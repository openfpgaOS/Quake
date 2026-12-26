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
// d_local.h:  private rasterization driver defs

#include "r_shared.h"

//
// TODO: fine-tune this; it's based on providing some overage even if there
// is a 2k-wide scan, with subdivision every 8, for 256 spans of 12 bytes each
//
#define SCANBUFFERPAD		0x1000

#define R_SKY_SMASK	0x007F0000
#define R_SKY_TMASK	0x007F0000

#define DS_SPAN_LIST_END	-128

#define SURFCACHE_SIZE_AT_320X200	600*1024

typedef struct surfcache_s
{
	struct surfcache_s	*next;
	struct surfcache_s 	**owner;		// NULL is an empty chunk of memory
	int					lightadj[MAXLIGHTMAPS]; // checked for strobe flush
	int					dlight;
	int					size;		// including header
	unsigned			width;
	unsigned			height;		// DEBUG only needed for debug
	float				mipscale;
	struct texture_s	*texture;	// checked for animating textures
	// Pad so data[] starts at 64-byte D-cache line boundary (offset 64).
	// CPU metadata writes (above) and HW pixel writes (data[]) are in
	// separate cache lines, eliminating the need for fence.i in D_CacheSurface.
	int					gpu_dirty;	// CPU rebuilt data[]; GPU needs cache clean before read
	unsigned			gpu_epoch;	// of_emit_retire_epoch when the GPU was last pointed at data[]
	struct surfcache_s	*nextver;	// the same surface and mip level with other light or texture
	int					_pad[1];
	byte				data[4];	// width*height elements
} surfcache_t;

static inline surfcache_t *D_SurfCacheForData (void *data)
{
	return (surfcache_t *)((byte *)data - __builtin_offsetof(surfcache_t, data));
}

// !!! if this is changed, it must be changed in asm_draw.h too !!!
typedef struct sspan_s
{
	int				u, v, count;
} sspan_t;

extern cvar_t	d_subdiv16;

extern float	scale_for_mip;

extern qboolean		d_roverwrapped;
extern surfcache_t	*sc_rover;
extern surfcache_t	*d_initial_rover;

extern float	d_sdivzstepu, d_tdivzstepu, d_zistepu;
extern float	d_sdivzstepv, d_tdivzstepv, d_zistepv;
extern float	d_sdivzorigin, d_tdivzorigin, d_ziorigin;

fixed16_t	sadjust, tadjust;
fixed16_t	bbextents, bbextentt;


PQ_FASTTEXT void D_DrawSpans8 (espan_t *pspans);
void D_DrawSpans16 (espan_t *pspans);
PQ_FASTTEXT void D_DrawZSpans (espan_t *pspans);

/* World-triangle path: tessellate world surfaces into GPU triangles that
 * sample the raw miptex directly (the only path that feeds from the fast memory
 * texture store).  Requires the HW edge walker — guarded at runtime by
 * of_emit_supports(OF_EMIT_CAP_TRIANGLES), so it falls back to the span path
 * on a GPU without triangles.  Default on; override to 0 to force spans. */
#ifndef D_GPU_WORLD_TRIS
#define D_GPU_WORLD_TRIS 1
#endif

/* Direct BSP-to-triangle path. Retired on current openfpgaOS SDKs; keep the
 * code compiled out and use parametric spans for the supported GPU path. */
#ifndef D_GPU_WORLD_DIRECT
#define D_GPU_WORLD_DIRECT 0
#endif

/* World textures, given to the portable texture manager once per map by
 * R_CreateWorldTextures(): texture_t.gpu_tex_addr holds each texture's GPU base
 * address (the manager picks the memory).  r_sky_gpu_addr is the animated sky's
 * GPU base address (a dynamic texture; see r_sky.c). */
extern unsigned r_sky_gpu_addr;
void R_CreateWorldTextures (void);

/* Runtime world draw-path selector, set from the GPU caps in R_CreateWorldTextures:
 * 1 = HW edge walker present (+ z-test) -> GPU triangles sampling raw miptex;
 * 0 = fall back to the CPU surface-cache span path.  Some bitstreams ship the
 * triangle path, some don't — never force it. */
extern int r_world_tris;

struct msurface_s;
void R_DrawSurfaceTris (struct msurface_s *fa, int miplevel);
/* Flush any accumulated world triangles to the GPU.  Caller must
 * invoke this before any GPU state change (FB rebind, kick, finish)
 * or before reading the framebuffer back to CPU.  Idempotent. */
void R_FlushWorldTriBatch (void);
void Turbulent8 (espan_t *pspan);

/* one row of a polygon of the weapon */
typedef struct {
	byte			*pdest, *ptex;
	int				count, sfrac, tfrac, light;
} aliasrow_t;

/* vid_of.c: n rows of one polygon as GPU spans, without depth.  Returns 0 if
 * the caller has to do it row by row. */
int VID_EmitPolygonRows (const aliasrow_t *p, int n, int sstep, int tstep, int texwidth);

/* ---- models before the world (d_scan.c, d_polyse.c, r_main.c) ----
 * The CPU draws the alias models before the GPU draws the world, so it never
 * waits for the GPU's depth values.  R_ModelsFirst decides per view.
 *   d_mf_cells	depth of the model pixels for the CPU, cached: view number in
 *				the upper half, 1/z in the lower.  Cells of older views count
 *				as empty, nothing has to be cleared.
 *   d_pzbuffer	gets 1/z + 1 of every model pixel.  The GPU depth tests the
 *				world spans that cross a model (new >= old), so the model
 *				still wins a tie.  Nothing else writes depth in such a view.
 *   d_mf_rows	one bit per 16 pixels of a row: a model may have pixels here. */
#define D_MF_MAXWIDTH	512		/* 32 blocks of 16 pixels */
#define D_MF_MAXPIXELS	(320 * 240)

extern int		d_mf_on;		/* the world of this view is drawn around its models */
extern int		d_mf_draw;		/* these models are being drawn */
extern int		d_mf_synced;	/* the draw buffer is ready for the CPU */
extern int		d_mf_corners;	/* the box still has to follow the triangles (clipped models) */
extern unsigned	d_mf_base;		/* view number << 16 */
extern unsigned	d_mf_cells[D_MF_MAXPIXELS];
extern unsigned	d_mf_rows[MAXHEIGHT];
extern int		d_mf_box[4];	/* left, top, right, bottom of the model being drawn */

int  D_ModelsFirstOk (void);
void D_ModelsBegin (void);
void D_ModelsSync (void);
void D_ModelsCommit (void);
void D_ModelsEnd (void);
void D_ModelsClearDepth (void);
int  D_ModelsNextRun (int u, int v, int count, int *pos, int izi, int izistep, int *start);

/* May a model cover pixels of this span? */
static inline unsigned D_ModelsCross (int u, int v, int count)
{
	return d_mf_rows[v] & ((2u << ((u + count - 1) >> 4)) - (1u << (u >> 4)));
}

static inline void D_ModelsBox (const int *p)
{
	if (p[0] < d_mf_box[0]) d_mf_box[0] = p[0];
	if (p[0] > d_mf_box[2]) d_mf_box[2] = p[0];
	if (p[1] < d_mf_box[1]) d_mf_box[1] = p[1];
	if (p[1] > d_mf_box[3]) d_mf_box[3] = p[1];
}
void D_SpriteDrawSpans (sspan_t *pspan);

void D_DrawSkyScans8 (espan_t *pspan);
void D_DrawSkyScans16 (espan_t *pspan);

void R_ShowSubDiv (void);
void (*prealspandrawer)(void);
surfcache_t	*D_CacheSurface (msurface_t *surface, int miplevel);
byte		D_GpuLightSurface (msurface_t *surface, int miplevel);
extern unsigned blocklights[18*18];
extern byte pq_world_light;
extern unsigned short pq_world_tex_w_mask;
extern unsigned short pq_world_tex_h_mask;
extern int pq_world_tex_s_offset;
extern int pq_world_tex_t_offset;
extern int pq_world_light_mode;

extern int D_MipLevelForScale (float scale);

#if id386
extern void D_PolysetAff8Start (void);
extern void D_PolysetAff8End (void);
#endif

extern short *d_pzbuffer;
extern unsigned int d_zrowbytes, d_zwidth;

extern int	*d_pscantable;
extern int	d_scantable[MAXHEIGHT];

extern int	d_vrectx, d_vrecty, d_vrectright_particle, d_vrectbottom_particle;

extern int	d_y_aspect_shift, d_pix_min, d_pix_max, d_pix_shift;

extern pixel_t	*d_viewbuffer;

/* d_scan.c: the warp render target, read back by D_WarpScreen.  Rasterize
 * into it through r_warpbuffer (its uncached alias), never through this one. */
extern byte		d_warpbuffer[WARP_WIDTH * WARP_HEIGHT];

extern short	*zspantable[MAXHEIGHT];

extern int		d_minmip;
extern float	d_scalemip[3];

extern void (*d_drawspans) (espan_t *pspan);
