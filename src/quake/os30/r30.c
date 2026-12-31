/* os30 prototype: Quake's world, doors, monsters and weapon through Quake 2's
 * GL layer (of_gl1.c). */
#include "quakedef.h"
#include "r_local.h"
#include "d_local.h"
#include <glad/glad.h>
#include "openfpga/of_world.h"
#include "r30.h"
#define NUMVERTEXNORMALS 162

/* ---- what the rest of the engine expects of the renderer ---- */
cvar_t	r_drawentities = {"r_drawentities","1"}, r_drawviewmodel = {"r_drawviewmodel","1"};
cvar_t	r_drawparticles = {"r_drawparticles","1",true}, r_dynamic = {"r_dynamic","1",true};
cvar_t	r_fullbright = {"r_fullbright","0"}, r_ambient = {"r_ambient","0"}, r_waterwarp = {"r_waterwarp","0"};
cvar_t	r_drawworld = {"r_drawworld","1"};
refdef_t	r_refdef;
vec3_t	vup, vpn, vright, r_origin, modelorg, r_entorigin;
vec3_t	r_pright, r_pup, r_ppn;
float	xscaleshrink, yscaleshrink;
entity_t	*currententity;
int		r_framecount = 1, r_visframecount, d_lightstylevalue[256], r_pixbytes = 1;
mleaf_t	*r_viewleaf, *r_oldviewleaf;
texture_t	*r_notexture_mip;
qboolean	r_cache_thrash;
extern cvar_t scr_fov, scr_viewsize;
float r_avertexnormals[NUMVERTEXNORMALS][3] = {
#include "anorms.h"
};

unsigned q30_colors[256], q30_skincolors[256];

/* ---- surfaces ---- */
typedef struct s30_s
{
	ofgl_world_poly_t *poly, *glow;	/* glow: again for the bright texels */
	unsigned short	tex;		/* number in r30_tex */
	unsigned char	flags;		/* SURF_PLANEBACK, S30_* */
	unsigned char	page;
	unsigned char	light_s, light_t, smax, tmax, lit;
	unsigned char	styles[MAXLIGHTMAPS];
	short			cached[MAXLIGHTMAPS];
	int				sky;		/* first sky polygon + 1 */
	short			box[6];		/* mins, maxs */
	struct s30_s	*fine;		/* cut small, for dynamic lights */
	struct s30_s	*more;		/* the rest of a polygon with over 32 corners */
} s30_t;
#define S30_LOOSE	0x40
#define S30_SKY		SURF_DRAWSKY
#define S30_TURB	SURF_DRAWTURB
typedef struct { msurface_t *surfaces; int num; s30_t s[1]; } b30_t;

#define MAX_TEX30	1000
static texture_t *r30_tex[MAX_TEX30];
/* Size in the GPU. The light unit needs the texture unstretched, and the GPU
 * needs powers of two: a 48 x 48 button is kept as 64 x 64 or 128 x 128 of
 * the repeated texture, as large as its surfaces need. */
static unsigned short r30_tw[MAX_TEX30], r30_th[MAX_TEX30];
static int		r30_numtex;
static byte		r30_glows[MAX_TEX30];
static unsigned short r30_first[MAX_TEX30], r30_last[MAX_TEX30];
#define MAX_DRAW30	8192
int OFGL_StrictDepth (int strict);
static struct { ofgl_world_poly_t *poly; unsigned short next, pad; } r30_draws[MAX_DRAW30];
static int		r30_numdraws;
static unsigned short r30_used[MAX_TEX30], r30_numused;

static void		*r30_blocks[2048];	/* memory of this map */
static int		r30_numblocks;
static byte		*r30_pool; static int r30_left;
/* Walls that a dynamic light falls on are cut small in a memory of their own,
 * which starts again when it is full. */
#define FINE_BLOCKS	40
#define MAX_FINE	2048
static byte		*r30_fineblock[FINE_BLOCKS];
static s30_t	*r30_finelist[MAX_FINE];
static int		r30_fineused, r30_fineat, r30_numfine, r30_force;	/* force: largest size of a piece, or 0 */
static void *R30_FineAlloc (int size)
{
	void *p;
	if (r30_fineat + size > 65536) { r30_fineused++; r30_fineat = 0; }
	p = (byte *)(((uintptr_t)r30_fineblock[r30_fineused] + 63) & ~63) + r30_fineat;
	r30_fineat += size;
	return memset (p, 0, size);
}
static int R30_FineRoom (void)
{
	int i;
	if (r30_fineused >= FINE_BLOCKS - 2 || r30_numfine == MAX_FINE) return 0;
	for (i=r30_fineused ; i<r30_fineused+2 ; i++) if (!r30_fineblock[i] && !(r30_fineblock[i] = malloc (65536 + 64))) return 0;
	return 1;
}
static void R30_FineReset (void)
{
	while (r30_numfine) r30_finelist[--r30_numfine]->fine = NULL;
	r30_fineused = r30_fineat = 0;
}
static void *R30_Alloc (int size)
{
	void *p;
	size = (size + 63) & ~63;
	if (r30_force) return R30_FineAlloc (size);
	if (size > r30_left)
	{
		int n = size > 65536 ? size : 65536;
		if (r30_numblocks == 2048 || !(r30_pool = calloc (1, n + 64))) Sys_Error ("R30_Alloc: out of memory");
		r30_blocks[r30_numblocks++] = r30_pool;
		r30_pool = (byte *)(((uintptr_t)r30_pool + 63) & ~63); r30_left = n;
	}
	p = r30_pool; r30_pool += size; r30_left -= size;
	return p;
}

/* ---- lightmap pages ---- */
#define PAGES 32
static short	r30_height[PAGES][128];
static int		r30_numpages;
static int R30_LightBlock (int w, int h, int *x, int *y)
{
	int p, i, j, best, best2;
	for (p=0 ; p<PAGES ; p++)
	{
		best = 128;
		for (i=0 ; i<=128-w ; i++)
		{
			best2 = 0;
			for (j=0 ; j<w ; j++)
			{
				if (r30_height[p][i+j] >= best) break;
				if (r30_height[p][i+j] > best2) best2 = r30_height[p][i+j];
			}
			if (j == w) { *x = i; *y = best = best2; }
		}
		if (best + h > 128) continue;
		for (i=0 ; i<w ; i++) r30_height[p][*x + i] = best + h;
		if (p >= r30_numpages) r30_numpages = p + 1;
		return p;
	}
	return -1;
}

/* Light at the corners of the walls, which are cut where it bends (r30_corner,
 * the way of Quake 2), or per pixel in squares of 16 units ("-r_squares").
 * Quake's light table is texel x light / 128 up to twice the texel; the light
 * unit gives 2 x texel x luxel. Corners give 1 x, so their wall textures are
 * stored 1.5 times as bright, like the skins. */
static int	r30_corner = 1;
static byte	r30_luxels[18*18];	/* the surface that was built last */
static void R30_BuildLight (const msurface_t *surf, s30_t *s, int upload)
{
	unsigned		block[18*18];
	const byte		*in = surf->samples;
	int				i, m, size = s->smax * s->tmax, x, y;
	unsigned short	*page = OFGL_LightmapPage (TEX_LIGHTMAPS + s->page), *out;
	unsigned		amb = r_refdef.ambientlight << 8;

	if (!page) return;
	if (r_fullbright.value || !cl.worldmodel->lightdata) amb = 255 << 8;
	for (i=0 ; i<size ; i++) block[i] = amb;
	for (m=0 ; m<MAXLIGHTMAPS && s->styles[m] != 255 ; m++)
	{
		unsigned scale = s->cached[m] = d_lightstylevalue[s->styles[m]];
		if (in) for (i=0 ; i<size ; i++) block[i] += *in++ * scale;
	}
	for (y=0, i=0 ; y<s->tmax ; y++)
	{
		out = page + (s->light_t + y) * 128 + s->light_s;
		for (x=0 ; x<s->smax ; x++, i++)
		{
			unsigned l = block[i] >> 8;
			l = (r30_corner ? q30_corner : q30_light)[l > 255 ? 255 : l];
			out[x] = ((l & 0xf8) << 8) | ((l & 0xfc) << 3) | (l >> 3);
		}
	}
	if (upload) OFGL_LightmapPageChanged (TEX_LIGHTMAPS + s->page, s->light_s, s->light_t, s->smax, s->tmax);
}

/* All its lights as bright as they can be: where a wall is cut must fit the
 * light of a lamp that is off when the map starts. */
static void R30_FullLight (const msurface_t *surf, const s30_t *s)
{
	int i, m, size = s->smax * s->tmax;
	for (i=0 ; i<size ; i++)
	{
		int l = 0;
		if (!surf->samples) l = 255;
		else for (m=0 ; m<MAXLIGHTMAPS && s->styles[m] != 255 ; m++) l += surf->samples[m*size + i];
		r30_luxels[i] = q30_corner[l > 255 ? 255 : l];
	}
}

/* ---- sky: polygons cut to 128 units, texture coordinates per picture ---- */
typedef struct { int first, count, next; } sky30_t;
#define MAX_SKYV 12000
static float	(*r30_skyv)[3];
static float	(*r30_skyst)[2];
static sky30_t	*r30_skyp;
static int		r30_numskyv, r30_numskyp;
static void R30_CutSky (int n, float *v, s30_t *s)
{
	vec3_t	mins, maxs;
	float	dist[64], m, frac, front[64][3], back[64][3];
	int		i, j, k, f, b;

	if (n > 60) return;
	for (j=0 ; j<3 ; j++)
	{
		mins[j] = 9999; maxs[j] = -9999;
		for (i=0 ; i<n ; i++) { m = v[i*3+j]; if (m < mins[j]) mins[j] = m; if (m > maxs[j]) maxs[j] = m; }
	}
	for (i=0 ; i<3 ; i++)
	{
		m = 128 * floorf ((mins[i] + maxs[i]) * 0.5f / 128 + 0.5f);
		if (maxs[i] - m < 8 || m - mins[i] < 8) continue;
		for (j=0 ; j<n ; j++) dist[j] = v[j*3+i] - m;
		f = b = 0;
		for (j=0 ; j<n ; j++)
		{
			float *p = v + j*3, *q = v + ((j+1) % n)*3, d = dist[j], e = dist[(j+1) % n];
			if (d >= 0) { VectorCopy (p, front[f]); f++; }
			if (d <= 0) { VectorCopy (p, back[b]); b++; }
			if ((d > 0 && e < 0) || (d < 0 && e > 0))
			{
				frac = d / (d - e);
				for (k=0 ; k<3 ; k++) front[f][k] = back[b][k] = p[k] + frac*(q[k] - p[k]);
				f++; b++;
			}
		}
		R30_CutSky (f, front[0], s); R30_CutSky (b, back[0], s);
		return;
	}
	if (r30_numskyv + n > MAX_SKYV || r30_numskyp == MAX_SKYV/3) return;
	r30_skyp[r30_numskyp].first = r30_numskyv; r30_skyp[r30_numskyp].count = n; r30_skyp[r30_numskyp].next = s->sky;
	s->sky = ++r30_numskyp;
	memcpy (r30_skyv[r30_numskyv], v, n * 12); r30_numskyv += n;
}

/* How many of 1000 texels glow in the dark. */
static int R30_Glow (const byte *p, int n)
{
	int i, c = 0;
	for (i=0 ; i<n ; i++) c += p[i] >= 256 - vid.fullbright;
	return c ? c * 1000LL / n + 1 : 0;
}

static int R30_AnyGlow (texture_t *t)
{
	static texture_t *last; static int glows; static byte *map;
	texture_t *a = t; int i;
	if (t == last && map == (byte *)cl.worldmodel->textures) return glows;
	last = t; map = (byte *)cl.worldmodel->textures; glows = 0;
	for (i=0 ; a && i<20 && !glows ; i++, a = a->anim_next == t ? NULL : a->anim_next)
	{
		glows = R30_Glow ((byte *)a + a->offsets[0], a->width * a->height) != 0;
		if (a->alternate_anims) glows |= R30_Glow ((byte *)a->alternate_anims + a->alternate_anims->offsets[0], a->alternate_anims->width * a->alternate_anims->height) != 0;
	}
	return glows;
}

/* ---- a brush model's surfaces ---- */
static int R30_TexNumber (texture_t *t, int w, int h)
{
	int i;
	for (i=0 ; i<r30_numtex ; i++) if (r30_tex[i] == t && r30_tw[i] == w && r30_th[i] == h) return i;
	if (r30_numtex == MAX_TEX30) return 0;
	r30_tex[r30_numtex] = t; r30_tw[r30_numtex] = w; r30_th[r30_numtex] = h;
	return r30_numtex++;
}

/* The GPU size of a dimension whose coordinates run from a to b. */
static int R30_Tile (int size, float a, float b, float *base)
{
	int w = 16;
	*base = 0;
	if (!(size & (size - 1))) return size;
	*base = floorf (a / size) * size;
	while (w < size || (w < b - *base && w < 1024)) w <<= 1;
	return w;
}

static float *R30_Corner (model_t *m, msurface_t *f, int i)
{
	int e = m->surfedges[f->firstedge + i];
	return e > 0 ? m->vertexes[m->edges[e].v[0]].position : m->vertexes[m->edges[-e].v[1]].position;
}

/* Does the light of the luxels a..b, c..d differ from what its corners give? */
static int	r30_bend = 24, r30_mincut = 48, r30_pieces;
static int R30_Bends (const s30_t *s, int a, int b, int c, int d)
{
	int x, y, w = b - a, h = d - c;
	const byte *l = r30_luxels;
	int l0 = l[c*s->smax+a], l1 = l[c*s->smax+b], l2 = l[d*s->smax+a], l3 = l[d*s->smax+b];
	for (y=c ; y<=d ; y++)
		for (x=a ; x<=b ; x++)
		{
			float u = w ? (float)(x-a)/w : 0, v = h ? (float)(y-c)/h : 0;
			float want = (l0*(1-u) + l1*u)*(1-v) + (l2*(1-u) + l3*u)*v;
			if (fabsf (l[y*s->smax+x] - want) > r30_bend) return 1;
		}
	return 0;
}

typedef struct { float o[7], s, t; } corner30_t;
typedef struct { msurface_t *f; s30_t *s; int first, glow; } cut30_t;
#define TEX_WHITE	(TEX_LIGHTMAPS + 40)	/* a page without shadows: for what the light leaves alone */
/* The luxel at or below / above a texture coordinate. */
static int R30_Luxel (float a, int min, int max, int up)
{
	a = (a - min) / 16;
	a = up ? ceilf (a - 0.01f) : floorf (a + 0.01f);
	return a < 0 ? 0 : a > max - 1 ? max - 1 : a;
}

static void R30_CutWall (cut30_t *c, const corner30_t *v, int n)
{
	msurface_t	*f = c->f;
	s30_t		*s = c->s, *d;
	corner30_t	side[2][40];
	float		lo[2], hi[2];
	int			i, j, k, x, count[2] = {0, 0};

	if (n < 3) return;
	for (k=0 ; k<2 ; k++)
	{
		lo[k] = 1e9; hi[k] = -1e9;
		for (i=0 ; i<n ; i++) { float a = (&v[i].s)[k]; if (a < lo[k]) lo[k] = a; if (a > hi[k]) hi[k] = a; }
	}
	if (r30_corner && !(s->flags & S30_TURB) && n <= 36
		&& ((r30_force && (hi[0] - lo[0] > r30_force || hi[1] - lo[1] > r30_force)) || R30_Bends (s, R30_Luxel (lo[0], f->texturemins[0], s->smax, 0), R30_Luxel (hi[0], f->texturemins[0], s->smax, 1),
			R30_Luxel (lo[1], f->texturemins[1], s->tmax, 0), R30_Luxel (hi[1], f->texturemins[1], s->tmax, 1))))
	{
		k = hi[1] - lo[1] > hi[0] - lo[0];
		/* A small thing such as a switch in the wall is dark at its corners
		 * and bright inside. */
		if (hi[k] - lo[k] > (s->smax <= 5 && s->tmax <= 5 ? 16 : r30_numblocks > 240 ? 128 : r30_mincut))
		{	/* on the coarsest line of the texture's grid that is well inside,
			 * so that neighbours are cut at the same places */
			float at = 0, room = (hi[k] - lo[k]) * 0.25f;
			int grid;
			for (grid=256 ; grid>=16 ; grid>>=1)
			{
				at = grid * floorf ((lo[k] + hi[k]) * 0.5f / grid + 0.5f);
				if (at - lo[k] >= room && hi[k] - at >= room) break;
			}
			if (grid >= 16)
			{
				for (i=0 ; i<n ; i++)
				{
					const corner30_t *p = v + i, *q = v + (i+1) % n;
					float a = (&p->s)[k] - at, b = (&q->s)[k] - at;
					if (fabsf (a) < 0.01f) a = 0;
					if (fabsf (b) < 0.01f) b = 0;
					if (a >= 0) side[0][count[0]++] = *p;
					if (a <= 0) side[1][count[1]++] = *p;
					if ((a > 0 && b < 0) || (a < 0 && b > 0))
					{	/* from the same end on both walls of an edge */
						corner30_t m;
						int turn = 0;
						for (j=0 ; j<3 ; j++) if (p->o[j] != q->o[j]) { turn = p->o[j] > q->o[j]; break; }
						if (turn) { const corner30_t *e = p; float g = a; p = q; q = e; a = b; b = g; }
						for (j=0 ; j<9 ; j++) { float g = ((float *)p)[j]; ((float *)&m)[j] = g + (((float *)q)[j] - g) * (a / (a - b)); }
						side[0][count[0]++] = m; side[1][count[1]++] = m;
					}
				}
				R30_CutWall (c, side[0], count[0]);
				R30_CutWall (c, side[1], count[1]);
				return;
			}
		}
	}
	for (x = 1 ; x < n - 1 ; x += 30)
	{	/* a fan of up to 32 corners around corner 0 */
		int num = n - x + 1 > 32 ? 32 : n - x + 1;
		float *o = R30_Alloc (num * 7 * sizeof(float));
		d = s;
		if (!c->first) { d = R30_Alloc (sizeof(s30_t)); d->tex = s->tex; d->more = s->more; s->more = d; }
		c->first = 0;
		for (j=0 ; j<num ; j++) memcpy (o + j*7, v[j ? x + j - 1 : 0].o, 28);
		d->poly = OFGL_BuildWorldPoly (R30_Alloc (OFGL_WorldPolyBytes (num)), o, num);
		OFGL_SetWorldPolyPage (d->poly, s->flags & S30_TURB ? TEX_WHITE : TEX_LIGHTMAPS + s->page);
		if (c->glow && (d->glow = OFGL_BuildWorldPoly (R30_Alloc (OFGL_WorldPolyBytes (num)), o, num)))
			OFGL_SetWorldPolyPage (d->glow, TEX_WHITE);
		r30_pieces++;
	}
}

static void R30_BuildPolys (model_t *m, msurface_t *f, s30_t *s)
{
	static corner30_t v[64];
	mtexinfo_t *ti = f->texinfo;
	cut30_t	cut = {f, s, 1, !(s->flags & S30_TURB) && R30_AnyGlow (ti->texture)};
	float	tw = 64, th = 64, bs = 0, bt = 0;
	int		j;

	if (!(s->flags & S30_TURB))
	{
		tw = R30_Tile (ti->texture->width, f->texturemins[0], f->texturemins[0] + f->extents[0], &bs);
		th = R30_Tile (ti->texture->height, f->texturemins[1], f->texturemins[1] + f->extents[1], &bt);
		R30_FullLight (f, s);
	}
	for (j=0 ; j<f->numedges && j<64 ; j++)
	{
		float *o = v[j].o, *p = R30_Corner (m, f, j);
		float a = DotProduct (p, ti->vecs[0]) + ti->vecs[0][3], e = DotProduct (p, ti->vecs[1]) + ti->vecs[1][3];
		int k;
		VectorCopy (p, o);
		v[j].s = a; v[j].t = e;
		o[3] = (a - bs) / tw; o[4] = (e - bt) / th;
		o[5] = (a - f->texturemins[0] + s->light_s*16 + 8) / 2048;
		o[6] = (e - f->texturemins[1] + s->light_t*16 + 8) / 2048;
		for (k=0 ; k<3 ; k++)
		{
			if (!j || floorf (p[k]) < s->box[k]) s->box[k] = floorf (p[k]);
			if (!j || ceilf (p[k]) > s->box[3+k]) s->box[3+k] = ceilf (p[k]);
		}
	}
	R30_CutWall (&cut, v, j);
}

static b30_t *R30_BuildBrush (model_t *m)
{
	b30_t	*b = R30_Alloc (sizeof(b30_t) + m->numsurfaces * sizeof(s30_t));
	int		i, j, x, y, n;
	static int page_full;

	b->surfaces = m->surfaces; b->num = m->numsurfaces;
	page_full = 0;
	for (i=0 ; i<m->numsurfaces ; i++)
	{
		msurface_t	*f = m->surfaces + i;
		s30_t		*s = b->s + i;
		mtexinfo_t	*ti = f->texinfo;
		float		tw = ti->texture->width, th = ti->texture->height, bs = 0, bt = 0;

		s->flags = f->flags & (SURF_PLANEBACK | SURF_DRAWSKY | SURF_DRAWTURB);
		n = f->numedges;
		if (f->flags & SURF_DRAWSKY)
		{
			float p[64][3];
			for (j=0 ; j<n && j<60 ; j++) VectorCopy (R30_Corner (m, f, j), p[j]);
			s->tex = R30_TexNumber (ti->texture, tw, th);
			R30_CutSky (j, p[0], s);
			continue;
		}
		if (f->flags & SURF_DRAWTURB) { s->tex = R30_TexNumber (ti->texture, tw, th); tw = th = 64; }
		else
		{
			tw = R30_Tile (tw, f->texturemins[0], f->texturemins[0] + f->extents[0], &bs);
			th = R30_Tile (th, f->texturemins[1], f->texturemins[1] + f->extents[1], &bt);
			s->tex = R30_TexNumber (ti->texture, tw, th);
			memcpy (s->styles, f->styles, sizeof(s->styles));
			s->smax = (f->extents[0]>>4) + 1; s->tmax = (f->extents[1]>>4) + 1;
			j = R30_LightBlock (s->smax, s->tmax, &x, &y);
			if (j < 0) { page_full++; j = x = y = 0; }
			else { s->page = j; s->light_s = x; s->light_t = y; R30_BuildLight (f, s, 0); }
		}
		R30_BuildPolys (m, f, s);
	}
	if (page_full) Con_Printf ("os30: %d surfaces without lightmap space\n", page_full);
	/* May what is known of a node's box be used for its surfaces? */
	for (i=0 ; i<m->numnodes ; i++)
	{
		mnode_t *node = m->nodes + i;
		for (j=0 ; j<node->numsurfaces ; j++)
		{
			msurface_t *f = m->surfaces + node->firstsurface + j;
			for (x=0 ; x<f->numedges ; x++)
				for (y=0 ; y<3 ; y++)
				{
					float c = R30_Corner (m, f, x)[y];
					if (c < node->minmaxs[y] - 1 || c > node->minmaxs[3+y] + 1) b->s[node->firstsurface + j].flags |= S30_LOOSE;
				}
		}
	}
	return b;
}

static void R30_Upload (int texnum, int w, int h, const byte *data, const unsigned *colors, int store)
{
	extern int ofgl_store_texture;
	int old = ofgl_store_texture;
	ofgl_store_texture = store;
	glBindTexture (GL_TEXTURE_2D, texnum);
	OFGL_TexImage8 (w, h, data, colors);
	ofgl_store_texture = old;
}

/* ---- sprites: explosions, bubbles ---- */
static struct { mspriteframe_t *frame; float s, t; } r30_sprites[TEX_PARTICLE - TEX_SPRITES];
static int r30_numsprites;
static int R30_SpriteTexture (mspriteframe_t *f)
{
	unsigned colors[256];
	int i, y, w = 1, h = 1;
	byte *d;
	for (i=0 ; i<r30_numsprites ; i++) if (r30_sprites[i].frame == f) return i;
	if (i == TEX_PARTICLE - TEX_SPRITES) return 0;
	while (w < f->width) w <<= 1;
	while (h < f->height) h <<= 1;
	d = malloc (w * h);
	memset (d, 255, w * h);
	for (y=0 ; y<f->height ; y++) memcpy (d + y*w, f->pixels + y*f->width, f->width);
	memcpy (colors, q30_colors, sizeof(colors)); colors[255] = 0;
	R30_Upload (TEX_SPRITES + i, w, h, d, colors, 2);
	free (d);
	r30_sprites[i].frame = f; r30_sprites[i].s = (float)f->width / w; r30_sprites[i].t = (float)f->height / h;
	r30_numsprites++;
	return i;
}
static void R30_UploadSprites (void)
{
	int i, j, k;
	model_t *m;
	r30_numsprites = 0;
	for (i=1 ; i<MAX_MODELS && (m = cl.model_precache[i]) ; i++)
	{
		msprite_t *p = m->cache.data;
		if (m->type != mod_sprite || !p) continue;
		for (j=0 ; j<p->numframes ; j++)
		{
			mspritegroup_t *g = (mspritegroup_t *)p->frames[j].frameptr;
			if (p->frames[j].type == SPR_SINGLE) R30_SpriteTexture (p->frames[j].frameptr);
			else for (k=0 ; k<g->numframes ; k++) R30_SpriteTexture (g->frames[k]);
		}
	}
}
/* Its picture of now, and where the sides lie from its middle. */
static mspriteframe_t *R30_Sprite (entity_t *e, vec3_t right, vec3_t up)
{
	msprite_t	*p = e->model->cache.data;
	int			i, frame = e->frame;
	vec3_t		fw;
	float		a;

	if (!p) return NULL;
	if (frame < 0 || frame >= p->numframes) frame = 0;
	VectorCopy (vright, right); VectorCopy (vup, up);
	if (p->type == SPR_ORIENTED) AngleVectors (e->angles, fw, right, up);
	else if (p->type == SPR_FACING_UPRIGHT || p->type == SPR_VP_PARALLEL_UPRIGHT)
	{
		vec3_t d;
		if (p->type == SPR_FACING_UPRIGHT) { VectorSubtract (e->origin, r_origin, d); } else VectorCopy (vpn, d);
		up[0] = up[1] = 0; up[2] = 1;
		right[0] = d[1]; right[1] = -d[0]; right[2] = 0;
		VectorNormalize (right);
	}
	else if (p->type == SPR_VP_PARALLEL_ORIENTED)
	{
		float sr = sinf (e->angles[2] * (M_PI/180)), cr = cosf (e->angles[2] * (M_PI/180));
		for (i=0 ; i<3 ; i++) { right[i] = vright[i]*cr + vup[i]*sr; up[i] = vup[i]*cr - vright[i]*sr; }
	}
	if (p->frames[frame].type == SPR_SINGLE) return p->frames[frame].frameptr;
	else
	{
		mspritegroup_t *g = (mspritegroup_t *)p->frames[frame].frameptr;
		float full = g->intervals[g->numframes-1];
		a = cl.time + e->syncbase; a -= (int)(a / full) * full;
		for (i=0 ; i<g->numframes-1 ; i++) if (g->intervals[i] > a) break;
		return g->frames[i];
	}
}
static void R30_DrawSprite (entity_t *e)
{
	static float xyz[4][3], st[4][2];
	static const unsigned short idx[6] = {0, 1, 2, 0, 2, 3};
	vec3_t	right, up;
	int		i, k, n;
	mspriteframe_t *f = R30_Sprite (e, right, up);

	if (!f) return;
	n = R30_SpriteTexture (f);
	for (i=0 ; i<4 ; i++)
	{
		float x = i == 0 || i == 3 ? f->left : f->right, y = i < 2 ? f->up : f->down;
		for (k=0 ; k<3 ; k++) xyz[i][k] = e->origin[k] + right[k]*x + up[k]*y;
		st[i][0] = i == 0 || i == 3 ? 0 : r30_sprites[n].s; st[i][1] = i < 2 ? 0 : r30_sprites[n].t;
	}
	glBindTexture (GL_TEXTURE_2D, TEX_SPRITES + n);
	glVertexPointer (3, GL_FLOAT, 0, xyz); glTexCoordPointer (2, GL_FLOAT, 0, st);
	glEnable (GL_ALPHA_TEST); glDisable (GL_CULL_FACE);
	glDrawElements (GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx);
	glDisable (GL_ALPHA_TEST); glEnable (GL_CULL_FACE);
}

/* ---- models ---- */
static int	r30_skintex = TEX_SKINS;
typedef struct { int xyz; float s, t; } a30v_t;		/* of_alias_vertex_t */
typedef struct
{
	char			name[MAX_QPATH];
	int				numverts, numindices, numskins;
	void			*plan;
	a30v_t			*verts;
	unsigned short	*indices;
	unsigned short	skins[32][4], glow[32][4];	/* glow: texture, 1 = all of it */
} a30_t;

static void R30_Skin (a30_t *a, int i, int k, mdl_t *mdl, const byte *data)
{
	int g = R30_Glow (data, mdl->skinwidth * mdl->skinheight);
	a->skins[i][k] = r30_skintex++;
	R30_Upload (a->skins[i][k], mdl->skinwidth, mdl->skinheight, data, g > 600 ? q30_colors : q30_skincolors, 2);
	a->glow[i][k] = g > 600;
	if (g > 3 && g <= 600)
		R30_Upload (a->glow[i][k] = r30_skintex++, mdl->skinwidth, mdl->skinheight, data, q30_glow, 2);
	if (g) Sys_Printf ("os30: %s skin %d glows %d/1000\n", a->name, i, g);
}

static void R30_Skins (a30_t *a, aliashdr_t *h)
{
	mdl_t		*mdl = (mdl_t *)((byte *)h + h->model);
	maliasskindesc_t *sd = (maliasskindesc_t *)((byte *)h + h->skindesc);
	int			i, k;

	a->numskins = mdl->numskins > 32 ? 32 : mdl->numskins;
	for (i=0 ; i<a->numskins ; i++)
	{
		if (sd[i].type == ALIAS_SKIN_GROUP)
		{
			maliasskingroup_t *g = (maliasskingroup_t *)((byte *)h + sd[i].skin);
			for (k=0 ; k<4 ; k++)
			{
				if (k >= g->numskins) { a->skins[i][k] = a->skins[i][k % g->numskins]; a->glow[i][k] = a->glow[i][k % g->numskins]; continue; }
				R30_Skin (a, i, k, mdl, (byte *)h + g->skindescs[k].skin);
			}
			continue;
		}
		R30_Skin (a, i, 0, mdl, (byte *)h + sd[i].skin);
		a->glow[i][1] = a->glow[i][2] = a->glow[i][3] = a->glow[i][0];
		a->skins[i][1] = a->skins[i][2] = a->skins[i][3] = a->skins[i][0];
	}
}

static a30_t *R30_BuildAlias (model_t *mod)
{
	aliashdr_t	*h = Mod_Extradata (mod);
	mdl_t		*mdl = (mdl_t *)((byte *)h + h->model);
	stvert_t	*st = (stvert_t *)((byte *)h + h->stverts);
	mtriangle_t	*tri = (mtriangle_t *)((byte *)h + h->triangles);
	a30_t		*a = mod->r30;
	short		*map;
	int			i, j, k;

	if (a && !a->name[0])
	{	/* only its skins are out of date */
		strcpy (a->name, mod->name);
		R30_Skins (a, h);
		return a;
	}
	a = calloc (1, sizeof(a30_t));
	map = malloc (mdl->numverts * 4);
	strcpy (a->name, mod->name);
	a->verts = malloc (mdl->numverts * 2 * sizeof(a30v_t));
	a->indices = malloc (mdl->numtris * 6);
	memset (map, 255, mdl->numverts * 4);
	for (i=0 ; i<mdl->numtris ; i++)
		for (j=0 ; j<3 ; j++)
		{
			int v = tri[i].vertindex[j], back = !tri[i].facesfront && (st[v].onseam & ALIAS_ONSEAM), *none = NULL;
			if (map[v*2+back] < 0)
			{
				a30v_t *o = &a->verts[map[v*2+back] = a->numverts++];
				o->xyz = v;
				o->s = ((st[v].s >> 16) + (back ? mdl->skinwidth/2 : 0) + 0.5f) / mdl->skinwidth;
				o->t = ((st[v].t >> 16) + 0.5f) / mdl->skinheight;
			}
			(void)none;
			a->indices[a->numindices++] = map[v*2+back];
		}
	free (map);
	R30_Skins (a, h);
	return a;
}

static a30_t *R30_Alias (model_t *mod)
{
	a30_t *a = mod->r30;
	if (!a || strcmp (a->name, mod->name)) mod->r30 = a = R30_BuildAlias (mod);
	return a;
}

/* ---- map textures ---- */
/* A liquid moves as in the software renderer: every texel comes from where two
 * waves put it. 32 pictures, 10 a second; the waves are 64 texels long instead
 * of 128, so that a picture is as large as the texture. */
static unsigned short r30_turb[MAX_TEX30];
static void R30_UploadTurb (int tex, const byte *src)
{
	static byte d[64*64];
	int i, u, v, wave[64];
	for (i=0 ; i<64 ; i++) wave[i] = lrintf (5 * sinf (i * (float)(M_PI/32)) + 64);
	for (i=0 ; i<32 ; i++)
	{
		for (v=0 ; v<64 ; v++)
			for (u=0 ; u<64 ; u++)
				d[v*64+u] = src[((v + wave[(u + i*2) & 63]) & 63) * 64 + ((u + wave[(v + i*2) & 63]) & 63)];
		R30_Upload (tex + i, 64, 64, d, q30_colors, 2);
	}
}
static inline int R30_TexOf (int tex)
{
	return r30_turb[tex] ? r30_turb[tex] + ((int)(cl.time*10) & 31) : tex + 1;
}
static void R30_UploadParticle (void)
{
	static const byte dot[16][16] = {
		{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
		{0, 0, 1, 2, 3, 3, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0},
		{0, 1, 3, 3, 3, 3, 3, 3, 1, 0, 0, 0, 0, 0, 0, 0},
		{0, 2, 3, 3, 3, 3, 3, 3, 2, 0, 0, 0, 0, 0, 0, 0},
		{0, 3, 3, 3, 3, 3, 3, 3, 3, 0, 0, 0, 0, 0, 0, 0},
		{0, 3, 3, 3, 3, 3, 3, 3, 3, 0, 0, 0, 0, 0, 0, 0},
		{0, 2, 3, 3, 3, 3, 3, 3, 2, 0, 0, 0, 0, 0, 0, 0},
		{0, 1, 3, 3, 3, 3, 3, 3, 1, 0, 0, 0, 0, 0, 0, 0},
		{0, 0, 1, 2, 3, 3, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0},
		{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
		{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
		{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
		{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
		{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
		{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
		{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
	};
	static const unsigned colors[4] = {0, 0, ~0u, ~0u};
	unsigned all[256] = {0};
	memcpy (all, colors, sizeof(colors));
	R30_Upload (TEX_PARTICLE, 16, 16, dot[0], all, 2);
}

static void R30_UploadTextures (void)
{
	int i, j, glows = 0, numturb = 0;
	byte *sky;

	memset (r30_turb, 0, sizeof(r30_turb));
	R30_UploadSprites ();
	R30_UploadParticle ();

	memset (r30_glows, 0, sizeof(r30_glows));
	/* animated textures that no surface names itself */
	for (i=0 ; i<r30_numtex ; i++)
	{
		texture_t *a = r30_tex[i];
		if (a->anim_next) R30_TexNumber (a->anim_next, r30_tw[i], r30_th[i]);
		if (a->alternate_anims) R30_TexNumber (a->alternate_anims, r30_tw[i], r30_th[i]);
	}
	for (i=0 ; i<r30_numtex ; i++)
	{
		texture_t *a = r30_tex[i];
		byte *src = (byte *)a + a->offsets[0];
		if (!Q_strncmp (a->name, "sky", 3) && a->width == 256)
		{	/* the layer behind, and the one in front with holes */
			unsigned colors[256];
			sky = malloc (128*128);
			for (j=0 ; j<128*128 ; j++) sky[j] = src[(j>>7)*256 + (j&127) + 128];
			R30_Upload (i + 1, 128, 128, sky, q30_colors, 2);
			for (j=0 ; j<128*128 ; j++) sky[j] = src[(j>>7)*256 + (j&127)];
			memcpy (colors, q30_colors, sizeof(colors)); colors[0] = 0;
			R30_Upload (TEX_SKYFRONT, 128, 128, sky, colors, 2);
			free (sky);
		}
		else
		{
			int w = r30_tw[i], h = r30_th[i], y;
			byte *tile = NULL;
			if (w != a->width || h != a->height)
			{
				tile = malloc (w * h);
				for (y=0 ; y<h ; y++) for (j=0 ; j<w ; j++) tile[y*w+j] = src[(y % a->height) * a->width + j % a->width];
				src = tile;
			}
			R30_Upload (i + 1, w, h, src, r30_corner && a->name[0] != '*' ? q30_skincolors : q30_colors, 2);
			r30_glows[i] = a->name[0] != '*' && R30_Glow (src, w * h);
			if (r30_glows[i]) R30_Upload (TEX_GLOW + i, w, h, src, q30_glow, 2), glows++;
			free (tile);
			if (a->name[0] == '*' && w == 64 && h == 64 && numturb < MAX_TURB) R30_UploadTurb (r30_turb[i] = TEX_TURB + 32 * numturb++, src);
		}
	}
}

/* the skins are loaded again when they are drawn, also those of models that only other maps use */
void R30_ForgetSkins (void)
{
	extern model_t	mod_known[];
	extern int		mod_numknown;
	int i;
	r30_skintex = TEX_SKINS;
	for (i=0 ; i<mod_numknown ; i++)
		if (mod_known[i].type == mod_alias && mod_known[i].r30) ((a30_t *)mod_known[i].r30)->name[0] = 0;
}
/* gamma was changed */
void R30_Reload (void)
{
	int i, j;
	b30_t *b;
	R30_ForgetSkins ();
	for (i=1 ; i<MAX_MODELS && cl.model_precache[i] ; i++)
	{
		model_t *m = cl.model_precache[i];
		if (m->type != mod_brush || m->name[0] == '*' || !(b = m->r30)) continue;
		for (j=0 ; j<b->num ; j++) if (!(b->s[j].flags & (S30_SKY|S30_TURB))) b->s[j].cached[0] = -1;
	}
	if (r30_numtex) R30_UploadTextures ();
}

/* ---- map start ---- */
static unsigned short *r30_marks, *r30_marksurf, r30_mark;
/* The picture size has changed: the walls stay as they are, the GPU needs the
 * light, the textures and the skins again. */
void R30_NewContext (void)
{
	model_t	*m;
	b30_t	*b;
	int		i, j;
	if (!cl.worldmodel || !r30_numtex) { R30_ForgetSkins (); return; }
	OFGL_UseLightUnit (!r30_corner);
	OFGL_LightmapUnitFrame ();
	if (!OFGL_LightmapPage (TEX_WHITE)) Sys_Error ("R30_NewContext: no light page");
	R30_Reload ();
	for (i=1 ; i<MAX_MODELS && (m = cl.model_precache[i]) ; i++)
	{
		if (m->type != mod_brush || m->name[0] == '*' || !(b = m->r30)) continue;
		for (j=0 ; j<b->num ; j++) if (!(b->s[j].flags & (S30_SKY|S30_TURB))) R30_BuildLight (b->surfaces + j, b->s + j, 0);
	}
	for (i=0 ; i<r30_numpages ; i++) OFGL_LightmapPageChanged (TEX_LIGHTMAPS + i, 0, 0, 128, 128);
}
void R_NewMap (void)
{
	extern void	R_ClearLightSpots (void);
	model_t	*m, *w = cl.worldmodel;
	GLuint	t;
	int		i;

	for (i=0 ; i<w->numleafs ; i++) w->leafs[i].efrags = NULL;
	r_viewleaf = r_oldviewleaf = NULL;
	R_ClearParticles ();
	R_ClearLightSpots ();
	R_AnimateLight ();

	OFGL_WorldStorageRelease ();
	for (i=0 ; i<r30_numblocks ; i++) free (r30_blocks[i]);
	r30_numblocks = r30_left = 0;
	r30_numfine = 0; R30_FineReset ();
	for (i=0 ; i<FINE_BLOCKS ; i++) { free (r30_fineblock[i]); r30_fineblock[i] = NULL; }
	for (i=1 ; i<=r30_numtex ; i++) { t = i; glDeleteTextures (1, &t); }
	r30_numtex = r30_numpages = r30_numskyv = r30_numskyp = 0;
	memset (r30_height, 0, sizeof(r30_height));
	r30_skyv = R30_Alloc (MAX_SKYV * 12); r30_skyst = R30_Alloc (MAX_SKYV * 8); r30_skyp = R30_Alloc (MAX_SKYV/3 * sizeof(sky30_t));

	r30_corner = !COM_CheckParm ("-r_squares");
	if ((i = COM_CheckParm ("-r_bend")) && i+1 < com_argc) r30_bend = Q_atoi (com_argv[i+1]);
	if ((i = COM_CheckParm ("-r_mincut")) && i+1 < com_argc) r30_mincut = Q_atoi (com_argv[i+1]);
	r30_pieces = 0;
	OFGL_UseLightUnit (!r30_corner);
	OFGL_LightmapUnitFrame ();
	if (!OFGL_LightmapPage (TEX_WHITE)) Sys_Error ("R_NewMap: no light page");
	for (i=1 ; i<MAX_MODELS && (m = cl.model_precache[i]) ; i++)
	{
		if (m->type == mod_brush && m->name[0] != '*') m->r30 = R30_BuildBrush (m);
		else if (m->type == mod_alias) R30_Alias (m);
	}
	for (i=1 ; i<MAX_MODELS && (m = cl.model_precache[i]) ; i++)
		if (m->type == mod_brush) { if (m->name[0] == '*') m->r30 = w->r30; }
	for (i=0 ; i<r30_numpages ; i++) OFGL_LightmapPageChanged (TEX_LIGHTMAPS + i, 0, 0, 128, 128);

	R30_UploadTextures ();
	r30_marks = R30_Alloc (w->numsurfaces * 2);
	r30_marksurf = R30_Alloc (w->nummarksurfaces * 2);
	for (i=0 ; i<w->nummarksurfaces ; i++) r30_marksurf[i] = w->marksurfaces[i] - w->surfaces;
	r30_mark = 0;
	{ extern int hunk_low_used, hunk_high_used; Sys_Printf ("os30: hunk %d KB used\n", (hunk_low_used + hunk_high_used) >> 10); }
	{ extern unsigned OFQ2_TexRoom (void); Sys_Printf ("os30: %u KB texture memory free\n", OFQ2_TexRoom () >> 10); }
	Sys_Printf ("os30: %d textures, %d lightmap pages, %d KB of polygons, %d sky corners, %d wall pieces of %d\n", r30_numtex, r30_numpages, r30_numblocks * 64, r30_numskyv, r30_pieces, w->numsurfaces);
}

/* ---- view ---- */
static struct { float n[3], d; } r30_side[4];	/* left, right, bottom, top */
static float	r30_tanx, r30_tany;

void R_SetVrect (vrect_t *in, vrect_t *out, int lineadj)
{
	float	size = scr_viewsize.value > 100 ? 100 : scr_viewsize.value;
	int		h;
	if (cl.intermission) { size = 100; lineadj = 0; }
	size /= 100;
	h = in->height - lineadj;
	out->width = in->width * size;
	if (out->width < 96) { size = 96.0f / in->width; out->width = 96; }
	out->width &= ~7;
	out->height = in->height * size;
	if (out->height > h) out->height = h;
	out->height &= ~1;
	out->x = (in->width - out->width)/2;
	out->y = (h - out->height)/2;
}

void R_ViewChanged (vrect_t *in, int lineadj, float aspect)
{
	R_SetVrect (in, &r_refdef.vrect, lineadj);
	r_refdef.horizontalFieldOfView = 2.0f * tanf (r_refdef.fov_x/360*M_PI);
}

static void R_MarkLeaf (mleaf_t *leaf)
{
	mnode_t	*node = (mnode_t *)leaf;
	do { if (node->visframe == r_visframecount) break; node->visframe = r_visframecount; node = node->parent; } while (node);
}

static void R_MarkLeaves (void)
{
	byte	*in;
	mleaf_t	*leafs, *leaf;
	int		i, b, row, numleafs;

	if (r_oldviewleaf == r_viewleaf) return;
	r_visframecount++;
	r_oldviewleaf = r_viewleaf;
	numleafs = cl.worldmodel->numleafs;
	leafs = cl.worldmodel->leafs + 1;
	if (r_viewleaf == cl.worldmodel->leafs || !r_viewleaf->compressed_vis)
	{
		for (i=0 ; i<numleafs ; i++) R_MarkLeaf (leafs + i);
		return;
	}
	row = (numleafs+7)>>3;
	in = r_viewleaf->compressed_vis;
	for (i = 0 ; i < row ; )
	{
		b = *in++;
		if (!b) { i += *in++; continue; }
		leaf = leafs + (i<<3);
		if (++i == row && (numleafs & 7)) b &= (1<<(numleafs & 7)) - 1;
		for ( ; b ; b >>= 1, leaf++) if (b & 1) R_MarkLeaf (leaf);
	}
}

/* ---- draw lists ---- */
static inline void R30_Add (int tex, ofgl_world_poly_t *poly, unsigned inside)
{
	int n = r30_numdraws;
	if (n >= MAX_DRAW30 - 1 || !poly) return;
	r30_numdraws = ++n;
	r30_draws[n].poly = (ofgl_world_poly_t *)((uintptr_t)poly | inside);
	r30_draws[n].next = 0;
	if (r30_first[tex]) r30_draws[r30_last[tex]].next = n;
	else { r30_first[tex] = n; r30_used[r30_numused++] = tex; }
	r30_last[tex] = n;
}

/* The world from near to far, for drawing it the other way round. */
static ofgl_world_poly_t *r30_order[MAX_DRAW30];
static unsigned short r30_ordertex[MAX_DRAW30];	/* texture; of a piece of sky (NULL): its number */
static int		r30_numorder, r30_ordering, r30_skyfirst;
static int		r30_now[MAX_TEX30], r30_nowframe[MAX_TEX30];
static int R30_Frame (int tex, int alternate);
static inline void R30_AddOrder (s30_t *s, unsigned inside)
{
	int tex = s->tex;
	if (r30_numorder > MAX_DRAW30 - 3) return;
	if (r30_nowframe[tex] != r_framecount) { r30_nowframe[tex] = r_framecount; r30_now[tex] = R30_Frame (tex, 0); }
	tex = r30_now[tex];
	for ( ; s ; s = s->more)
	{
		if (!s->poly || r30_numorder > MAX_DRAW30 - 3) continue;
		if (s->glow && r30_glows[tex])
		{
			r30_order[r30_numorder] = (ofgl_world_poly_t *)((uintptr_t)s->glow | inside);
			r30_ordertex[r30_numorder++] = TEX_GLOW + tex;
		}
		r30_order[r30_numorder] = (ofgl_world_poly_t *)((uintptr_t)s->poly | inside);
		r30_ordertex[r30_numorder++] = R30_TexOf (tex);
	}
}
static s30_t *r30_skysurfs[1024];
static msurface_t *r30_skyface[1024];
/* ---- dynamic lights ---- */
static struct { vec3_t origin; float radius, minlight; } r30_lights[MAX_DLIGHTS];
static int		r30_numlights, r30_lightnumber[MAX_DLIGHTS], r30_finebudget;
static model_t	*r30_model;		/* whose surfaces are added; its place is in r30_lights */
static void R30_FindLights (void)
{
	int i;
	r30_numlights = 0;
	if (!r_dynamic.value || !r30_corner || r_fullbright.value) return;
	for (i=0 ; i<MAX_DLIGHTS ; i++)
	{
		dlight_t *l = &cl_dlights[i];
		if (l->die < cl.time || l->radius <= 0) continue;
		VectorCopy (l->origin, r30_lights[r30_numlights].origin);
		r30_lights[r30_numlights].radius = l->radius; r30_lights[r30_numlights].minlight = l->minlight;
		r30_lightnumber[r30_numlights++] = i;
	}
}
static float	r30_lightbox[6];	/* around all of them */
static void R30_MoveLights (const vec3_t by)
{
	int i, k;
	for (k=0 ; k<3 ; k++)
	{
		r30_lightbox[k] = 1e9; r30_lightbox[3+k] = -1e9;
		for (i=0 ; i<r30_numlights ; i++)
		{
			float o = cl_dlights[r30_lightnumber[i]].origin[k] - by[k], q = r30_lights[i].radius;
			if (o - q < r30_lightbox[k]) r30_lightbox[k] = o - q;
			if (o + q > r30_lightbox[3+k]) r30_lightbox[3+k] = o + q;
		}
	}
	for (i=0 ; i<r30_numlights ; i++) for (k=0 ; k<3 ; k++) r30_lights[i].origin[k] = cl_dlights[r30_lightnumber[i]].origin[k] - by[k];
}
/* The surface with the light of now; its pieces to draw. */
static s30_t *R30_Dynamic (msurface_t *f, s30_t *s)
{
	int			i, k, m, n, num = 0, near[MAX_DLIGHTS], size = s->smax * s->tmax;
	s30_t		*p;
	unsigned	amb = r_refdef.ambientlight << 8;

	for (i=0 ; i<r30_numlights ; i++)
	{
		float d = 0, r = r30_lights[i].radius - (r30_lights[i].minlight > 12 ? r30_lights[i].minlight : 12);
		for (k=0 ; k<3 ; k++)
		{
			float o = r30_lights[i].origin[k], a = s->box[k] - o, b = o - s->box[3+k];
			if (a < b) a = b;
			if (a > 0) d += a*a;
		}
		if (r > 0 && d < r*r) near[num++] = i;
	}
	if (!num)
	{
		if (s->lit) { s->lit = 0; R30_BuildLight (f, s, 1); }
		return s;
	}
	if (!s->fine && r30_finebudget > 0 && (f->extents[0] > 64 || f->extents[1] > 64) && R30_FineRoom ())
	{
		int pieces = r30_pieces;
		r30_finebudget--;
		r30_force = 64;
		p = R30_Alloc (sizeof(s30_t));
		*p = *s; p->poly = p->glow = NULL; p->more = NULL;
		R30_BuildPolys (r30_model, f, p);
		r30_force = 0; r30_pieces = pieces;
		s->fine = p; r30_finelist[r30_numfine++] = s;
	}
	/* The light of a surface changes 30 times a second. */
	else if (s->lit && ((r_framecount + (f - cl.worldmodel->surfaces)) & 1)) return s->fine ? s->fine : s;
	s->lit = 1;
	if (!cl.worldmodel->lightdata) amb = 255 << 8;
	for (p = s->fine ? s->fine : s ; p ; p = p->more)
	{
		const float		*v;
		const uint16_t	*at;
		uint16_t		rgb[32];
		if (!p->poly) continue;
		v = OFGL_WorldPolyVerts (p->poly); at = OFGL_WorldPolyLuxels (p->poly, &n);
		for (i=0 ; i<n ; i++, v += 7)
		{
			int			x = (at[i] & 127) - s->light_s, y = (at[i] >> 7) - s->light_t, l;
			unsigned	sum = amb;
			if (x < 0) x = 0; else if (x >= s->smax) x = s->smax - 1;
			if (y < 0) y = 0; else if (y >= s->tmax) y = s->tmax - 1;
			if (f->samples) for (m=0 ; m<MAXLIGHTMAPS && s->styles[m] != 255 ; m++) sum += f->samples[m*size + y*s->smax + x] * d_lightstylevalue[s->styles[m]];
			l = sum >> 8;
			for (k=0 ; k<num ; k++)
			{
				float a = v[0] - r30_lights[near[k]].origin[0], b = v[1] - r30_lights[near[k]].origin[1], c = v[2] - r30_lights[near[k]].origin[2];
				float add = r30_lights[near[k]].radius - __builtin_sqrtf (a*a + b*b + c*c);
				if (add > r30_lights[near[k]].minlight) l += (int)add;
			}
			l = q30_corner[l > 255 ? 255 : l];
			rgb[i] = ((l & 0xf8) << 8) | ((l & 0xfc) << 3) | (l >> 3);
		}
		OFGL_SetWorldPolyLight (p->poly, TEX_LIGHTMAPS + s->page, rgb);
	}
	return s->fine ? s->fine : s;
}

static inline void R30_AddSurface (msurface_t *f, s30_t *s, unsigned inside)
{
	if (s->flags & S30_SKY)
	{
		if (r30_skyfirst == 1024) return;
		if (r30_ordering && r30_numorder < MAX_DRAW30 - 3)
		{
			r30_skyface[r30_skyfirst] = f;
			r30_order[r30_numorder] = NULL; r30_ordertex[r30_numorder++] = r30_skyfirst;
		}
		r30_skysurfs[r30_skyfirst++] = s;
		return;
	}
	if (!(s->flags & S30_TURB))
	{
		int m;
		for (m=0 ; m<MAXLIGHTMAPS && s->styles[m] != 255 ; m++)
			if (s->cached[m] != d_lightstylevalue[s->styles[m]]) { R30_BuildLight (f, s, 1); break; }
		if (s->lit || (r30_numlights && s->box[0] < r30_lightbox[3] && s->box[3] > r30_lightbox[0] && s->box[1] < r30_lightbox[4]
			&& s->box[4] > r30_lightbox[1] && s->box[2] < r30_lightbox[5] && s->box[5] > r30_lightbox[2])) s = R30_Dynamic (f, s);
	}
	if (r30_ordering) { R30_AddOrder (s, inside); return; }
	R30_Add (s->tex, s->poly, inside);
	if (__builtin_expect (s->more != NULL, 0))
		for (s = s->more ; s ; s = s->more) R30_Add (s->tex, s->poly, inside);
}

/* The world from near to far. planes: sides of the view that may still cut. */
static void R30_Walk (mnode_t *node, unsigned planes)
{
	int		side, c, i;
	float	dot;
	mplane_t *plane;

	for (;;)
	{
		if (node->visframe != r_visframecount || node->contents == CONTENTS_SOLID) return;
		for (i=0 ; i<4 ; i++)
		{
			const float *n = r30_side[i].n;
			float a, b;
			if (!(planes & (1<<i))) continue;
			a = n[0] * node->minmaxs[n[0] < 0 ? 0 : 3] + n[1] * node->minmaxs[n[1] < 0 ? 1 : 4] + n[2] * node->minmaxs[n[2] < 0 ? 2 : 5];
			if (a < r30_side[i].d) return;
			b = n[0] * node->minmaxs[n[0] < 0 ? 3 : 0] + n[1] * node->minmaxs[n[1] < 0 ? 4 : 1] + n[2] * node->minmaxs[n[2] < 0 ? 5 : 2];
			if (b > r30_side[i].d + 2) planes &= ~(1<<i);
		}
		if (node->contents < 0)
		{
			mleaf_t *leaf = (mleaf_t *)node;
			const unsigned short *number = r30_marksurf + (leaf->firstmarksurface - cl.worldmodel->marksurfaces);
			for (c = leaf->nummarksurfaces ; c > 0 ; c--) r30_marks[*number++] = r30_mark;
			if (leaf->efrags) R_StoreEfrags (&leaf->efrags);
			return;
		}
		plane = node->plane;
		dot = plane->type < 3 ? r_origin[plane->type] - plane->dist : DotProduct (r_origin, plane->normal) - plane->dist;
		side = dot < 0;
		R30_Walk (node->children[side], planes);
		if (node->numsurfaces)
		{
			b30_t	*b = cl.worldmodel->r30;
			s30_t	*s = b->s + node->firstsurface;
			unsigned back = side ? SURF_PLANEBACK : 0, inside = ~planes & 15;
			const unsigned short *mark = r30_marks + node->firstsurface;
			for (c = 0 ; c < node->numsurfaces ; c++, s++)
				if (*mark++ == r30_mark && (s->flags & SURF_PLANEBACK) == back)
					R30_AddSurface (b->surfaces + node->firstsurface + c, s, s->flags & S30_LOOSE ? 0 : inside);
		}
		node = node->children[!side];
	}
}

static texture_t *R30_Animate (texture_t *t, int alternate)
{
	int n, count = 0;
	if (alternate && t->alternate_anims) t = t->alternate_anims;
	if (!t->anim_total) return t;
	n = (int)(cl.time*10) % t->anim_total;
	while (t->anim_min > n || t->anim_max <= n)
	{
		t = t->anim_next;
		if (!t || ++count > 100) Sys_Error ("R30_Animate: broken cycle");
	}
	return t;
}

static int R30_Frame (int tex, int alternate)
{
	texture_t *t = R30_Animate (r30_tex[tex], alternate);
	return t == r30_tex[tex] ? tex : R30_TexNumber (t, r30_tw[tex], r30_th[tex]);
}

static void R30_Lightmaps (int on)
{
	glActiveTexture (GL_TEXTURE1);
	if (on) { glEnable (GL_TEXTURE_2D); glTexEnvi (GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE); glBindTexture (GL_TEXTURE_2D, TEX_LIGHTMAPS); }
	else glDisable (GL_TEXTURE_2D);
	glActiveTexture (GL_TEXTURE0);
}

static void R30_Flush (int alternate)
{
	static ofgl_world_poly_t *batch[MAX_DRAW30];
	int u, k, n, lit = -1, glow = 0;

	for (u=0 ; u<r30_numused ; u++)
	{
		int tex = r30_used[u], want, now = R30_Frame (tex, alternate);
		for (n = 0, k = r30_first[tex] ; k ; k = r30_draws[k].next) batch[n++] = r30_draws[k].poly;
		if (r30_glows[now]) glow = 1; else r30_first[tex] = 0;
		want = r30_tex[now]->name[0] != '*';
		if (want != lit) R30_Lightmaps (lit = want);
		glBindTexture (GL_TEXTURE_2D, R30_TexOf (now));
		OFGL_DrawWorldPolys (batch, n);
	}
	if (lit) R30_Lightmaps (0);
	if (glow)
	{	/* lamps, runes: their bright texels again, without light */
		OFGL_StrictDepth (false);
		for (u=0 ; u<r30_numused ; u++)
		{
			if (!r30_first[r30_used[u]]) continue;
			for (n = 0, k = r30_first[r30_used[u]] ; k ; k = r30_draws[k].next) batch[n++] = r30_draws[k].poly;
			r30_first[r30_used[u]] = 0;
			glBindTexture (GL_TEXTURE_2D, TEX_GLOW + R30_Frame (r30_used[u], alternate));
			OFGL_DrawWorldPolys (batch, n);
		}
	}
	r30_numused = r30_numdraws = 0;
}

/* ---- entities ---- */
static void R30_Matrix (entity_t *e, float pitch)
{
	glPushMatrix ();
	glTranslatef (e->origin[0], e->origin[1], e->origin[2]);
	if (e->angles[1]) glRotatef (e->angles[1], 0, 0, 1);
	if (e->angles[0]) glRotatef (pitch * e->angles[0], 0, 1, 0);
	if (e->angles[2]) glRotatef (e->angles[2], 1, 0, 0);
}

/* The normals of the sides are (1, tan): as long as the root of 1 + tan^2. */
#define r30_sidelen(i) __builtin_sqrtf (1 + ((i) < 2 ? r30_tanx*r30_tanx : r30_tany*r30_tany))
static int R30_Outside (const vec3_t center, float radius)
{
	int i;
	for (i=0 ; i<4 ; i++)
		if (DotProduct (r30_side[i].n, center) + radius * r30_sidelen (i) < r30_side[i].d) return 1;
	return DotProduct (vpn, center) + radius < DotProduct (vpn, r_origin);
}

static void R30_DrawBrush (entity_t *e)
{
	model_t	*m = e->model;
	b30_t	*b = m->r30;
	s30_t	*s;
	msurface_t *f;
	vec3_t	c, org;
	int		i, k;
	float	r;

	if (!b) return;
	for (i=0 ; i<3 ; i++) c[i] = e->origin[i];
	if (e->angles[0] || e->angles[1] || e->angles[2]) r = m->radius;
	else
	{
		vec3_t h;
		for (i=0 ; i<3 ; i++) { c[i] += (m->mins[i] + m->maxs[i]) * 0.5f; h[i] = (m->maxs[i] - m->mins[i]) * 0.5f; }
		r = Length (h);
	}
	if (R30_Outside (c, r)) return;
	VectorSubtract (r_origin, e->origin, org);
	if (e->angles[0] || e->angles[1] || e->angles[2])
	{
		vec3_t t, fw, rt, up;
		VectorCopy (org, t);
		AngleVectors (e->angles, fw, rt, up);
		org[0] = DotProduct (t, fw); org[1] = -DotProduct (t, rt); org[2] = DotProduct (t, up);
	}
	if (r30_numlights) R30_MoveLights (e->origin);
	r30_model = m;
	k = m->firstmodelsurface;
	for (i=0, f = b->surfaces + k, s = b->s + k ; i<m->nummodelsurfaces ; i++, f++, s++)
	{
		float dot = DotProduct (org, f->plane->normal) - f->plane->dist;
		if ((dot < 0) == ((s->flags & SURF_PLANEBACK) != 0)) R30_AddSurface (f, s, 0);
	}
	if (!r30_numused) return;
	R30_Matrix (e, 1);
	R30_Flush (e->frame);
	glPopMatrix ();
}

static float	r30_expanded[1024][4];
static byte		r30_clr[4096][4];
static const float *R30_Expand (const of_alias_pose_t *p)
{
	const a30_t *a = p->mesh;
	int i, k;
	for (i=0 ; i<p->num_xyz && i<1024 ; i++)
		for (k=0 ; k<3 ; k++) r30_expanded[i][k] = p->move[k] + p->front[i*4+k] * p->frontv[k];
	for (i=0 ; i<a->numverts && i<4096 ; i++)
	{
		int k2 = (p->ambient + p->shadelight[0] * p->shadedots[p->front[a->verts[i].xyz*4+3]]) * 255, l = q30_model[k2 < 0 ? 0 : k2 > 255 ? 255 : k2];
		r30_clr[i][0] = r30_clr[i][1] = r30_clr[i][2] = l;
		r30_clr[i][3] = 255;
	}
	return r30_expanded[0];
}

/* Light from the front of the world's x axis, as in r_alias.c, for 64 yaws. */
static const float *R30_Dots (entity_t *e)
{
	static float	table[64][NUMVERTEXNORMALS];
	static byte		made[64];
	int				i, y = (int)(e->angles[1] * (64/360.0f) + 1024.5f) & 63;
	if (!made[y])
	{
		float a = y * (float)(M_PI/32), c = -cosf (a), s = sinf (a);
		made[y] = 1;
		for (i=0 ; i<NUMVERTEXNORMALS ; i++)
		{
			float d = r_avertexnormals[i][0] * c + r_avertexnormals[i][1] * s;
			table[y][i] = d < 0 ? -d : 0;
		}
	}
	return table[y];
}

/* The frame of now: where its corners are, and its box. */
static int R30_AliasFrame (entity_t *e, aliashdr_t *h, mdl_t *mdl, vec3_t mins, vec3_t maxs)
{
	int i, frame = e->frame, data;
	trivertx_t *lo, *hi;

	if (frame < 0 || frame >= mdl->numframes) frame = 0;
	data = h->frames[frame].frame; lo = &h->frames[frame].bboxmin; hi = &h->frames[frame].bboxmax;
	if (h->frames[frame].type != ALIAS_SINGLE)
	{
		maliasgroup_t *g = (maliasgroup_t *)((byte *)h + data);
		float *iv = (float *)((byte *)h + g->intervals), full = iv[g->numframes-1], t = cl.time + e->syncbase;
		t -= (int)(t / full) * full;
		for (i=0 ; i<g->numframes-1 ; i++) if (iv[i] > t) break;
		data = g->frames[i].frame;
	}
	for (i=0 ; i<3 ; i++)
	{
		mins[i] = mdl->scale_origin[i] + mdl->scale[i] * lo->v[i];
		maxs[i] = mdl->scale_origin[i] + mdl->scale[i] * hi->v[i];
	}
	return data;
}

/* The world from far to near: no depth test, and depth only where a door,
 * monster or item is to be compared with it. */
static byte r30_hidden[MAX_VISEDICTS];
static int R30_Tested (entity_t *e, int front)
{
	vec3_t	mins, maxs, axis[3], angles, center, half[3];
	int		i, k;

	VectorCopy (e->angles, angles);
	if (e->model->type == mod_alias)
	{
		aliashdr_t *h;
		R30_Alias (e->model);
		h = Mod_Extradata (e->model);
		R30_AliasFrame (e, h, (mdl_t *)((byte *)h + h->model), mins, maxs);
		angles[0] = -angles[0];
	}
	else if (e->model->type == mod_brush)
	{
		VectorCopy (e->model->mins, mins); VectorCopy (e->model->maxs, maxs);
	}
	else
	{
		mspriteframe_t *f = R30_Sprite (e, half[0], half[1]);
		if (!f) return 1;
		for (k=0 ; k<3 ; k++)
		{
			center[k] = e->origin[k] + half[0][k] * (f->left + f->right) * 0.5f + half[1][k] * (f->up + f->down) * 0.5f;
			half[0][k] *= (f->right - f->left) * 0.5f; half[1][k] *= (f->up - f->down) * 0.5f;
		}
		return OFGL_TestedBox (center, (const float (*)[3])half, 2, 0.25f, 0);
	}
	AngleVectors (angles, axis[0], axis[1], axis[2]);
	VectorInverse (axis[1]);
	VectorCopy (e->origin, center);
	for (i=0 ; i<3 ; i++)
	{
		float mid = (mins[i] + maxs[i]) * 0.5f, size = (maxs[i] - mins[i]) * 0.5f;
		for (k=0 ; k<3 ; k++) { center[k] += axis[i][k] * mid; half[i][k] = axis[i][k] * size; }
	}
	if (front) { OFGL_TestedFront (center, (const float (*)[3])half, 3, 0.25f, 1); return 0; }
	return OFGL_TestedBox (center, (const float (*)[3])half, 3, 0.25f, 0);
}

static int R30_WeaponShown (void)
{
	return r_drawentities.value && r_drawviewmodel.value && scr_fov.value <= 90 && !(cl.items & IT_INVISIBILITY)
		&& cl.stats[STAT_HEALTH] > 0 && cl.viewent.model;
}
/* ---- particles ---- */
part30_t r30_parts[MAX_PARTS30];
int r30_numparts;
static int r30_partstested;
void D_StartParticles (void) { r30_numparts = 0; }
void D_EndParticles (void) {}
static void R30_DrawParticles (void)
{
	static byte same[256];
	vec3_t up, right;
	int i;
	if (!r30_numparts) return;
	if (!same[255]) for (i=0 ; i<256 ; i++) same[i] = i;
	VectorScale (vup, 1.5f, up); VectorScale (vright, 1.5f, right);
	glBindTexture (GL_TEXTURE_2D, TEX_PARTICLE);
	glDepthMask (GL_FALSE); glEnable (GL_BLEND); glTexEnvi (GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	OFGL_DrawParticleBillboards (r30_parts[0].org, &r30_parts[0].color, &r30_parts[0].alpha, sizeof(r30_parts[0]),
		r30_numparts, up, right, r_origin, vpn, q30_colors, same, r30_partstested);
	glTexEnvi (GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE); glDisable (GL_BLEND); glDepthMask (GL_TRUE);
}

static void R30_DrawSky (int from, int to, int front);
static int R30_WorldFarToNear (void)
{
	static ofgl_world_poly_t *batch[MAX_DRAW30];
	static unsigned short textures[MAX_DRAW30];
	int i, k, n = 0;

	for (i=0, k=0 ; i<r30_numorder ; i++) if (r30_order[i]) textures[k++] = r30_ordertex[i];
	if (!k || !OFGL_WorldMixed (textures, k, 4)) return 0;

	OFGL_TestedBegin (r_origin, vright, vup, vpn, 1e9f, r30_order, sizeof(r30_order[0]), r30_numorder);
	for (i=0 ; i<r30_numorder ; i++)
	{	/* sky */
		vec3_t mins = {1e9, 1e9, 1e9}, maxs = {-1e9, -1e9, -1e9}, center, extent, normal;
		msurface_t *f;
		int j, p;
		float side;
		if (r30_order[i]) continue;
		for (p = r30_skysurfs[r30_ordertex[i]]->sky ; p ; p = r30_skyp[p-1].next)
			for (j=0 ; j<r30_skyp[p-1].count ; j++)
			{
				float *v = r30_skyv[r30_skyp[p-1].first + j];
				for (k=0 ; k<3 ; k++) { if (v[k] < mins[k]) mins[k] = v[k]; if (v[k] > maxs[k]) maxs[k] = v[k]; }
			}
		if (mins[0] > maxs[0]) continue;
		f = r30_skyface[r30_ordertex[i]]; side = f->flags & SURF_PLANEBACK ? -1 : 1;
		for (k=0 ; k<3 ; k++) { center[k] = (mins[k] + maxs[k]) * 0.5f; extent[k] = (maxs[k] - mins[k]) * 0.5f + 0.25f; normal[k] = f->plane->normal[k] * side; }
		OFGL_TestedSurface (i, center, extent, normal, f->plane->dist * side);
	}
	if (r_drawentities.value)
		for (i=0 ; i<cl_numvisedicts ; i++)
			r30_hidden[i] = cl_visedicts[i] == &cl_entities[cl.viewentity] || R30_Tested (cl_visedicts[i], 0);
	if (R30_WeaponShown ()) R30_Tested (&cl.viewent, 1);
	if (r30_numparts)
	{
		i = OFGL_TestedParticles (r30_parts[0].org, sizeof(r30_parts[0]), r30_numparts, OFGL_FarToNear () == 2);
		if (i >= 0) { r30_numparts = i; r30_partstested = 1; }
	}
	OFGL_TestedEnd (0);

	OFGL_StrictDepth (true);
	for (i = r30_numorder - 1 ; i >= 0 ; )
	{
		if (!r30_order[i])
		{	/* pieces of sky that follow each other in one draw */
			int last = r30_ordertex[i], need = 0;
			for (k = last + 1 ; i >= 0 && !r30_order[i] ; i--) { last = r30_ordertex[i]; need |= OFGL_TestedNeeds (i) != OFGL_DEPTH_NONE; }
			OFGL_SolidDepth (need ? OFGL_DEPTH_WRITE : OFGL_DEPTH_NONE);
			R30_DrawSky (last, k, 0);
			OFGL_SolidDepth (OFGL_DEPTH_NONE);
			R30_DrawSky (last, k, 1);
			continue;
		}
		for (n = 0 ; i >= 0 && r30_order[i] ; i--) { batch[n] = r30_order[i]; textures[n++] = r30_ordertex[i]; }
		R30_Lightmaps (1);
		OFGL_SolidDepth (OFGL_DEPTH_WORLD);
		glBindTexture (GL_TEXTURE_2D, textures[0]);
		OFGL_DrawWorldMixed (batch, textures, n);
		R30_Lightmaps (0);
	}
	OFGL_SolidDepth (OFGL_DEPTH_GL);
	OFGL_StrictDepth (false);
	return 1;
}

static void R30_DrawAlias (entity_t *e, int minlight)
{
	static of_alias_pose_t pose;
	static unsigned short lut[3][256];
	static float lutgamma;
	model_t		*m = e->model;
	a30_t		*a = R30_Alias (m);
	aliashdr_t	*h = Mod_Extradata (m);
	mdl_t		*mdl = (mdl_t *)((byte *)h + h->model);
	int			i, skin = e->skinnum, amb, shade, data, glow;
	vec3_t		mins, maxs, c;

	if (skin < 0 || skin >= a->numskins) skin = 0;
	data = R30_AliasFrame (e, h, mdl, mins, maxs);
	for (i=0 ; i<3 ; i++) c[i] = fabsf (mins[i]) > fabsf (maxs[i]) ? mins[i] : maxs[i];
	if (e != &cl.viewent && R30_Outside (e->origin, Length (c))) return;

	amb = shade = R_LightPoint (e->origin);
	if (amb < minlight) amb = shade = minlight;
	if (r_dynamic.value)
		for (i=0 ; i<MAX_DLIGHTS ; i++)
		{
			dlight_t *l = &cl_dlights[i];
			vec3_t d;
			float r = l->radius, q;
			if (l->die < cl.time || r <= 0) continue;
			VectorSubtract (e->origin, l->origin, d);
			q = DotProduct (d, d);
			if (q < r*r) amb += (int)(r - __builtin_sqrtf (q));
		}
	if (amb > 128) amb = 128;
	if (amb + shade > 192) shade = 192 - amb;
	if (amb < 5) amb = 5;

	if (lutgamma != q30_gamma)
		for (i=0, lutgamma = q30_gamma ; i<256 ; i++) { int l = q30_model[i]; lut[0][i] = (l>>3)<<11; lut[1][i] = (l>>2)<<5; lut[2][i] = l>>3; }
	pose.front = pose.back = (byte *)h + data;
	for (i=0 ; i<3 ; i++) { pose.move[i] = mdl->scale_origin[i]; pose.frontv[i] = mdl->scale[i]; pose.shadelight[i] = shade / 192.0f; }
	pose.ambient = amb / 192.0f;
	pose.shadedots = R30_Dots (e);
	pose.rgb565 = (const uint16_t (*)[256])lut;
	pose.num_xyz = mdl->numverts; pose.alpha = 255; pose.expand = R30_Expand; pose.mesh = a;

	i = (int)(cl.time*10) & 3;
	glow = a->glow[skin][i];
	if (glow == 1) { pose.ambient = 1; pose.shadelight[0] = pose.shadelight[1] = pose.shadelight[2] = 0; }
	R30_Matrix (e, -1);
	glBindTexture (GL_TEXTURE_2D, a->skins[skin][i]);
	glTexCoordPointer (2, GL_FLOAT, sizeof(a30v_t), &a->verts[0].s);
	OFGL_SetDrawBounds (mins, maxs);
	OFGL_DrawAliasPose (&pose, &a->plan, a->verts, a->numverts, a->indices, a->numindices);
	if (glow > 1)
	{
		pose.ambient = 1; pose.shadelight[0] = pose.shadelight[1] = pose.shadelight[2] = 0;
		glBindTexture (GL_TEXTURE_2D, glow);
		OFGL_SetDrawBounds (mins, maxs);
		OFGL_DrawAliasPose (&pose, &a->plan, a->verts, a->numverts, a->indices, a->numindices);
	}
	OFGL_SetDrawBounds (NULL, NULL);
	glPopMatrix ();
}

static void R30_DrawSky (int from, int to, int front)
{
	static unsigned short idx[MAX_SKYV * 3];
	int i, k, j, n = 0;
	float scroll;

	if (from >= to) return;
	scroll = cl.time * (front ? 16 : 8); scroll -= (int)scroll & ~127;
	for (i=from ; i<to ; i++)
		for (k = r30_skysurfs[i]->sky ; k ; k = r30_skyp[k-1].next)
		{
			sky30_t *p = &r30_skyp[k-1];
			for (j=0 ; j<p->count ; j++)
			{
				float *v = r30_skyv[p->first+j], d[3], l;
				VectorSubtract (v, r_origin, d);
				d[2] *= 3;
				l = 378.0f / __builtin_sqrtf (DotProduct (d, d));
				r30_skyst[p->first+j][0] = (scroll + d[0]*l) * (1.0f/128);
				r30_skyst[p->first+j][1] = (scroll + d[1]*l) * (1.0f/128);
				if (j >= 2) { idx[n++] = p->first; idx[n++] = p->first+j-1; idx[n++] = p->first+j; }
			}
		}
	glBindTexture (GL_TEXTURE_2D, front ? TEX_SKYFRONT : r30_skysurfs[from]->tex + 1);
	if (front) glEnable (GL_ALPHA_TEST);
	glDisableClientState (GL_COLOR_ARRAY);
	glVertexPointer (3, GL_FLOAT, 0, r30_skyv);
	glTexCoordPointer (2, GL_FLOAT, 0, r30_skyst);
	OFGL_SetWorldDraw (1);
	glDrawElements (GL_TRIANGLES, n, GL_UNSIGNED_SHORT, idx);
	OFGL_SetWorldDraw (0);
	glDisable (GL_ALPHA_TEST);
}

/* ---- one picture ---- */
void R_RenderView (void)
{
	vrect_t	*v = &r_refdef.vrect;
	float	blend[4] = {0, 0, 0, 0};
	int		i, j, order;

	if (!cl_entities[0].model || !cl.worldmodel) Sys_Error ("R_RenderView: NULL worldmodel");
	r_refdef.ambientlight = r_ambient.value;
	R_AnimateLight ();
	r_framecount++;
	VectorCopy (r_refdef.vieworg, r_origin);
	VectorCopy (r_origin, modelorg);
	AngleVectors (r_refdef.viewangles, vpn, vright, vup);
	r_viewleaf = Mod_PointInLeaf (r_origin, cl.worldmodel);
	V_SetContentsColor (r_viewleaf->contents);

	r30_tanx = r_refdef.horizontalFieldOfView * 0.5f;
	r30_tany = r30_tanx * v->height / v->width;
	for (i=0 ; i<4 ; i++)
	{
		const float *a = i < 2 ? vright : vup, t = i < 2 ? r30_tanx : r30_tany, g = i & 1 ? -1 : 1;
		for (j=0 ; j<3 ; j++) r30_side[i].n[j] = g * a[j] + t * vpn[j];
		r30_side[i].d = DotProduct (r30_side[i].n, r_origin);
	}

	Draw_End2D ();
	glViewport (v->x * q30_scale, (vid.height - v->y - v->height) * q30_scale, v->width * q30_scale, v->height * q30_scale);
	glMatrixMode (GL_PROJECTION);
	glLoadIdentity ();
	glFrustumf (-4*r30_tanx, 4*r30_tanx, -4*r30_tany, 4*r30_tany, 4, 4096);
	glCullFace (GL_FRONT);
	glMatrixMode (GL_MODELVIEW);
	glLoadIdentity ();
	glRotatef (-90, 1, 0, 0);
	glRotatef (90, 0, 0, 1);
	glRotatef (-r_refdef.viewangles[2], 1, 0, 0);
	glRotatef (-r_refdef.viewangles[0], 0, 1, 0);
	glRotatef (-r_refdef.viewangles[1], 0, 0, 1);
	glTranslatef (-r_origin[0], -r_origin[1], -r_origin[2]);
	glEnable (GL_CULL_FACE); glEnable (GL_DEPTH_TEST); glDepthMask (GL_TRUE);
	glDisable (GL_BLEND); glDisable (GL_ALPHA_TEST); glEnable (GL_TEXTURE_2D);
	glColor4f (1, 1, 1, 1);
	glClear (GL_DEPTH_BUFFER_BIT);
	glDepthRangef (0, 1);

	/* the tint of water, damage and items, as V_CalcBlend in GLQuake */
	for (j=0 ; j<NUM_CSHIFTS ; j++)
	{
		float a2 = cl.cshifts[j].percent / 255.0f, a;
		if (!a2) continue;
		blend[3] = a = blend[3] + a2*(1-blend[3]);
		a2 /= a;
		for (i=0 ; i<3 ; i++) blend[i] = blend[i]*(1-a2) + cl.cshifts[j].destcolor[i]*a2/255.0f;
	}
	OFGL_LightmapUnitFrame ();
	OFGL_SetPolyBlend (blend[3] > 0 && !COM_CheckParm ("-noblend") ? blend : NULL);
	OFGL_WorldFrame (r_drawworld.value != 0);

	R_MarkLeaves ();
	if (++r30_mark == 0) { memset (r30_marks, 0, cl.worldmodel->numsurfaces * 2); r30_mark = 1; }

	glEnableClientState (GL_VERTEX_ARRAY); glEnableClientState (GL_TEXTURE_COORD_ARRAY);
	glVertexPointer (3, GL_FLOAT, 0, r30_skyv); glTexCoordPointer (2, GL_FLOAT, 0, r30_skyst);
	glClientActiveTexture (GL_TEXTURE1);
	glEnableClientState (GL_TEXTURE_COORD_ARRAY); glTexCoordPointer (2, GL_FLOAT, 0, r30_skyst);
	glClientActiveTexture (GL_TEXTURE0);
	glTexEnvi (GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glDisableClientState (GL_COLOR_ARRAY);

	/* The walk also names the static models in view, so it comes first; its
	 * draws wait until the models are done. */
	r30_numparts = r30_partstested = 0;
	if (r_drawparticles.value) R_DrawParticles ();
	if (r30_fineused >= FINE_BLOCKS - 2 || r30_numfine == MAX_FINE) { OFGL_WorldStorageRelease (); R30_FineReset (); }
	r30_finebudget = 24; r30_model = cl.worldmodel;
	R30_FindLights ();
	R30_MoveLights (vec3_origin);
	r30_skyfirst = r30_numorder = 0;
	r30_ordering = r30_corner && r_drawworld.value && OFGL_FarToNear ();
	R30_Walk (cl.worldmodel->nodes, 15);
	if (r30_ordering && !R30_WorldFarToNear ())
	{	/* the textures lie in two memories */
		r30_ordering = r30_skyfirst = 0;
		if (++r30_mark == 0) { memset (r30_marks, 0, cl.worldmodel->numsurfaces * 2); r30_mark = 1; }
		R30_Walk (cl.worldmodel->nodes, 15);
	}
	order = r30_ordering; r30_ordering = 0;
	if (!order) memset (r30_hidden, 0, cl_numvisedicts);
	{
		int numdraws = r30_numdraws, numused = r30_numused;
		static unsigned short used[MAX_TEX30], first[MAX_TEX30];
		int skies = r30_skyfirst;

		for (i=0 ; i<numused ; i++) { used[i] = r30_used[i]; first[i] = r30_first[used[i]]; r30_first[used[i]] = 0; }
		if (r_drawentities.value)
		{
			for (i=0 ; i<cl_numvisedicts ; i++)
			{
				currententity = cl_visedicts[i];
				if (currententity->model->type != mod_brush || r30_hidden[i]) continue;
				r30_numused = 0; r30_numdraws = numdraws;
				R30_DrawBrush (currententity);
			}
			glShadeModel (GL_SMOOTH);
			glTexEnvi (GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
			glEnableClientState (GL_COLOR_ARRAY); glColorPointer (4, GL_UNSIGNED_BYTE, 0, r30_clr);
			for (i=0 ; i<cl_numvisedicts ; i++)
			{
				currententity = cl_visedicts[i];
				if (!r30_hidden[i] && currententity->model->type == mod_alias && currententity != &cl_entities[cl.viewentity])
					R30_DrawAlias (currententity, 0);
			}
			if (R30_WeaponShown ())
			{
				glDepthRangef (0, 0.3f);
				R30_DrawAlias (currententity = &cl.viewent, 24);
				glDepthRangef (0, 1);
			}
			glTexEnvi (GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
			glDisableClientState (GL_COLOR_ARRAY);
			for (i=0 ; i<cl_numvisedicts ; i++)
				if (!r30_hidden[i] && cl_visedicts[i]->model->type == mod_sprite) R30_DrawSprite (cl_visedicts[i]);
			glVertexPointer (3, GL_FLOAT, 0, r30_skyv);
			glTexCoordPointer (2, GL_FLOAT, 0, r30_skyst);
		}
		r30_skyfirst = skies; r30_numused = numused;
		for (i=0 ; i<numused ; i++) { r30_used[i] = used[i]; r30_first[used[i]] = first[i]; }
	}
	if (order) ;
	else if (r_drawworld.value)
	{
		OFGL_StrictDepth (true);
		R30_Flush (0);
		R30_DrawSky (0, r30_skyfirst, 0);
		OFGL_StrictDepth (false);
		R30_DrawSky (0, r30_skyfirst, 1);
	}
	else { for (i=0 ; i<r30_numused ; i++) r30_first[r30_used[i]] = 0; r30_numused = 0; }
	R30_DrawParticles ();
	OFGL_SetPolyBlend (NULL);
	r30_numdraws = 0;
}

/* ---- the rest ---- */
void R_InitTextures (void)
{
	int x, y;
	byte *d;
	r_notexture_mip = Hunk_AllocName (sizeof(texture_t) + 16*16+8*8+4*4+2*2, "notexture");
	r_notexture_mip->width = r_notexture_mip->height = 16;
	r_notexture_mip->offsets[0] = sizeof(texture_t);
	d = (byte *)(r_notexture_mip + 1);
	for (y=0 ; y<16 ; y++) for (x=0 ; x<16 ; x++) *d++ = (y < 8) ^ (x < 8) ? 0 : 0xff;
}
static void R_Nothing_f (void) {}
void R_Init (void)
{
	Cmd_AddCommand ("pointfile", R_ReadPointFile_f);
	Cmd_AddCommand ("fog", R_Nothing_f);
	Cvar_RegisterVariable (&r_drawentities); Cvar_RegisterVariable (&r_drawviewmodel);
	Cvar_RegisterVariable (&r_drawparticles); Cvar_RegisterVariable (&r_dynamic);
	Cvar_RegisterVariable (&r_fullbright); Cvar_RegisterVariable (&r_ambient);
	Cvar_RegisterVariable (&r_waterwarp); Cvar_RegisterVariable (&r_drawworld);
	R_InitParticles ();
}
void R_InitSky (texture_t *t) {}
void D_FlushCaches (void) {}
void D_EnableBackBufferAccess (void) {}
void D_DisableBackBufferAccess (void) {}
void D_BeginDirectRect (int x, int y, byte *p, int w, int h) {}
void D_EndDirectRect (int x, int y, int w, int h) {}
void D_UpdateRects (vrect_t *r) {}
void R_ApplyGLBuffer (void) {}

/* timers and counters that host.c prints; not kept here */
int r_c_surfmiss, r_drawnpolycount;
float r_t_setup, r_t_edges, r_t_alias, r_t_view, r_t_part, r_t_warp, r_t_rworld, r_t_bent, r_t_scan,
	r_t_surf, r_t_surfcache, r_t_surfsky, r_t_surfturb, r_t_surfz;
