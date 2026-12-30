/* SPDX-License-Identifier: GPL-2.0-or-later
 * MD2 models from the two packed animation frames to GPU commands. Part of
 * of_gl1.c.
 *
 * The general path interpolates every vertex into a float array, writes a
 * colour array, reads both back per vertex with the texture coordinates,
 * converts, and copies each vertex once more into its packets. Here one loop
 * goes over the model's positions and one over the vertices of the packets
 * (models on the geometry worker, whole or in parts), or one over the triangles
 * (without a worker that can take them).
 *
 * The triangles are the same, word for word: every float expression has the
 * operands and the order of ofgl_fetch_position, ofgl_classify_cvert,
 * ofgl_project_cvert and ofgl_emit_ctri. What is left out is what cannot
 * matter here: tests for infinities (the pose has finite bounds), the clamp
 * of screen coordinates inside the guard band, and the rebase of texture
 * coordinates (`regular` below).
 *
 * On the worker three things differ from ofgl_alias_gpu: an opaque model's
 * triangles are grouped so that fewer corners are sent (of_alias_packets.h),
 * the triangles come from a command list that the GPU reads by itself, and
 * the positions are interpolated in fixed point, which can round to the other
 * neighbour (1/256 unit). With OFQ2_CAP_BARE that list also brings the texture
 * coordinates, which never change: a corner is then two words from the CPU
 * instead of six, with the same result. */

#include "of_alias_packets.h"

typedef struct
{
	int regular;		/* no triangle lies beyond the first repeat of the skin */
	ofgl_alias_set_t *set[2];	/* packets, for fewer corners and in the order of the file */
} ofgl_alias_mesh_plan_t;

/* The positions of the present model. Larger ones take the general path. */
#define OFGL_ALIAS_XYZ 1024
#define OFGL_ALIAS_CORNERS 2048
typedef struct
{
	float sx, sy, iw;
	uint32_t xy;		/* screen y, x: 12.4 */
	int32_t depth;
	uint32_t code;		/* clipcode | viewcode << 8 */
	float x, y, z;
	uint32_t rgb;		/* rgb565 << 16 */
} ofgl_alias_point_t;
static union
{
	uint32_t rec[OFGL_ALIAS_XYZ][4];	/* geometry worker: rgb565 << 16, x, y, z */
	uint32_t brief[OFGL_ALIAS_XYZ][2];	/* ... y << 16 | x, rgb565 << 16 | z */
	ofgl_alias_point_t point[OFGL_ALIAS_XYZ];
} ofgl_alias_now;
#define ofgl_alias_rec ofgl_alias_now.rec
#define ofgl_alias_brief ofgl_alias_now.brief
#define ofgl_alias_point ofgl_alias_now.point
/* One vertex of the mesh: position and texture coordinates. */
typedef struct
{
	const ofgl_alias_point_t *p;
	uint32_t s, t;		/* texels, 16.16 */
	float mag;		/* largest of 1/z, s/z, t/z */
} ofgl_alias_corner_t;
static ofgl_alias_corner_t ofgl_alias_corner[OFGL_ALIAS_CORNERS];

static void
ofgl_alias_free_lists(ofgl_alias_set_t *set)
{
	for (int i = 0; i < 4; i++)
	{
		free(set->memory[i]);
		set->memory[i] = NULL;
		set->lists[i] = NULL;
	}
}

static void
ofgl_alias_free_set(ofgl_alias_set_t *set)
{
	if (!set) return;
	ofgl_alias_free_lists(set);
	free(set);
}

void
OFGL_FreeAliasPlan(void *slot)
{
	ofgl_alias_mesh_plan_t *plan = slot;
	if (!plan) return;
	OFGL_WorldStorageRelease();	/* the GPU may still have to read a list */
	ofgl_alias_free_set(plan->set[0]);
	ofgl_alias_free_set(plan->set[1]);
	free(plan);
}

static ofgl_alias_mesh_plan_t *
ofgl_alias_build_plan(const ofgl_alias_vertex_t *vertices, int numverts,
	const unsigned short *indices, int count)
{
	if (numverts < 3 || numverts > OFGL_ALIAS_CORNERS || count < 3) return NULL;
	ofgl_alias_mesh_plan_t *plan = calloc(1, sizeof(*plan));
	if (!plan) return NULL;
	/* ofgl_emit_ctri subtracts whole repeats of the texture, counted at the
	 * triangle's smallest coordinate. */
	plan->regular = 1;
	for (int i = 0; i < numverts; i++)
		if (!(vertices[i].s >= 0.0f && vertices[i].t >= 0.0f)) plan->regular = 0;
	for (int g = 0; g + 3 <= count; g += 3)
	{
		const ofgl_alias_vertex_t *a = &vertices[indices[g]], *b = &vertices[indices[g + 1]],
			*c = &vertices[indices[g + 2]];
		if (!((a->s < 1.0f || b->s < 1.0f || c->s < 1.0f) &&
			(a->t < 1.0f || b->t < 1.0f || c->t < 1.0f))) plan->regular = 0;
	}
	return plan;
}

/* While a level loads: the packets, which otherwise the first picture with the
 * model has to wait for (0.2 to 0.4 million cycles). ordered: see
 * ofgl_alias_get_set. */
void
OFGL_PrepareAliasPlan(void **slot, const void *mesh_vertices, int numverts,
	const unsigned short *indices, int count, int ordered)
{
	const ofgl_alias_vertex_t *vertices = mesh_vertices;
	if (!*slot) *slot = ofgl_alias_build_plan(vertices, numverts, indices, count);
	ofgl_alias_mesh_plan_t *plan = *slot;
	ordered = ordered != 0;
	if (plan && plan->regular && !plan->set[ordered])
		plan->set[ordered] = ofgl_alias_make_set(vertices, indices, count, numverts, !ordered);
}

/* The packets for this draw with the texture coordinates for its skin, or NULL.
 * Blending needs the order of the file, and so does the weapon: its depth
 * reaches the limit 8 units from the eye, and among nearer triangles the last
 * one is seen. */
static ofgl_alias_set_t *
ofgl_alias_get_set(ofgl_alias_mesh_plan_t *plan, const ofgl_alias_vertex_t *vertices,
	int numverts, const unsigned short *indices, int count, float tw, float th)
{
	const int ordered = ofgl_blend_on || ofgl_depth_scale != 1.0f;
	ofgl_alias_set_t *set = plan->set[ordered];
	uint32_t size = ((uint32_t)tw << 16) | (uint32_t)th;
	if (set && set->size == size) return set->max_st > 0.0f ? set : NULL;
	if (!set && !(set = plan->set[ordered] =
		ofgl_alias_make_set(vertices, indices, count, numverts, !ordered)))
		return NULL;
	float max_st = 1.0f;
	if (set->bare)
	{
		/* Another skin size: the lists hold the texture coordinates. */
		OFGL_WorldStorageRelease();
		ofgl_alias_free_lists(set);
	}
	set->size = size;
	for (unsigned k = 0; k < set->nout; k++)
	{
		ofgl_alias_out_t *o = &set->out[k];
		const ofgl_alias_vertex_t *v = &vertices[set->vert[k]];
		float s = v->s * tw, t = v->t * th;
		float m = fmaxf(fabsf(s), fabsf(t));
		if (!ofgl_finite(m) || m > 32767.0f)
		{
			set->max_st = 0.0f;
			return NULL;
		}
		if (m > max_st) max_st = m;
		o->rec = (uint32_t)v->xyz * sizeof(ofgl_alias_rec[0]);
		set->at[k] = (uint16_t)(v->xyz * sizeof(ofgl_alias_brief[0]));
		o->s = (uint32_t)(int32_t)lrintf(s * 65536.0f);
		o->t = (uint32_t)(int32_t)lrintf(t * 65536.0f);
	}
	set->max_st = max_st;
	return set;
}

/* The triangles of all packets as commands. They never change, so the GPU
 * reads them from memory (0x65) and the queue carries three words a packet
 * instead of two a triangle. NULL: send them with the packet. With
 * OFQ2_CAP_BARE the texture coordinates of the corners are in front of them. */
static const uint32_t *
ofgl_alias_lists(ofgl_alias_set_t *set, unsigned cull)
{
	if (set->lists[cull]) return set->lists[cull];
	if (!OFQ2_Supports(OFQ2_CAP_INDEXED_FETCH)) return NULL;
	if (!set->bare && OFQ2_Supports(OFQ2_CAP_BARE)) ofgl_alias_bare_layout(set);
	void *memory = malloc(set->list_words * sizeof(uint32_t) + 63);
	if (!memory) return NULL;
	uint32_t *lists = (uint32_t *)(((uintptr_t)memory + 63) & ~(uintptr_t)63);
	const uint16_t *d = set->tris;
	const ofgl_alias_out_t *o = set->out;
	for (unsigned b = 0; b < set->npackets; b++)
	{
		uint32_t *w = lists + set->packets[b].list;
		if (set->bare)
		{
			*w++ = OFQ2_TEXCOORDS(set->packets[b].nverts);
			for (unsigned k = 0; k < set->packets[b].nverts; k++, o++) { *w++ = o->s; *w++ = o->t; }
			*w++ = OFQ2_TRIANGLES(set->packets[b].ntris);
			for (unsigned k = 0; k < set->packets[b].ntris; k++) *w++ = *d++ | cull << 15;
			continue;
		}
		for (unsigned k = 0; k < set->packets[b].ntris; k++, w += 2)
		{
			w[0] = 0x5b000001u;
			w[1] = *d++ | cull << 15;
		}
	}
	OFQ2_CacheClean(lists, set->list_words * sizeof(uint32_t));
	set->memory[cull] = memory;
	return set->lists[cull] = lists;
}

/* rgb565 << 16 of the normals under the model's light, valid for those that
 * occur in its front frame. The limits 0 and 255 apply before the conversion,
 * which gives the same integers. */
static uint32_t ofgl_alias_colour[256];

/* The normals of the front frame, for a model without a list of them. */
static unsigned __attribute__((noinline))
ofgl_alias_find_normals(const of_alias_pose_t *pose, uint8_t list[257])
{
	uint8_t seen[256] = {0};
	unsigned n = 0;
	const uint8_t *f = pose->front;
	for (int i = 0; i < pose->num_xyz; i++, f += 4)
	{
		list[n] = f[3];
		n += !seen[f[3]];
		seen[f[3]] = 1;
	}
	return n;
}

/* Two at a time: the multiplications of one fill the pauses of the other. */
static inline void __attribute__((always_inline))
ofgl_alias_light(const of_alias_pose_t *pose, const uint8_t *restrict list, unsigned count, const int limits)
{
	const float *restrict dots = pose->shadedots;
	const uint16_t *restrict red = pose->rgb565[0], *restrict green = pose->rgb565[1],
		*restrict blue = pose->rgb565[2];
	const float base = pose->ambient, r = pose->shadelight[0], g = pose->shadelight[1], b = pose->shadelight[2];
	uint32_t *restrict colour = ofgl_alias_colour;
#define OFGL_ALIAS_LIMITS(v) (limits ? fminf(fmaxf(v, 0.0f), 255.0f) : (v))
	for (; count >= 2; count -= 2, list += 2)
	{
		const unsigned n = list[0], m = list[1];
		const float l = dots[n], k = dots[m];
		float r0 = base + l * r, g0 = base + l * g, b0 = base + l * b, r1 = base + k * r, g1 = base + k * g, b1 = base + k * b;
		r0 = r0 * 255.0f; g0 = g0 * 255.0f; b0 = b0 * 255.0f;
		r1 = r1 * 255.0f; g1 = g1 * 255.0f; b1 = b1 * 255.0f;
		r0 = OFGL_ALIAS_LIMITS(r0); g0 = OFGL_ALIAS_LIMITS(g0); b0 = OFGL_ALIAS_LIMITS(b0);
		r1 = OFGL_ALIAS_LIMITS(r1); g1 = OFGL_ALIAS_LIMITS(g1); b1 = OFGL_ALIAS_LIMITS(b1);
		const uint32_t c0 = (uint32_t)(red[(int)r0] | green[(int)g0] | blue[(int)b0]),
			c1 = (uint32_t)(red[(int)r1] | green[(int)g1] | blue[(int)b1]);
		colour[n] = c0 << 16; colour[m] = c1 << 16;
	}
	if (count)
	{
		const unsigned n = list[0];
		const float l = dots[n];
		float r0 = base + l * r, g0 = base + l * g, b0 = base + l * b;
		r0 = r0 * 255.0f; g0 = g0 * 255.0f; b0 = b0 * 255.0f;
		r0 = OFGL_ALIAS_LIMITS(r0); g0 = OFGL_ALIAS_LIMITS(g0); b0 = OFGL_ALIAS_LIMITS(b0);
		colour[n] = (uint32_t)(red[(int)r0] | green[(int)g0] | blue[(int)b0]) << 16;
	}
#undef OFGL_ALIAS_LIMITS
}

static void
ofgl_alias_colours(const of_alias_pose_t *pose)
{
	uint8_t found[257];
	const uint8_t *list = pose->normals;
	unsigned count = pose->num_normals;
	if (!count) { list = found; count = ofgl_alias_find_normals(pose, found); }
	const float *l = pose->shadelight;
	/* No dot is above 2: a light up to one half stays below the limit. */
	if (fminf(l[0], fminf(l[1], l[2])) >= 0.0f && pose->ambient >= 0.0f && pose->ambient + fmaxf(l[0], fmaxf(l[1], l[2])) <= 1.0f)
		ofgl_alias_light(pose, list, count, 0);
	else
		ofgl_alias_light(pose, list, count, 1);
}

/* Interpolated position k of the pose. */
#define OFGL_ALIAS_LERP(px, py, pz, f, b) \
	float px = (float)(b)[0] * bx, py = (float)(b)[1] * by, pz = (float)(b)[2] * bz; \
	{ float qx = (float)(f)[0] * fx, qy = (float)(f)[1] * fy, qz = (float)(f)[2] * fz; \
	px = mx + px; py = my + py; pz = mz + pz; \
	px = px + qx; py = py + qy; pz = pz + qz; }

/* Colour and position of every vertex of the pose for the worker: rgb565 << 16
 * and x, y, z in 24.8. size: no coordinate is larger. The sums keep up to 15
 * more bits (all that fit; most models are smaller than 255 units). */
static void
ofgl_alias_records(const of_alias_pose_t *pose, float size)
{
	const uint8_t *restrict f = pose->front, *restrict b = pose->back;
	uint32_t *restrict w = ofgl_alias_rec[0], *const end = w + 4 * pose->num_xyz;
	int bits = 15;
	for (float limit = 255.0f; size >= limit && bits > 0; limit = limit + limit) bits--;
	const float scale = (float)(256 << bits);
	const uint32_t half = (1u << bits) >> 1;
	const uint32_t mx = (uint32_t)(int32_t)lrintf(pose->move[0] * scale) + half,
		my = (uint32_t)(int32_t)lrintf(pose->move[1] * scale) + half,
		mz = (uint32_t)(int32_t)lrintf(pose->move[2] * scale) + half;
	const uint32_t fx = (uint32_t)(int32_t)lrintf(pose->frontv[0] * scale),
		fy = (uint32_t)(int32_t)lrintf(pose->frontv[1] * scale),
		fz = (uint32_t)(int32_t)lrintf(pose->frontv[2] * scale);
	const uint32_t bx = (uint32_t)(int32_t)lrintf(pose->backv[0] * scale),
		by = (uint32_t)(int32_t)lrintf(pose->backv[1] * scale),
		bz = (uint32_t)(int32_t)lrintf(pose->backv[2] * scale);
	for (; w != end; w += 4, f += 4, b += 4)
	{
		uint32_t x = f[0] * fx + b[0] * bx, y = f[1] * fy + b[1] * by, z = f[2] * fz + b[2] * bz;
		w[0] = ofgl_alias_colour[f[3]];
		w[1] = (uint32_t)((int32_t)(x + mx) >> bits);
		w[2] = (uint32_t)((int32_t)(y + my) >> bits);
		w[3] = (uint32_t)((int32_t)(z + mz) >> bits);
	}
}

/* The same in two words for a model within 127 units: y << 16 | x and
 * rgb565 << 16 | z in signed 8.8. fold: of coordinates that many times as large. */
static void
ofgl_alias_brief_records(const of_alias_pose_t *pose, float fold)
{
	const float scale = 8388608.0f * fold;	/* 1/256 unit and 15 more bits */
	const uint32_t half = 1u << 14;
	const uint32_t mx = (uint32_t)(int32_t)lrintf(pose->move[0] * scale) + half,
		my = (uint32_t)(int32_t)lrintf(pose->move[1] * scale) + half,
		mz = (uint32_t)(int32_t)lrintf(pose->move[2] * scale) + half;
	uint32_t fx = (uint32_t)(int32_t)lrintf(pose->frontv[0] * scale),
		fy = (uint32_t)(int32_t)lrintf(pose->frontv[1] * scale),
		fz = (uint32_t)(int32_t)lrintf(pose->frontv[2] * scale);
	const uint32_t bx = (uint32_t)(int32_t)lrintf(pose->backv[0] * scale),
		by = (uint32_t)(int32_t)lrintf(pose->backv[1] * scale),
		bz = (uint32_t)(int32_t)lrintf(pose->backv[2] * scale);
	const uint32_t *restrict colour = ofgl_alias_colour;
	const uint8_t *restrict f = pose->front, *restrict b = pose->back;
	uint32_t *restrict w = ofgl_alias_brief[0], *const end = w + 2 * pose->num_xyz;
	if (f == b)
	{
		/* A model that does not move its parts: whole numbers, same sum. */
		fx += bx; fy += by; fz += bz;
		for (; w != end; w += 2, f += 4)
		{
			uint32_t c = colour[f[3]], x = f[0] * fx, y = f[1] * fy, z = f[2] * fz;
			x += mx; y += my; z += mz;
			w[0] = ((y << 1) & 0xffff0000u) | (x << 1) >> 16;
			w[1] = c | (z << 1) >> 16;
		}
		return;
	}
	for (; w != end; w += 2, f += 4, b += 4)
	{
		uint32_t c = colour[f[3]], x = f[0] * fx + b[0] * bx, y = f[1] * fy + b[1] * by,
			z = f[2] * fz + b[2] * bz;
		x += mx; y += my; z += mz;
		w[0] = ((y << 1) & 0xffff0000u) | (x << 1) >> 16;
		w[1] = c | (z << 1) >> 16;
	}
}

/* The records of n corners. */
static inline void __attribute__((always_inline))
ofgl_alias_put_brief(uint32_t *restrict w, const uint16_t *restrict at, unsigned n)
{
	const byte *const rec = (const byte *)ofgl_alias_brief;
	for (; n >= 4; n -= 4, at += 4, w += 8)
	{
		const uint32_t *r0 = (const uint32_t *)(rec + at[0]), *r1 = (const uint32_t *)(rec + at[1]),
			*r2 = (const uint32_t *)(rec + at[2]), *r3 = (const uint32_t *)(rec + at[3]);
		uint32_t a0 = r0[0], b0 = r0[1], a1 = r1[0], b1 = r1[1],
			a2 = r2[0], b2 = r2[1], a3 = r3[0], b3 = r3[1];
		w[0] = a0; w[1] = b0; w[2] = a1; w[3] = b1;
		w[4] = a2; w[5] = b2; w[6] = a3; w[7] = b3;
	}
	for (; n; n--, at++, w += 2)
	{
		const uint32_t *r = (const uint32_t *)(rec + at[0]);
		uint32_t a = r[0], b = r[1];
		w[0] = a; w[1] = b;
	}
}
static inline void __attribute__((always_inline))
ofgl_alias_put_wide(uint32_t *restrict w, const ofgl_alias_out_t *restrict o, unsigned n)
{
	for (unsigned k = 0; k < n; k++, w += 6, o++)
	{
		const uint32_t *r = (const uint32_t *)((const byte *)ofgl_alias_rec + o->rec);
		uint32_t w0 = r[0], x = r[1], y = r[2], z = r[3];
		w[0] = w0 | k; w[1] = x; w[2] = y; w[3] = z;
		w[4] = o->s; w[5] = o->t;
	}
}

/* The corners of all packets without texture coordinates. 0: nothing sent. */
static int
ofgl_alias_send_brief(const ofgl_alias_set_t *set, const uint32_t *lists)
{
	const uint16_t *at = set->at;
	for (const ofgl_alias_packet_t *p = set->packets, *last = p + set->npackets; p != last; p++)
	{
		uint32_t *w = OFQ2_BareListBegin(p->nverts, 2);
		if (!w) return p != set->packets;
		ofgl_alias_put_brief(w, at, p->nverts);
		at += p->nverts;
		OFQ2_WideListCommit(lists + p->list, p->words);
	}
	return 1;
}

static int
ofgl_alias_send_bare(const ofgl_alias_set_t *set, const uint32_t *lists)
{
	const ofgl_alias_out_t *o = set->out;
	for (const ofgl_alias_packet_t *p = set->packets, *last = p + set->npackets; p != last; p++)
	{
		uint32_t *restrict w = OFQ2_BareListBegin(p->nverts, 4);
		if (!w) return p != set->packets;
		for (unsigned k = 0; k < p->nverts; k++, w += 4, o++)
		{
			const uint32_t *r = (const uint32_t *)((const byte *)ofgl_alias_rec + o->rec);
			uint32_t w0 = r[0], x = r[1], y = r[2], z = r[3];
			w[0] = w0 | k; w[1] = x; w[2] = y; w[3] = z;
		}
		OFQ2_WideListCommit(lists + p->list, p->words);
	}
	return 1;
}

/* The rule for the texture's precision (ofgl_world_precision) is meant for
 * triangles as large as the screen. Those of a model are small, so eight times
 * as much is allowed: the measured error stays below 1/50 texel. */
#define OFGL_ALIAS_SPREAD 1048576.0f

/* A whole model on the worker. The conditions of ofgl_alias_gpu, but with that
 * limit and from 8 units on, and its state. */
static int
ofgl_alias_pose_gpu(const of_alias_pose_t *pose, ofgl_alias_set_t *set)
{
	if (!ofgl_alias_cv || !ofgl_alias_cv->value || ofgl_batch_region < 1 ||
		!OFQ2_Supports(OFQ2_CAP_WIDE) || ofgl_depth_scale != 1.0f ||
		!ofgl_world_raw_matrix)
		return 0;
	/* max_st bounds s * 256 / z. */
	float min_z, max_z;
	const float span = set->max_st + 1.0f;
	if (ofgl_box_bounds(ofgl_draw_center, ofgl_draw_extent, 0, &min_z, &max_z) < 1 ||
		!(min_z >= 8.0f && max_z <= 4096.0f) || min_z < set->max_st / 32.0f ||
		!(span * span * max_z <= OFGL_ALIAS_SPREAD * min_z))
		return 0;
	float size = 0.0f;
	for (int i = 0; i < 3; i++)
		size = fmaxf(size, fabsf(ofgl_draw_center[i]) + ofgl_draw_extent[i]);
	if (!(size < 4194304.0f)) return 0;
	if (ofgl_blend_on)
	{
		if (pose->alpha == 0) return 1;
		if (pose->alpha != ofgl_batch_alpha)
		{
			ofgl_setup_tri_state(ofgl_batch_tex, pose->alpha);
			ofgl_batch_alpha = pose->alpha;
		}
	}
	if (!OFQ2_SetObjectState(&ofgl_world_object))
		return 0;

	const uint32_t cull = ofgl_cull_on ?
		((ofgl_cull_face == GL_FRONT) == (ofgl_front_face == GL_CCW) ? 1u : 2u) : 0u;
	const uint32_t *lists = ofgl_alias_lists(set, cull);
	ofgl_alias_colours(pose);
	if (lists && set->bare && size < 127.0f)
	{
		ofgl_alias_brief_records(pose, 1.0f);
		return ofgl_alias_send_brief(set, lists);
	}
	ofgl_alias_records(pose, size);
	if (lists && set->bare) return ofgl_alias_send_bare(set, lists);

	const uint16_t *d = set->tris;
	const ofgl_alias_out_t *o = set->out;
	for (const ofgl_alias_packet_t *p = set->packets, *last = p + set->npackets; p != last; p++)
	{
		unsigned nverts = p->nverts;
		uint32_t *w = lists ? OFQ2_WideListBegin(nverts) :
			OFQ2_WideBatchBegin(nverts, p->ntris);
		if (!w) return p != set->packets;
		ofgl_alias_put_wide(w, o, nverts);
		w += 6 * nverts; o += nverts;
		if (lists)
		{
			OFQ2_WideListCommit(lists + p->list, p->words);
			continue;
		}
		for (const uint16_t *end = d + p->ntris; d != end; w += 2)
		{
			w[0] = 0x5b000001u;
			w[1] = *d++ | cull << 15;
		}
		OFQ2_WideBatchCommit();
	}
	return 1;
}

/* A triangle that crosses the near plane or the guard band. */
static void __attribute__((noinline))
ofgl_alias_clipped(const ofgl_alias_vertex_t *vertices, const unsigned short *g, int alpha,
	float tw, float th)
{
	ofgl_cvert_t v[3];
	for (int k = 0; k < 3; k++)
	{
		const ofgl_alias_vertex_t *m = &vertices[g[k]];
		const ofgl_alias_point_t *p = &ofgl_alias_point[m->xyz];
		v[k].x = p->x; v[k].y = p->y; v[k].z = p->z;
		v[k].clipcode = (uint8_t)p->code; v[k].viewcode = (uint8_t)(p->code >> 8);
		ofgl_project_cvert(&v[k]);
		v[k].s = m->s * tw; v[k].t = m->t * th;
		v[k].rgb = (uint16_t)(p->rgb >> 16); v[k].a = (uint8_t)alpha;
		v[k].attrs_valid = 1;
	}
	ofgl_clipped_tri(&v[0], &v[1], &v[2], tw, th);
}

static void
ofgl_alias_pose_cpu(const of_alias_pose_t *pose, const ofgl_alias_vertex_t *vertices,
	int numverts, const unsigned short *indices, int count, float tw, float th)
{
	const int alpha = ofgl_blend_on ? pose->alpha : 255;
	const int inside = ofgl_batch_inside;
	const float *mv = OFGL_MV;
	const float xc = ofgl_pc_xc, yc = ofgl_pc_yc, xs = ofgl_pc_xs, ys = ofgl_pc_ys;
	const float near = ofgl_pc_near, left = ofgl_view_left, right = ofgl_view_right,
		top = ofgl_view_top, bottom = ofgl_view_bottom;
	const float depth_scale = 1073741824.0f * ofgl_depth_scale;
	const float m0 = mv[0], m1 = mv[1], m2 = mv[2], m4 = mv[4], m5 = mv[5], m6 = mv[6],
		m8 = mv[8], m9 = mv[9], m10 = mv[10], m12 = mv[12], m13 = mv[13], m14 = mv[14];
	const float mx = pose->move[0], my = pose->move[1], mz = pose->move[2];
	const float fx = pose->frontv[0], fy = pose->frontv[1], fz = pose->frontv[2];
	const float bx = pose->backv[0], by = pose->backv[1], bz = pose->backv[2];

	ofgl_alias_colours(pose);
	const uint8_t *restrict f = pose->front, *restrict b = pose->back;
	for (ofgl_alias_point_t *p = ofgl_alias_point, *end = p + pose->num_xyz; p != end; p++, f += 4, b += 4)
	{
		OFGL_ALIAS_LERP(wx, wy, wz, f, b)
		float x = m0 * wx, y = m1 * wx, z = m2 * wx;
		x = x + m4 * wy; y = y + m5 * wy; z = z + m6 * wy;
		x = x + m8 * wz; y = y + m9 * wz; z = z + m10 * wz;
		x = x + m12; y = -(y + m13); z = -(z + m14);
		p->x = x; p->y = y; p->z = z;
		float px = xs * x, py = ys * y;
		uint32_t code = 0;
		if (!inside)
		{
			float l = px + left * z, r = -px + right * z, u = py + top * z, d = -py + bottom * z;
			float gx, gy;
			ofgl_reach(z, &gx, &gy);
			code = (uint32_t)(z < near) | (uint32_t)(l + gx < 0.0f) << 1 | (uint32_t)(r + gx < 0.0f) << 2 |
				(uint32_t)(u + gy < 0.0f) << 3 | (uint32_t)(d + gy < 0.0f) << 4 |
				(uint32_t)(l + z < 0.0f) << 8 | (uint32_t)(r + z < 0.0f) << 9 |
				(uint32_t)(u + z < 0.0f) << 10 | (uint32_t)(d + z < 0.0f) << 11;
		}
		p->code = code;
		p->rgb = ofgl_alias_colour[f[3]];
		/* A clipped triangle projects its corners again (ofgl_alias_clipped). */
		float iw = 1.0f / z;
		float sx = xc + px * iw, sy = yc + py * iw;
		p->iw = iw; p->sx = sx; p->sy = sy;
		if (code & 0xffu) continue;
		float depth = fmaxf(1.0f, fminf(iw * depth_scale, 2147483520.0f));
		p->xy = ((uint32_t)lrintf(sy * 16.0f) << 16) | (uint16_t)lrintf(sx * 16.0f);
		p->depth = (int32_t)lrintf(depth);
	}
	ofgl_alias_corner_t *restrict c = ofgl_alias_corner;
	for (const ofgl_alias_vertex_t *m = vertices, *end = m + numverts; m != end; m++, c++)
	{
		const ofgl_alias_point_t *p = &ofgl_alias_point[m->xyz];
		float s = m->s * tw, t = m->t * th, iw = p->iw;
		c->p = p;
		float ms = s * iw, mt = t * iw;
		c->s = (uint32_t)(int32_t)lrintf(s * 65536.0f);
		c->t = (uint32_t)(int32_t)lrintf(t * 65536.0f);
		c->mag = fmaxf(iw, fmaxf(ms, mt));
	}

	/* Which sign of the area faces the viewer; 0: both. */
	int ready = 0;
	const int face = !ofgl_cull_on ? 0 : (ofgl_cull_face == GL_FRONT) == (ofgl_front_face == GL_CCW) ? 1 : -1;
	for (const unsigned short *g = indices, *end = indices + count / 3 * 3; g != end; g += 3)
	{
		const ofgl_alias_corner_t *c0 = &ofgl_alias_corner[g[0]], *c1 = &ofgl_alias_corner[g[1]],
			*c2 = &ofgl_alias_corner[g[2]];
		const ofgl_alias_point_t *p0 = c0->p, *p1 = c1->p, *p2 = c2->p;
		const uint32_t k0 = p0->code, k1 = p1->code, k2 = p2->code;
		if (k0 & k1 & k2) continue;
		if ((k0 | k1 | k2) & 0xffu)
		{
			if (alpha && ofgl_draw_enabled(OFGL_DRAW_CLIPPED))
				ofgl_alias_clipped(vertices, g, alpha, tw, th);
			continue;
		}
		const float ax = p0->sx, ay = p0->sy;
		const float ex = p1->sx - ax, fy1 = p2->sy - ay, fx1 = p2->sx - ax, ey = p1->sy - ay;
		const float area = ex * fy1 - fx1 * ey;
		if (face > 0 ? !(area > 0.0f) : face < 0 ? !(area < 0.0f) : area == 0.0f) continue;
		if (alpha == 0) continue;
		if (alpha != ofgl_batch_alpha)
		{
			ofgl_setup_tri_state(ofgl_batch_tex, alpha);
			ofgl_batch_alpha = alpha;
		}
		if (!ready && !(ready = OFQ2_VertTriReady())) return;
		uint32_t *restrict w = OFQ2_VertTriBegin();
		float scale = OFGL_ZI_TARGET / fmaxf(fmaxf(c0->mag, c1->mag), c2->mag);
		w[1] = p0->xy; w[2] = p1->xy; w[3] = p2->xy;
		w[4] = c0->s; w[5] = c1->s; w[6] = c2->s;
		w[7] = c0->t; w[8] = c1->t; w[9] = c2->t;
		w[13] = p1->rgb | (p0->rgb >> 16);
		w[14] = p2->rgb >> 16;
		w[15] = (uint32_t)p0->depth; w[16] = (uint32_t)p1->depth; w[17] = (uint32_t)p2->depth;
		scale = 65536.0f * fmaxf(scale, 1.0f);
		w[10] = (uint32_t)(int32_t)lrintf(p0->iw * scale);
		w[11] = (uint32_t)(int32_t)lrintf(p1->iw * scale);
		w[12] = (uint32_t)(int32_t)lrintf(p2->iw * scale);
		OFQ2_VertTriCommit();
	}
}

/* ---- Parts of a model --------------------------------------------------------
 *
 * A model that the worker cannot take as a whole: one that comes too close, or
 * the weapon in the player's hands, which reaches behind the near plane. Nearly
 * all of it can go there all the same. Only triangles with a corner nearer than
 * a limit remain, and most of these lie beside the view. The others take the
 * general way, except that corners which they share with the worker's triangles
 * get the worker's place on the screen.
 *
 * The weapon's depth is 16 times that of its distance (ofgl_depth_scale). It
 * comes from a camera space 16 times as large, 2^38 / (16 * 256 z), and the
 * factor 256 of OFQ2_CAP_BARE. Its positions are up to four times as fine.
 * Less than 8 units from the eye this depth is at its limit and the last
 * triangle is seen, so the order of the file stays (ofgl_alias_part_slots). */
#define OFGL_ALIAS_MARGIN 0.03125f	/* more than the distances here are off */
typedef struct
{
	const of_alias_pose_t *pose;
	const ofgl_alias_vertex_t *vertices;
	const ofq2_object_state_t *object;
	const uint32_t *lists;
	int brief, alpha, ordered;
	float face;		/* sign of the camera space's determinant that is seen, 0: both */
	float near;		/* the worker takes corners from this distance on */
	float tw, th;
	/* The packet at hand, its triangles that the worker has yet to get, and
	 * whether the state and the corners are there. */
	const ofgl_alias_packet_t *packet;
	const uint16_t *at;
	int ready, sent;
	unsigned ngood;
	uint32_t good[OFQ2_WIDE_BATCH_TRIANGLES];
	/* The positions before that limit, and those behind the near plane. */
	struct { uint32_t close, behind; } marks[OFGL_ALIAS_XYZ / 32];
} ofgl_alias_parts_t;

static inline void __attribute__((always_inline))
ofgl_alias_position(int brief, unsigned xyz, int32_t q[3])
{
	if (brief)
	{
		const uint32_t *r = ofgl_alias_brief[xyz];
		q[0] = (int16_t)r[0]; q[1] = (int32_t)r[0] >> 16; q[2] = (int16_t)r[1];
	}
	else
	{
		const uint32_t *r = ofgl_alias_rec[xyz];
		q[0] = (int32_t)r[1]; q[1] = (int32_t)r[2]; q[2] = (int32_t)r[3];
	}
}

/* Marks the positions nearer than a->near. Returns the packets that have one. */
static inline uint32_t __attribute__((always_inline))
ofgl_alias_find_close(ofgl_alias_parts_t *a, const uint32_t *owners, float fold, const int brief)
{
	const float *mv = OFGL_MV;
	/* The distance less the limit, 2^22 times fold to a unit. Coordinates below
	 * 2^15 and a row of length 1: no sum leaves 32 bits. */
	const uint32_t r0 = (uint32_t)(int32_t)lrintf(-mv[2] * 16384.0f),
		r1 = (uint32_t)(int32_t)lrintf(-mv[6] * 16384.0f),
		r2 = (uint32_t)(int32_t)lrintf(-mv[10] * 16384.0f),
		r3 = (uint32_t)(int32_t)lrintf((-mv[14] - a->near) * (4194304.0f * fold));
	const int32_t behind = (int32_t)lrintf((ofgl_pc_near - OFGL_ALIAS_MARGIN - a->near) * (4194304.0f * fold));
	const unsigned n = (unsigned)a->pose->num_xyz;
	uint32_t packets = 0;
	memset(a->marks, 0, (n + 31) / 32 * sizeof(a->marks[0]));
	for (unsigned i = 0; i < n; i++)
	{
		int32_t q[3];
		ofgl_alias_position(brief, i, q);
		const int32_t z = (int32_t)((uint32_t)q[0] * r0 + (uint32_t)q[1] * r1 + (uint32_t)q[2] * r2 + r3);
		if (z >= 0) continue;
		a->marks[i >> 5].close |= 1u << (i & 31u);
		a->marks[i >> 5].behind |= (uint32_t)(z < behind) << (i & 31u);
		packets |= owners[i];
	}
	return packets;
}

/* A position in the camera's space and where it lies, once for all triangles. */
static ofgl_cvert_t * __attribute__((noinline))
ofgl_alias_part_point(const of_alias_pose_t *pose, unsigned xyz)
{
	const unsigned slot = xyz & (OFGL_VMEMO_N - 1);
	const int32_t key = (int32_t)(ofgl_alias_keytag | xyz);
	ofgl_cvert_t *v = &ofgl_vmemo[slot];
	if (ofgl_vmemo_idx[slot] == key) return v;
	ofgl_vmemo_idx[slot] = key;
	const float *mv = OFGL_MV;
	const float mx = pose->move[0], my = pose->move[1], mz = pose->move[2];
	const float fx = pose->frontv[0], fy = pose->frontv[1], fz = pose->frontv[2];
	const float bx = pose->backv[0], by = pose->backv[1], bz = pose->backv[2];
	const float m0 = mv[0], m1 = mv[1], m2 = mv[2], m4 = mv[4], m5 = mv[5], m6 = mv[6],
		m8 = mv[8], m9 = mv[9], m10 = mv[10], m12 = mv[12], m13 = mv[13], m14 = mv[14];
	const uint8_t *f = pose->front + 4 * xyz, *b = pose->back + 4 * xyz;
	OFGL_ALIAS_LERP(wx, wy, wz, f, b)
	float x = m0 * wx, y = m1 * wx, z = m2 * wx;
	x = x + m4 * wy; y = y + m5 * wy; z = z + m6 * wy;
	x = x + m8 * wz; y = y + m9 * wz; z = z + m10 * wz;
	v->x = x + m12; v->y = -(y + m13); v->z = -(z + m14);
	v->projected_valid = v->attrs_valid = 0;
	ofgl_classify_cvert(v);
	return v;
}

/* With OFQ2_CAP_BARE: what has come together of a packet that is not whole. Its
 * corners go once; CPU triangles leave them in their slots, and the state. */
static void
ofgl_alias_part_slots(ofgl_alias_parts_t *a)
{
	const ofgl_alias_packet_t *p = a->packet;
	const unsigned n = a->ngood;
	a->ngood = 0;
	if (!n || (!a->ready && !(a->ready = OFQ2_SetObjectState(a->object)))) return;
	if (!a->sent)
	{
		uint32_t *w = OFQ2_BareListBegin(p->nverts, 2);
		if (!w) return;
		ofgl_alias_put_brief(w, a->at, p->nverts);
		/* only the texture coordinates from the list */
		OFQ2_WideListCommit(a->lists + p->list, 1u + 2u * p->nverts);
		a->sent = 1;
	}
	OFQ2_DrawSlots(a->good, n);
}

/* One triangle on the CPU. */
static void __attribute__((noinline))
ofgl_alias_part_tri(ofgl_alias_parts_t *a, const uint16_t *vert, unsigned word)
{
	const of_alias_pose_t *pose = a->pose;
	const ofgl_alias_vertex_t *m[3];
	ofgl_cvert_t v[3];
	unsigned clip = 0, all = 0xffffu;
	for (int k = 0; k < 3; k++, word >>= 5)
	{
		m[k] = &a->vertices[vert[word & 31u]];
		const ofgl_cvert_t *p = ofgl_alias_part_point(pose, (unsigned)m[k]->xyz);
		clip |= p->clipcode;
		all &= p->clipcode | (unsigned)p->viewcode << 8;
	}
	if (all) return;
	for (int k = 0; k < 3; k++)
	{
		const unsigned xyz = (unsigned)m[k]->xyz;
		ofgl_cvert_t *p = ofgl_alias_part_point(pose, xyz);
		if (!p->attrs_valid)
		{
			/* also behind the near plane, towards which an edge is cut */
			p->rgb = (uint16_t)(ofgl_alias_colour[pose->front[4 * xyz + 3]] >> 16);
			p->a = (uint8_t)a->alpha;
			p->attrs_valid = 1;
			int32_t q[3];
			ofgl_alias_position(a->brief, xyz, q);
			if (!(p->clipcode & 1u) && ((a->marks[xyz >> 5].close >> (xyz & 31u) & 1u) ||
				!ofgl_worker_corner(a->object, q, a->object->near_clip, 1, p)))
				ofgl_project_cvert(p);
		}
		v[k] = *p;
		v[k].s = m[k]->s * a->tw; v[k].t = m[k]->t * a->th;
	}
	if (!clip)
	{
		if (!ofgl_front_visible(&v[0], &v[1], &v[2])) return;
		if (a->ordered) ofgl_alias_part_slots(a);
		ofgl_emit_ctri(&v[0], &v[1], &v[2], a->tw, a->th);
		return;
	}
	/* It turns the same way as its part before the camera. */
	const float turn = v[0].x * (v[1].y * v[2].z - v[1].z * v[2].y) +
		v[0].y * (v[1].z * v[2].x - v[1].x * v[2].z) + v[0].z * (v[1].x * v[2].y - v[1].y * v[2].x);
	if (turn * a->face < 0.0f) return;
	if (!ofgl_draw_enabled(OFGL_DRAW_CLIPPED)) return;
	if (a->ordered) ofgl_alias_part_slots(a);
	ofgl_clipped_tri(&v[0], &v[1], &v[2], a->tw, a->th);
}

/* 0: nothing drawn. */
static int
ofgl_alias_pose_parts(const of_alias_pose_t *pose, ofgl_alias_set_t *set,
	const ofgl_alias_vertex_t *vertices, float tw, float th)
{
	static ofq2_object_state_t weapon_object;
	const int weapon = ofgl_depth_scale == 16.0f;
	if (!ofgl_alias_cv || !ofgl_alias_cv->value || !ofgl_batch_bounded ||
		(!weapon && ofgl_depth_scale != 1.0f) ||
		!OFQ2_Supports(weapon ? OFQ2_CAP_BARE : OFQ2_CAP_WIDE))
		return 0;
	if (ofgl_batch_region < 0) return 1;	/* beyond a side of the view */

	/* The box of the pose in the camera's space. */
	const float *mv = OFGL_MV, *c = ofgl_draw_center, *e = ofgl_draw_extent;
	float mid[3], half[3], size = 0.0f, fold = 1.0f;
	for (int r = 0; r < 3; r++)
	{
		mid[r] = mv[r] * c[0] + mv[4 + r] * c[1] + mv[8 + r] * c[2] + mv[12 + r];
		half[r] = fabsf(mv[r]) * e[0] + fabsf(mv[4 + r]) * e[1] + fabsf(mv[8 + r]) * e[2];
		size = fmaxf(size, fabsf(c[r]) + e[r]);
	}
	/* The worker's corners stay in front of the near plane, out of the way of
	 * the attributes' limit (s * 256 / z, as in ofgl_alias_pose_gpu), so far
	 * away that the texture is exact at the model's far end and, here by their
	 * distance alone, within ofgl_band_far pixels of the view. */
	const float far = half[2] - mid[2], span = set->max_st + 1.0f;
	float near = weapon ? ofgl_pc_near : fmaxf(ofgl_pc_near, fmaxf(8.0f, set->max_st / 32.0f));
	near = fmaxf(near, span * span * far * (1.0f / OFGL_ALIAS_SPREAD));
	near = fmaxf(near, fmaxf((fabsf(mid[0]) + half[0]) * fabsf(ofgl_pc_xs),
		(fabsf(mid[1]) + half[1]) * fabsf(ofgl_pc_ys)) / ofgl_band_far) + OFGL_ALIAS_MARGIN;
	if (weapon)
		while (fold < 4.0f && size * 2.0f * fold < 127.0f) fold *= 2.0f;
	if (!(size < 127.0f) || !(far > near) || !(far * fold < 500.0f)) return 0;

	const uint32_t cull = ofgl_cull_on ?
		((ofgl_cull_face == GL_FRONT) == (ofgl_front_face == GL_CCW) ? 1u : 2u) : 0u;
	const uint32_t *lists = ofgl_alias_lists(set, cull);
	ofgl_alias_parts_t a;
	a.pose = pose; a.vertices = vertices; a.object = &ofgl_world_object; a.lists = lists;
	a.brief = lists && set->bare; a.alpha = ofgl_blend_on ? pose->alpha : 255;
	a.ordered = a.brief && !set->grouped; a.ready = 0;
	/* The weapon in the left hand is mirrored by the projection. */
	a.face = !cull ? 0.0f : (cull == 1u) == (ofgl_pc_xs * ofgl_pc_ys > 0.0f) ? 1.0f : -1.0f;
	a.near = near; a.tw = tw; a.th = th;
	if (weapon)
	{
		if (!a.brief || !ofgl_object_state(&weapon_object, 16.0f, fold)) return 0;
		weapon_object.depth_256 = 1;
		a.object = &weapon_object;
	}
	else
	{
		ofgl_world_prepare();
		if (!ofgl_world_raw_matrix) return 0;
	}
	if (a.alpha == 0) return 1;

	ofgl_alias_colours(pose);
	uint32_t close;
	if (a.brief)
	{
		ofgl_alias_brief_records(pose, fold);
		close = ofgl_alias_find_close(&a, set->owners, fold, 1);
	}
	else
	{
		ofgl_alias_records(pose, size);
		close = ofgl_alias_find_close(&a, set->owners, fold, 0);
	}
	/* Blending needs the order of the file throughout. */
	if (ofgl_blend_on && close) return 0;

	if (a.alpha != ofgl_batch_alpha)
	{
		ofgl_setup_tri_state(ofgl_batch_tex, a.alpha);
		ofgl_batch_alpha = a.alpha;
	}
	const uint16_t *tri = set->tris, *vert = set->vert, *at = set->at;
	const ofgl_alias_out_t *o = set->out;
	int drawn = 1;
	/* What the worker's triangles may have for corners the CPU's keep as well. */
	ofgl_reach_near = ofgl_band_far;
	for (unsigned i = 0; i < set->npackets; i++)
	{
		const ofgl_alias_packet_t *p = &set->packets[i];
		const int whole = !(close >> (i & 31u) & 1u);
		unsigned ngood = p->ntris;
		if (!whole)
		{
			a.packet = p; a.at = at; a.sent = 0; a.ngood = 0;
			uint32_t near_slots = 0, hidden = 0;
			for (unsigned k = 0; k < p->nverts; k++)
			{
				const unsigned xyz = at[k] / sizeof(ofgl_alias_brief[0]);
				const uint32_t n = a.marks[xyz >> 5].close >> (xyz & 31u) & 1u,
					h = a.marks[xyz >> 5].behind >> (xyz & 31u) & 1u;
				near_slots |= n << k; hidden |= h << k;
			}
			if (hidden != ~0u >> (32u - p->nverts))
				for (const uint16_t *t = tri, *end = t + p->ntris; t != end; t++)
				{
					const unsigned word = *t, s1 = word >> 5 & 31u, s2 = word >> 10 & 31u;
					if (!((near_slots >> (word & 31u) | near_slots >> s1 | near_slots >> s2) & 1u))
						a.good[a.ngood++] = word | cull << 15;
					else if (!(hidden >> (word & 31u) & hidden >> s1 & hidden >> s2 & 1u))
						ofgl_alias_part_tri(&a, vert, word);
				}
			if (a.brief) ofgl_alias_part_slots(&a);
			ngood = a.ngood;
		}
		if (ngood)
		{
			if (!a.ready && !(a.ready = OFQ2_SetObjectState(a.object))) { drawn = i != 0; break; }
			uint32_t *w = a.brief ? OFQ2_BareListBegin(p->nverts, 2) :
				lists && whole ? OFQ2_WideListBegin(p->nverts) : OFQ2_WideBatchBegin(p->nverts, ngood);
			if (!w) { drawn = i != 0; break; }
			if (a.brief) ofgl_alias_put_brief(w, at, p->nverts);
			else ofgl_alias_put_wide(w, o, p->nverts);
			if (whole && lists) OFQ2_WideListCommit(lists + p->list, p->words);
			else
			{
				w += 6 * p->nverts;
				for (unsigned k = 0; k < ngood; k++, w += 2)
				{
					w[0] = 0x5b000001u;
					w[1] = whole ? tri[k] | cull << 15 : a.good[k];
				}
				OFQ2_WideBatchCommit();
			}
		}
		at += p->nverts; o += p->nverts; vert += p->nverts; tri += p->ntris;
	}
	ofgl_reach_near = ofgl_band_near;
	return drawn;
}

/* Draw one model. *slot keeps the mesh's plan (OFGL_FreeAliasPlan). What the
 * loops here do not cover goes through the general path on the arrays that
 * pose->expand makes. */
void
OFGL_DrawAliasPose(const of_alias_pose_t *pose, void **slot, const void *mesh_vertices,
	int numverts, const unsigned short *indices, int count)
{
	const ofgl_alias_vertex_t *vertices = mesh_vertices;
	const ofq2_texture_t *tex;
	float tw, th;
	if (!ofgl_draw_enabled(OFGL_DRAW_INDEXED)) return;
	if (!*slot) *slot = ofgl_alias_build_plan(vertices, numverts, indices, count);
	ofgl_alias_mesh_plan_t *plan = *slot;
	if (!plan || pose->num_xyz > OFGL_ALIAS_XYZ || (ofgl_bisect_cv && ofgl_bisect_cv->value))
	{
		OFGL_DrawAliasElements(&vertices[0].xyz, sizeof(vertices[0]), pose->expand(pose), indices, count);
		return;
	}
	/* ofgl_begin3d wants a position array; nothing here reads it. */
	ofgl_array_t saved = ofgl_va_vertex;
	ofgl_va_vertex.ptr = pose->front;
	if (ofgl_begin3d(&tex, &tw, &th))
	{
		ofgl_alias_set_t *set = ofgl_attrs.mode == OFGL_ATTR_RGBA && ofgl_attrs.uv_ptr && plan->regular ?
			ofgl_alias_get_set(plan, vertices, numverts, indices, count, tw, th) : NULL;
		if (set)
		{
			if (!ofgl_alias_pose_gpu(pose, set) &&
				!ofgl_alias_pose_parts(pose, set, vertices, tw, th))
				ofgl_alias_pose_cpu(pose, vertices, numverts, indices, count, tw, th);
		}
		else
		{
			ofgl_va_vertex.ptr = (const byte *)pose->expand(pose);
			ofgl_va_vertex.size = 3;
			ofgl_va_vertex.stride = 4 * sizeof(float);
			if (!ofgl_alias_gpu((const byte *)&vertices[0].xyz, sizeof(vertices[0]), indices, count, tw, th))
				for (int g = 0; g + 3 <= count; g += 3)
					ofgl_alias_tri(indices[g], indices[g + 1], indices[g + 2],
						(const byte *)&vertices[0].xyz, sizeof(vertices[0]), tw, th);
		}
		ofgl_end3d();
	}
	ofgl_va_vertex = saved;
}
