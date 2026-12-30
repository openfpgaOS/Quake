/* SPDX-License-Identifier: GPL-2.0-or-later
 * A model's triangles in packets for the geometry worker: up to 32 corners and
 * the triangles between them. Part of of_gl1.c. */

typedef struct { int xyz; float s, t; } ofgl_alias_vertex_t;	/* of_alias_vertex_t */

typedef struct
{
	uint32_t rec;		/* 16 * position index */
	uint32_t s, t;		/* texels, 16.16 */
} ofgl_alias_out_t;

typedef struct
{
	uint16_t nverts, ntris;
	uint32_t list, words;	/* in the command lists: the first, on a cache line, and how many */
} ofgl_alias_packet_t;

typedef struct
{
	unsigned npackets, nout, list_words;
	int grouped;		/* the triangles are not in the order of the file */
	int bare;		/* the lists bring s and t (ofgl_alias_bare_layout) */
	uint32_t size;		/* texture width << 16 | height that s and t are for; 0: none */
	float max_st;		/* largest |s|, |t| in texels, at least 1; 0: out of range */
	ofgl_alias_out_t *out;	/* the corners of all packets in order */
	uint16_t *vert;		/* ... and their vertices in the mesh */
	uint16_t *at;		/* ... and 8 * position index */
	uint16_t *tris;		/* slots of a triangle's corners, five bits each */
	uint32_t *owners;	/* of every position: the packets with it, bit = number & 31 */
	void *memory[4];
	uint32_t *lists[4];	/* the triangles as commands, by the two cull bits */
	ofgl_alias_packet_t packets[];
} ofgl_alias_set_t;

/* An order in which neighbours follow each other, so that fewer corners are
 * sent in more than one packet. Opaque models only: blending needs the order
 * of the file. work: 2 * numverts + 5 * nt + 2 entries. */
static void
ofgl_alias_group(uint16_t *restrict order, uint16_t (*tri)[3], unsigned nt,
	unsigned numverts, uint16_t *work)
{
	uint16_t *first = work, *left = first + numverts + 1, *adj = left + numverts, *open = adj + 3 * nt;
	uint8_t *need = (uint8_t *)(open + nt);	/* corners outside the packet; 0xff: done */
	uint8_t *in = need + nt;		/* vertex is in the packet */
	unsigned nopen = 0, nverts = 0, ntris = 0, n = 0, scan = 0, sum = 0;

	/* The triangles of vertex v: adj[first[v]] to adj[first[v + 1] - 1]. */
	memset(left, 0, numverts * sizeof(*left));
	for (unsigned t = 0; t < nt; t++)
		for (int k = 0; k < 3; k++) left[tri[t][k]]++;
	for (unsigned v = 0; v < numverts; v++) first[v] = (uint16_t)(sum += left[v]);
	first[numverts] = (uint16_t)sum;
	for (unsigned t = nt; t-- > 0;)
		for (int k = 0; k < 3; k++) adj[--first[tri[t][k]]] = (uint16_t)t;
	memset(need, 3, nt);
	memset(in, 0, numverts);
	while (n < nt)
	{
		/* The fewest new corners; among equals the triangle whose corners
		 * have the fewest triangles left. */
		unsigned best = ~0u, pick = 0;
		for (unsigned i = 0; i < nopen;)
		{
			unsigned t = open[i];
			if (need[t] == 0xff) { open[i] = open[--nopen]; continue; }
			unsigned key = need[t] * 1024u + left[tri[t][0]] + left[tri[t][1]] + left[tri[t][2]];
			if (key < best && nverts + need[t] <= 32) { best = key; pick = t; }
			i++;
		}
		if (best == ~0u || ntris == OFQ2_WIDE_BATCH_TRIANGLES)
		{
			/* The next packet begins beside this one, or anywhere. */
			best = ~0u;
			for (unsigned i = 0; i < nopen; i++)
			{
				unsigned t = open[i], key = left[tri[t][0]] + left[tri[t][1]] + left[tri[t][2]];
				need[t] = 3;
				if (key < best) { best = key; pick = t; }
			}
			if (best == ~0u)
			{
				while (need[scan] == 0xff) scan++;
				pick = scan;
			}
			memset(in, 0, numverts);
			nopen = nverts = ntris = 0;
		}
		order[n++] = (uint16_t)pick; ntris++;
		need[pick] = 0xff;
		for (int k = 0; k < 3; k++)
		{
			unsigned v = tri[pick][k];
			left[v]--;
			if (in[v]) continue;
			in[v] = 1; nverts++;
			for (unsigned a = first[v]; a < first[v + 1]; a++)
			{
				unsigned t = adj[a];
				if (need[t] == 0xff) continue;
				if (need[t]-- == 3) open[nopen++] = (uint16_t)t;
			}
		}
	}
}

static ofgl_alias_set_t *
ofgl_alias_make_set(const ofgl_alias_vertex_t *vertices, const uint16_t *indices, int count,
	int numverts, int grouped)
{
	unsigned nt = 0, max = (unsigned)count / 3, nv = (unsigned)numverts, np = 0;
	if (max < 1 || max > 21000 || nv < 3 || nv > 32768) return NULL;
	for (unsigned v = 0; v < nv; v++)
		if ((unsigned)vertices[v].xyz >= np) np = (unsigned)vertices[v].xyz + 1;
	/* Triangles, order, and ofgl_alias_group's or the slots' room. */
	uint16_t *work = malloc((9 * max + 3 * nv + 2) * sizeof(*work));
	if (!work) return NULL;
	uint16_t (*tri)[3] = (uint16_t (*)[3])work, *order = work + 3 * max, *rest = order + max;
	for (unsigned i = 0; i < max; i++, indices += 3)
	{
		/* Shared indices have zero area; the CPU path rejects them too. */
		if (indices[0] == indices[1] || indices[1] == indices[2] || indices[0] == indices[2]) continue;
		memcpy(tri[nt++], indices, sizeof(tri[0]));
	}
	if (grouped && nt) ofgl_alias_group(order, tri, nt, nv, rest);
	else for (unsigned i = 0; i < nt; i++) order[i] = (uint16_t)i;

	/* A triangle joins the packet while its new corners fit the worker's 32
	 * slots. Twice: the first time only counts. */
	ofgl_alias_set_t *set = NULL;
	uint16_t *slot = rest;			/* packet number * 32 + slot + 1; 0: not sent yet */
	for (int fill = 0; nt && fill < 2; fill++)
	{
		unsigned npackets = 0, nout = 0, words = 0, nverts = 0, ntris = 0;
		memset(slot, 0, nv * sizeof(*slot));
		if (fill && !set) break;
		for (unsigned i = 0; i <= nt; i++)
		{
			const uint16_t *t = i < nt ? tri[order[i]] : NULL;
			const unsigned base = npackets * 32 + 1;
			unsigned fresh = 0;
			if (t) for (int k = 0; k < 3; k++) fresh += slot[t[k]] < base;
			if (!t || nverts + fresh > 32 || ntris == OFQ2_WIDE_BATCH_TRIANGLES)
			{
				if (fill)
				{
					ofgl_alias_packet_t *p = &set->packets[npackets];
					p->nverts = (uint16_t)nverts; p->ntris = (uint16_t)ntris;
					p->list = words; p->words = 2 * ntris;
				}
				words = (words + 2 * ntris + 15) & ~15u;
				npackets++;
				nverts = ntris = 0;
				if (!t) break;
				i--;
				continue;
			}
			unsigned word = 0;
			for (int k = 0; k < 3; k++)
			{
				if (slot[t[k]] < base)
				{
					slot[t[k]] = (uint16_t)(base + nverts++);
					if (fill)
					{
						set->vert[nout] = t[k];
						set->owners[vertices[t[k]].xyz] |= 1u << (npackets & 31u);
					}
					nout++;
				}
				word |= (slot[t[k]] - base) << (5 * k);
			}
			if (fill) set->tris[i] = (uint16_t)word;
			ntris++;
		}
		if (fill) break;
		if (npackets > 2047) break;	/* slot[] holds 16 bits */
		set = malloc(sizeof(*set) + npackets * sizeof(set->packets[0]) + np * sizeof(set->owners[0]) +
			nout * (sizeof(set->out[0]) + sizeof(set->vert[0]) + sizeof(set->at[0])) +
			nt * sizeof(set->tris[0]));
		if (!set) break;
		memset(set, 0, sizeof(*set));
		set->npackets = npackets; set->nout = nout; set->list_words = words;
		set->grouped = grouped;
		set->owners = (uint32_t *)(set->packets + npackets);
		memset(set->owners, 0, np * sizeof(set->owners[0]));
		set->out = (ofgl_alias_out_t *)(set->owners + np);
		set->vert = (uint16_t *)(set->out + nout);
		set->at = set->vert + nout;
		set->tris = set->at + nout;
	}
	free(work);
	return set;
}

/* Room in the lists for s and t of the corners too (OFQ2_TEXCOORDS) and all
 * triangles of a packet in one command (OFQ2_TRIANGLES). */
static void
ofgl_alias_bare_layout(ofgl_alias_set_t *set)
{
	unsigned words = 0;
	for (unsigned b = 0; b < set->npackets; b++)
	{
		ofgl_alias_packet_t *p = &set->packets[b];
		p->list = words;
		p->words = 2u + 2u * p->nverts + p->ntris;
		words = (words + p->words + 15) & ~15u;
	}
	set->list_words = words;
	set->bare = 1;
}
