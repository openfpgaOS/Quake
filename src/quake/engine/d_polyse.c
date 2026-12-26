/*
Copyright (C) 1996-1997 Id Software, Inc.

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

*/
// d_polyset.c: routines for drawing sets of polygons sharing the same
// texture (used for Alias models)

#include "quakedef.h"
#include "r_local.h"
#include "d_local.h"
#include "of_emit.h"
#include "of_cache.h"

/* Alias rendering mode:
 *   2 = hardware triangle edge walker (CMD_DRAW_PARAM_TRI): three
 *       vertices per triangle, GPU walks the edges and z-tests against
 *       the world's param-span depth. Runtime-gated on
 *       OF_EMIT_CAP_TRIANGLES (+ CAP_PARAM_SPAN_ZTEST for world
 *       aliases); falls through to the lower modes when the bitstream
 *       doesn't advertise it.
 *   1 = CPU edge-walker with GPU affine span emit.
 *   0 = pure CPU scanline (slowest, portable).
 */
#ifndef D_USE_GPU_ALIAS
#define D_USE_GPU_ALIAS 2
#endif

/* The viewmodel is rendered last through D_PolysetDrawSpans8_NoZ, so it does
 * not need to read or update d_pzbuffer. Keep that path GPU-assisted even
 * while world aliases remain CPU-z-tested. */
#ifndef D_USE_GPU_ALIAS_NOZ
#define D_USE_GPU_ALIAS_NOZ 1
#endif
/* There is no GPU affine z-test: the hardware param-span z-path only behaves
 * correctly for perspective/Q29 attrs, and alias spans are affine. World-alias
 * z-testing stays on the CPU, which writes pixels straight into the uncached
 * framebuffer alias (d_viewbuffer) — no cache maintenance and no GPU copy
 * traffic. The old scratch-row + GPU-blit scheme cost ~150-250 cycles of
 * overhead per (typically <16 px) span plus a full GPU drain every 128 spans,
 * dominating alias time on monster-heavy scenes. */

/* Triangle path bisection toggle — flip to 0 to flatten alias lighting
 * (colormap row 0) when bisecting gateware regressions. Perspective is
 * structural in mode 2: the param-tri z plane derives from vertex w,
 * so there is no affine toggle anymore. */
#ifndef D_ALIAS_GOURAUD
#define D_ALIAS_GOURAUD 1
#endif

byte		*d_pcolormap;

int			d_aflatcolor;
int			d_xdenom;

byte	*skintable[MAX_LBM_HEIGHT];
int		skinwidth;
byte	*skinstart;

static inline int D_ModelsPixel (int u, int v, int z);
void D_DrawSubdiv (void);
void D_DrawNonSubdiv (void);
void D_PolysetRecursiveTriangle (int *p1, int *p2, int *p3);

int pq_noz_mode;
extern cvar_t pq_gpu_zwrite;
extern int pq_gpu_zwrite_pending;

/*
================
D_PolysetHWTriangles

True when alias triangles go to the hardware edge walker. World aliases
z-test/write through the param z plane, so they additionally need the
z-test cap; the viewmodel (pq_noz_mode) draws with z disabled. r_alias.c
also keys recursive subdivision off this: subdivision exists to bound
affine texture warp, and the walker interpolates true perspective.
================
*/
int D_PolysetHWTriangles (void)
{
#if D_USE_GPU_ALIAS == 2
	if (!of_emit_supports(OF_EMIT_CAP_TRIANGLES))
		return 0;
	return pq_noz_mode ||
		of_emit_supports(OF_EMIT_CAP_PARAM_SPAN_ZTEST);
#else
	return 0;
#endif
}


#if	!id386

/*
================
D_PolysetDraw
================
*/
void D_PolysetDraw (void)
{
	if (d_mf_draw && !d_mf_synced)
		D_ModelsSync ();

	if (r_affinetridesc.drawtype)
	{
		D_DrawSubdiv ();
	}
	else
	{
		D_DrawNonSubdiv ();
	}
}


/*
================
D_PolysetDrawFinalVerts
================
*/
void D_PolysetDrawFinalVerts (finalvert_t *fv, int numverts)
{
	int		i, z;
	short	*zbuf;

	if (d_mf_draw && !d_mf_synced)
		D_ModelsSync ();
	if (pq_gpu_zwrite_pending)
	{
		of_emit_prepare_framebuffer_for_cpu();
		pq_gpu_zwrite_pending = 0;
	}

	for (i=0 ; i<numverts ; i++, fv++)
	{
	// valid triangle coordinates for filling can include the bottom and
	// right clip edges, due to the fill rule; these shouldn't be drawn
		if ((fv->v[0] < r_refdef.vrectright) &&
			(fv->v[1] < r_refdef.vrectbottom))
		{
			z = fv->v[5]>>16;
			zbuf = zspantable[fv->v[1]] + fv->v[0];
			if (d_mf_draw)
			{
				if (D_ModelsPixel (fv->v[0], fv->v[1], z))
				{
					*(d_viewbuffer + d_scantable[fv->v[1]] + fv->v[0]) =
						(pixel_t)((byte *)acolormap)[skintable[fv->v[3]>>16][fv->v[2]>>16] + (fv->v[4] & 0xFF00)];
				}
			}
			else if (z >= *zbuf)
			{
				int		pix;

				*zbuf = z;
				pix = skintable[fv->v[3]>>16][fv->v[2]>>16];
				pix = ((byte *)acolormap)[pix + (fv->v[4] & 0xFF00) ];
			// d_viewbuffer is the uncached FB alias — direct store
				*(d_viewbuffer + d_scantable[fv->v[1]] + fv->v[0]) =
						(pixel_t)pix;
			}
		}
	}
}


/*
================
D_DrawSubdiv
================
*/
void D_DrawSubdiv (void)
{
	mtriangle_t		*ptri;
	finalvert_t		*pfv, *index0, *index1, *index2;
	int				i;
	int				lnumtriangles;

	if (pq_gpu_zwrite_pending)
	{
		of_emit_prepare_framebuffer_for_cpu();
		pq_gpu_zwrite_pending = 0;
	}

	pfv = r_affinetridesc.pfinalverts;
	ptri = r_affinetridesc.ptriangles;
	lnumtriangles = r_affinetridesc.numtriangles;

	for (i=0 ; i<lnumtriangles ; i++)
	{
		index0 = pfv + ptri[i].vertindex[0];
		index1 = pfv + ptri[i].vertindex[1];
		index2 = pfv + ptri[i].vertindex[2];

		if (((index0->v[1]-index1->v[1]) *
			 (index0->v[0]-index2->v[0]) -
			 (index0->v[0]-index1->v[0]) * 
			 (index0->v[1]-index2->v[1])) >= 0)
		{
			continue;
		}

		if (d_mf_corners)
		{
			D_ModelsBox (index0->v);
			D_ModelsBox (index1->v);
			D_ModelsBox (index2->v);
		}

		d_pcolormap = &((byte *)acolormap)[index0->v[4] & 0xFF00];

		if (ptri[i].facesfront)
		{
			D_PolysetRecursiveTriangle(index0->v, index1->v, index2->v);
		}
		else
		{
			int		s0, s1, s2;

			s0 = index0->v[2];
			s1 = index1->v[2];
			s2 = index2->v[2];

			if (index0->flags & ALIAS_ONSEAM)
				index0->v[2] += r_affinetridesc.seamfixupX16;
			if (index1->flags & ALIAS_ONSEAM)
				index1->v[2] += r_affinetridesc.seamfixupX16;
			if (index2->flags & ALIAS_ONSEAM)
				index2->v[2] += r_affinetridesc.seamfixupX16;

			D_PolysetRecursiveTriangle(index0->v, index1->v, index2->v);

			index0->v[2] = s0;
			index1->v[2] = s1;
			index2->v[2] = s2;
		}
	}
}


/*
===============================================================================

TRIANGLES

Most triangles of a model have two to four rows with a few pixels each.  Both
edges are walked at the same time and every row is drawn at once.  Gradients
are only computed for triangles that have a pixel, and the values at the start
of a row come from the first vertex of the left edge.

===============================================================================
*/

enum {
	DT_NOZ,			/* the weapon: GPU spans without depth */
	DT_FIRST,		/* before the world: depth test against d_mf_cells, the depth
					 * buffer gets 1/z + 1 for the GPU */
	DT_ZBUFFER		/* after the world: depth test against the depth buffer */
};

/* An edge is at x0 + ceil (k * dx / dy) after k rows.  In 12.20 fixed point,
 * started just below the next pixel, one addition per row gives exactly this.
 * Short edges use a table: a step that is too small by less than |dx| units
 * still gives the same pixels. */
#define DT_ONE			(1 << 20)
#define DT_EDGE(x)		((x) * DT_ONE + DT_ONE - 1)
#define DT_I4(n)		DT_ONE / (n), DT_ONE / ((n) + 1), DT_ONE / ((n) + 2), DT_ONE / ((n) + 3)

static const int	dt_inverse[28] = {
	0, DT_ONE, DT_ONE / 2, DT_ONE / 3, DT_I4 (4), DT_I4 (8), DT_I4 (12), DT_I4 (16), DT_I4 (20), DT_I4 (24)
};

static inline int D_EdgeStep (const finalvert_t *from, const finalvert_t *to)
{
	int		dx = to->v[0] - from->v[0];
	int		dy = to->v[1] - from->v[1];

	if (dy < (int)(sizeof(dt_inverse) / sizeof(dt_inverse[0])))
		return dx * dt_inverse[dy] + (dx & (dx >> 31));
	return dx * DT_ONE / dy - (dx < 0);
}

/* s of a vertex; on the back half of the skin the seam lies on the other side */
#define DT_SEAM(v)		(-(((v)->flags & ALIAS_ONSEAM) != 0) & seamfix)

/* spans of this length on access the depth buffer by words */
#define DT_PAIRSPAN		4

typedef unsigned int __attribute__((__may_alias__)) dtword_t;

/* The rows of one weapon polygon. */
static void D_DrawRowsNoZ (const aliasrow_t *row, int n, int sstep, int tstep, int lstep)
{
#if D_USE_GPU_ALIAS || D_USE_GPU_ALIAS_NOZ
	static of_emit_span_t	sp;		// fields not assigned below stay zero

	if (VID_EmitPolygonRows (row, n, sstep, tstep, r_affinetridesc.skinwidth))
		return;

	sp.sstep     = sstep;
	sp.tstep     = tstep;
	sp.flags     = OF_EMIT_COLORMAP;
	sp.fb_stride = 1;
	sp.tex_width = (uint16_t)r_affinetridesc.skinwidth;
	for ( ; n ; n--, row++)
	{
		sp.fb_addr  = (uint32_t)(uintptr_t)row->pdest;
		sp.tex_addr = (uint32_t)(uintptr_t)row->ptex;
		sp.s        = row->sfrac;
		sp.t        = row->tfrac;
		sp.count    = (uint16_t)row->count;
		sp.light    = (uint8_t)((row->light >> 8) & 0x3F);
		of_emit_span(&sp);
	}
#else
	for ( ; n ; n--, row++)
	{
		int		i, s = row->sfrac, t = row->tfrac, light = row->light;

		for (i=0 ; i<row->count ; i++)
		{
			row->pdest[i] = host_colormap[row->ptex[(s >> 16) + (t >> 16) * r_affinetridesc.skinwidth] + (light & 0xFF00)];
			s += sstep;
			t += tstep;
			light += lstep;
		}
	}
#endif
}

static inline __attribute__((always_inline)) void D_DrawTriangles (const int mode)
{
	static aliasrow_t			rows[MAXHEIGHT];
	const finalvert_t *const	verts = r_affinetridesc.pfinalverts;
	const mtriangle_t			*tri = r_affinetridesc.ptriangles;
	const mtriangle_t *const	tend = tri + r_affinetridesc.numtriangles;
	byte *const					skin = r_affinetridesc.pskin;
	const int					skinw = r_affinetridesc.skinwidth;
	const byte *const			cmap = host_colormap;
	byte *const					vbuf = (byte *)d_viewbuffer;
	short *const				zbuf = d_pzbuffer;
	const int					width = screenwidth;
	const unsigned				base = d_mf_base;
	const int					box = d_mf_corners;

	for ( ; tri != tend ; tri++)
	{
	// the rounding of the gradients depends on the order of the vertices, so
	// v0, v1, v2 are the ones of the model.  a, b, c are the same, turned: a is
	// the top (the left one of two), b follows on the right side, c on the left.
		const finalvert_t	*v0 = verts + tri->vertindex[0];
		const finalvert_t	*v1 = verts + tri->vertindex[1];
		const finalvert_t	*v2 = verts + tri->vertindex[2];
		const finalvert_t	*a, *b, *c, *left;
		int		dx02 = v0->v[0] - v2->v[0], dy02 = v0->v[1] - v2->v[1];
		int		dx01 = v0->v[0] - v1->v[0], dy01 = v0->v[1] - v1->v[1];
		int		denom = dy01 * dx02 - dx01 * dy02;
		int		y, yb, yc, yend, ylast;
		int		xl, xr, xlstep, xrstep;
		int		ls = 0, lt = 0, lstart = 0;
		int		sx = 0, sy = 0, tx = 0, ty = 0, lx = 0, ly = 0, zx = 0, zy = 0;
		int		seamfix = 0, ready = 0, n = 0;

		if (denom >= 0)
			continue;			// the back, or no area at all

		if (box)
		{
			D_ModelsBox (v0->v);
			D_ModelsBox (v1->v);
			D_ModelsBox (v2->v);
		}

		if (dy01 > 0)
		{
			if (v2->v[1] < v1->v[1])
				a = v2, b = v0, c = v1;
			else
				a = v1, b = v2, c = v0;
		}
		else if (dy02 < 0)
			a = v0, b = v1, c = v2;
		else
			a = v2, b = v0, c = v1;

		y = a->v[1];
		yb = b->v[1];
		yc = c->v[1];
		left = a;
		xl = DT_EDGE (a->v[0]);
		xlstep = D_EdgeStep (a, c);
		if (yb == y)
		{
			xr = DT_EDGE (b->v[0]);
			xrstep = D_EdgeStep (b, c);
			yend = ylast = yc;
		}
		else
		{
			xr = xl;
			xrstep = D_EdgeStep (a, b);
			yend = yb < yc ? yb : yc;
			ylast = yb < yc ? yc : yb;
		}

		while (1)
		{
			do
			{
				int		x = xl >> 20;
				int		count = (xr >> 20) - x;

				if (count > 0)
				{
					int		s, t, light, z, dx, dy;

					if (!ready)
					{
						float	inv = 1.0f / (float)denom;
						float	p00 = dx02, p01 = dy02;
						float	p10 = v1->v[0] - v2->v[0], p11 = v1->v[1] - v2->v[1];
						float	t0, t1, f;
						int		s0 = v0->v[2], s1 = v1->v[2], s2 = v2->v[2];

					// the products are fused in a fixed way, so that every
					// compiler and every option gives the same values
#define DT_STEPX	(__builtin_fmaf (t1, p01, -(t0 * p11)) * inv)
#define DT_STEPY	(__builtin_fmaf (-t1, p00, t0 * p10) * inv)
						ready = 1;
						ls = left->v[2];
						lt = left->v[3];
						if (!tri->facesfront)
						{
							seamfix = r_affinetridesc.seamfixupX16;
							s0 += DT_SEAM (v0);
							s1 += DT_SEAM (v1);
							s2 += DT_SEAM (v2);
							ls += DT_SEAM (left);
						}
						if (left != a)
						{
							ls &= ~0xFFFF;
							lt &= ~0xFFFF;
						}

						t0 = s0 - s2;
						t1 = s1 - s2;
						sx = (int)DT_STEPX;
						sy = (int)DT_STEPY;
						t0 = v0->v[3] - v2->v[3];
						t1 = v1->v[3] - v2->v[3];
						tx = (int)DT_STEPX;
						ty = (int)DT_STEPY;
					// ceil () for light so positive steps are exaggerated, negative
					// steps diminished, pushing us away from underflow toward
					// overflow.  Underflow is very visible, overflow is very
					// unlikely, because of ambient lighting
						t0 = v0->v[4] - v2->v[4];
						t1 = v1->v[4] - v2->v[4];
						f = DT_STEPX;
						lx = (int)f;
						lx += f > (float)lx;
						f = DT_STEPY;
						ly = (int)f;
						ly += f > (float)ly;
						if (mode != DT_NOZ)
						{
							t0 = v0->v[5] - v2->v[5];
							t1 = v1->v[5] - v2->v[5];
							zx = (int)DT_STEPX;
							zy = (int)DT_STEPY;
						}
#undef DT_STEPX
#undef DT_STEPY
					// along an edge that goes to the left, light is biased toward
					// overflow as well
						lstart = lx + (xlstep >> 31);
					}

					dx = x - left->v[0];
					dy = y - left->v[1];
					s = ls + dy * sy + dx * sx;
					t = lt + dy * ty + dx * tx;
					light = left->v[4] + dy * ly + dx * lstart;
					z = left->v[5] + dy * zy + dx * zx;

					if (mode == DT_NOZ)
					{
						aliasrow_t	*row = &rows[n++];

						row->pdest = vbuf + y * width + x;
						row->ptex = skin + (s >> 16) + (t >> 16) * skinw;
						row->count = count;
						row->sfrac = s & 0xFFFF;
						row->tfrac = t & 0xFFFF;
						row->light = light;
					}
					else if (mode == DT_FIRST)
					{
					// D_ModelsFirstOk: one row has the same length in both buffers
						int			ofs = y * width + x;
						byte		*pdest = vbuf + ofs;
						short		*pz = zbuf + ofs;
						unsigned	*cell = d_mf_cells + ofs, *cend = cell + count;

					// a pixel with a negative 1/z was always hidden by the
					// cleared depth buffer
						do
						{
							int			zi = z >> 16;
							unsigned	key = base + zi;

							if (key >= *cell && z >= 0)
							{
								*cell = key;
								*pz = zi + 1;
								*pdest = cmap[skin[(s >> 16) + (t >> 16) * skinw] + (light & 0xFF00)];
							}
							pdest++;
							pz++;
							z += zx;
							light += lx;
							s += sx;
							t += tx;
						} while (++cell != cend);
					}
					else
					{
						byte	*pdest = vbuf + y * width + x;
						short	*pz = zbuf + y * (int)d_zwidth + x;

						if (pq_gpu_zwrite_pending)
						{
							of_emit_prepare_framebuffer_for_cpu();
							pq_gpu_zwrite_pending = 0;
						}

#define DT_COLOR	cmap[skin[(s >> 16) + (t >> 16) * skinw] + (light & 0xFF00)]
#define DT_STEP		z += zx; light += lx; s += sx; t += tx
#define DT_PIXEL						\
	if ((z >> 16) >= *pz)				\
	{									\
		*pz = z >> 16;					\
		*pdest = DT_COLOR;				\
	}									\
	pdest++;							\
	pz++;								\
	DT_STEP;

					// the depth buffer is uncached, so each access is a bus
					// transaction: longer spans read and write the words that lie
					// wholly inside them as one word each
						if (count < DT_PAIRSPAN)
						{
							do
							{
								DT_PIXEL
							} while (--count);
						}
						else
						{
							do
							{
								if (count >= 2 && !((uintptr_t)pz & 2))
								{
								// pz[0] is the low half (little-endian)
									unsigned	zold, znew;

									zold = znew = *(dtword_t *)pz;
									if ((z >> 16) >= (short)zold)
									{
										znew = (znew & 0xFFFF0000) | ((z >> 16) & 0xFFFF);
										pdest[0] = DT_COLOR;
									}
									DT_STEP;
									if ((z >> 16) >= (short)(zold >> 16))
									{
										znew = (znew & 0xFFFF) | ((unsigned)(z >> 16) << 16);
										pdest[1] = DT_COLOR;
									}
									DT_STEP;
									if (znew != zold)
										*(dtword_t *)pz = znew;
									pdest += 2;
									pz += 2;
									count -= 2;
								}
								else
								{
									DT_PIXEL
									count--;
								}
							} while (count > 0);
						}
#undef DT_COLOR
#undef DT_STEP
#undef DT_PIXEL
					}
				}
				xl += xlstep;
				xr += xrstep;
			} while (++y != yend);

			if (y == ylast)
				break;
			yend = ylast;
			if (yb < yc)
			{
				xr = DT_EDGE (b->v[0]);
				xrstep = D_EdgeStep (b, c);
			}
			else
			{
			// the second left edge starts without the fraction of the texture
			// coordinates (only clipped triangles have one)
				left = c;
				xl = DT_EDGE (c->v[0]);
				xlstep = D_EdgeStep (c, b);
				ls = (c->v[2] + DT_SEAM (c)) & ~0xFFFF;
				lt = c->v[3] & ~0xFFFF;
				lstart = lx + (xlstep >> 31);
			}
		}

		if (mode == DT_NOZ && n)
			D_DrawRowsNoZ (rows, n, sx, tx, lx);
	}
}

PQ_HOT static __attribute__((noinline)) void D_TrianglesNoZ (void)
{
	D_DrawTriangles (DT_NOZ);
}

PQ_HOT static __attribute__((noinline)) void D_TrianglesFirst (void)
{
	D_DrawTriangles (DT_FIRST);
}

PQ_HOT static __attribute__((noinline)) void D_TrianglesZBuffer (void)
{
	D_DrawTriangles (DT_ZBUFFER);
}

/*
================
D_DrawNonSubdiv
================
*/
void D_DrawNonSubdiv (void)
{
	mtriangle_t		*ptri;
	finalvert_t		*pfv, *index0, *index1, *index2;
	int				i;
	int				lnumtriangles;


	pfv = r_affinetridesc.pfinalverts;
	ptri = r_affinetridesc.ptriangles;
	lnumtriangles = r_affinetridesc.numtriangles;


	/* Alias skins are immutable after model load; model reloads invalidate
	 * the clean-once registry in Mod_LoadAliasModel. Clipped models come
	 * through here once per triangle, so repeat calls within one
	 * R_AliasDrawModel (same frame and model count) skip the lookup. */
	{
		static void	*cleanskin;
		static int	cleansize, cleanframe, cleanmodel;
		int			size;

		size = r_affinetridesc.skinwidth * r_affinetridesc.skinheight;
		if (r_affinetridesc.pskin != cleanskin || size != cleansize ||
			r_framecount != cleanframe || r_amodels_drawn != cleanmodel)
		{
			of_emit_cache_clean_once(r_affinetridesc.pskin, size);
			cleanskin = r_affinetridesc.pskin;
			cleansize = size;
			cleanframe = r_framecount;
			cleanmodel = r_amodels_drawn;
		}
	}

#if D_USE_GPU_ALIAS == 2
	if (D_PolysetHWTriangles()) {
		/* Hardware edge walker: bind one alias skin per model (the
		 * param-tri header carries it; the bind also captures it for
		 * the triangle lowering in vid_of.c). */
		{
			of_emit_texture_t skin = {
				.addr   = (uint32_t)(uintptr_t)r_affinetridesc.pskin,
				.width  = (uint16_t)r_affinetridesc.skinwidth,
				.height = (uint16_t)r_affinetridesc.skinheight,
			};
			of_emit_bind_texture(&skin);
		}

		/* One triangle = 37 ring words; kick every 96 so a batch
		 * (3552 words) fits both the 16 KB ring and one command-DMA
		 * pull while the GPU walks ahead of the CPU. */
		#define BATCH_TRIS_MAX  96
		static of_emit_vertex_t batch_buf[BATCH_TRIS_MAX * 3];
		int batch_count = 0;

		#define PACK_V(dst, src, sval) do {                                     \
			byte _l;                                                            \
			if (D_ALIAS_GOURAUD) {                                              \
				int _row = (src)->v[4] >> 8;                                    \
				if (_row > 63) _row = 63;                                       \
				if (_row < 0)  _row = 0;                                        \
				_l = (byte)_row;                                                \
			} else {                                                            \
				_l = 0;                                                         \
			}                                                                   \
			(dst).x   = (int16_t)((src)->v[0] << 4);                            \
			(dst).y   = (int16_t)((src)->v[1] << 4);                            \
			(dst).z   = 0; /* unused: the z plane derives from w */             \
			(dst).pad = 0;                                                      \
			(dst).s   = (sval);                                                 \
			(dst).t   = (src)->v[3];                                            \
			/* zi Q16.16 unclamped: persp divide + z plane source */            \
			(dst).w   = (int32_t)((src)->v[5] >> 15);                           \
			(dst).r = _l; (dst).g = _l; (dst).b = _l; (dst).a = 0xFF;           \
		} while (0)

		for (i = 0; i < lnumtriangles; i++, ptri++) {
			index0 = pfv + ptri->vertindex[0];
			index1 = pfv + ptri->vertindex[1];
			index2 = pfv + ptri->vertindex[2];

			d_xdenom = (index0->v[1]-index1->v[1]) *
			           (index0->v[0]-index2->v[0]) -
			           (index0->v[0]-index1->v[0]) *
			           (index0->v[1]-index2->v[1]);
			if (d_xdenom >= 0)
				continue;   /* back-face cull */

			int s0 = index0->v[2], s1 = index1->v[2], s2 = index2->v[2];
			if (!ptri->facesfront) {
				if (index0->flags & ALIAS_ONSEAM) s0 += r_affinetridesc.seamfixupX16;
				if (index1->flags & ALIAS_ONSEAM) s1 += r_affinetridesc.seamfixupX16;
				if (index2->flags & ALIAS_ONSEAM) s2 += r_affinetridesc.seamfixupX16;
			}

			PACK_V(batch_buf[batch_count*3 + 0], index0, s0);
			PACK_V(batch_buf[batch_count*3 + 1], index1, s1);
			PACK_V(batch_buf[batch_count*3 + 2], index2, s2);
			batch_count++;

			if (batch_count == BATCH_TRIS_MAX) {
				of_emit_triangles_batch(batch_buf, batch_count * 3);
				of_emit_kick();
				batch_count = 0;
			}
		}

		if (batch_count > 0) {
			of_emit_triangles_batch(batch_buf, batch_count * 3);
			of_emit_kick();
		}

		/* World aliases co-wrote depth on the GPU; CPU z consumers
		 * (particles, CPU sprite fallback) must drain first. The
		 * viewmodel writes no z. */
		if (!pq_noz_mode)
			pq_gpu_zwrite_pending = 1;

		#undef PACK_V
		#undef BATCH_TRIS_MAX
		return;
	}
#endif
	/* Mode 1/0: the CPU walks the edges, and draws the pixels itself (world)
	 * or as GPU affine spans (weapon). */
	if (pq_noz_mode)
		D_TrianglesNoZ ();
	else if (d_mf_draw)
		D_TrianglesFirst ();
	else
		D_TrianglesZBuffer ();
}


/*
================
D_PolysetRecursiveTriangle
================
*/
void D_PolysetRecursiveTriangle (int *lp1, int *lp2, int *lp3)
{
	int		*temp;
	int		d;
	int		new[6];
	int		z;
	short	*zbuf;

	d = lp2[0] - lp1[0];
	if (d < -1 || d > 1)
		goto split;
	d = lp2[1] - lp1[1];
	if (d < -1 || d > 1)
		goto split;

	d = lp3[0] - lp2[0];
	if (d < -1 || d > 1)
		goto split2;
	d = lp3[1] - lp2[1];
	if (d < -1 || d > 1)
		goto split2;

	d = lp1[0] - lp3[0];
	if (d < -1 || d > 1)
		goto split3;
	d = lp1[1] - lp3[1];
	if (d < -1 || d > 1)
	{
split3:
		temp = lp1;
		lp1 = lp3;
		lp3 = lp2;
		lp2 = temp;

		goto split;
	}

	return;			// entire tri is filled

split2:
	temp = lp1;
	lp1 = lp2;
	lp2 = lp3;
	lp3 = temp;

split:
// split this edge
	new[0] = (lp1[0] + lp2[0]) >> 1;
	new[1] = (lp1[1] + lp2[1]) >> 1;
	new[2] = (lp1[2] + lp2[2]) >> 1;
	new[3] = (lp1[3] + lp2[3]) >> 1;
	new[5] = (lp1[5] + lp2[5]) >> 1;

// draw the point if splitting a leading edge
	if (lp2[1] > lp1[1])
		goto nodraw;
	if ((lp2[1] == lp1[1]) && (lp2[0] < lp1[0]))
		goto nodraw;


	z = new[5]>>16;
	zbuf = zspantable[new[1]] + new[0];
	if (d_mf_draw)
	{
		if (D_ModelsPixel (new[0], new[1], z))
			*(d_viewbuffer + d_scantable[new[1]] + new[0]) =
				(pixel_t)d_pcolormap[skintable[new[3]>>16][new[2]>>16]];
	}
	else if (z >= *zbuf)
	{
		int		pix;

		*zbuf = z;
		pix = d_pcolormap[skintable[new[3]>>16][new[2]>>16]];
	// d_viewbuffer is the uncached FB alias — direct store
		*(d_viewbuffer + d_scantable[new[1]] + new[0]) = (pixel_t)pix;
	}

nodraw:
// recursively continue
	D_PolysetRecursiveTriangle (lp3, lp1, new);
	D_PolysetRecursiveTriangle (lp3, new, lp2);
}

#endif	// !id386


/*
================
D_PolysetUpdateTables
================
*/
void D_PolysetUpdateTables (void)
{
	int		i;
	byte	*s;

	if (r_affinetridesc.skinwidth != skinwidth ||
		r_affinetridesc.pskin != skinstart)
	{
		skinwidth = r_affinetridesc.skinwidth;
		skinstart = r_affinetridesc.pskin;
		s = skinstart;
		for (i=0 ; i<MAX_LBM_HEIGHT ; i++, s+=skinwidth)
			skintable[i] = s;
		/* GPU skin cache flush lives in D_DrawNonSubdiv. It is clean-once
		 * per immutable skin, with model-cache reloads invalidating the
		 * registry in Mod_LoadAliasModel. */
	}
}


#if 0
byte gelmap[256];
void InitGel (byte *palette)
{
	int		i;
	int		r;

	for (i=0 ; i<256 ; i++)
	{
//		r = (palette[i*3]>>4);
		r = (palette[i*3] + palette[i*3+1] + palette[i*3+2])/(16*3);
		gelmap[i] = /* 64 */ 0 + r;
	}
}
#endif


/* One pixel of a small model.  True if it is visible so far. */
static inline int D_ModelsPixel (int u, int v, int z)
{
	unsigned	*cell = d_mf_cells + v * (int)d_zwidth + u;
	unsigned	key = d_mf_base + z;

	if (key < *cell || z < 0)
		return 0;
	*cell = key;
	zspantable[v][u] = z + 1;
	return 1;
}

#if 0

void D_PolysetRecursiveDrawLine (int *lp1, int *lp2)
{
	int		d;
	int		new[6];
	int 	ofs;
	
	d = lp2[0] - lp1[0];
	if (d < -1 || d > 1)
		goto split;
	d = lp2[1] - lp1[1];
	if (d < -1 || d > 1)
		goto split;

	return;	// line is completed

split:
// split this edge
	new[0] = (lp1[0] + lp2[0]) >> 1;
	new[1] = (lp1[1] + lp2[1]) >> 1;
	new[5] = (lp1[5] + lp2[5]) >> 1;
	new[2] = (lp1[2] + lp2[2]) >> 1;
	new[3] = (lp1[3] + lp2[3]) >> 1;
	new[4] = (lp1[4] + lp2[4]) >> 1;

// draw the point
	ofs = d_scantable[new[1]] + new[0];
	if (new[5] > d_pzbuffer[ofs])
	{
		int		pix;
		
		d_pzbuffer[ofs] = new[5];
		pix = skintable[new[3]>>16][new[2]>>16];
//		pix = ((byte *)acolormap)[pix + (new[4] & 0xFF00)];
		of_emit_clear_rect_addr((uint32_t)(uintptr_t)(d_viewbuffer + ofs),
			screenwidth, 1, 1, (unsigned char)pix);
	}

// recursively continue
	D_PolysetRecursiveDrawLine (lp1, new);
	D_PolysetRecursiveDrawLine (new, lp2);
}

void D_PolysetRecursiveTriangle2 (int *lp1, int *lp2, int *lp3)
{
	int		d;
	int		new[4];
	
	d = lp2[0] - lp1[0];
	if (d < -1 || d > 1)
		goto split;
	d = lp2[1] - lp1[1];
	if (d < -1 || d > 1)
		goto split;
	return;

split:
// split this edge
	new[0] = (lp1[0] + lp2[0]) >> 1;
	new[1] = (lp1[1] + lp2[1]) >> 1;
	new[5] = (lp1[5] + lp2[5]) >> 1;
	new[2] = (lp1[2] + lp2[2]) >> 1;
	new[3] = (lp1[3] + lp2[3]) >> 1;
	new[4] = (lp1[4] + lp2[4]) >> 1;

	D_PolysetRecursiveDrawLine (new, lp3);

// recursively continue
	D_PolysetRecursiveTriangle (lp1, new, lp3);
	D_PolysetRecursiveTriangle (new, lp2, lp3);
}

#endif
