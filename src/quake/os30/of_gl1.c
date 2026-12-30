/*
 * of_gl1.c -- openfpgaOS GL platform + mini-GL for the gl1 (GLES1) renderer.
 *
 * The Pocket has no OpenGL. gl1 built with -DYQ2_GL1_GLES resolves every gl*
 * through gladLoadGLES1Loader(RI_GetProcAddress); we return our OWN functions
 * that draw directly. gl1's call sites never change. The command ring is owned
 * by of_emit_q2.c; this file also provides the RI_* window/context glue
 * the pristine, SDL_GL-based gl1_sdl.c used to (gl1_sdl.c is NOT compiled).
 *
 * Framebuffer is RGB565 truecolor, 320x240.
 *
 * 3D (world, models, sky, sprites, particles) goes to the OFQ2 triangle GPU:
 * the CPU transforms + projects to screen space and emits CMD_DRAW_VERT_TRI_RGB
 * (0x4E) under a sticky CMD_SET_TRI_STATE (0x4A) surface state; the GPU derives
 * the perspective planes, samples RGB565 texels and does the z test. Texture
 * data lives in the core's dedicated fast texture memory when it has any.
 * See ofgl_emit_ctri for the two things that path is fussy about: every GPU
 * texture must be power-of-two (the sampler wraps with a bitmask) and the
 * per-vertex 1/z must be scaled per triangle (the plane derive keeps
 * significant bits in proportion to the attribute magnitude).
 *
 * 2D (HUD, menu, console) stays on the CPU: it is all axis-aligned rectangles
 * in screen space, so ofgl_blit_rect writes them through the uncached alias
 * after draining the GPU once per frame. The bulk fills the CPU used to do --
 * the framebuffer and z-buffer clears -- are GPU CLEAR_RECT commands.
 *
 * gl1 in GLES mode always hands textures over as RGBA8888 (local.h redefines
 * GL_COLOR_INDEX8_EXT -> GL_RGBA); glTexImage2D downconverts to RGB565 with
 * 0x0000 as the transparent key (matching OF_GPU_SPAN_SKIP_ZERO).
 *
 * Multitexturing is live on this build, so texture units are tracked
 * separately: gl1 drives unit 1 with the lightmap and unit 0 with the diffuse
 * texture, and only unit 0 is rasterised.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>		/* sinf/cosf/sqrtf (routed to hw by of_mathf.h) */

#include <glad/glad.h>		/* GL types/constants + gladLoadGLES1Loader */

#include "q30_shim.h"
#include "of_video.h"		/* of_video_flip, of_video_surface, palette */
#include "of_timer.h"		/* of_time_ms -- drives the auto-bisect phases */
#include "of_cache.h"		/* of_uncached -- display scans DRAM, not the D-cache */
#include "of_caps.h"
#include "of_fastram.h"
#include "openfpga/of_emit_q2.h"	/* OFQ2 triangle GPU (3D world, Stage 4) */
#include "openfpga/of_world.h"

/* gl1_image.c's master 256-color palette (RGBA, byte order R,G,B,A). */
extern unsigned d_8to24table[256];

/* gl1_main.c reads this (gl1_sdl.c normally owns it); no high-DPI on the
 * Pocket framebuffer, so it stays false. */
qboolean IsHighDPIaware = false;

/* Active framebuffer mode (set in RI_InitContext, reported by RI_GetDrawableSize). */
static int ofgl_fb_width = 320;
static int ofgl_fb_height = 240;
static int ofgl_fb_stride = 320;

/* ---- 3D (Stage 4) state: GL matrix stack + OFQ2 GPU. Declared up here so the
 * 2D blit can drain the GPU before compositing the HUD. ---- */
typedef float ofgl_mat4[16];		/* column-major (OpenGL order) */

/* BOTH matrix modes need a real stack. gl1 push/pops the PROJECTION around the
 * view model to give it its own r_gunfov, and if the pop is a no-op the world
 * projection is never restored -- everything drawn after the weapon (particles,
 * alpha surfaces) then projects through the gun's frustum. */
static ofgl_mat4 ofgl_proj_stack[4];
static int ofgl_proj_sp = 0;
static int ofgl_proj_over;		/* pushes past the stack, so pops stay paired */
static ofgl_mat4 ofgl_mv_stack[16];
static int ofgl_mv_sp = 0;
static int ofgl_mv_over;
static GLenum ofgl_mat_mode = GL_MODELVIEW;
#define OFGL_MV   (ofgl_mv_stack[ofgl_mv_sp])
#define ofgl_proj (ofgl_proj_stack[ofgl_proj_sp])

static int ofgl_vp_x = 0, ofgl_vp_y = 0, ofgl_vp_w = 320, ofgl_vp_h = 240;

static int ofgl_gpu_ok = 0;		/* OFQ2 up + a truecolor 3D path present */
static int ofgl_obj_dirty = 1;		/* projection constants must be rebuilt */
static unsigned ofgl_world_epoch = 1;
static float ofgl_draw_center[3], ofgl_draw_extent[3];
static int ofgl_draw_bounds_valid, ofgl_batch_inside;
/* The batch's ofgl_box_bounds; 0 without bounds. */
static int ofgl_batch_region;
static int ofgl_batch_bounded;	/* ofgl_draw_center and _extent are the batch's */
static int ofgl_world_draw_valid;
/* 0: not of the world; 1, 2: its corners get the worker's places, those of 0x59
 * or those of 0x5D (ofgl_world_fine). */
static int ofgl_batch_world;
static int ofgl_world_fine(void);
static int ofgl_world_projection_enabled(void);
static int ofgl_draw_bounds_region(void);
static cvar_t *ofgl_world_cv, *ofgl_geometry_cv, *ofgl_alias_cv, *ofgl_world_fetch_cv, *ofgl_guard_cv;
static int ofgl_gpu_pending = 0;	/* GPU 3D queued; drain before any CPU 2D blit */
static uint8_t *ofgl_zbuf = NULL;	/* uncached z-buffer alias */
static uint8_t *ofgl_zraw;		/* allocation to release on vid_restart */
#define OFGL_Z_BYTES 2			/* GPU stores compressed 16-bit inverse depth */
static uint32_t ofgl_z_base = 0;
static int ofgl_z_major = 0;
/* CPU-projection constants (vert-tri path), recomputed on matrix change. */
static float ofgl_pc_xc, ofgl_pc_yc, ofgl_pc_xs, ofgl_pc_ys, ofgl_pc_near = 4.0f;

/* ---- GL raster state the 3D path actually consumes ---- */
static int ofgl_depth_test = 1;
static int ofgl_depth_mask = 1;		/* glDepthMask: 0 = test only, no z write */
static int ofgl_blend_on = 0;		/* glEnable(GL_BLEND) */
static int ofgl_cull_on = 0;		/* glEnable(GL_CULL_FACE) */
static GLenum ofgl_cull_face = GL_FRONT;	/* gl1's R_SetupGL default */
static GLenum ofgl_front_face = GL_CCW;		/* GL default; gl1 never changes it */
static float ofgl_depth_scale = 1.0f;		/* glDepthRange view-model hack */

/* Per-triangle perspective scale for the hardware plane derive (0x4B/0x4E).
 *
 * The GPU derives szi = (s*zi)>>16, tzi = (t*zi)>>16 and zi from the RAW
 * per-vertex values, and the derived gradient carries a FIXED 1/65536 ULP —
 * so the number of SIGNIFICANT gradient bits scales with the MAGNITUDE of the
 * derived attributes.  Handing it the natural zi = 1/z leaves 1/z at ~16..655
 * in Q16.16 over Quake2's 4..4096 unit depth range, i.e. ~7 significant bits,
 * and the interpolation error works out to (span_px/65536)*z texels: several
 * texels of swim on any surface past arm's reach.  That is the "textures are
 * wrong" artifact, and it gets worse with distance.
 *
 * The scale CANCELS in texel = interp(s*zi)/interp(zi), so it is free to vary
 * per triangle: pick K so the largest of |1/z|, |s/z|, |t/z| lands at
 * OFGL_ZI_TARGET.  8192 keeps the raw Q16.16 near 2^29 — inside the derive's
 * 33-bit difference saturation (which needs values under 16384) with a bit of
 * headroom.  Same construction SM64's gfx_gpu.c uses (ZI_DERIVE_TARGET). */
#define OFGL_ZI_TARGET   8192.0f
#define OFGL_ZI_FALLBACK 64.0f		/* degenerate (zero-magnitude) triangles */

static ofq2_texture_t ofgl_flat_tex;	/* tiny solid-gray tex for untextured (a) */
static int ofgl_flat_ready = 0;

/* ------------------------------------------------------------------------ *
 *  truecolor: RGB565 packing + blending (the 8-bit palette path is gone)
 * ------------------------------------------------------------------------ */

/* RGB components 0..255 -> RGB565. Quake/gl1 RGBA byte order is R,G,B,A. */
static inline uint16_t
ofgl_rgba_to_565(uint32_t rgba)
{
	uint32_t r = rgba & 0xff, g = (rgba >> 8) & 0xff, b = (rgba >> 16) & 0xff;
	return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

/* src over dst, a = 0..256 (256 = fully opaque). */
static inline uint16_t
ofgl_blend565(uint16_t s, uint16_t d, int a)
{
	int sr = (s >> 11) & 31, sg = (s >> 5) & 63, sb = s & 31;
	int dr = (d >> 11) & 31, dg = (d >> 5) & 63, db = d & 31;
	int r = (sr * a + dr * (256 - a)) >> 8;
	int g = (sg * a + dg * (256 - a)) >> 8;
	int b = (sb * a + db * (256 - a)) >> 8;
	return (uint16_t)((r << 11) | (g << 5) | b);
}

/* 0x0000 (black) is the transparent key (matches OF_GPU_SPAN_SKIP_ZERO); an
 * opaque black texel is nudged to this so it still draws. */
#define OFGL_TEX_TRANSPARENT 0x0000u
#define OFGL_TEX_BLACK       0x0020u	/* Quake: no blue in its blacks */

/* ------------------------------------------------------------------------ *
 *  2D renderer state
 * ------------------------------------------------------------------------ */

#define OFGL_MAX_TEX 4096

/* Lightmaps have a separate CPU-side store for per-vertex sampling; keep
 * their reserved texnum range out of the ordinary GPU texture allocator. */
#define OFGL_TEXNUM_LIGHTMAPS 1024
#define OFGL_TEXNUM_SCRAPS    1408

static inline int
ofgl_tex_skip(int texnum)
{
	return texnum >= OFGL_TEXNUM_LIGHTMAPS && texnum < OFGL_TEXNUM_SCRAPS;
}

/* ---- lightmaps -----------------------------------------------------------
 *
 * gl1 lights the world by MULTITEXTURING: unit 0 samples the wall texture,
 * unit 1 samples a 128x128 RGBA lightmap page, and the two are multiplied.
 * The GPU samples one texture per triangle, so we can't do that per pixel --
 * but the lightmap is low-frequency, so sampling it once PER VERTEX on the CPU
 * and handing the result to the GPU as the per-vertex modulation colour gives
 * Gouraud-interpolated lighting for the cost of one lookup per vertex.
 *
 * Without this the world renders fullbright. That is not just "a bit flat":
 * world textures are pre-scaled UP by r_intensity at upload (gl1's
 * R_LightScaleTexture) precisely because the lightmap is expected to scale them
 * back down, so an unlit world comes out uniformly BLAZING -- and correctly-lit
 * alias models then look nearly black next to it.
 *
 * Pages are kept in RGB565 at full resolution: per-vertex sampling lands on the
 * texel centres that gl1's own texcoords aim at (its +8 half-texel inset), and
 * halving the resolution would blend neighbouring surfaces packed into the same
 * page and seam their edges. Only pages the map actually uses get allocated. */
#define OFGL_LM_BLOCKS  128		/* MAX_LIGHTMAPS */
#define OFGL_LM_DIM     128		/* BLOCK_WIDTH / BLOCK_HEIGHT */
#define OFGL_LM_BUDGET  (1024u * 1024u)

static uint16_t *ofgl_lm[OFGL_LM_BLOCKS];
static uint32_t ofgl_lm_version[OFGL_LM_BLOCKS], ofgl_lm_serial;
static uint32_t ofgl_lm_bytes;
static int ofgl_lm_dropped;

/* Lightmap page index for a bound texnum, or -1. gl1_lightmapcopies keeps
 * MAX_LIGHTMAPS-sized copies of the whole set to avoid updating a page that is
 * still in flight; every copy holds the same data, so they fold onto one. */
static inline int
ofgl_lm_index(int texnum)
{
	if (texnum < OFGL_TEXNUM_LIGHTMAPS || texnum >= OFGL_TEXNUM_SCRAPS)
	{
		return -1;
	}
	return (texnum - OFGL_TEXNUM_LIGHTMAPS) % OFGL_LM_BLOCKS;
}

static uint16_t *
ofgl_lm_page(int block)
{
	if (block < 0 || block >= OFGL_LM_BLOCKS)
	{
		return NULL;
	}
	if (!ofgl_lm[block])
	{
		uint32_t bytes = OFGL_LM_DIM * OFGL_LM_DIM * 2;

		if (ofgl_lm_bytes + bytes > OFGL_LM_BUDGET)
		{
			if (!ofgl_lm_dropped)
			{
				Com_Printf("of_gl1: lightmap budget %u KB exhausted at page "
					"%d; remaining pages render fullbright\n",
					(unsigned)(OFGL_LM_BUDGET >> 10), block);
			}
			ofgl_lm_dropped++;
			return NULL;	/* over budget: that page stays fullbright */
		}
		ofgl_lm[block] = (uint16_t *)malloc(bytes);
		if (!ofgl_lm[block])
		{
			ofgl_lm_dropped++;
			return NULL;
		}
		memset(ofgl_lm[block], 0xFF, bytes);
		ofgl_lm_bytes += bytes;
		Com_Printf("of_gl1: lightmap page %d (%u KB resident)\n",
			block, (unsigned)(ofgl_lm_bytes >> 10));
	}
	return ofgl_lm[block];
}

/* ---- per-pixel lightmaps: the GPU lightmap unit and material shader --------
 *
 * Cores with the lightmap unit (0x66), the in-stream fast-tier upload (0x67)
 * and the material shader (0x69) light world surfaces per pixel instead: the
 * unit finds each pixel's luxel from its own integer texel coordinate,
 *     ls = (s + s_add) >> shift,  lt = (t + t_add) >> shift,
 * and the shader multiplies the texel by it (OFQ2_SHADER_LIGHTMAP, x2/x4 for
 * gl1_overbrightbits 2/4). World vertex colours are then constant white, so a
 * surface's cached 0x65 command list no longer changes with its lighting.
 *
 * The unit reads through the texture port, which the fast tier owns while the
 * world textures live there, so the pages are mirrored into one fast-tier
 * block: page b at luxel rows 128 * b, pitch 128. The unit masks ls and lt to
 * 12 bits and ORs (lt << 7) | ls, so every address it can form lies in the
 * first 4,096 rows: OFGL_LMU_PAGES pages, all of them reserved and filled at
 * context init, whatever a stray texel coordinate does at a grazing edge.
 * The CPU pages stay the source of truth (and the per-vertex fallback's): a
 * page write is copied into the mirror with 0x67, in stream order, so earlier
 * draws still read the old luxels and later ones the new; a texture-cache
 * flush rides on the next lit batch.
 *
 * Texel -> luxel. gl1's lightmap coordinate is (U - texturemins + 8) / 16 +
 * light_s for the texture coordinate U; the GPU texel coordinate is U * r with
 * r = stored width / image width. With r = 2^k (k in -3..3, both axes) the
 * luxel is (s_gpu + C) >> (4 + k), C a per-surface integer found from the
 * vertices (ofgl_world_lm_params). A texture resampled to a power of two from
 * a non-power-of-two size has no such shift: those surfaces keep the
 * per-vertex path (exactly today's lighting, no seams within them). */
#define OFGL_LMU_PAGES 32u
#define OFGL_LMU_BYTES (OFGL_LMU_PAGES * OFGL_LM_DIM * OFGL_LM_DIM * 2u)
#define OFGL_LMU_FILL  0x8410u		/* rows no page owns: mid grey */
static uint32_t ofgl_lmu_base = ~0u;	/* GPU address of the mirror; ~0u: none */
static int ofgl_lmu_sync;		/* the mirror is kept current this frame */
static int ofgl_lmu_dirty;		/* luxels sent since the last cache flush */
static uint32_t ofgl_lmu_last_addr, ofgl_lmu_last_word;	/* re-sent to flush */
static cvar_t *ofgl_shader_cv, *ofgl_overbright_cv;
/* Last material requested by ofgl_select_shader; [0] bit 31: valid, bit 0:
 * a material (not legacy shading) is armed. */
static uint32_t ofgl_shader_key[3];
/* ofgl_shader is on and the core has the shader: latched once per frame
 * (OFGL_SetPolyBlend from R_SetupFrame, and RI_EndFrame). */
static int ofgl_shader_live;
static int ofgl_shader_enabled(void);
/* GPU dynamic lights and the material's intensity scale. */
static cvar_t *ofgl_gpudlights_cv, *ofgl_shader_intensity_cv, *ofgl_intensity_cv;
static int ofgl_gpudlights_live;	/* latched by OFGL_LightmapUnitFrame */
static int ofgl_obb_scale = 1;		/* gl1_overbrightbits as x1/x2/x4, latched there */
static int ofgl_upload_unscaled;	/* the next 3D upload skipped the prescale */
static int ofgl_batch_scale = 1;	/* material x1/x2/x4 for the batch's texture */
static int ofgl_dl_pass;		/* drawing a dynamic light (OFGL_DrawDynamicLight) */
static uint16_t ofgl_dl_tint;
static int ofgl_dl_scale;
static const ofq2_texture_t *ofgl_tex_hint;	/* begin3d: use this texture */
static int ofgl_fragment_blend;		/* defined with its notes below */

/* Copy page rows into the GPU mirror (pairs of luxels: 0x67 stores words). */
static void
ofgl_lmu_upload(int block, int x0, int y0, int w, int h)
{
	const uint16_t *page;
	uint32_t row0;
	int xa, xb;

	if (!ofgl_lmu_sync || block < 0 || block >= (int)OFGL_LMU_PAGES ||
		!(page = ofgl_lm[block]) || w <= 0 || h <= 0)
	{
		return;
	}
	xa = x0 & ~1;
	xb = (x0 + w + 1) & ~1;
	if (xb > OFGL_LM_DIM) xb = OFGL_LM_DIM;
	row0 = (uint32_t)block * OFGL_LM_DIM;
	if (xa == 0 && xb == OFGL_LM_DIM)
	{
		OFQ2_FastUpload(ofgl_lmu_base + 2u * (row0 + (uint32_t)y0) * OFGL_LM_DIM,
			page + y0 * OFGL_LM_DIM, 2u * OFGL_LM_DIM * (uint32_t)h, 0);
	}
	else
	{
		OFQ2_FastUploadRect(ofgl_lmu_base +
			2u * ((row0 + (uint32_t)y0) * OFGL_LM_DIM + (uint32_t)xa),
			2u * OFGL_LM_DIM, page + y0 * OFGL_LM_DIM + xa, 2u * OFGL_LM_DIM,
			(uint32_t)(xb - xa) >> 1, (uint32_t)h);
	}
	{
		int y = y0 + h - 1, x = xb - 2;
		ofgl_lmu_last_addr = ofgl_lmu_base + 2u * ((row0 + (uint32_t)y) * OFGL_LM_DIM + (uint32_t)x);
		memcpy(&ofgl_lmu_last_word, page + y * OFGL_LM_DIM + x, 4);
	}
	ofgl_lmu_dirty = 1;
}

/* The luxels sent so far must be visible to the next lit draw: re-send the
 * last word with the texture-cache flush flag. */
static void
ofgl_lmu_flush(void)
{
	if (ofgl_lmu_dirty)
	{
		OFQ2_FastUpload(ofgl_lmu_last_addr, &ofgl_lmu_last_word, 4, 1);
		ofgl_lmu_dirty = 0;
	}
}

static int ofgl_use_lmu;
void OFGL_UseLightUnit(int on) { ofgl_use_lmu = on; }
int OFGL_PictureWidth(void) { return ofgl_fb_width; }
int
OFGL_LightmapUnitFrame(void)
{
	/* Quake: the unit alone. Without the shader it gives 2 x texel x luxel,
	 * which is what Quake's light table does. */
	int on = ofgl_use_lmu && ofgl_lmu_base != ~0u && OFQ2_Supports(OFQ2_CAP_LIGHTMAP);
	int was = ofgl_lmu_sync;

	ofgl_shader_live = ofgl_gpu_ok && ofgl_shader_enabled();
	ofgl_lmu_sync = on;
	ofgl_gpudlights_live = on && ofgl_gpudlights_cv && ofgl_gpudlights_cv->value != 0 &&
		ofgl_fragment_blend;
	{
		int obb = ofgl_overbright_cv ? (int)ofgl_overbright_cv->value : 0;
		ofgl_obb_scale = obb == 2 ? 2 : obb == 4 ? 4 : 1;
	}
	return on ? (was ? 1 : 2) : 0;
}

int
OFGL_GPUDynamicLights(void)
{
	return ofgl_gpudlights_live;
}

/* gl1_intensity as a material scale: only x2 and x4 exist, and the lit world
 * multiplies it with gl1_overbrightbits, which must stay within x4. */
static int
ofgl_intensity_scale(void)
{
	int i = ofgl_intensity_cv ? (int)ofgl_intensity_cv->value : 1;
	return (ofgl_intensity_cv && (float)i == ofgl_intensity_cv->value &&
		(i == 2 || i == 4)) ? i : 1;
}

int
OFGL_ShaderIntensity(void)
{
	int obb = ofgl_overbright_cv ? (int)ofgl_overbright_cv->value : 0;
	int scale = ofgl_intensity_scale();

	ofgl_upload_unscaled = ofgl_gpu_ok && ofgl_shader_cv && ofgl_shader_cv->value != 0 &&
		ofgl_shader_intensity_cv && ofgl_shader_intensity_cv->value != 0 &&
		OFQ2_Supports(OFQ2_CAP_SHADER) && scale > 1 &&
		scale * (obb == 2 ? 2 : obb == 4 ? 4 : 1) <= 4;
	return ofgl_upload_unscaled;
}

/* Copy an RGBA8888 sub-rect of a lightmap page in as RGB565. Used for both the
 * full upload and gl1's per-frame dynamic-light sub-updates. */
static void
ofgl_lm_store_stride(int block, int x0, int y0, int w, int h,
	const uint32_t *src, int source_stride)
{
	uint16_t *page = ofgl_lm_page(block);

	if (!page || !src)
	{
		return;
	}

	ofgl_lm_version[block] = ++ofgl_lm_serial;
	/* Clip once, retaining the original source row stride. Test disjoint
	 * rectangles before negating an origin, including INT_MIN origins. */
	if (w <= 0 || h <= 0 || source_stride < w ||
		x0 >= OFGL_LM_DIM || y0 >= OFGL_LM_DIM ||
		x0 <= -w || y0 <= -h)
	{
		return;
	}
	int first_col = x0 < 0 ? -x0 : 0;
	int first_row = y0 < 0 ? -y0 : 0;
	int dx = x0 + first_col, dy = y0 + first_row;
	int columns = w - first_col, rows = h - first_row;
	if (columns > OFGL_LM_DIM - dx) columns = OFGL_LM_DIM - dx;
	if (rows > OFGL_LM_DIM - dy) rows = OFGL_LM_DIM - dy;
	for (int row = 0; row < rows; row++)
	{
		const uint32_t *in = src + (size_t)(first_row + row) * source_stride + first_col;
		uint16_t *out = page + (dy + row) * OFGL_LM_DIM + dx;
		for (int col = 0; col < columns; col++)
		{
			/* Black is a valid modulation colour, not a transparent key. */
			out[col] = ofgl_rgba_to_565(in[col]);
		}
	}
	ofgl_lmu_upload(block, dx, dy, columns, rows);
}

uint16_t *
OFGL_LightmapPage(int texnum)
{
	return ofgl_lm_page(ofgl_lm_index(texnum));
}

void
OFGL_LightmapPageChanged(int texnum, int x, int y, int w, int h)
{
	int block = ofgl_lm_index(texnum);

	if (block < 0 || !ofgl_lm[block] || w <= 0 || h <= 0 ||
		x < 0 || y < 0 || x + w > OFGL_LM_DIM || y + h > OFGL_LM_DIM)
	{
		return;
	}
	ofgl_lm_version[block] = ++ofgl_lm_serial;
	ofgl_lmu_upload(block, x, y, w, h);
}

static void
ofgl_lm_store(int block, int x0, int y0, int w, int h, const uint32_t *src)
{
	ofgl_lm_store_stride(block, x0, y0, w, h, src, w);
}

void
OFGL_UpdateLightmapRect(int texnum, int x, int y, int w, int h,
	const uint32_t *src, int source_stride)
{
	int block = ofgl_lm_index(texnum);
	if (block >= 0)
		ofgl_lm_store_stride(block, x, y, w, h, src, source_stride);
}

static int
ofgl_lm_put_samples(int block, const uint32_t *rgba_page,
	const uint16_t *indices, int count)
{
	if (block < 0 || !rgba_page || !indices || count <= 0) return 0;
	uint16_t *page = ofgl_lm_page(block);
	if (!page) return 0;
	for (int k = 0; k < count; k++)
	{
		unsigned index = indices[k];
		if (index < OFGL_LM_DIM * OFGL_LM_DIM)
		{
			page[index] = ofgl_rgba_to_565(rgba_page[index]);
			if (ofgl_lmu_sync)
				ofgl_lmu_upload(block, (int)(index % OFGL_LM_DIM),
					(int)(index / OFGL_LM_DIM), 1, 1);
		}
	}
	return 1;
}

void
OFGL_UpdateLightmapSamples(int texnum, const uint32_t *rgba_page,
	const uint16_t *indices, int count)
{
	int block = ofgl_lm_index(texnum);
	if (ofgl_lm_put_samples(block, rgba_page, indices, count))
		ofgl_lm_version[block] = ++ofgl_lm_serial;
}

static inline uint16_t
ofgl_lm_sample(const uint16_t *page, float ls, float lt)
{
	int x = (int)(ls * (float)OFGL_LM_DIM);
	int y = (int)(lt * (float)OFGL_LM_DIM);

	if (x < 0) x = 0; else if (x >= OFGL_LM_DIM) x = OFGL_LM_DIM - 1;
	if (y < 0) y = 0; else if (y >= OFGL_LM_DIM) y = OFGL_LM_DIM - 1;
	return page[y * OFGL_LM_DIM + x];
}

typedef struct
{
	uint16_t *texels;	/* RGB565, or NULL. 0x0000 = transparent key */
	uint16_t w, h;
	ofq2_texture_t gtex;	/* GPU handle (truecolor 3D sampler); lazy-built */
	int gtex_valid;
	uint32_t heap_bytes;	/* SDRAM heap bytes charged to the 3D-texture budget */
	uint16_t mean565;	/* average opaque texel (GPU dynamic lights) */
	uint8_t unscaled;	/* gl1_intensity not applied: the material does it */
} ofgl_tex_t;

/* 3D textures (world+skins) live in the app heap when CRAM is off. Cap their
 * total so map load can't OOM; over-budget textures render flat white. */
static uint32_t ofgl_3d_tex_bytes = 0;
#define OFGL_3D_TEX_BUDGET (768u * 1024u)	/* bounded SDRAM texture pool */

static ofgl_tex_t ofgl_tex[OFGL_MAX_TEX];
static GLuint ofgl_gen_next = 1;

/* The GPU's two palettes for textures of one byte a texel, and how many use
 * them. The renderer has two sets of colours: with and without gl1_intensity. */
static struct { uint16_t color[256]; int users; } ofgl_pal[2];
static cvar_t *ofgl_palette_cv;

/* The memory that a texture of the 3D view takes */
static uint32_t
ofgl_tex_size(const ofgl_tex_t *t)
{
	return (uint32_t)t->w * t->h * (t->gtex.flags & OFQ2_TEX_INDEXED ? 1u : 2u);
}

/* Per-texture-unit state. gl1 runs with multitexturing ENABLED on this build
 * (rf_opengles10 makes R_GetProcAddress hand back non-NULL glActiveTexture
 * stubs, so gl_config.multitexture ends up true), and it drives TMU1 with the
 * lightmap and TMU0 with the diffuse texture.
 *
 * Collapsing both units onto one binding was silently wrong: R_MBind returns
 * EARLY when the unit already holds the requested texnum, so a batch whose
 * diffuse texture matched the previous batch's never re-issued glBindTexture --
 * leaving the shared binding pointing at the LIGHTMAP that TMU1 had just bound.
 * Lightmap texnums are in the skipped range, so those surfaces fell back to the
 * flat white texture. Same story for glEnable/glDisable(GL_TEXTURE_2D), which
 * R_EnableMultitexture toggles while TMU1 is selected.
 *
 * Everything the renderer draws comes from unit 0; unit 1 is tracked so it
 * cannot corrupt unit 0 (and so lightmap coords are there when we want them). */
#define OFGL_NTMU 2
static int ofgl_tex_bound[OFGL_NTMU];
static int ofgl_active_tmu = 0;		/* glActiveTexture */
static int ofgl_client_tmu = 0;		/* glClientActiveTexture */
#define ofgl_cur_tex (ofgl_tex_bound[0])

/* Set by gl1's R_LoadPic to the imagetype being uploaded:
 *   0 = don't store, 1 = it_pic (2D HUD/menu, CPU-blitted, exact dims),
 *   2 = it_wall, 3 = it_skin, 4 = it_sky, 5 = it_sprite.
 * Everything >= 2 is sampled by the GPU, so it gets a power-of-two resample
 * and an of_texture handle. The scrap atlas (2D pics) is always kept
 * regardless, since it isn't uploaded through a typed R_LoadPic. */
int ofgl_store_texture = 1;

static inline int
ofgl_tex_is3d(int store)
{
	return store >= 2;
}

typedef struct
{
	const uint8_t *ptr;
	int size;
	int stride;		/* bytes; 0 = tightly packed */
	int enabled;
} ofgl_array_t;

static ofgl_array_t ofgl_va_vertex;
static ofgl_array_t ofgl_va_texcoord_tmu[OFGL_NTMU];
static ofgl_array_t ofgl_va_color;

/* Unit 0 is the one that gets rasterised (see the per-TMU note above). */
#define ofgl_va_texcoord (ofgl_va_texcoord_tmu[0])

/* Unit 1 starts DISABLED: gl1's R_SetDefaultState enables GL_TEXTURE_2D with
 * unit 0 selected, and only R_EnableMultitexture turns unit 1 on. */
static int ofgl_tex2d_on[OFGL_NTMU] = {1, 0};
#define ofgl_tex2d_enabled (ofgl_tex2d_on[0])

/* glTexEnvi(GL_TEXTURE_ENV_MODE): GL_REPLACE = texel only, GL_MODULATE /
 * GL_COMBINE = texel * vertex colour. gl1 leaves unit 0 on GL_REPLACE for the
 * world and switches to GL_MODULATE for alias models, particles and the
 * translucent/turb passes -- so this is what decides whether a surface is
 * tinted by the colour array at all. */
static GLint ofgl_texenv[OFGL_NTMU] = {GL_REPLACE, GL_REPLACE};

static inline GLint
ofgl_texenv_mode(int tmu)
{
	return ofgl_texenv[tmu];
}
static float ofgl_cur_color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
static uint16_t ofgl_clear565 = 0;
static uint16_t ofgl_polyblend_target;	/* the screen blend's colour */
static int ofgl_polyblend_alpha;	/* of the GPU's constant tint, 0 = off */
static uint8_t *ofgl_framebuffer;

/* Only a byte-uniform GPU clear can establish this state. The pointer is
 * invalidated by every framebuffer rebind and CPU/GPU colour drawing path.
 * Keep the eager post-flip clear: it overlaps client work and serves 2D-only
 * frames. This merely avoids clearing its untouched result again in R_Clear. */
static struct
{
	uint16_t *fb;
	int width, height, stride;
	uint16_t color;
} ofgl_fb_clear;

static void
ofgl_refresh_fb(void)
{
	/* The draw buffer changes only at our flips. Resolve it once per frame,
	 * avoiding a kernel service call for every surface and HUD glyph. */
	uint8_t *fb = of_video_surface();
	ofgl_fb_clear.fb = NULL;
	ofgl_framebuffer = fb ? (uint8_t *)of_uncached(fb) : NULL;
}

/* Asynchronous presentation (as in the Half-Life port). RI_EndFrame queues
 * a GPU CMD_FLIP behind the frame's commands and returns at once; the next
 * draw takes a free buffer from the kernel, which waits only for that flip's
 * fence. CPU game logic and sound then overlap the GPU's last raster work.
 * ofgl_draw_index < 0 keeps the kernel flip and its drain. */
static cvar_t *ofgl_async_flip_cv;
static int ofgl_draw_index = -1;	/* buffer being drawn, or -1 */
static int ofgl_flip_index = -1;	/* buffer of the queued flip */
static uint32_t ofgl_flip_fence;	/* its fence; 0 = a buffer is held */
static int ofgl_flip_outstanding;	/* a queued swap may not have happened yet */
/* Working ahead (ofgl_ahead): the next frame starts as soon as the GPU has
 * finished the frame before the last. Its buffer is the one that is neither
 * the last frame's nor that of the one before. The GPU runs its commands after
 * the last frame's flip, and that one waits until the display has taken the
 * flip before it: by then the third buffer is free. Whatever the CPU itself
 * draws waits for the GPU first (ofgl_gpu_pending). */
static cvar_t *ofgl_ahead_cv;
static int ofgl_last_index = -1;	/* buffer of the flip before the queued one */
static uint32_t ofgl_flip_id, ofgl_flip_mark;	/* the queued flip's frame, and its end in the queue */
static struct
{
	int index;
	uint32_t fence;		/* 0: none */
	uint32_t id, mark;
} ofgl_late;				/* a flip the kernel has not been told of */
/* Counts the frames. Data that the GPU last read in frame n can be rewritten
 * when n is not above ofgl_done_id, the last frame it is known to have
 * finished. */
static uint32_t ofgl_frame_id = 1, ofgl_done_id;
static void ofgl_acquire(void);
/* glClear before the frame has a buffer (R_Clear in RI_BeginFrame) is kept for
 * ofgl_acquire. That one waits until the GPU has finished the frame before, so
 * it belongs to the first draw: the work on entities, lights and visibility
 * then overlaps that frame, as in the Half-Life port. The frame number already
 * counts the new frame: whatever rewrites data of the GPU draws first. */
static GLbitfield ofgl_deferred_clear;
static uint16_t ofgl_deferred_color;
static int ofgl_frame_begun;		/* ofgl_frame_id names the frame to come */
static int ofgl_world_covers;		/* OFGL_WorldFrame */
static int ofgl_next_index = -1;	/* buffer named by ofgl_poll_flip */
static cvar_t *ofgl_clear_cv, *ofgl_order_cv;
/* Who waits for whom: by how many microseconds per frame the GPU is behind the
 * CPU, below 0 when it is idle until the next frame's first draw (an average
 * over about 4 frames, begun anew at every step). In a large picture
 * OFGL_FarToNear spares the GPU 3 to 10 ms and costs the CPU up to 2, so it
 * pays as soon as the CPU waits, and until the GPU is idle for longer than it
 * saved. The exact way for particles spares it up to 3 ms more, for up to 2.5
 * of the CPU. */
static int ofgl_lag, ofgl_far_to_near;	/* 0 to 2, see OFGL_FarToNear */
static uint32_t ofgl_busy_us, ofgl_idle_us;	/* the GPU was last seen at work; it had finished */

static inline uint8_t *
ofgl_fb(void)
{
	if (!ofgl_framebuffer && ofgl_flip_fence)
	{
		ofgl_acquire();
	}
	return ofgl_framebuffer;
}

/* 16-bit (RGB565) view of the current draw buffer. */
static inline uint16_t *
ofgl_fb16(void)
{
	return (uint16_t *)ofgl_fb();
}

/* framebuffer stride in pixels (ofgl_fb_stride is bytes; RGB565 = 2 B/px). */
static inline int
ofgl_fb_stride_px(void)
{
	return ofgl_fb_stride >> 1;
}

/* DIAGNOSTIC test gradient: drives RGB565 directly so we can see whether the
 * panel displays 16-bit output at all + the stride is right. Set to 1 to fill
 * a red(x)/green(y) ramp instead of the real clear color. Remove once 2D is
 * confirmed on the truecolor scanout. */
#define OFGL_DBG_GRADIENT 0

/* Clear the current draw buffer to ofgl_clear565.
 *
 * The GPU's CLEAR_RECT is a DMA fill, so this costs the CPU a 4-word ring
 * command instead of 150 KB of UNCACHED stores -- and the equivalent z-buffer
 * clear costs another 150 KB. Those two memsets were the largest fixed cost in
 * the frame. CLEAR_RECT replicates one BYTE across the fill word, so it can
 * only express byte-uniform RGB565; black (and white) qualify, and gl1 only
 * ever asks for a coloured clear under r_clear, which is off by default. */
static void
ofgl_clear_fb565(void)
{
	uint16_t *fb16 = ofgl_fb16();
	int spx = ofgl_fb_stride_px();
	size_t n, k;

	if (!fb16)
	{
		return;
	}

	if (ofgl_gpu_ok && (ofgl_clear565 & 0xFF) == (ofgl_clear565 >> 8))
	{
		if (ofgl_fb_clear.fb == fb16 &&
			ofgl_fb_clear.color == ofgl_clear565 &&
			ofgl_fb_clear.width == ofgl_fb_width &&
			ofgl_fb_clear.height == ofgl_fb_height &&
			ofgl_fb_clear.stride == ofgl_fb_stride)
		{
			/* The earlier clear may still be queued: preserve pending state. */
			return;
		}
		OFQ2_ClearRect((uint8_t *)fb16, ofgl_fb_stride, ofgl_fb_width * 2,
			ofgl_fb_height, (uint8_t)(ofgl_clear565 & 0xFF));
		ofgl_gpu_pending = 1;
		ofgl_fb_clear.fb = fb16;
		ofgl_fb_clear.color = ofgl_clear565;
		ofgl_fb_clear.width = ofgl_fb_width;
		ofgl_fb_clear.height = ofgl_fb_height;
		ofgl_fb_clear.stride = ofgl_fb_stride;
		return;
	}

	/* CPU fallback/diagnostic fills do not establish reusable GPU state. */
	if (ofgl_gpu_pending)
	{
		OFQ2_Finish();
		ofgl_gpu_pending = 0;
	}
	ofgl_fb_clear.fb = NULL;
#if OFGL_DBG_GRADIENT
	{
		int x, y;

		for (y = 0; y < ofgl_fb_height; y++)
		{
			uint16_t *row = fb16 + (size_t)y * spx;
			int g = (y * 63 / ofgl_fb_height) & 63;

			for (x = 0; x < ofgl_fb_width; x++)
			{
				int r = (x * 31 / ofgl_fb_width) & 31;
				row[x] = (uint16_t)((r << 11) | (g << 5));
			}
		}
		return;
	}
#endif

	if (ofgl_clear565 == 0)
	{
		memset(fb16, 0, (size_t)ofgl_fb_stride * (size_t)ofgl_fb_height);
		return;
	}
	n = (size_t)spx * (size_t)ofgl_fb_height;
	for (k = 0; k < n; k++)
	{
		fb16[k] = ofgl_clear565;
	}
}

/* Clear the packed 16-bit depth buffer. Zero means "infinitely far" for the
 * 1/z depth convention, which is what the TEST_WRITE mode wants.
 *
 * A marked clear (OFQ2_CLEAR_GPU_ONLY) takes no time, but only one region can
 * be marked, and its size is limited. The rows of the clear need not be those
 * of the picture: 400x300 fits as 250 rows of 960 bytes. Of 640x480 a core
 * without OFQ2_CAP_LARGE_CLEAR marks 189 rows. */
#define OFGL_QUICK_BYTES 960
static int ofgl_quick_rows;	/* rows of the picture that a marked clear takes */

static int
ofgl_quick_whole_rows(void)
{
	return !(ofgl_z_major & 63) &&
		ofgl_z_major <= (OFQ2_Supports(OFQ2_CAP_LARGE_CLEAR) ? 1280 : OFGL_QUICK_BYTES);
}

static int
ofgl_count_quick_rows(void)
{
	int step = 1, rows = 255;

	if (!OFQ2_Supports(OFQ2_CAP_QUICK_CLEAR)) return 0;
	if (ofgl_quick_whole_rows())
		rows = OFQ2_Supports(OFQ2_CAP_LARGE_CLEAR) ? 511 : 255;
	else
	{
		while (step * ofgl_z_major % OFGL_QUICK_BYTES) step++;
		rows = 255 * OFGL_QUICK_BYTES / ofgl_z_major;
	}
	if (rows > ofgl_fb_height) rows = ofgl_fb_height;
	return rows / step * step;
}

static void
ofgl_mark_depth(int first, int rows)
{
	uint8_t *at = ofgl_zbuf + (size_t)first * ofgl_z_major;

	if (ofgl_quick_whole_rows())
		OFQ2_ClearRect(at, ofgl_z_major, ofgl_z_major, rows, OFQ2_CLEAR_GPU_ONLY);
	else
		OFQ2_ClearRect(at, OFGL_QUICK_BYTES, OFGL_QUICK_BYTES, rows * ofgl_z_major / OFGL_QUICK_BYTES,
			OFQ2_CLEAR_GPU_ONLY);
}

/* The parts of the buffer that will be read, if a frame knows them before its
 * first draw (ofgl_tested_parts): pixels x0 to x1 - 1 of every 8 rows. */
#define OFGL_BAND_ROWS 8
#define OFGL_BANDS 64
typedef struct { short x0, x1; } ofgl_span_t;
static ofgl_span_t ofgl_depth_span[OFGL_BANDS];
static int ofgl_depth_parts;	/* the frame's clear is for these only */

static void
ofgl_clear_depth_parts(void)
{
	const int bands = (ofgl_fb_height + OFGL_BAND_ROWS - 1) / OFGL_BAND_ROWS, window = ofgl_quick_rows / OFGL_BAND_ROWS;
	int first = 0, sum = 0, most = 0;

	/* The marked rows go where they spare the most. */
	for (int i = 0; window && i < bands; i++)
	{
		const ofgl_span_t *in = &ofgl_depth_span[i], *out = in - window;

		if (in->x0 < in->x1) sum += in->x1 - in->x0;
		if (i >= window && out->x0 < out->x1) sum -= out->x1 - out->x0;
		if (sum > most)
		{
			most = sum;
			first = i >= window ? i + 1 - window : 0;
		}
	}
	if (most)
	{
		int row = first * OFGL_BAND_ROWS;

		if (row + ofgl_quick_rows > ofgl_fb_height) row = ofgl_fb_height - ofgl_quick_rows;
		ofgl_mark_depth(row, ofgl_quick_rows);
	}
	for (int i = 0, end; i < bands; i = end)
	{
		int x0 = ofgl_depth_span[i].x0, x1 = ofgl_depth_span[i].x1, area = x1 - x0;

		end = i + 1;
		if (most && i >= first && i < first + window)
		{
			end = first + window;
			continue;
		}
		if (area <= 0) continue;
		for (; end < bands && !(most && end == first); end++)
		{
			const int a = ofgl_depth_span[end].x0 < x0 ? ofgl_depth_span[end].x0 : x0;
			const int b = ofgl_depth_span[end].x1 > x1 ? ofgl_depth_span[end].x1 : x1;
			const int own = ofgl_depth_span[end].x1 - ofgl_depth_span[end].x0;

			/* 32 pixels of 8 rows more are cheaper than another command. */
			if (own <= 0 || (b - a) * (end + 1 - i) > area + own + 32) break;
			x0 = a; x1 = b;
			area += own;
		}
		x0 &= ~31;	/* whole lines */
		x1 = (x1 + 31) & ~31;
		if (x1 > ofgl_fb_width) x1 = ofgl_fb_width;
		const int row = i * OFGL_BAND_ROWS, last = end * OFGL_BAND_ROWS < ofgl_fb_height ? end * OFGL_BAND_ROWS : ofgl_fb_height;
		OFQ2_ClearRect(ofgl_zbuf + (size_t)row * ofgl_z_major + x0 * OFGL_Z_BYTES, ofgl_z_major,
			(x1 - x0) * OFGL_Z_BYTES, last - row, 0);
	}
	ofgl_gpu_pending = 1;
}

static void
ofgl_clear_depth(void)
{
	if (ofgl_quick_rows) ofgl_mark_depth(0, ofgl_quick_rows);
	if (ofgl_quick_rows < ofgl_fb_height)
		OFQ2_ClearRect(ofgl_zbuf + (size_t)ofgl_quick_rows * ofgl_z_major, ofgl_z_major,
			ofgl_fb_width * OFGL_Z_BYTES, ofgl_fb_height - ofgl_quick_rows, 0);
	ofgl_gpu_pending = 1;
}

/* The frame before may have retired already: acquire without waiting. The
 * kernel then learns early that it is ready (variable refresh). */
static void
ofgl_retire_late(void)
{
	(void)of_video_acquire_next(ofgl_late.index, ofgl_late.fence);
	ofgl_done_id = ofgl_late.id;
	ofgl_late.fence = 0;
}

static void
ofgl_poll_flip(void)
{
	uint32_t now;

	if (ofgl_late.fence)
	{
		if (!OFQ2_FlipReached(ofgl_late.fence))
		{
			return;
		}
		ofgl_retire_late();
	}
	if (ofgl_flip_fence && ofgl_next_index < 0)
	{
		now = of_time_us();
		if (!OFQ2_FlipReached(ofgl_flip_fence))
		{
			ofgl_busy_us = now;
			return;
		}
		/* somewhere between the last look and this one */
		ofgl_idle_us = now - (now - ofgl_busy_us) / 2;
		ofgl_next_index = of_video_acquire_next(ofgl_flip_index, ofgl_flip_fence);
		ofgl_done_id = ofgl_flip_id;
	}
}

/* A colour under the constant tint, with the GPU's arithmetic. */
static uint16_t
ofgl_tint565(uint16_t color)
{
	static const uint8_t shift[3] = { 11, 5, 0 }, mask[3] = { 31, 63, 31 };
	uint32_t result = 0;

	for (int i = 0; i < 3; i++)
	{
		uint32_t p = ((color >> shift[i]) & mask[i]) * (255u - (uint32_t)ofgl_polyblend_alpha) +
			((ofgl_polyblend_target >> shift[i]) & mask[i]) * (uint32_t)ofgl_polyblend_alpha;
		result |= ((p >> 8) + ((p >> 8) + (p & 255u) >= 128u)) << shift[i];
	}
	return (uint16_t)result;
}

static void
ofgl_acquire(void)
{
	int next, lag;
	uint32_t from;

	ofgl_poll_flip();
	/* The GPU had finished everything at that time, or the CPU waits below. */
	from = ofgl_next_index >= 0 ? ofgl_idle_us : of_time_us();
	lag = ofgl_next_index >= 0 ? -1 : 1;
	if (ofgl_late.fence)
	{
		/* No more than one frame in the GPU besides the new one. */
		OFQ2_QueueDrainTo(ofgl_late.mark);
		ofgl_retire_late();
	}
	if (ofgl_next_index < 0 && ofgl_last_index >= 0 && ofgl_ahead_cv->value)
	{
		OFQ2_QueueFrame(0);
		next = 3 - ofgl_flip_index - ofgl_last_index;
		ofgl_late.index = ofgl_flip_index;
		ofgl_late.fence = ofgl_flip_fence;
		ofgl_late.id = ofgl_flip_id;
		ofgl_late.mark = ofgl_flip_mark;
		ofgl_gpu_pending = 1;
	}
	else
	{
		/* The kernel's fence wait does not pump the SDK software queue; this
		 * is also the frame point where the queue may switch on or off. */
		OFQ2_QueueFrame(1);
		next = ofgl_next_index >= 0 ? ofgl_next_index :
			of_video_acquire_next(ofgl_flip_index, ofgl_flip_fence);
		/* The flip's fence orders after every earlier command: nothing is
		 * left in flight. */
		ofgl_done_id = ofgl_flip_id;
		OFQ2_NotifyFlipRetired();
		ofgl_gpu_pending = 0;
	}
	ofgl_next_index = -1;
	/* With a full queue the CPU has waited earlier, while it drew. 10 ms at
	 * most: a system menu or a level's start says nothing. */
	from = of_time_us() - from;
	lag *= from < 10000 ? (int)from : 10000;
	from = OFQ2_RoomWaited();
	lag += from < 10000 ? (int)from : 10000;
	if (lag > 10000) lag = 10000;
	ofgl_lag += (lag - ofgl_lag) / 4;
	if (ofgl_far_to_near < 2 && ofgl_lag > (ofgl_far_to_near ? 2500 : 1000))
	{
		ofgl_far_to_near++;
		ofgl_lag = 0;
	}
	else if (ofgl_far_to_near && ofgl_lag < (ofgl_far_to_near == 2 ? -1000 : -4500))
	{
		ofgl_far_to_near--;
		ofgl_lag = 0;
	}

	if (next < 0 || next > 2)
	{
		Com_Error(ERR_FATAL, "of_gl1: buffer acquire failed (%d)", next);
	}
	ofgl_flip_fence = 0;
	if (!ofgl_frame_begun)
	{
		ofgl_frame_id++;
	}
	ofgl_frame_begun = 0;
	ofgl_draw_index = next;
	ofgl_framebuffer = (uint8_t *)of_uncached(of_video_buffer_addr(next));
	ofgl_fb_clear.fb = NULL;
	if (ofgl_deferred_clear)
	{
		OFQ2_BindFramebuffer(ofgl_framebuffer, ofgl_fb_stride);
	}
	/* The fill the kernel-flip path queued right after presenting: 2D-only
	 * frames never call glClear. A world view that covers the picture does
	 * not need it. */
	if (!ofgl_world_covers || (ofgl_deferred_clear & GL_COLOR_BUFFER_BIT))
	{
		uint16_t color = ofgl_clear565;

		if (ofgl_deferred_clear)
		{
			ofgl_clear565 = ofgl_deferred_color;
		}
		if (ofgl_polyblend_alpha)
		{
			ofgl_clear565 = ofgl_tint565(ofgl_clear565);
		}
		ofgl_clear_fb565();
		ofgl_clear565 = color;
	}
	if ((ofgl_deferred_clear & GL_DEPTH_BUFFER_BIT) && ofgl_zbuf)
	{
		if (ofgl_depth_parts) ofgl_clear_depth_parts();
		else ofgl_clear_depth();
	}
	ofgl_depth_parts = 0;
	ofgl_deferred_clear = 0;
	if (ofgl_gpu_pending)
	{
		OFQ2_KickNow();
	}
}

static inline int
ofgl_iround(float v)
{
	return (int)(v + (v >= 0.0f ? 0.5f : -0.5f));
}

/* Read screen pos + texcoord of array element `i`. */
static void
ofgl_vertex(int i, float *x, float *y, float *s, float *t)
{
	int vstride = ofgl_va_vertex.stride ? ofgl_va_vertex.stride
		: ofgl_va_vertex.size * (int)sizeof(float);
	const float *v = (const float *)(ofgl_va_vertex.ptr + (size_t)i * vstride);

	*x = v[0];
	*y = v[1];

	if (ofgl_va_texcoord.enabled && ofgl_va_texcoord.ptr)
	{
		int tstride = ofgl_va_texcoord.stride ? ofgl_va_texcoord.stride
			: ofgl_va_texcoord.size * (int)sizeof(float);
		const float *tc = (const float *)(ofgl_va_texcoord.ptr + (size_t)i * tstride);
		*s = tc[0];
		*t = tc[1];
	}
	else
	{
		*s = 0.0f;
		*t = 0.0f;
	}
}

/* ------------------------------------------------------------------------ *
 *  GPU HUD blits
 *
 *  A CPU blit must first drain the GPU, so every frame used to wait for its
 *  whole 3D pass before the status bar. An opaque, unscaled textured blit
 *  instead goes to the GPU as two affine RGB565 triangles that copy the same
 *  texels: the CPU and GPU then overlap through the end of the frame.
 *
 *  2D textures keep their original size (only 3D ones are resampled), but
 *  the sampler wraps with a bitmask, so each one gets a zero-padded
 *  power-of-two copy in fast texture memory. Padding keeps every texel
 *  index. Texture coordinates sit a quarter texel inside the texel the CPU
 *  picks, so the copy is exact whether the rasterizer samples pixel centres
 *  or corners. Anything else -- scaled or translucent blits, fills,
 *  textures uploaded more than once, no fast memory -- keeps the CPU path.
 * ------------------------------------------------------------------------ */

static cvar_t *ofgl_hud_gpu_cv;
/* A rebuilt copy costs a wait for the GPU and an upload: after this many
 * builds in one level (a texture changing every frame, such as a cinematic)
 * the texture keeps the CPU blit. */
#define OFGL_HUD_MAX_BUILDS 4
static struct
{
	ofq2_texture_t gtex;
	uint32_t generation;
	int8_t state;		/* 0 = not built, 1 = ready, -1 = CPU only */
	uint8_t builds;
} ofgl_hud_tex[OFGL_MAX_TEX];

/* The CPU texels changed: the HUD copy must be rebuilt before its next use.
 * Draws already queued keep reading the old copy until then. */
static void
ofgl_hud_invalidate(int texnum)
{
	ofgl_hud_tex[texnum].state = 0;
}

/* Give back the memory of a HUD copy; nothing queued uses it any more. */
static void
ofgl_hud_free(int texnum)
{
	ofq2_texture_t *g = &ofgl_hud_tex[texnum].gtex;

	if (ofgl_hud_tex[texnum].generation == OFQ2_TexGeneration())
		OFQ2_TexFree(g, (uint32_t)g->width * g->height * 2);
	g->flags = 0;
}

static uint16_t
ofgl_pow2_up(uint16_t v)
{
	uint16_t p = 1;

	while (p < v && p < 32768)
	{
		p <<= 1;
	}
	return p;
}

static const ofq2_texture_t *
ofgl_hud_texture(int texnum)
{
	const ofgl_tex_t *t = &ofgl_tex[texnum];

	if (ofgl_hud_tex[texnum].state == 1 &&
		ofgl_hud_tex[texnum].generation != OFQ2_TexGeneration())
	{
		ofgl_hud_tex[texnum].state = 0;	/* the fast tier was reset */
	}
	if (ofgl_hud_tex[texnum].state == 0)
	{
		uint16_t w2 = ofgl_pow2_up(t->w), h2 = ofgl_pow2_up(t->h);
		size_t bytes = (size_t)w2 * h2 * 2;
		uint16_t *buf;
		int y;

		ofgl_hud_tex[texnum].state = -1;
		if (ofgl_hud_tex[texnum].builds >= OFGL_HUD_MAX_BUILDS ||
			!OFQ2_HasFastTexMem() || bytes > 512u * 1024u)
		{
			return NULL;
		}
		ofgl_hud_tex[texnum].builds++;
		buf = (uint16_t *)calloc(1, bytes);
		if (!buf)
		{
			return NULL;
		}
		for (y = 0; y < t->h; y++)
		{
			memcpy(buf + (size_t)y * w2, t->texels + (size_t)y * t->w,
				(size_t)t->w * 2);
		}
		/* A fast upload is an immediate MMIO copy: keep it behind
		 * completed draws. This happens once per HUD texture. */
		if (ofgl_gpu_pending)
		{
			OFQ2_Finish();
			ofgl_gpu_pending = 0;
		}
		ofgl_hud_free(texnum);
		OFQ2_TexCreate(&ofgl_hud_tex[texnum].gtex, buf, w2, h2, (uint32_t)bytes);
		free(buf);
		if (!(ofgl_hud_tex[texnum].gtex.flags & 0x1u))	/* _OF_TEX_FAST */
		{
			/* Landed in SDRAM: the source is gone, and sampling there
			 * would switch fetch domains (a drain) every frame. */
			return NULL;
		}
		ofgl_hud_tex[texnum].generation = OFQ2_TexGeneration();
		ofgl_hud_tex[texnum].state = 1;
	}
	return ofgl_hud_tex[texnum].state == 1 ? &ofgl_hud_tex[texnum].gtex : NULL;
}

/* Copy texel (k + i / mag, m + j / mag) to pixel (cx0 + i, cy0 + j) over the
 * clipped rectangle, skipping transparent texels; mag is 1 or 2. Returns 1 if
 * the GPU took it. */
static int
ofgl_hud_gpu_blit(int texnum, int cx0, int cy0, int cx1, int cy1, int k, int m, int mag)
{
#ifdef OF_PC
	(void)texnum; (void)cx0; (void)cy0; (void)cx1; (void)cy1; (void)k; (void)m; (void)mag;
	return 0;
#else
	const ofq2_texture_t *g;
	ofq2_tri_state_t st;
	uint32_t a[17], b[17];
	uint16_t *fb16 = ofgl_fb16();
	int32_t s0, s1, t0, t1;
	int i;

	if (!ofgl_hud_gpu_cv || !ofgl_hud_gpu_cv->value || !ofgl_gpu_ok || !fb16 ||
		!OFQ2_Supports(OFQ2_CAP_VERT_TRI_RGB))
	{
		return 0;
	}
	g = ofgl_hud_texture(texnum);
	if (!g)
	{
		return 0;
	}

	memset(&st, 0, sizeof(st));
	st.fb_base = (uint32_t)(uintptr_t)fb16;
	st.fb_major_step = ofgl_fb_stride;
	st.fb_minor_step = 2;
	st.tex_addr = g->addr;
	st.tex_width = g->width;
	st.tex_w_mask = (uint16_t)(g->width - 1);
	st.tex_h_mask = (uint16_t)(g->height - 1);
	st.flags = OFQ2_EMIT_TRUECOLOR | OFQ2_EMIT_SKIP_ZERO;	/* affine, opaque */
	st.z_mode = OFQ2_PARAM_Z_NONE;
	st.z_base = ofgl_z_base;
	st.z_major_step = ofgl_z_major;
	st.z_minor_step = OFGL_Z_BYTES;
	st.clip_x0 = 0;
	st.clip_x1 = (int16_t)ofgl_fb_width;
	st.clip_y0 = 0;
	st.clip_y1 = (int16_t)ofgl_fb_height;
	st.subpix_y = 1;
	OFQ2_TexBindDomain(g);
	OFQ2_SetFragment2D();	/* also restores legacy shading */
	ofgl_shader_key[0] = 0;
	OFQ2_SetTriState(&st);

	/* Q16.16 texel coordinates, a quarter of a pixel past each texel's start. */
	s0 = (int32_t)(k << 16) + 0x4000 / mag;
	s1 = s0 + (int32_t)((cx1 - cx0) << 16) / mag;
	t0 = (int32_t)(m << 16) + 0x4000 / mag;
	t1 = t0 + (int32_t)((cy1 - cy0) << 16) / mag;

	/* (cx0,cy0) (cx1,cy0) (cx1,cy1), then (cx0,cy0) (cx1,cy1) (cx0,cy1).
	 * With sub-pixel vertices both x and y are Q12.4. The edge walker then
	 * covers exactly pixels [cx0,cx1) x [cy0,cy1). */
	a[0] = ((uint32_t)(uint16_t)(cy0 * 16) << 16) | (uint16_t)(cx0 * 16);
	a[1] = ((uint32_t)(uint16_t)(cy0 * 16) << 16) | (uint16_t)(cx1 * 16);
	a[2] = ((uint32_t)(uint16_t)(cy1 * 16) << 16) | (uint16_t)(cx1 * 16);
	a[3] = (uint32_t)s0; a[4] = (uint32_t)s1; a[5] = (uint32_t)s1;
	a[6] = (uint32_t)t0; a[7] = (uint32_t)t0; a[8] = (uint32_t)t1;
	b[0] = a[0];
	b[1] = a[2];
	b[2] = ((uint32_t)(uint16_t)(cy1 * 16) << 16) | (uint16_t)(cx0 * 16);
	b[3] = (uint32_t)s0; b[4] = (uint32_t)s1; b[5] = (uint32_t)s0;
	b[6] = (uint32_t)t0; b[7] = (uint32_t)t1; b[8] = (uint32_t)t1;
	for (i = 9; i < 12; i++)
	{
		a[i] = b[i] = 65536u;	/* constant 1/z: unused by affine sampling */
	}
	a[12] = b[12] = 0xFFFFFFFFu;	/* white vertex colour: no modulation */
	a[13] = b[13] = 0xFFFFu;
	for (i = 14; i < 17; i++)
	{
		a[i] = b[i] = 0;
	}
	if (!OFQ2_DrawVertTriRGBPacked(a) || !OFQ2_DrawVertTriRGBPacked(b))
	{
		/* Nothing was queued only if the first failed; a half-drawn
		 * rectangle is redrawn identically by the CPU below. */
		return 0;
	}
	ofgl_gpu_pending = 1;
	return 1;
#endif
}

static void ofgl_ensure_flat_tex(void);

/* A filled rectangle, solid or translucent (alpha 0 to 256). The framebuffer is
 * uncached: a pixel that the CPU blends costs it a slow read and a write, 0.3 s
 * for the dimmed picture behind a menu at 640x480. Returns 1 if the GPU took it. */
static int
ofgl_fill_gpu(int cx0, int cy0, int cx1, int cy1, uint16_t color, int alpha)
{
#ifdef OF_PC
	(void)cx0; (void)cy0; (void)cx1; (void)cy1; (void)color; (void)alpha;
	return 0;
#else
	ofq2_tri_state_t st;
	uint32_t a[17], b[17];
	uint16_t *fb16 = ofgl_fb16();
	int i, drawn;

	if (!ofgl_hud_gpu_cv || !ofgl_hud_gpu_cv->value || !ofgl_gpu_ok || !fb16 ||
		!ofgl_fragment_blend || !OFQ2_Supports(OFQ2_CAP_VERT_TRI_RGB))
	{
		return 0;
	}
	if (alpha <= 0)
	{
		return 1;
	}
	if (!ofgl_flat_ready && ofgl_gpu_pending)
	{
		OFQ2_Finish();		/* its upload needs an idle GPU */
		ofgl_gpu_pending = 0;
	}
	ofgl_ensure_flat_tex();

	memset(&st, 0, sizeof(st));
	st.fb_base = (uint32_t)(uintptr_t)fb16;
	st.fb_major_step = ofgl_fb_stride;
	st.fb_minor_step = 2;
	st.tex_addr = ofgl_flat_tex.addr;
	st.tex_width = ofgl_flat_tex.width;
	st.tex_w_mask = (uint16_t)(ofgl_flat_tex.width - 1);
	st.tex_h_mask = (uint16_t)(ofgl_flat_tex.height - 1);
	st.flags = OFQ2_EMIT_TRUECOLOR;		/* white, times the vertex colour */
	if (alpha < 256)
	{
		st.flags |= OFQ2_EMIT_BLEND;
		st.const_alpha = 128;		/* the alpha is in the fragment state */
	}
	st.z_mode = OFQ2_PARAM_Z_NONE;
	st.z_base = ofgl_z_base;
	st.z_major_step = ofgl_z_major;
	st.z_minor_step = OFGL_Z_BYTES;
	st.clip_x1 = (int16_t)ofgl_fb_width;
	st.clip_y1 = (int16_t)ofgl_fb_height;
	st.subpix_y = 1;
	OFQ2_TexBindDomain(&ofgl_flat_tex);
	OFQ2_SetFragment2D();
	ofgl_shader_key[0] = 0;
	if (alpha < 256)
	{
		OFQ2_SetFragment2DAlpha(alpha);
	}
	OFQ2_SetTriState(&st);

	/* The two triangles of ofgl_hud_gpu_blit. */
	memset(a, 0, sizeof(a));
	a[0] = ((uint32_t)(uint16_t)(cy0 * 16) << 16) | (uint16_t)(cx0 * 16);
	a[1] = ((uint32_t)(uint16_t)(cy0 * 16) << 16) | (uint16_t)(cx1 * 16);
	a[2] = ((uint32_t)(uint16_t)(cy1 * 16) << 16) | (uint16_t)(cx1 * 16);
	for (i = 9; i < 12; i++)
	{
		a[i] = 65536u;
	}
	a[12] = ((uint32_t)color << 16) | color;
	a[13] = color;
	memcpy(b, a, sizeof(b));
	b[1] = a[2];
	b[2] = ((uint32_t)(uint16_t)(cy1 * 16) << 16) | (uint16_t)(cx0 * 16);
	drawn = OFQ2_DrawVertTriRGBPacked(a);
	if (drawn)
	{
		/* Never back to the CPU from here: it would blend twice. */
		(void)OFQ2_DrawVertTriRGBPacked(b);
		ofgl_gpu_pending = 1;
	}
	if (alpha < 256)
	{
		OFQ2_SetFragment2DAlpha(255);
	}
	return drawn;
#endif
}

/* Blit one axis-aligned quad. ul = corner v0 (min x,y), dr = corner v2. */
static void
ofgl_blit_rect(float ulx, float uly, float drx, float dry,
	float uls, float ult, float drs, float drt)
{
	uint8_t *fb;
	int x0, y0;
	uint16_t *fb16;
	int spx;

	fb16 = ofgl_fb16();
	spx = ofgl_fb_stride_px();
	x0 = ofgl_iround(ulx); y0 = ofgl_iround(uly);
	int x1 = ofgl_iround(drx), y1 = ofgl_iround(dry);
	int textured;
	int alpha = (int)(ofgl_cur_color[3] * 256.0f);	/* 0..256 */
	const ofgl_tex_t *tex = (ofgl_cur_tex > 0 && ofgl_cur_tex < OFGL_MAX_TEX)
		? &ofgl_tex[ofgl_cur_tex] : NULL;
	int cx0, cy0, cx1, cy1, py;
	float sstep, tstep, s_at_cx0, t_at_cy0;

	(void)fb;
	if (!fb16 || x1 <= x0 || y1 <= y0)
	{
		return;
	}
	if (alpha > 256) alpha = 256; else if (alpha < 0) alpha = 0;

	textured = ofgl_tex2d_enabled && ofgl_va_texcoord.enabled &&
		tex && tex->texels && tex->w && tex->h;

	/* per-pixel texcoord deltas computed on the UNCLIPPED rect */
	sstep = (drs - uls) / (float)(x1 - x0);
	tstep = (drt - ult) / (float)(y1 - y0);

	/* clip to the framebuffer */
	cx0 = x0 < 0 ? 0 : x0;
	cy0 = y0 < 0 ? 0 : y0;
	cx1 = x1 > ofgl_fb_width ? ofgl_fb_width : x1;
	cy1 = y1 > ofgl_fb_height ? ofgl_fb_height : y1;
	if (cx1 <= cx0 || cy1 <= cy0)
	{
		return;
	}

	/* Both solid/alpha fills and textured HUD blits write colour here. */
	ofgl_fb_clear.fb = NULL;

	if (textured && alpha >= 256 && ofgl_hud_gpu_cv && ofgl_hud_gpu_cv->value)
	{
		/* Take the GPU only when the CPU below would copy texel (k+i, m+j)
		 * to pixel (cx0+i, cy0+j): replay its exact float index choices. */
		float s_first = uls + (cx0 - x0 + 0.5f) * sstep;
		float t_first = ult + (cy0 - y0 + 0.5f) * tstep;
		float first_texel = s_first * tex->w;
		int k = -1, m = (int)(t_first * tex->h), ok = 1;
		/* At 640x480 the 2D pictures are drawn at twice their size. */
		int mag = sstep * tex->w < 0.75f ? 2 : 1;

		if (mag == 2 && (((cx0 - x0) | (cy0 - y0)) & 1))
			ok = 0;		/* starts in the middle of a texel */

		if (tex->w <= 32768 && !(tex->w & (tex->w - 1)) &&
			sstep * tex->w == 1.0f && first_texel >= 0.5f &&
			first_texel <= (float)tex->w - 0.5f &&
			first_texel == (float)(int)first_texel + 0.5f &&
			cx1 - cx0 <= tex->w - (int)first_texel)
		{
			k = (int)first_texel;	/* the CPU's unit-step copy */
		}
		else
		{
			float scur = s_first;

			k = (int)(scur * tex->w);
			for (int px = 0; px < cx1 - cx0 && ok; px++)
			{
				ok = (int)(scur * tex->w) == k + px / mag;
				scur += sstep;
			}
		}
		ok = ok && k >= 0 && k + (cx1 - cx0 + mag - 1) / mag <= tex->w &&
			m >= 0 && m + (cy1 - cy0 + mag - 1) / mag <= tex->h;
		for (int py2 = 0; py2 < cy1 - cy0 && ok; py2++)
		{
			ok = (int)((t_first + py2 * tstep) * tex->h) == m + py2 / mag;
		}
		if (ok && ofgl_hud_gpu_blit(ofgl_cur_tex, cx0, cy0, cx1, cy1, k, m, mag))
		{
			return;
		}
	}

	if (!textured && ofgl_fill_gpu(cx0, cy0, cx1, cy1, ofgl_rgba_to_565(
			((uint32_t)(ofgl_cur_color[0] * 255.0f) & 0xff) |
			(((uint32_t)(ofgl_cur_color[1] * 255.0f) & 0xff) << 8) |
			(((uint32_t)(ofgl_cur_color[2] * 255.0f) & 0xff) << 16)), alpha))
	{
		return;
	}

	/* The CPU writes the framebuffer below: drain the GPU first so it
	 * can't race or be half-overwritten. */
	if (ofgl_gpu_pending)
	{
		OFQ2_Finish();
		ofgl_gpu_pending = 0;
	}

	if (!textured)
	{
		/* solid fill. Real alpha blend now (truecolor) -- this restores the
		 * RDraw_FadeScreen menu dim that the 8-bit path used to drop. */
		uint16_t color = ofgl_rgba_to_565(
			((uint32_t)(ofgl_cur_color[0] * 255.0f) & 0xff) |
			(((uint32_t)(ofgl_cur_color[1] * 255.0f) & 0xff) << 8) |
			(((uint32_t)(ofgl_cur_color[2] * 255.0f) & 0xff) << 16));
		int px;

		for (py = cy0; py < cy1; py++)
		{
			uint16_t *dstrow = fb16 + (size_t)py * spx;

			if (alpha >= 256)
			{
				for (px = cx0; px < cx1; px++) dstrow[px] = color;
			}
			else
			{
				for (px = cx0; px < cx1; px++)
					dstrow[px] = ofgl_blend565(color, dstrow[px], alpha);
			}
		}
		return;
	}

	s_at_cx0 = uls + (cx0 - x0 + 0.5f) * sstep;
	t_at_cy0 = ult + (cy0 - y0 + 0.5f) * tstep;

	/* For an opaque unit-texel walk, every horizontal sample is exact.
	 * A power-of-two width makes the normalized step a binary power;
	 * half-texel start plus in-range indices below 32768 needs at most
	 * 17 significant bits, so every original float add/multiply is exact.
	 * Vertical sampling is unchanged and may still be scaled or clipped. */
	float first_texel = s_at_cx0 * tex->w;
	if (alpha >= 256 && tex->w <= 32768 && !(tex->w & (tex->w - 1)) &&
		sstep * tex->w == 1.0f && first_texel >= 0.5f &&
		first_texel <= (float)tex->w - 0.5f)
	{
		int first = (int)first_texel;
		if (first_texel == (float)first + 0.5f && cx1 - cx0 <= tex->w - first)
		{
			for (py = cy0; py < cy1; py++)
			{
				float tcur = t_at_cy0 + (py - cy0) * tstep;
				int ty = (int)(tcur * tex->h);
				if (ty < 0) ty = 0; else if (ty >= tex->h) ty = tex->h - 1;
				const uint16_t *src = tex->texels + (size_t)ty * tex->w + first;
				uint16_t *dst = fb16 + (size_t)py * spx + cx0;
				for (int px = 0; px < cx1 - cx0; px++)
				{
					uint16_t texel = src[px];
					if (texel != OFGL_TEX_TRANSPARENT) dst[px] = texel;
				}
			}
			return;
		}
	}

	for (py = cy0; py < cy1; py++)
	{
		float tcur = t_at_cy0 + (py - cy0) * tstep;
		int ty = (int)(tcur * tex->h);
		const uint16_t *texrow;
		uint16_t *dstrow = fb16 + (size_t)py * spx;
		float scur = s_at_cx0;
		int px;

		if (ty < 0) ty = 0; else if (ty >= tex->h) ty = tex->h - 1;
		texrow = tex->texels + (size_t)ty * tex->w;

		for (px = cx0; px < cx1; px++)
		{
			int tx = (int)(scur * tex->w);
			uint16_t texel;

			if (tx < 0) tx = 0; else if (tx >= tex->w) tx = tex->w - 1;
			texel = texrow[tx];
			if (texel != OFGL_TEX_TRANSPARENT)
			{
				dstrow[px] = (alpha >= 256) ? texel
					: ofgl_blend565(texel, dstrow[px], alpha);
			}
			scur += sstep;
		}
	}
}

/* ======================================================================== *
 *  3D world on the OFQ2 triangle GPU (Stage 4, milestone (a): flat geometry)
 *
 *  gl1 hands us world-space vertices (glVertexPointer size 3) plus a GL matrix
 *  stack. OFQ2_DrawXformTri takes RAW world verts + a sticky object-state
 *  (camera matrix + projection consts) and does transform + perspective +
 *  z-raster on the GPU. We track the GL matrices, convert modelview+projection
 *  into ofq2_object_state_t, and stream triangles. Everything gates on
 *  OFQ2_CAP_XFORM_TRI: absent -> 3D stays skipped, the 2D HUD is unaffected.
 *  (State globals are declared near the top of this file.)
 * ======================================================================== */

/* Finite test by IEEE-754 bit pattern.
 *
 * The build is -ffast-math, so isfinite()/isnan() fold to constants and plain
 * `<`/`>` clamps let a NaN pass straight through (both comparisons are false).
 * A NaN vertex is not hypothetical in this port -- one reaching the soft
 * renderer's edge scan was the old always-crash-on-new-game -- so test the
 * exponent field directly and drop the triangle rather than hand the GPU a
 * garbage screen coordinate. */
static inline uint32_t
ofgl_float_bits(float v)
{
	uint32_t b;
#if defined(__riscv) && defined(__riscv_flen) && __riscv_flen >= 32
	/* A plain copy may go through the stack, and a load just after the store
	 * to the same word waits about 14 cycles. */
	__asm__("fmv.x.w %0, %1" : "=r"(b) : "f"(v));
#else
	memcpy(&b, &v, sizeof(b));
#endif
	return b;
}

static inline int
ofgl_finite(float v)
{
	return (ofgl_float_bits(v) & 0x7F800000u) != 0x7F800000u;
}

static GLfloat *
ofgl_top_matrix(void)
{
	return (ofgl_mat_mode == GL_PROJECTION) ? ofgl_proj : OFGL_MV;
}

static void
ofgl_mat4_identity(ofgl_mat4 m)
{
	int i;

	for (i = 0; i < 16; i++)
	{
		m[i] = 0.0f;
	}
	m[0] = m[5] = m[10] = m[15] = 1.0f;
}

/* out = a * b, column-major (OpenGL convention) */
static void
ofgl_mat4_mul(ofgl_mat4 out, const ofgl_mat4 a, const ofgl_mat4 b)
{
	ofgl_mat4 r;
	int c, row, k;

	for (c = 0; c < 4; c++)
	{
		for (row = 0; row < 4; row++)
		{
			float s = 0.0f;

			for (k = 0; k < 4; k++)
			{
				s += a[k * 4 + row] * b[c * 4 + k];
			}
			r[c * 4 + row] = s;
		}
	}
	memcpy(out, r, sizeof(r));
}

/* top = top * m */
static void
ofgl_mat_postmul(const ofgl_mat4 m)
{
	GLfloat *top = ofgl_top_matrix();

	ofgl_mat4_mul(top, top, m);
	ofgl_obj_dirty = 1;
}

/* ---- matrix-stack gl* (replace the no-op defaults) ---- */

static void
ofgl_MatrixMode(GLenum mode)
{
	ofgl_mat_mode = mode;
}

static void
ofgl_LoadIdentity(void)
{
	ofgl_mat4_identity(ofgl_top_matrix());
	ofgl_obj_dirty = 1;
}

static void
ofgl_LoadMatrixf(const GLfloat *m)
{
	if (m)
	{
		memcpy(ofgl_top_matrix(), m, 16 * sizeof(GLfloat));
		ofgl_obj_dirty = 1;
	}
}

static void
ofgl_MultMatrixf(const GLfloat *m)
{
	if (m)
	{
		ofgl_mat_postmul((const float *)m);
	}
}

static void
ofgl_PushMatrix(void)
{
	if (ofgl_mat_mode == GL_PROJECTION)
	{
		if (ofgl_proj_sp + 1 < (int)(sizeof(ofgl_proj_stack) / sizeof(ofgl_mat4)))
		{
			memcpy(ofgl_proj_stack[ofgl_proj_sp + 1],
				ofgl_proj_stack[ofgl_proj_sp], sizeof(ofgl_mat4));
			ofgl_proj_sp++;
		}
		else
		{
			ofgl_proj_over++;	/* count it so the matching pop is absorbed */
		}
		return;
	}
	if (ofgl_mv_sp + 1 < (int)(sizeof(ofgl_mv_stack) / sizeof(ofgl_mat4)))
	{
		memcpy(ofgl_mv_stack[ofgl_mv_sp + 1], ofgl_mv_stack[ofgl_mv_sp],
			sizeof(ofgl_mat4));
		ofgl_mv_sp++;
	}
	else
	{
		ofgl_mv_over++;
	}
}

static void
ofgl_PopMatrix(void)
{
	if (ofgl_mat_mode == GL_PROJECTION)
	{
		if (ofgl_proj_over)
		{
			ofgl_proj_over--;
		}
		else if (ofgl_proj_sp > 0)
		{
			ofgl_proj_sp--;
			ofgl_obj_dirty = 1;
		}
		return;
	}
	if (ofgl_mv_over)
	{
		ofgl_mv_over--;
	}
	else if (ofgl_mv_sp > 0)
	{
		ofgl_mv_sp--;
		ofgl_obj_dirty = 1;
	}
}

/* R_SetGL2D installs an ortho projection; without this it stayed the identity
 * matrix left by the preceding glLoadIdentity. */
static int
ofgl_ortho_matrix(ofgl_mat4 m, GLdouble l, GLdouble r, GLdouble b, GLdouble t,
	GLdouble n, GLdouble f)
{

	ofgl_mat4_identity(m);
	if (r == l || t == b || f == n)
	{
		return 0;
	}
	m[0]  = (float)(2.0 / (r - l));
	m[5]  = (float)(2.0 / (t - b));
	m[10] = (float)(-2.0 / (f - n));
	m[12] = (float)(-(r + l) / (r - l));
	m[13] = (float)(-(t + b) / (t - b));
	m[14] = (float)(-(f + n) / (f - n));
	return 1;
}

static void
ofgl_frustum_matrix(ofgl_mat4 m, GLdouble l, GLdouble r, GLdouble b, GLdouble t,
	GLdouble n, GLdouble f)
{

	ofgl_mat4_identity(m);
	m[0]  = (float)(2.0 * n / (r - l));
	m[5]  = (float)(2.0 * n / (t - b));
	m[8]  = (float)((r + l) / (r - l));
	m[9]  = (float)((t + b) / (t - b));
	m[10] = (float)(-(f + n) / (f - n));
	m[11] = -1.0f;
	m[14] = (float)(-2.0 * f * n / (f - n));
	m[15] = 0.0f;
}

static void
ofgl_Ortho(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f)
{
	ofgl_mat4 m;
	if (ofgl_ortho_matrix(m, l, r, b, t, n, f)) ofgl_mat_postmul(m);
}

static void
ofgl_Frustum(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f)
{
	ofgl_mat4 m;
	ofgl_frustum_matrix(m, l, r, b, t, n, f);
	ofgl_mat_postmul(m);
}

typedef struct {
	GLfloat args[6];
	ofgl_mat4 matrix;
	int valid;
} ofgl_projection_cache_t;

/* GLES1 SPELLS THESE DIFFERENTLY. gl1's local.h redefines glFrustum ->
 * glFrustumf, glOrtho -> glOrthof and glDepthRange -> glDepthRangef under
 * YQ2_GL1_GLES, and GLAD asks the loader for those exact names -- so matching
 * only the desktop spelling handed back the no-op stub and the PROJECTION
 * MATRIX WAS NEVER BUILT. It stayed the identity left by glLoadIdentity, which
 * happens to give a roughly-plausible horizontal scale (160 vs 162) and a
 * badly wrong vertical one (120 vs 162), i.e. a ~106-degree vertical FOV
 * instead of 73. Both spellings are accepted now. */
static void
ofgl_Frustumf(GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f)
{
	/* The world and weapon repeatedly alternate between two projections.
	 * Keep the original double-precision construction on a cache miss. */
	static ofgl_projection_cache_t cache[2];
	static unsigned next;
	GLfloat args[6] = {l, r, b, t, n, f};
	for (unsigned i = 0; i < 2; i++)
		if (cache[i].valid && !memcmp(args, cache[i].args, sizeof(args)))
		{
			ofgl_mat_postmul(cache[i].matrix);
			return;
		}
	ofgl_projection_cache_t *entry = &cache[next];
	next ^= 1;
	ofgl_frustum_matrix(entry->matrix, l, r, b, t, n, f);
	memcpy(entry->args, args, sizeof(args));
	entry->valid = 1;
	ofgl_mat_postmul(entry->matrix);
}

static void
ofgl_Orthof(GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f)
{
	static ofgl_projection_cache_t cache;
	GLfloat args[6] = {l, r, b, t, n, f};
	if (!cache.valid || memcmp(args, cache.args, sizeof(args)))
	{
		if (!ofgl_ortho_matrix(cache.matrix, l, r, b, t, n, f))
		{
			cache.valid = 0;
			return;
		}
		memcpy(cache.args, args, sizeof(args));
		cache.valid = 1;
	}
	ofgl_mat_postmul(cache.matrix);
}

/* glDepthRange is gl1's view-model hack: it squeezes the weapon into the
 * nearest 30% of the depth buffer so the gun can't poke through walls. Our
 * depth is 1/z (larger = nearer) rather than a window-z, so reserve the near
 * field by scaling the weapon's depth up -- uniform, so the gun keeps its own
 * internal ordering while always beating world geometry. */
static void
ofgl_DepthRangef(GLfloat n, GLfloat f)
{
	float span = f - n;

	if (span < 0.0f)
	{
		span = -span;
	}
	ofgl_depth_scale = (span < 0.9f) ? 16.0f : 1.0f;
}

static void
ofgl_Rotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z)
{
	/* Upright entities usually have zero pitch and roll. Multiplying by
	 * their identity rotations only repeats the matrix and clip-plane work. */
	if (angle == 0.0f)
	{
		return;
	}
	float rad = angle * (3.14159265358979f / 180.0f);
	float c = cosf(rad), s = sinf(rad);
	float len = sqrtf(x * x + y * y + z * z);
	ofgl_mat4 m;

	if (len < 1e-8f)
	{
		return;
	}
	x /= len; y /= len; z /= len;
	ofgl_mat4_identity(m);
	m[0] = x * x * (1 - c) + c;     m[1] = y * x * (1 - c) + z * s; m[2]  = x * z * (1 - c) - y * s;
	m[4] = x * y * (1 - c) - z * s; m[5] = y * y * (1 - c) + c;     m[6]  = y * z * (1 - c) + x * s;
	m[8] = x * z * (1 - c) + y * s; m[9] = y * z * (1 - c) - x * s; m[10] = z * z * (1 - c) + c;
	ofgl_mat_postmul(m);
}

static void
ofgl_Translatef(GLfloat x, GLfloat y, GLfloat z)
{
	ofgl_mat4 m;

	ofgl_mat4_identity(m);
	m[12] = x; m[13] = y; m[14] = z;
	ofgl_mat_postmul(m);
}

static void
ofgl_Scalef(GLfloat x, GLfloat y, GLfloat z)
{
	ofgl_mat4 m;

	ofgl_mat4_identity(m);
	m[0] = x; m[5] = y; m[10] = z;
	ofgl_mat_postmul(m);
}

static void
ofgl_Viewport(GLint x, GLint y, GLsizei w, GLsizei h)
{
	ofgl_vp_x = x; ofgl_vp_w = w; ofgl_vp_h = h;
	/* GL measures the viewport from the BOTTOM of the window; our framebuffer
	 * addresses rows from the top, and both the projection centre and the GPU
	 * clip rect are in framebuffer rows. Quake2 centres the 3D view vertically,
	 * which makes the two agree by accident -- flip explicitly so an
	 * off-centre view (letterboxed cinematic, split-screen stereo) doesn't
	 * silently render at the wrong height with a mismatched clip rect. */
	ofgl_vp_y = ofgl_fb_height - (y + h);
	if (ofgl_vp_y < 0)
	{
		ofgl_vp_y = 0;
	}
	ofgl_obj_dirty = 1;
}

/* NOTE (0x50/0x52 transform front-end): os30 does implement the GPU transform
 * path, but its projection registers are INTEGER PIXELS -- screen.x =
 * (xcenter<<4) + ((xscale * ratio_x) >>> 12) in gpu_core.v -- while the port's
 * earlier object-state builder handed them Q16.16, which saturates every vertex
 * to the guard band. It also derives zi (and hence the plane precision) itself
 * from the raw camera z, so it cannot use the per-triangle attribute scale the
 * screen-space path below relies on; Quake2's absolute surface texel coords
 * make that scale the difference between sharp and swimming textures. The CPU
 * projection + 0x4E path is the one SM64 validated on this bitstream, so it is
 * the only path here. */

/* 8x8 white RGB565 texture for untextured 3D tris (the GPU always samples a
 * texture; white passes through the per-vertex-color modulation unchanged). */
static void
ofgl_ensure_flat_tex(void)
{
	static uint16_t white[8 * 8];
	int i;

	if (ofgl_flat_ready)
	{
		return;
	}
	for (i = 0; i < 8 * 8; i++)
	{
		white[i] = 0xFFFF;
	}
	OFQ2_TexCreate(&ofgl_flat_tex, white, 8, 8, sizeof(white));
	ofgl_flat_ready = 1;
}

/* A vertex already in OFQ2 camera space: +X right, +Y DOWN, +Z forward (the
 * GL-camera basis flip diag(1,-1,-1) is folded into the transform below), with
 * raw texel coords and the resolved per-vertex modulation colour. */
typedef struct
{
	float x, y, z;
	float s, t;
	float iw, sx, sy;	/* projected once per surviving shared vertex */
	int32_t depth;
	int16_t px, py;
	uint16_t rgb;
	uint8_t a;
	uint8_t clipcode;	/* bit i set = outside ofgl_cplane[i] */
	uint8_t viewcode;	/* conservative viewport rejection, before clipping */
	uint8_t attrs_valid;
	uint8_t projected_valid;	/* 1 = ready, 2 = nonfinite projection */
} ofgl_cvert_t;

/* Camera-space clip planes: keep d(v) = a*x + b*y + c*z + e >= 0.
 *
 * Plane 0 is the near plane. Planes 1-4 are a GUARD BAND around the viewport,
 * expressed in camera space by multiplying the screen test through by z (valid
 * because everything reaching them is already in front of near):
 *   screen_x = xc + xs*(x/z) >= GX0   <=>   xs*x + (xc - GX0)*z >= 0
 *
 * The guard band is what stops a clipped vertex from projecting to infinity.
 * Near-plane clipping puts new vertices exactly ON the near plane, and their
 * x/y can be enormous -- a wall edge running off to the side. Projecting those
 * gives screen coordinates in the tens of thousands, and merely CLAMPING them
 * into int16 range moves the vertex sideways, which re-routes the triangle's
 * edges and smears it across the display. Clipping (rather than clamping) keeps
 * the shape exact and bounds the coordinates by construction. */
typedef struct { float a, b, c, e; } ofgl_plane_t;

#define OFGL_NPLANE 5
#define OFGL_GUARD_X 512.0f
/* The OS30 edge divider stores |dy| in 13 bits, including four fractional
 * bits for subpixel Y. A 512-pixel vertical guard allowed edges taller than
 * 511 15/16 pixels: their divisor wrapped and the edges crossed the screen.
 * At 240 lines, this guard bounds every edge to 496 pixels (7936 subpixels). */
#define OFGL_GUARD_Y ofgl_guard_y
#define OFGL_GUARD_Y_240 128.0f
/* At 480 lines it bounds every edge to 510 pixels (8160 subpixels). */
#define OFGL_GUARD_Y_480 15.0f
/* At 300 lines: also 510 pixels. */
#define OFGL_GUARD_Y_300 105.0f
static float ofgl_guard_y = OFGL_GUARD_Y_240;
/* How far beyond the view a polygon or a model may reach that the GPU places
 * (ofgl_box_bounds). Cores with the wide vertex command keep all 16 bits of the
 * divisor above, take positions up to 2,047 pixels and lose no time on lines
 * outside the clip rectangle. What remains is the precision of the reciprocal
 * of a triangle's area: the depth of a polygon stays within one step of the
 * depth buffer up to 262,144 square pixels per unit of its nearest distance.
 * A band of 515 + 22.8 z pixels, at most 1,700, keeps that from z = 16 on for
 * a view of 320x240. ofgl_set_guards has the numbers for the other sizes. */
#define OFGL_BAND_SLOPE 22.8f
static float ofgl_band_near = 515.0f, ofgl_band_far = 1700.0f;
static float ofgl_reach_near = 515.0f;	/* the first as ofgl_reach takes it: the second while parts of a model are drawn */
#define OFGL_CLIP_MAX 10	/* 3 verts + one new vertex per plane, plus slack */

/* The guard bands for a view of w x h pixels. The wide one is b pixels at the
 * distance z, with (w + 2b) * (h + 2b) = 262144 * z at z = 16 less four pixels
 * for the rounding, and ends seven pixels before the last position. */
static void
ofgl_set_guards(int w, int h)
{
	const float sum = (float)(w + h), area = (float)w * (float)h;

	ofgl_guard_y = h > 300 ? OFGL_GUARD_Y_480 : h > 240 ? OFGL_GUARD_Y_300 : OFGL_GUARD_Y_240;
	ofgl_band_near = floorf((sqrtf(sum * sum + 4.0f * (16.0f * 262144.0f - area)) - sum) * 0.25f -
		16.0f * OFGL_BAND_SLOPE) - 4.0f;
	ofgl_band_far = fminf(1700.0f, 2040.0f - (float)(w > h ? w : h));
	ofgl_reach_near = ofgl_band_near;
}

static ofgl_plane_t ofgl_cplane[OFGL_NPLANE];
static float ofgl_view_left, ofgl_view_right, ofgl_view_top, ofgl_view_bottom;
static float ofgl_world_band;	/* the most that ofgl_band_near makes of the wide band, -1: there is none */

/* How far beyond the view a corner may be, in pixels times its distance z.
 *
 * An edge keeps its course on the screen only with its own two corners. A new
 * corner between them is rounded to 1/16 pixel, and pixels between the old and
 * the new course would belong to neither of the two polygons at the edge if only
 * one of them were cut. So what is cut off must depend on the edge, not on the
 * polygon: a corner goes only if it is out of reach by itself, that is where no
 * polygon with it passes ofgl_box_sides, and then the edge ends at the guard band.
 * Corners between the guard band and this limit stay. (That test counts from one
 * pixel beside the view, and both round: two pixels more.) */
static inline __attribute__((always_inline)) void
ofgl_reach(float z, float *x, float *y)
{
	const float band = fminf(ofgl_reach_near + OFGL_BAND_SLOPE * z, ofgl_world_band) + 2.0f;
	*x = fmaxf(band, OFGL_GUARD_X) * z;
	*y = fmaxf(band, OFGL_GUARD_Y) * z;
}

static void
ofgl_project_cvert(ofgl_cvert_t *v)
{
	v->iw = 1.0f / v->z;
	v->sx = ofgl_pc_xc + ofgl_pc_xs * v->x * v->iw;
	v->sy = ofgl_pc_yc + ofgl_pc_ys * v->y * v->iw;
	/* Shared fan/strip vertices only need these checks once. Use bit tests:
	 * -ffast-math makes the standard isfinite() unsuitable here. */
	v->projected_valid = 2;
	if (!ofgl_finite(v->sx) || !ofgl_finite(v->sy) || !ofgl_finite(v->iw))
	{
		return;
	}
	/* The finite guard above makes hardware min/max equivalent here,
	 * including signed zero, without per-coordinate clamp branches. */
	v->sx = fmaxf(-2047.0f, fminf(v->sx, 2047.0f));
	v->sy = fmaxf(-2047.0f, fminf(v->sy, 2047.0f));
	v->px = (int16_t)lrintf(v->sx * 16.0f);
	v->py = (int16_t)lrintf(v->sy * 16.0f);
	float depth = v->iw * (1073741824.0f * ofgl_depth_scale);
	/* Depth scale is always 1 or 16. Finite iw can overflow this
	 * positive product to infinity but cannot make it NaN. */
	depth = fmaxf(1.0f, fminf(depth, 2147483520.0f));
	v->depth = (int32_t)lrintf(depth);
	v->projected_valid = 1;
}

static cvar_t *ofgl_guard_cv;

static void
ofgl_build_clip_planes(void)
{
	ofgl_world_band = ofgl_guard_cv && ofgl_guard_cv->value && OFQ2_Supports(OFQ2_CAP_WIDE) ? ofgl_band_far : -1.0f;
	float gx0 = ofgl_vp_x - OFGL_GUARD_X;
	float gx1 = ofgl_vp_x + ofgl_vp_w + OFGL_GUARD_X;
	float gy0 = ofgl_vp_y - OFGL_GUARD_Y;
	float gy1 = ofgl_vp_y + ofgl_vp_h + OFGL_GUARD_Y;

	ofgl_view_left = ofgl_pc_xc - ofgl_vp_x;
	ofgl_view_right = ofgl_vp_x + ofgl_vp_w - ofgl_pc_xc;
	ofgl_view_top = ofgl_pc_yc - ofgl_vp_y;
	ofgl_view_bottom = ofgl_vp_y + ofgl_vp_h - ofgl_pc_yc;

	ofgl_cplane[0].a = 0.0f;          ofgl_cplane[0].b = 0.0f;
	ofgl_cplane[0].c = 1.0f;          ofgl_cplane[0].e = -ofgl_pc_near;
	ofgl_cplane[1].a = ofgl_pc_xs;    ofgl_cplane[1].b = 0.0f;
	ofgl_cplane[1].c = ofgl_pc_xc - gx0; ofgl_cplane[1].e = 0.0f;
	ofgl_cplane[2].a = -ofgl_pc_xs;   ofgl_cplane[2].b = 0.0f;
	ofgl_cplane[2].c = gx1 - ofgl_pc_xc; ofgl_cplane[2].e = 0.0f;
	ofgl_cplane[3].a = 0.0f;          ofgl_cplane[3].b = ofgl_pc_ys;
	ofgl_cplane[3].c = ofgl_pc_yc - gy0; ofgl_cplane[3].e = 0.0f;
	ofgl_cplane[4].a = 0.0f;          ofgl_cplane[4].b = -ofgl_pc_ys;
	ofgl_cplane[4].c = gy1 - ofgl_pc_yc; ofgl_cplane[4].e = 0.0f;
}

static inline float
ofgl_plane_dist(const ofgl_plane_t *p, const ofgl_cvert_t *v)
{
	return p->a * v->x + p->b * v->y + p->c * v->z + p->e;
}

/* gl1 submits the world through ONE indexed draw per texture batch, and its
 * fan/strip expansion reuses each vertex ~3x. Memoise the modelview transform
 * on a small direct-mapped cache keyed by array index: fan/strip locality makes
 * the hit rate near-total, so we pay ~1.1 transforms per triangle instead of 3.
 * Tagged per draw call, so a new batch (or a matrix change) costs nothing to
 * invalidate. */
#define OFGL_VMEMO_N 256
/* Resolved once per batch by ofgl_begin3d: the lightmap page unit 1 is bound
 * to, or NULL when this batch isn't a lightmapped world pass. */
static const uint16_t *ofgl_lm_cur;
static int ofgl_lm_active;
/* Batch state of the lightmap unit (decided in ofgl_begin3d). */
static ofgl_world_poly_t *ofgl_lmu_hint;	/* first surface of a world batch */
static int ofgl_bisect_on;		/* ofgl_bisect at the start of the batch */
static int ofgl_bisect_on;		/* ofgl_bisect at the start of the batch */
static int ofgl_lmu_draw;		/* draws now carry OFQ2_EMIT_COLORMAP + LIGHTMAP */
static int ofgl_lmu_batch, ofgl_lmu_shift, ofgl_lmu_block;
static uint32_t ofgl_lmu_face = ~0u;	/* offsets the GPU holds (~0u: unknown) */
static int ofgl_lmu_tri;		/* CPU triangles of a lit surface: */
static int32_t ofgl_lmu_cs, ofgl_lmu_ct;	/* its offsets before the rebase */
/* Material constant colour: TINT + RAW in place of identical vertex colours. */
static int ofgl_tint_active;
static uint16_t ofgl_tint_rgb;

/* Screen blend folded into the material (OFGL_SetPolyBlend). */
static int ofgl_polyblend_folded;
static uint16_t ofgl_polyblend_weight;
static cvar_t *ofgl_tint_cv;
/* A constant colour for the next draw's colour array (OFGL_SetConstantColor). */
static int ofgl_const_hint, ofgl_vcolor_hint;
static uint8_t ofgl_const_rgba[4];
static int ofgl_world_lit_shift(ofgl_world_poly_t *p, float tw, float th);
static int ofgl_dbg_big;	/* screen-covering-triangle reports emitted */
static uint32_t ofgl_gpu_slots_valid;
static int ofgl_gpu_slots[32];
static int ofgl_indexed_geometry;
static int ofgl_geometry_state_ready;
static int ofgl_geometry_tri(int i0, int i1, int i2,
	ofgl_cvert_t *a, ofgl_cvert_t *b, ofgl_cvert_t *c, float tw, float th);
static const ofq2_texture_t *ofgl_batch_tex;
static int ofgl_batch_alpha;
/* 1 = translucency through the 0x60 fragment state (standard os30; latched
 * at context init, ofgl_fragment 0 keeps the plain dithered blend). */
static int ofgl_fragment_blend;
static cvar_t *ofgl_fragment_cv;
static float ofgl_inv_tw, ofgl_inv_th;

/* ---- `ofgl_draw` bisect switch --------------------------------------------
 *
 * Set from the Quake2 console to isolate which class of 3D submission is
 * producing an artifact, without a rebuild. Bitmask, default 15 = everything:
 *
 *   1  indexed draws  (glDrawElements: the world and alias models)
 *   2  array draws    (glDrawArrays: sky, particles, beams, null model,
 *                      the R_PolyBlend screen wash)
 *   4  clipped tris   (off = DROP triangles that need near/guard clipping
 *                      instead of clipping them -- the pre-clipper behaviour)
 *   8  lightmaps      (off = fullbright world)
 *
 * e.g. `ofgl_draw 1` leaves only the world+models, `ofgl_draw 11` keeps
 * everything but the clipper. */
#define OFGL_DRAW_INDEXED  1
#define OFGL_DRAW_ARRAYS   2
#define OFGL_DRAW_CLIPPED  4
#define OFGL_DRAW_LIGHTMAP 8
static cvar_t *ofgl_draw_cv;
static int ofgl_draw_mask = 15;		/* effective mask for this frame */

static inline int
ofgl_draw_enabled(int bit)
{
	return ofgl_draw_mask & bit;
}

/* AUTO-BISECT. The Pocket has no keyboard, so there is no console to type
 * `ofgl_draw` into. Instead walk the interesting masks on a timer and announce
 * each one with Com_Printf -- Quake2 echoes recent console lines as notify
 * text at the top of the screen (con_notifytime, 3s), so the current mode is
 * readable in-game with nothing but the display. Disabled during normal play;
 * set ofgl_bisect 1 in config.cfg to enable this diagnostic sequence. */
static cvar_t *ofgl_bisect_cv;
static const struct
{
	int mask;
	const char *what;
} ofgl_bisect_seq[] = {
	{ 15, "1/5 ALL ON" },
	{ 11, "2/5 CLIPPER OFF" },
	{  1, "3/5 WORLD+MODELS ONLY" },
	{  2, "4/5 SKY+FX ONLY" },
	{  7, "5/5 LIGHTMAPS OFF" },
};
#define OFGL_BISECT_N   (int)(sizeof(ofgl_bisect_seq) / sizeof(ofgl_bisect_seq[0]))
#define OFGL_BISECT_MS  6000u		/* per phase */
#define OFGL_BISECT_REP 2000u		/* re-announce, so the label never fades */

static cvar_t *ofgl_texfilter_cv;	/* 1: the GPU's dithered texture filter */

static void
ofgl_bisect_tick(void)
{
	static unsigned phase_t0, last_say;
	static int phase = -1;
	unsigned now;

	if (!ofgl_bisect_cv || !ofgl_bisect_cv->value)
	{
		ofgl_draw_mask = ofgl_draw_cv ? (int)ofgl_draw_cv->value : 15;
		phase = -1;
		return;
	}

	now = of_time_ms();
	if (phase < 0 || (now - phase_t0) >= OFGL_BISECT_MS)
	{
		phase = (phase < 0) ? 0 : (phase + 1) % OFGL_BISECT_N;
		phase_t0 = now;
		last_say = now - OFGL_BISECT_REP;	/* announce immediately */
	}
	if ((now - last_say) >= OFGL_BISECT_REP)
	{
		last_say = now;
		Com_Printf("ofgl bisect: %s\n", ofgl_bisect_seq[phase].what);
	}
	ofgl_draw_mask = ofgl_bisect_seq[phase].mask;
}

static ofgl_cvert_t ofgl_vmemo[OFGL_VMEMO_N];
static int32_t ofgl_vmemo_idx[OFGL_VMEMO_N];	/* full index: glDrawArrays can
						 * exceed 16 bits, and a truncated
						 * key would alias two vertices */
static uint8_t ofgl_vmemo_tag[OFGL_VMEMO_N];
static uint32_t ofgl_alias_keytag;
static uint8_t ofgl_vmemo_cur;		/* 0 = "no batch yet", never reused */

static void
ofgl_vmemo_new_batch(void)
{
	if (++ofgl_vmemo_cur == 0)
	{
		memset(ofgl_vmemo_tag, 0, sizeof(ofgl_vmemo_tag));
		memset(ofgl_vmemo_idx, 0, sizeof(ofgl_vmemo_idx));
		ofgl_vmemo_cur = 1;
	}
	ofgl_alias_keytag = 0x80000000u | ((uint32_t)ofgl_vmemo_cur << 23);
}

static int ofgl_world_project_original(const float xyz[3], ofgl_cvert_t *v);

void
OFGL_SetWorldDraw(int enabled)
{
	ofgl_world_draw_valid = enabled != 0;
}

/* Read array element `i` and transform it into camera space. */
static inline __attribute__((always_inline)) const float *
ofgl_fetch_position(int i, ofgl_cvert_t *out)
{
	const float *mv = OFGL_MV;
	int vstride = ofgl_va_vertex.stride ? ofgl_va_vertex.stride
		: ofgl_va_vertex.size * (int)sizeof(float);
	const float *v = (const float *)(ofgl_va_vertex.ptr + (size_t)i * vstride);
	float wx = v[0], wy = v[1], wz = v[2];

	out->attrs_valid = 0;
	out->projected_valid = 0;

	out->x =   mv[0] * wx + mv[4] * wy + mv[8]  * wz + mv[12];
	out->y = -(mv[1] * wx + mv[5] * wy + mv[9]  * wz + mv[13]);
	out->z = -(mv[2] * wx + mv[6] * wy + mv[10] * wz + mv[14]);
	return v;
}

/* The bits of clipcode, for the limits gx and gy of ofgl_reach, and viewcode << 8 */
static inline __attribute__((always_inline)) uint32_t
ofgl_corner_code(float x, float y, float z, float nearest, float gx, float gy)
{
	const float px = ofgl_pc_xs * x, py = ofgl_pc_ys * y;
	const float l = px + ofgl_view_left * z, r = -px + ofgl_view_right * z,
		t = py + ofgl_view_top * z, b = -py + ofgl_view_bottom * z;
	return (uint32_t)(z < nearest) |
		(uint32_t)(l + gx < 0.0f) << 1 | (uint32_t)(r + gx < 0.0f) << 2 |
		(uint32_t)(t + gy < 0.0f) << 3 | (uint32_t)(b + gy < 0.0f) << 4 |
		/* A one-pixel margin keeps the rejection conservative. */
		(uint32_t)(l + z < 0.0f) << 8 | (uint32_t)(r + z < 0.0f) << 9 |
		(uint32_t)(t + z < 0.0f) << 10 | (uint32_t)(b + z < 0.0f) << 11;
}

static inline __attribute__((always_inline)) void
ofgl_classify_cvert(ofgl_cvert_t *out)
{
	float gx, gy;
	ofgl_reach(out->z, &gx, &gy);
	const uint32_t code = ofgl_corner_code(out->x, out->y, out->z, ofgl_pc_near, gx, gy);
	out->clipcode = (uint8_t)code;
	out->viewcode = (uint8_t)(code >> 8);
}

static inline __attribute__((always_inline)) void
ofgl_fetch_cvert(int i, ofgl_cvert_t *out)
{
	const float *v = ofgl_fetch_position(i, out);
	if (ofgl_batch_world) ofgl_world_project_original(v, out);
	ofgl_classify_cvert(out);
}

/* Attribute reads are deferred until a triangle survives coarse rejection.
 * The position cache is also the attribute cache for shared fan/strip verts. */
enum
{
	OFGL_ATTR_FIXED,
	OFGL_ATTR_RGB,
	OFGL_ATTR_RGBA,
	OFGL_ATTR_LIGHTMAP,
	OFGL_ATTR_CONSTANT_PENDING
};

static struct
{
	const uint8_t *uv_ptr, *color_ptr;
	int uv_stride, color_stride;
	unsigned mode;
	uint16_t rgb;
	uint8_t alpha;
} ofgl_attrs;

/* Array formats and material priority are invariant during a GL draw.
 * Resolve only their views here: reads still wait for a surviving triangle.
 * Do not snapshot the position view: raw world surfaces replace it inside
 * one begin3d/end3d batch. */
static void
ofgl_prepare_attrs(void)
{
	/* Untextured draws may leave a dangling client texcoord array enabled. */
	ofgl_attrs.uv_ptr = (ofgl_tex2d_enabled && ofgl_va_texcoord.enabled)
		? ofgl_va_texcoord.ptr : NULL;
	ofgl_attrs.uv_stride = ofgl_va_texcoord.stride ? ofgl_va_texcoord.stride
		: ofgl_va_texcoord.size * (int)sizeof(float);

	if (ofgl_lm_active && ofgl_lm_cur)
	{
		const ofgl_array_t *lmc = &ofgl_va_texcoord_tmu[1];
		ofgl_attrs.mode = OFGL_ATTR_LIGHTMAP;
		ofgl_attrs.color_ptr = lmc->ptr;
		ofgl_attrs.color_stride = lmc->stride ? lmc->stride
			: lmc->size * (int)sizeof(float);
	}
	else if (ofgl_tex2d_enabled && ofgl_texenv_mode(0) == GL_REPLACE)
	{
		ofgl_attrs.mode = OFGL_ATTR_FIXED;
		ofgl_attrs.rgb = 0xffff;
		ofgl_attrs.alpha = 255;
	}
	else if (ofgl_va_color.enabled && ofgl_va_color.ptr)
	{
		ofgl_attrs.mode = ofgl_va_color.size >= 4 ? OFGL_ATTR_RGBA : OFGL_ATTR_RGB;
		ofgl_attrs.color_ptr = ofgl_va_color.ptr;
		ofgl_attrs.color_stride = ofgl_va_color.stride ? ofgl_va_color.stride
			: ofgl_va_color.size;
	}
	else
	{
		/* Convert constant color at most once, but not for rejected batches. */
		ofgl_attrs.mode = OFGL_ATTR_CONSTANT_PENDING;
	}
}

static void
ofgl_fetch_attrs(int i, float tw, float th, ofgl_cvert_t *out)
{
	if (ofgl_attrs.uv_ptr)
	{
		const float *tc = (const float *)(ofgl_attrs.uv_ptr +
			(size_t)i * ofgl_attrs.uv_stride);
		out->s = tc[0] * tw;
		out->t = tc[1] * th;
	}
	else
	{
		out->s = out->t = 0.0f;
	}

	if (ofgl_attrs.mode == OFGL_ATTR_LIGHTMAP)
	{
		const float *lc = (const float *)(ofgl_attrs.color_ptr +
			(size_t)i * ofgl_attrs.color_stride);
		out->rgb = ofgl_lm_sample(ofgl_lm_cur, lc[0], lc[1]);
		out->a = 255;
	}
	else if (ofgl_attrs.mode == OFGL_ATTR_RGB || ofgl_attrs.mode == OFGL_ATTR_RGBA)
	{
		const uint8_t *c = ofgl_attrs.color_ptr +
			(size_t)i * ofgl_attrs.color_stride;
		out->rgb = (uint16_t)(((c[0] & 0xF8) << 8) | ((c[1] & 0xFC) << 3) |
			(c[2] >> 3));
		out->a = ofgl_attrs.mode == OFGL_ATTR_RGBA ? c[3] : 255;
	}
	else
	{
		if (ofgl_attrs.mode == OFGL_ATTR_CONSTANT_PENDING)
		{
			ofgl_attrs.rgb = ofgl_rgba_to_565(
				((uint32_t)(ofgl_cur_color[0] * 255.0f) & 0xff) |
				(((uint32_t)(ofgl_cur_color[1] * 255.0f) & 0xff) << 8) |
				(((uint32_t)(ofgl_cur_color[2] * 255.0f) & 0xff) << 16));
			ofgl_attrs.alpha = (uint8_t)(ofgl_cur_color[3] * 255.0f + 0.5f);
			ofgl_attrs.mode = OFGL_ATTR_FIXED;
		}
		out->rgb = ofgl_attrs.rgb;
		out->a = ofgl_attrs.alpha;
	}
	out->attrs_valid = 1;
}

/* Bounds apply only to the next submitted batch. Callers bracket an alias
 * draw and clear the hint even if no geometry was submitted. */
void
OFGL_SetDrawBounds(const float mins[3], const float maxs[3])
{
	ofgl_draw_bounds_valid = 0;
	ofgl_batch_inside = ofgl_batch_region = 0;
	if (!mins || !maxs) return;
	for (int i = 0; i < 3; i++)
	{
		if (!ofgl_finite(mins[i]) || !ofgl_finite(maxs[i]) || mins[i] > maxs[i]) return;
		ofgl_draw_center[i] = (mins[i] + maxs[i]) * 0.5f;
		ofgl_draw_extent[i] = (maxs[i] - mins[i]) * 0.5f;
		if (!ofgl_finite(ofgl_draw_center[i]) || !ofgl_finite(ofgl_draw_extent[i])) return;
		/* Cover center/extent conversion and transformed-plane rounding. */
		ofgl_draw_extent[i] += 0.125f + fabsf(ofgl_draw_center[i]) * 0.00001f;
	}
	ofgl_draw_bounds_valid = 1;
}

static ofgl_cvert_t *
ofgl_cvert(int i)
{
	int slot = i & (OFGL_VMEMO_N - 1);

	if (ofgl_vmemo_tag[slot] == ofgl_vmemo_cur && ofgl_vmemo_idx[slot] == i)
	{
		return &ofgl_vmemo[slot];
	}
	const float *v = ofgl_fetch_position(i, &ofgl_vmemo[slot]);
	if (ofgl_batch_world) ofgl_world_project_original(v, &ofgl_vmemo[slot]);
	if (ofgl_batch_inside)
		ofgl_vmemo[slot].clipcode = ofgl_vmemo[slot].viewcode = 0;
	else
		ofgl_classify_cvert(&ofgl_vmemo[slot]);
	ofgl_vmemo_idx[slot] = i;
	ofgl_vmemo_tag[slot] = ofgl_vmemo_cur;
	return &ofgl_vmemo[slot];
}

/* Alias position identity is independent of its UV seam identity. Reuse
 * the existing position/projection memo; this small tag identifies which seam
 * owns the optional cached attributes. It is read only after a current-batch
 * geometry hit, so no extra clear or generation counter is needed. */
static uint16_t ofgl_alias_attridx[OFGL_VMEMO_N];

/* An MD2 source XYZ is validated below MAX_VERTS (2048). Pack its identity
 * with the batch generation; the high bit separates alias keys from every
 * legal nonnegative full-width generic array index. Generic draws retain
 * their original tag+index check. Generation wrap clears both arrays. */
/* Keep transform/classification outside the frequent cache-hit path. */
static ofgl_cvert_t * __attribute__((noinline))
ofgl_alias_cvert_miss(int i, int xyz, int slot)
{
	ofgl_fetch_position(xyz, &ofgl_vmemo[slot]);
	if (ofgl_batch_inside)
		ofgl_vmemo[slot].clipcode = ofgl_vmemo[slot].viewcode = 0;
	else
		ofgl_classify_cvert(&ofgl_vmemo[slot]);
	ofgl_vmemo_idx[slot] = (int32_t)(ofgl_alias_keytag | (uint32_t)xyz);
	ofgl_alias_attridx[slot] = i;
	return &ofgl_vmemo[slot];
}

static inline __attribute__((always_inline)) ofgl_cvert_t *
ofgl_alias_cvert(int i, int xyz)
{
	int slot = xyz & (OFGL_VMEMO_N - 1);
	if ((uint32_t)ofgl_vmemo_idx[slot] == (ofgl_alias_keytag | (uint32_t)xyz))
	{
		if (ofgl_alias_attridx[slot] != i)
		{
			ofgl_vmemo[slot].attrs_valid = 0;
			ofgl_alias_attridx[slot] = i;
		}
		return &ofgl_vmemo[slot];
	}
	return ofgl_alias_cvert_miss(i, xyz, slot);
}

/* Sutherland-Hodgman against one plane. s/t/colour interpolate linearly in
 * camera space (they are affine in position on the source surface), so a
 * clipped vertex gets exact texcoords. Returns the new vertex count. */
static int
ofgl_clip_plane(int plane, const ofgl_cvert_t *in, int n,
	ofgl_cvert_t *out)
{
	const ofgl_plane_t *p = &ofgl_cplane[plane];
	const ofgl_cvert_t *first = &in[n - 1];
	int m = 0, i, before = 0;
	float dfirst = ofgl_plane_dist(p, first);
	/* out of reach (ofgl_reach), or behind the near plane */
	int ofirst = (first->clipcode >> plane & 1) && dfirst < 0.0f;

	for (i = 0; i < n; i++)
	{
		const ofgl_cvert_t *second = &in[i];
		const float dsecond = ofgl_plane_dist(p, second);
		const int osecond = (second->clipcode >> plane & 1) && dsecond < 0.0f;

		before |= dsecond >= 0.0f;
		if (!ofirst && m < OFGL_CLIP_MAX)
		{
			out[m++] = *first;
		}
		/* The new corner lies between one before the plane, a, and one that
		 * goes, b: the same whichever way round a polygon follows the edge. */
		const ofgl_cvert_t *a = ofirst ? second : first, *b = ofirst ? first : second;
		const float da = ofirst ? dsecond : dfirst, db = ofirst ? dfirst : dsecond;

		first = second; dfirst = dsecond;
		if (ofirst != osecond && da >= 0.0f && m < OFGL_CLIP_MAX)
		{
			const float f = da / (da - db);

			out[m].x = a->x + (b->x - a->x) * f;
			out[m].y = a->y + (b->y - a->y) * f;
			out[m].z = a->z + (b->z - a->z) * f;
			out[m].s = a->s + (b->s - a->s) * f;
			out[m].t = a->t + (b->t - a->t) * f;
			/* Lighting and alpha follow the same edge interpolation as UVs.
			 * Taking the outside endpoint's colour made clipped models flash. */
			int ar = (a->rgb >> 11) & 31, br = (b->rgb >> 11) & 31;
			int ag = (a->rgb >> 5) & 63, bg = (b->rgb >> 5) & 63;
			int ab = a->rgb & 31, bb = b->rgb & 31;
			out[m].rgb = (uint16_t)(((int)(ar + (br - ar) * f + 0.5f) << 11) |
				((int)(ag + (bg - ag) * f + 0.5f) << 5) |
				(int)(ab + (bb - ab) * f + 0.5f));
			out[m].a = (uint8_t)(a->a + (b->a - a->a) * f + 0.5f);
			ofgl_classify_cvert(&out[m]);
			/* Only what one of the corners had; behind the near plane they mean nothing. */
			if (plane) out[m].clipcode &= a->clipcode | b->clipcode;
			ofgl_project_cvert(&out[m]);
			m++;
		}
		ofirst = osecond;
	}
	return before ? m : 0;	/* 0: nothing of it is seen */
}

/* Clip a triangle against the near plane and the guard band. Returns the
 * polygon vertex count (0 = fully rejected); the caller fans it.
 *
 * Before this existed the code DROPPED any triangle with a vertex nearer than
 * the near plane -- Quake2's world polygons are large, so standing next to a
 * wall deleted the whole surface and you could see through it. */
static int
ofgl_clip_poly(ofgl_cvert_t *poly, int n)
{
	ofgl_cvert_t scratch[OFGL_CLIP_MAX];
	int i;

	for (i = 0; i < OFGL_NPLANE && n >= 3; i++)
	{
		unsigned any = 0;

		/* skip the plane entirely when no vertex has to go */
		for (int k = 0; k < n; k++)
		{
			any |= poly[k].clipcode;
		}
		if (!(any >> i & 1u))
		{
			continue;
		}
		n = ofgl_clip_plane(i, poly, n, scratch);
		memcpy(poly, scratch, (size_t)n * sizeof(poly[0]));
	}
	return (n >= 3) ? n : 0;
}

static void ofgl_setup_tri_state(const ofq2_texture_t *tex, int alpha);
static int ofgl_solid_mode(void);
typedef struct { short x0, y0, x1, y1; } ofgl_rect_t;
static const ofgl_rect_t *ofgl_patch;	/* the part of the view that a draw is for, NULL: all */

static int
ofgl_front_visible(const ofgl_cvert_t *a, const ofgl_cvert_t *b,
	const ofgl_cvert_t *c)
{
	if ((a->projected_valid | b->projected_valid | c->projected_valid) != 1)
	{
		return 0;
	}
	float area = (b->sx - a->sx) * (c->sy - a->sy) -
		(c->sx - a->sx) * (b->sy - a->sy);
	/* GL window Y points up, while our screen Y points down. GL_FRONT with
	 * CCW winding therefore keeps positive area here. */
	if (ofgl_cull_on)
	{
		int cull_ccw = (ofgl_cull_face == GL_FRONT) ==
			(ofgl_front_face == GL_CCW);
		return cull_ccw ? area > 0.0f : area < 0.0f;
	}
	return area != 0.0f;
}

/* Keep optional reporting and its screen-coordinate temporaries off the
 * normal triangle path. The caller retains the original diagnostic guard. */
static void __attribute__((noinline, cold))
ofgl_report_big_tri(const ofgl_cvert_t *v0, const ofgl_cvert_t *v1,
	const ofgl_cvert_t *v2, float tw, float th)
{
	const ofgl_cvert_t *v[3] = {v0, v1, v2};
	float fx[3], fy[3];
	int k;
	for (k = 0; k < 3; k++)
	{
		fx[k] = v[k]->sx;
		fy[k] = v[k]->sy;
	}
	float bx0 = fx[0], bx1 = fx[0], by0 = fy[0], by1 = fy[0];

	for (k = 1; k < 3; k++)
	{
		if (fx[k] < bx0) bx0 = fx[k];
		if (fx[k] > bx1) bx1 = fx[k];
		if (fy[k] < by0) by0 = fy[k];
		if (fy[k] > by1) by1 = fy[k];
	}
	if ((bx1 - bx0) >= (float)ofgl_vp_w && (by1 - by0) >= (float)ofgl_vp_h)
	{
		ofgl_dbg_big++;
		Com_Printf("of_gl1: big tri x[%.0f..%.0f] y[%.0f..%.0f] "
			"z %.1f/%.1f/%.1f tex %dx%d lm%d tex%d clr%d blend%d zm%d\n",
			bx0, bx1, by0, by1, v[0]->z, v[1]->z, v[2]->z,
			(int)tw, (int)th, ofgl_lm_active, ofgl_tex2d_enabled,
			(ofgl_va_color.enabled && ofgl_va_color.ptr) ? 1 : 0,
			ofgl_blend_on,
			ofgl_depth_test ? (ofgl_depth_mask ? 3 : 2) : 0);
	}
}

/* Floor the texture-rebase quotient with the F extension. Values below
 * 2^23 fit exactly in both conversion directions; explicit round-down avoids
 * depending on the current floating-point rounding mode. Signed zero is
 * unchanged; floats at least 2^23 are already integral. The bundled RV32
 * floorf also returns infinity/NaN input bits unchanged, so those paths need
 * no call or floating-point operation. Keep the library on other hosts. */
static inline float
ofgl_uv_floor(float v)
{
#if defined(__riscv) && defined(__riscv_flen) && __riscv_flen >= 32
	uint32_t magnitude = ofgl_float_bits(v) & 0x7fffffffu;
	if (magnitude != 0 && magnitude < 0x4b000000u)
	{
		int32_t integral;
		__asm__("fcvt.w.s %0, %1, rdn" : "=r"(integral) : "f"(v));
		return (float)integral;
	}
	return v;
#else
	return floorf(v);
#endif
}

static int __attribute__((noinline, cold))
ofgl_special_tri(float *base_s, float *base_t)
{
	if (ofgl_dl_pass)
	{
		*base_s = *base_t = 0.0f;
		return 1;
	}
	uint32_t face = ((uint32_t)(ofgl_lmu_ct + (int32_t)*base_t) << 16) |
		((uint32_t)(ofgl_lmu_cs + (int32_t)*base_s) & 0xffffu);
	if (face != ofgl_lmu_face)
	{
		if (!OFQ2_LightmapFace(face))
			return 0;
		ofgl_lmu_face = face;
	}
	return 1;
}

/* The alpha of the next triangles. */
static void
ofgl_batch_set_alpha(int alpha)
{
	/* Between two translucent alphas only the 0x60 alpha changes. */
	if (!(ofgl_fragment_blend && alpha < 255 && ofgl_batch_alpha > 0 &&
			ofgl_batch_alpha < 255 && OFQ2_SetBlendAlpha(alpha)))
		ofgl_setup_tri_state(ofgl_batch_tex, alpha);
	ofgl_batch_alpha = alpha;
}

/* Emit a finite, visible triangle. Returns 1 if it reached the GPU. */
static int
ofgl_emit_ctri(const ofgl_cvert_t *v0, const ofgl_cvert_t *v1,
	const ofgl_cvert_t *v2, float tw, float th)
{
	/* A fully faded triangle must not become an opaque, depth-writing one. */
	int alpha = ofgl_blend_on ? (v0->a + v1->a + v2->a + 1) / 3 : 255;
	if (alpha == 0)
		return 0;

	/* Texcoord rebase. The sampler wraps modulo the (power-of-two) texture
	 * size, so subtracting a whole multiple of it leaves every sampled texel
	 * identical -- while removing the arbitrary, potentially huge texinfo
	 * offset a Quake2 surface carries. That keeps the derived s*zi / t*zi
	 * planes inside the hardware's 33-bit difference saturation, and lets the
	 * per-triangle scale below spend its range on precision instead of
	 * absorbing an offset nobody can see. */
	float s0 = v0->s, s1 = v1->s, s2 = v2->s, t0 = v0->t, t1 = v1->t, t2 = v2->t;
	float base_s = ofgl_uv_floor(fminf(fminf(s0, s1), s2) * ofgl_inv_tw) * tw;
	float base_t = ofgl_uv_floor(fminf(fminf(t0, t1), t2) * ofgl_inv_th) * th;
	/* Light pass (clamped falloff: keep its coordinates) or a lit surface's
	 * CPU triangle (its luxel offsets): both rare, off the hot path. */
	if (__builtin_expect(ofgl_lmu_tri | ofgl_dl_pass, 0))
	{
		float bs = base_s, bt = base_t;
		if (!ofgl_special_tri(&bs, &bt))
			return 0;
		base_s = bs; base_t = bt;
	}

	/* Bound the three derived attribute planes: szi = (s-base)*iw,
	 * tzi = (t-base)*iw, zi = iw. */
	const float iw0 = v0->iw, iw1 = v1->iw, iw2 = v2->iw;
	s0 = s0 - base_s; s1 = s1 - base_s; s2 = s2 - base_s;
	t0 = t0 - base_t; t1 = t1 - base_t; t2 = t2 - base_t;
	const float ma = fmaxf(fabsf(iw0), fabsf(iw1)), mb = fmaxf(fabsf(iw2), fabsf(s0 * iw0));
	const float mc = fmaxf(fabsf(s1 * iw1), fabsf(s2 * iw2));
	const float md = fmaxf(fabsf(t0 * iw0), fabsf(t1 * iw1)), me = fabsf(t2 * iw2);
	const float mag = fmaxf(fmaxf(fmaxf(ma, mb), fmaxf(mc, md)), me);
	if (!ofgl_finite(mag) || !ofgl_finite(base_s) || !ofgl_finite(base_t))
		return 0;

	if (__builtin_expect(ofgl_bisect_on, 0) && ofgl_dbg_big < 20)
		ofgl_report_big_tri(v0, v1, v2, tw, th);

	/* zi = iw*zscale and szi/tzi = (s-base)*iw*zscale are all <= mag*zscale =
	 * OFGL_ZI_TARGET by construction, so the emitted Q16.16 tops out at 2^29 --
	 * inside the derive's 33-bit difference saturation. The upper clamp only
	 * exists so a pathological near-zero magnitude can't overflow the float
	 * 65536*zscale product on the way there; the lower one never shrinks. */
	float zscale = mag > 0.0f ? OFGL_ZI_TARGET / mag : OFGL_ZI_FALLBACK;
	zscale = 65536.0f * fmaxf(1.0f, fminf(zscale, 1.0e12f));

	if (alpha != ofgl_batch_alpha)
		ofgl_batch_set_alpha(alpha);
	if (!OFQ2_VertTriReady())
		return 0;
	/* The final wire layout, in place: XY, S, T, ZI, packed RGB565, then
	 * depth. Depth is decoupled from zi: a fixed 1/z * 2^30 that the GPU
	 * float-compresses, so the per-triangle zi scale can't perturb z ordering
	 * between triangles. */
	uint32_t *restrict w = OFQ2_VertTriBegin();
	if (!w)
		return 0;
	w[1] = ((uint32_t)(uint16_t)v0->py << 16) | (uint16_t)v0->px;
	w[2] = ((uint32_t)(uint16_t)v1->py << 16) | (uint16_t)v1->px;
	w[3] = ((uint32_t)(uint16_t)v2->py << 16) | (uint16_t)v2->px;
	w[4] = (uint32_t)(int32_t)lrintf(s0 * 65536.0f);
	w[5] = (uint32_t)(int32_t)lrintf(s1 * 65536.0f);
	w[6] = (uint32_t)(int32_t)lrintf(s2 * 65536.0f);
	w[7] = (uint32_t)(int32_t)lrintf(t0 * 65536.0f);
	w[8] = (uint32_t)(int32_t)lrintf(t1 * 65536.0f);
	w[9] = (uint32_t)(int32_t)lrintf(t2 * 65536.0f);
	w[10] = (uint32_t)(int32_t)lrintf(fmaxf(1.0f, iw0 * zscale));
	w[11] = (uint32_t)(int32_t)lrintf(fmaxf(1.0f, iw1 * zscale));
	w[12] = (uint32_t)(int32_t)lrintf(fmaxf(1.0f, iw2 * zscale));
	w[13] = ((uint32_t)v1->rgb << 16) | v0->rgb;
	w[14] = v2->rgb;
	w[15] = (uint32_t)v0->depth;
	w[16] = (uint32_t)v1->depth;
	w[17] = (uint32_t)v2->depth;
	OFQ2_VertTriCommit();
	return 1;
}

static void
ofgl_setup_tri_state(const ofq2_texture_t *tex, int alpha)
{
	ofq2_tri_state_t st;

	memset(&st, 0, sizeof(st));
	st.fb_base = (uint32_t)(uintptr_t)ofgl_fb();
	st.fb_major_step = ofgl_fb_stride;	/* bytes/scanline (RGB565 = width*2) */
	st.fb_minor_step = 2;			/* RGB565: 2 bytes/pixel */
	st.tex_addr = tex->addr;
	st.tex_width = tex->width;
	/* Power-of-two by construction (ofgl_TexImage2D resamples every GPU
	 * texture), so the sampler's bitmask wrap is a true modulo. */
	st.tex_w_mask = (uint16_t)(tex->width - 1);
	st.tex_h_mask = (uint16_t)(tex->height - 1);
	st.tex_format = tex->flags & OFQ2_TEX_FORMAT;
	/* TRUECOLOR: sample RGB565 texels + write RGB565 to the framebuffer.
	 * SKIP_ZERO: 0x0000 texels are the transparent key (masked surfaces).
	 * PERSP: perspective-correct s/t (else affine warping on angled surfaces). */
	st.flags = OFQ2_EMIT_TRUECOLOR | OFQ2_EMIT_SKIP_ZERO | OFQ2_EMIT_PERSP;
	/* Flag bit 0 sends the draw through the lightmap unit. */
	if (ofgl_lmu_draw)
		st.flags |= OFQ2_EMIT_COLORMAP;
	st.colormap_id = 0;

	/* Hardware src-over blend: gl1 arms glEnable(GL_BLEND) + a glColor4f alpha
	 * for translucent water/glass, sky, particles and the dynamic-light flash.
	 * Only genuinely translucent surfaces blend -- a fully opaque alpha would
	 * cost the read-modify-write for nothing, and alpha 0 would erase the
	 * surface, which several gl1 paths reach transiently. */
	if (ofgl_blend_on && alpha > 0 && alpha < 255)
	{
		st.flags |= OFQ2_EMIT_BLEND;
		/* With the fragment state the alpha lives in 0x60: every alpha
		 * then shares one 0x4A, which a particle storm re-armed per
		 * particle. Otherwise it is the plain pipeline's constant. */
		if (ofgl_fragment_blend && OFQ2_SetBlendAlpha(alpha))
			st.const_alpha = 128;
		else
			st.const_alpha = (uint8_t)alpha;
	}

	if (!ofgl_depth_test)
	{
		st.z_mode = OFQ2_PARAM_Z_NONE;
	}
	else
	{
		st.z_mode = ofgl_depth_mask ? OFQ2_PARAM_Z_TEST_WRITE
			: OFQ2_PARAM_Z_TEST_ZI;
	}
	if (!ofgl_blend_on && ofgl_solid_mode() != OFGL_DEPTH_GL)
	{
		st.z_mode = ofgl_solid_mode() == OFGL_DEPTH_NONE ? OFQ2_PARAM_Z_NONE : OFQ2_PARAM_Z_WRITE_ZI;
	}
	if (ofgl_dl_pass)
	{
		/* Added over the surface already drawn (0x60 depth EQUAL, blend
		 * ADD): no depth write; texcoords clamped to the zero border. */
		st.flags |= OFQ2_EMIT_BLEND;
		st.const_alpha = 128;
		st.z_mode = OFQ2_PARAM_Z_TEST_ZI;
		st.clamp_max[0] = st.clamp_max[1] = 63 << 16;
	}
	st.z_base = ofgl_z_base;
	st.z_major_step = ofgl_z_major;
	st.z_minor_step = OFGL_Z_BYTES;
	st.clip_x0 = (int16_t)ofgl_vp_x;
	st.clip_x1 = (int16_t)(ofgl_vp_x + ofgl_vp_w);
	st.clip_y0 = (int16_t)ofgl_vp_y;
	st.clip_y1 = (int16_t)(ofgl_vp_y + ofgl_vp_h);
	if (ofgl_patch)
	{
		st.clip_x0 = ofgl_patch->x0; st.clip_x1 = ofgl_patch->x1;
		st.clip_y0 = ofgl_patch->y0; st.clip_y1 = ofgl_patch->y1;
	}
	st.attr_q29 = 0;
	/* Vertex y is Q12.4 (control bit 31): 1/16-scanline edge precision instead
	 * of snapping every vertex to a whole scanline. Every triangle this file
	 * emits goes through the same path, so there is no mixed-quantization seam. */
	st.subpix_y = 1;
	OFQ2_SetTriState(&st);
}

static int
ofgl_shader_enabled(void)
{
	return ofgl_shader_cv && ofgl_shader_cv->value != 0 &&
		OFQ2_Supports(OFQ2_CAP_SHADER);
}

/* The material of the following 3D draws: the page luxel (lit world), a
 * constant colour (TINT + RAW: the vertex colours would all be that colour),
 * or legacy shading; each with the folded screen blend. 2D draws reset it
 * (OFQ2_SetFragment2D). Without the shader, legacy shading throughout. */
static inline void
ofgl_select_shader(void)
{
	ofq2_shader_t sh;
	uint32_t key[3] = {0x80000000u, 0, 0};

	/* Material scale: the texture's missing intensity, times the overbright
	 * of a lit world draw; the hardware has x1, x2 and x4. */
	int scale = ofgl_dl_pass ? ofgl_dl_scale :
		ofgl_batch_scale * (ofgl_lmu_draw ? ofgl_obb_scale : 1);
	uint16_t tint = ofgl_dl_pass ? ofgl_dl_tint : ofgl_tint_rgb;

	if (!ofgl_shader_live && !(ofgl_shader_key[0] & 1u) && scale == 1)
		return;
	if (ofgl_tint_active && !ofgl_dl_pass)
		scale = 1;	/* the constant colour already carries it (begin3d) */
	if (ofgl_dl_pass || scale > 1 || (ofgl_shader_live &&
		(ofgl_lmu_draw || ofgl_tint_active || ofgl_polyblend_folded)))
	{
		key[0] |= 1u | (ofgl_lmu_draw ? 2u : 0u) | (ofgl_tint_active ? 4u : 0u) |
			(ofgl_dl_pass ? 8u : 0u) | ((uint32_t)scale << 4);
		key[1] = (ofgl_tint_active || ofgl_dl_pass) ? tint : 0u;
		key[2] = (ofgl_polyblend_folded && ofgl_shader_live) ?
			((uint32_t)ofgl_polyblend_weight << 16) | ofgl_polyblend_target : 0u;
	}
	if (key[0] == ofgl_shader_key[0] && key[1] == ofgl_shader_key[1] &&
		key[2] == ofgl_shader_key[2])
		return;
	ofgl_shader_key[0] = key[0]; ofgl_shader_key[1] = key[1]; ofgl_shader_key[2] = key[2];
	if (!(key[0] & 1u))
	{
		OFQ2_SetShader(NULL);
		return;
	}
	memset(&sh, 0, sizeof(sh));
	/* gl1_overbrightbits is GL_RGB_SCALE on the lightmap stage. */
	sh.flags = scale >= 4 ? OFQ2_SHADER_QUAD : scale == 2 ? OFQ2_SHADER_DOUBLE : 0u;
	if (ofgl_dl_pass)
	{
		/* falloff texel x surface colour (vertex) x light colour, added */
		sh.flags |= OFQ2_SHADER_TINT;
		sh.tint = tint;
	}
	else if (ofgl_lmu_draw)
		sh.flags |= OFQ2_SHADER_LIGHTMAP;
	else if (ofgl_tint_active)
	{
		sh.flags |= OFQ2_SHADER_TINT | OFQ2_SHADER_RAW;
		sh.tint = tint;
	}
	if (ofgl_polyblend_folded && ofgl_shader_live)
	{
		/* An added light is tinted by scaling it toward black: the blend
		 * of the whole sum is lerp(A + B, P, w) = lerp(A, P, w) + B(1 - w). */
		sh.post_target = ofgl_dl_pass ? 0 : ofgl_polyblend_target;
		sh.post_weight = ofgl_polyblend_weight;
	}
	OFQ2_SetShader(&sh);
}

/* Switch the lightmap unit on or off within a lit world batch (a surface
 * the unit cannot light keeps its per-vertex colours). */
static void
ofgl_lmu_select(int on)
{
	ofgl_lmu_draw = on;
	if (!on)
		OFQ2_LightmapOff();
	else
		OFQ2_LightmapBind(ofgl_lmu_base, 7, (unsigned)ofgl_lmu_shift);
	ofgl_setup_tri_state(ofgl_batch_tex, 255);
	ofgl_batch_alpha = 255;
	ofgl_select_shader();
}

/* The screen blend through the GPU's constant tint: the colour and alpha of
 * R_PolyBlend's rectangle (ofgl_fetch_attrs), mixed over every pixel of the
 * view as it is drawn. The arithmetic is the same, so solid surfaces come out
 * the same; what is drawn translucently over them can differ by one step. */
static int
ofgl_polyblend_tint(const float rgba[4])
{
	int alpha = 0;

	if (rgba && ofgl_gpu_ok && ofgl_fragment_blend && ofgl_tint_cv->value &&
		rgba[3] > 0.0f && rgba[3] <= 1.0f)
	{
		alpha = (int)(rgba[3] * 255.0f + 0.5f);
		ofgl_polyblend_target = ofgl_rgba_to_565(
			((uint32_t)(rgba[0] * 255.0f) & 0xff) |
			(((uint32_t)(rgba[1] * 255.0f) & 0xff) << 8) |
			(((uint32_t)(rgba[2] * 255.0f) & 0xff) << 16));
	}
	ofgl_polyblend_alpha = alpha;
	if (!OFQ2_SetTint(ofgl_polyblend_target, alpha) || !alpha)
		return 0;
	ofgl_polyblend_folded = 1;
	return 1;
}

int
OFGL_SetPolyBlend(const float rgba[4])
{
	ofgl_shader_live = ofgl_gpu_ok && ofgl_shader_enabled();
	ofgl_polyblend_folded = 0;
	ofgl_polyblend_weight = 0;
	if (!ofgl_shader_live)
		return ofgl_polyblend_tint(rgba);
	if (!rgba)
		return 0;
	float c[4];
	for (int i = 0; i < 4; i++)
	{
		c[i] = rgba[i];
		if (!ofgl_finite(c[i]) || c[i] < 0.0f) c[i] = 0.0f;
		else if (c[i] > 1.0f) c[i] = 1.0f;
	}
	/* The pass it replaces: glColor4f(v_blend) over the view, src-over. */
	ofgl_polyblend_target = ofgl_rgba_to_565(((uint32_t)(c[0] * 255.0f) & 0xff) |
		(((uint32_t)(c[1] * 255.0f) & 0xff) << 8) |
		(((uint32_t)(c[2] * 255.0f) & 0xff) << 16));
	ofgl_polyblend_weight = (uint16_t)lrintf(c[3] * 256.0f);
	if (!ofgl_polyblend_weight)
		return 0;
	ofgl_polyblend_folded = 1;
	return 1;
}

int
OFGL_PolyBlendFolded(void)
{
	return ofgl_polyblend_folded;
}

void
OFGL_SetConstantColor(const unsigned char rgba[4])
{
	ofgl_const_hint = rgba != NULL;
	if (rgba)
		memcpy(ofgl_const_rgba, rgba, 4);
}

/* Arm the GPU for a 3D batch: resolve the texture, refresh the projection
 * constants, emit the sticky surface state. Returns 0 if 3D can't run. */
/* A texture for the GPU, the flat white one if there is none; scale: the
 * factor that its material needs. */
static const ofq2_texture_t *
ofgl_texture(int number, int *scale)
{
	*scale = 1;
	if (number > 0 && number < OFGL_MAX_TEX)
	{
		ofgl_tex_t *ct = &ofgl_tex[number];

		if (!ct->gtex_valid && ct->texels)
		{
			/* fallback lazy build (world textures are built eagerly at upload) */
			OFQ2_TexCreate(&ct->gtex, ct->texels, ct->w, ct->h,
				(uint32_t)((size_t)ct->w * (size_t)ct->h * 2));
			ct->gtex_valid = 1;
		}
		if (ct->gtex_valid)
		{
			/* Stored without gl1_intensity: the material applies it. */
			if (ct->unscaled) *scale = ofgl_intensity_scale();
			return &ct->gtex;
		}
	}
	return &ofgl_flat_tex;
}

static int
ofgl_begin3d(const ofq2_texture_t **out_tex, float *out_tw, float *out_th)
{
	const ofq2_texture_t *tex;
	float tw, th;
	int bounds = ofgl_draw_bounds_valid;
	int world = ofgl_world_draw_valid;
	ofgl_world_poly_t *lit_hint = ofgl_lmu_hint;
	int const_hint = ofgl_const_hint, vcolor = ofgl_vcolor_hint;
	const ofq2_texture_t *tex_hint = ofgl_tex_hint;
	ofgl_draw_bounds_valid = ofgl_world_draw_valid = 0;
	ofgl_batch_inside = ofgl_batch_region = ofgl_batch_world = 0;
	ofgl_lmu_hint = NULL;
	ofgl_tex_hint = NULL;
	ofgl_const_hint = ofgl_vcolor_hint = 0;
	ofgl_batch_scale = 1;
	ofgl_lmu_draw = ofgl_lmu_batch = ofgl_lmu_tri = 0;
	ofgl_lmu_face = ~0u;
	ofgl_tint_active = 0;

	if (!ofgl_gpu_ok || !ofgl_va_vertex.ptr)
	{
		return 0;
	}

	/* The projection MUST be a perspective frustum: the whole path below
	 * divides by view-space z. A perspective matrix has proj[11] == -1 (and
	 * proj[15] == 0); ortho has proj[11] == 0. R_SetGL2D installs an ortho
	 * projection for the HUD, and any 3D draw issued under it -- or under a
	 * bare glLoadIdentity, mid-way through gl1 rebuilding the matrix -- would
	 * push world coordinates through a meaningless transform and land
	 * arbitrarily large triangles on screen. Refuse instead of guessing. */
	if (!(ofgl_proj[11] < -0.5f))
	{
		return 0;
	}

	/* Every CPU-prepared, indexed and raw-world GPU draw enters here. */
	ofgl_fb_clear.fb = NULL;
	OFQ2_RestoreFragment();
	ofgl_ensure_flat_tex();

	/* Is this a lightmapped world batch? R_EnableMultitexture is what arms
	 * unit 1 (and it declines when r_fullbright is set), so unit 1's
	 * GL_TEXTURE_2D enable is the honest signal -- gl1 leaves unit 1's client
	 * texcoord array enabled after an mtex batch, so that flag alone isn't. */
	ofgl_lm_cur = NULL;
	ofgl_lm_active = 0;
	if (ofgl_draw_enabled(OFGL_DRAW_LIGHTMAP) &&
		ofgl_tex2d_on[1] && ofgl_va_texcoord_tmu[1].enabled &&
		ofgl_va_texcoord_tmu[1].ptr)
	{
		int block = ofgl_lm_index(ofgl_tex_bound[1]);

		if (block >= 0 && ofgl_lm[block])
		{
			ofgl_lm_cur = ofgl_lm[block];
			ofgl_lm_active = 1;
		}
	}

	/* Bind the currently-bound texture's GPU handle (world surface / skin);
	 * fall back to the flat white texture for untextured draws. The GPU handle
	 * is built lazily on first 3D use, so 2D-only pics never consume fast
	 * texture memory. */
	/* glDisable(GL_TEXTURE_2D) means "vertex colour only": gl1 arms it for
	 * powerup shells, dynamic-light flashes and shadow volumes. The GPU always
	 * samples SOMETHING, so point it at the flat white texture -- modulating
	 * white by the vertex colour reproduces the untextured result. Sampling
	 * the stale bound texture instead painted those effects with whatever
	 * skin happened to be bound. */
	tex = ofgl_tex2d_enabled ? ofgl_texture(ofgl_cur_tex, &ofgl_batch_scale) : &ofgl_flat_tex;
	if (tex_hint)
	{
		tex = tex_hint;
		ofgl_batch_scale = 1;
	}
	tw = (float)tex->width;
	th = (float)tex->height;
	ofgl_inv_tw = 1.0f / tw;
	ofgl_inv_th = 1.0f / th;

	OFQ2_TexBindDomain(tex);
	if (ofgl_obj_dirty)
	{
		/* CPU-projection constants for the vert-tri path. */
		ofgl_pc_xs = 0.5f * ofgl_vp_w * ofgl_proj[0];
		ofgl_pc_ys = 0.5f * ofgl_vp_h * ofgl_proj[5];
		ofgl_pc_xc = ofgl_vp_x + 0.5f * ofgl_vp_w - 0.5f;
		ofgl_pc_yc = ofgl_vp_y + 0.5f * ofgl_vp_h - 0.5f;
		ofgl_pc_near = (ofgl_proj[10] != 1.0f)
			? ofgl_proj[14] / (ofgl_proj[10] - 1.0f) : 4.0f;
		if (!(ofgl_pc_near > 0.1f))
		{
			ofgl_pc_near = 4.0f;
		}
		ofgl_build_clip_planes();
		ofgl_world_epoch++;
		ofgl_obj_dirty = 0;
	}
	ofgl_batch_bounded = bounds;
	ofgl_batch_region = bounds ? ofgl_draw_bounds_region() : 0;
	ofgl_batch_inside = ofgl_batch_region == 1;
	ofgl_batch_world = !world || !ofgl_world_projection_enabled() ? 0 : ofgl_world_fine() ? 2 : 1;
	ofgl_prepare_attrs();
	if (ofgl_shader_live || ofgl_lmu_sync)
	{
		/* A lit world batch the lightmap unit can take: opaque, on a page
		 * of the mirror, with a texture whose luxel ratio is a power of two
		 * (its first surface decides; others switch per surface). */
		if (lit_hint && ofgl_lmu_sync && ofgl_lm_active && !ofgl_blend_on &&
			ofgl_fragment_blend && ofgl_tex2d_enabled)
		{
			int block = ofgl_lm_index(ofgl_tex_bound[1]);
			int shift = ofgl_world_lit_shift(lit_hint, tw, th);
			if (block >= 0 && block < (int)OFGL_LMU_PAGES && shift >= 0 &&
				OFQ2_LightmapBind(ofgl_lmu_base, 7, (unsigned)shift))
			{
				ofgl_lmu_draw = ofgl_lmu_batch = 1;
				ofgl_lmu_shift = shift;
				ofgl_lmu_block = block;
			}
		}
		/* One colour for every vertex: the material takes it as a constant
		 * and the vertices stay white. Not for callers that supply their own
		 * per-vertex colours (particles). */
		if (ofgl_shader_live && !ofgl_lmu_draw && !vcolor)
		{
			if (ofgl_attrs.mode == OFGL_ATTR_CONSTANT_PENDING)
			{
				/* A texture stored without gl1_intensity gets it here, at
				 * full precision (gl1's inverse_intensity x 2 = white). */
				float k = (float)ofgl_batch_scale, c[3];
				for (int i = 0; i < 3; i++)
				{
					c[i] = ofgl_cur_color[i] * k;
					if (c[i] > 1.0f) c[i] = 1.0f;
				}
				ofgl_tint_rgb = ofgl_rgba_to_565(
					((uint32_t)(c[0] * 255.0f) & 0xff) |
					(((uint32_t)(c[1] * 255.0f) & 0xff) << 8) |
					(((uint32_t)(c[2] * 255.0f) & 0xff) << 16));
				ofgl_attrs.alpha = (uint8_t)(ofgl_cur_color[3] * 255.0f + 0.5f);
				ofgl_tint_active = 1;
			}
			else if (const_hint && (ofgl_attrs.mode == OFGL_ATTR_RGB ||
				ofgl_attrs.mode == OFGL_ATTR_RGBA))
			{
				unsigned cr = ofgl_const_rgba[0] * (unsigned)ofgl_batch_scale;
				unsigned cg = ofgl_const_rgba[1] * (unsigned)ofgl_batch_scale;
				unsigned cb = ofgl_const_rgba[2] * (unsigned)ofgl_batch_scale;
				if (cr > 255) cr = 255;
				if (cg > 255) cg = 255;
				if (cb > 255) cb = 255;
				ofgl_tint_rgb = (uint16_t)(((cr & 0xF8) << 8) | ((cg & 0xFC) << 3) | (cb >> 3));
				ofgl_attrs.alpha = ofgl_attrs.mode == OFGL_ATTR_RGBA ? ofgl_const_rgba[3] : 255;
				ofgl_tint_active = 1;
			}
			if (ofgl_tint_active)
			{
				ofgl_attrs.mode = OFGL_ATTR_FIXED;
				ofgl_attrs.rgb = 0xffff;
			}
		}
	}
	if (!ofgl_lmu_draw)
		OFQ2_LightmapOff();
	ofgl_select_shader();
	/* Alpha is resolved from the actual triangle, including nonzero first /
	 * index offsets and independently fading particles within a single draw. */
	ofgl_batch_tex = tex;
	ofgl_batch_alpha = -1;
	if (!ofgl_blend_on)
	{
		ofgl_setup_tri_state(tex, 255);
		ofgl_batch_alpha = 255;
	}
	ofgl_bisect_on = ofgl_bisect_cv && ofgl_bisect_cv->value;
	ofgl_vmemo_new_batch();
	ofgl_gpu_slots_valid = 0;
	ofgl_geometry_state_ready = 0;
	/* ofgl_geometry currently offloads persistent BSP world surfaces only.
	 * Generic/alias indexed vertices must first share an exact projection
	 * convention with their CPU-clipped neighbours before enabling 0x56. */
	ofgl_indexed_geometry = 0;

	*out_tex = tex;
	*out_tw = tw;
	*out_th = th;
	return 1;
}

/* Keep the polygon scratch buffer off the common, unclipped triangle path. */
static void __attribute__((noinline))
ofgl_clipped_tri(const ofgl_cvert_t *a, const ofgl_cvert_t *b,
	const ofgl_cvert_t *c, float tw, float th)
{
	ofgl_cvert_t poly[OFGL_CLIP_MAX];
	poly[0] = *a; poly[1] = *b; poly[2] = *c;
	int np = ofgl_clip_poly(poly, 3);
	for (int k = 2; k < np; k++)
	{
		if (ofgl_front_visible(&poly[0], &poly[k - 1], &poly[k]))
		{
			ofgl_emit_ctri(&poly[0], &poly[k - 1], &poly[k], tw, th);
		}
	}
}

static void
ofgl_cached_tri(int i0, int i1, int i2, ofgl_cvert_t *a,
	ofgl_cvert_t *b, ofgl_cvert_t *c, float tw, float th)
{
	/* Wholly offscreen primitives can spill colour into the viewport on
	 * OS30. Reject them here as well as avoiding their attribute/setup work. */
	if ((a->viewcode & b->viewcode & c->viewcode) ||
		(a->clipcode & b->clipcode & c->clipcode))
	{
		return;
	}
	if (ofgl_indexed_geometry &&
		!(a->clipcode | b->clipcode | c->clipcode | a->viewcode | b->viewcode | c->viewcode) &&
		ofgl_geometry_tri(i0, i1, i2, a, b, c, tw, th)) return;
	if (!a->projected_valid) ofgl_project_cvert(a);
	if (!b->projected_valid) ofgl_project_cvert(b);
	if (!c->projected_valid) ofgl_project_cvert(c);
	int clipped = a->clipcode | b->clipcode | c->clipcode;
	/* Reject backfaces before fetching UVs, lightmaps and colours. Clipped
	 * triangles need their final screen positions before the winding test. */
	if (!clipped && !ofgl_front_visible(a, b, c))
	{
		return;
	}
	if (!a->attrs_valid) ofgl_fetch_attrs(i0, tw, th, a);
	if (!b->attrs_valid) ofgl_fetch_attrs(i1, tw, th, b);
	if (!c->attrs_valid) ofgl_fetch_attrs(i2, tw, th, c);
	if (!clipped)
	{
		ofgl_emit_ctri(a, b, c, tw, th);
	}
	else if (ofgl_draw_enabled(OFGL_DRAW_CLIPPED))
	{
		ofgl_clipped_tri(a, b, c, tw, th);
	}
}

/* A large batch may put two different indices in the same memo slot. Copy
 * before the next lookup in that case; the usual fan/strip uses cache entries
 * directly, without copying three complete vertices for every triangle. */
static void __attribute__((noinline))
ofgl_colliding_tri(int i0, int i1, int i2, float tw, float th)
{
	ofgl_cvert_t a = *ofgl_cvert(i0);
	ofgl_cvert_t b = *ofgl_cvert(i1);
	ofgl_cvert_t c = *ofgl_cvert(i2);
	ofgl_cached_tri(i0, i1, i2, &a, &b, &c, tw, th);
}

static void
ofgl_tri3d(int i0, int i1, int i2, float tw, float th)
{
	if (!((i0 ^ i1) & (OFGL_VMEMO_N - 1)) ||
		!((i1 ^ i2) & (OFGL_VMEMO_N - 1)) ||
		!((i0 ^ i2) & (OFGL_VMEMO_N - 1)))
	{
		ofgl_colliding_tri(i0, i1, i2, tw, th);
		return;
	}
	ofgl_cvert_t *a = ofgl_cvert(i0);
	ofgl_cvert_t *b = ofgl_cvert(i1);
	ofgl_cvert_t *c = ofgl_cvert(i2);
	ofgl_cached_tri(i0, i1, i2, a, b, c, tw, th);
}

static void __attribute__((noinline))
ofgl_alias_colliding_tri(int i0, int i1, int i2, int x0, int x1, int x2,
	float tw, float th)
{
	ofgl_cvert_t a = *ofgl_alias_cvert(i0, x0);
	ofgl_cvert_t b = *ofgl_alias_cvert(i1, x1);
	ofgl_cvert_t c = *ofgl_alias_cvert(i2, x2);
	ofgl_cached_tri(i0, i1, i2, &a, &b, &c, tw, th);
}

static void
ofgl_alias_tri(int i0, int i1, int i2, const byte *map, int stride,
	float tw, float th)
{
	int x0 = *(const int *)(map + (size_t)i0 * stride);
	int x1 = *(const int *)(map + (size_t)i1 * stride);
	int x2 = *(const int *)(map + (size_t)i2 * stride);
	if (!((x0 ^ x1) & (OFGL_VMEMO_N - 1)) ||
		!((x1 ^ x2) & (OFGL_VMEMO_N - 1)) ||
		!((x0 ^ x2) & (OFGL_VMEMO_N - 1)))
	{
		ofgl_alias_colliding_tri(i0, i1, i2, x0, x1, x2, tw, th);
		return;
	}
	ofgl_cvert_t *a = ofgl_alias_cvert(i0, x0);
	ofgl_cvert_t *b = ofgl_alias_cvert(i1, x1);
	ofgl_cvert_t *c = ofgl_alias_cvert(i2, x2);
	ofgl_cached_tri(i0, i1, i2, a, b, c, tw, th);
}

static void
ofgl_end3d(void)
{
	ofgl_gpu_pending = 1;
	/* Publish this batch so the GPU rasterises it while the CPU builds the
	 * next one; without a kick the ring only drains when it fills. */
	OFQ2_Kick();
}

/* A BSP polygon owns this cache for its whole model lifetime. The immutable
 * positions/UVs stay in the model hunk; only material-sized UVs and sampled
 * light colours need refreshing after a texture or lightmap change. */
#define OFGL_WORLD_VERTS 32
struct ofgl_world_poly_s
{
	/* What every draw reads: one cache line. words[] starts another one. */
	float center[3], extent[3], max_st;
	uint8_t count;
	uint8_t raw_ok : 4;	/* the worker takes it as 0x59 (quarter units) or
				 * 0x5D (1/256 units): 1, only as 0x5D: 2, not: 0 */
	uint8_t flat : 4;	/* the axis that its plane is perpendicular to, 3: none */
	int16_t lm_home;	/* its lightmap page, -1: the one that is bound */
	uint16_t tex_w, tex_h;
	int lm_block;		/* page of the vertex colours; -2: they are out of date */
	uint32_t light_version;
	uint32_t dl_frame;	/* ofgl_frame_id it is to get a dynamic-light pass */
	uint32_t words_serial;	/* bumped whenever words[] changes */
	/* The fan's complete command list (0x59 or 0x5D upload, then one 0x5B
	 * per triangle), on its own cache lines, for 0x65 fetch: the GPU reads
	 * it in place of the CPU streaming the same words every frame. A lit
	 * list starts two words earlier with the surface's 0x66 luxel offsets. */
	uint32_t *packet;
	uint32_t packet_key;	/* 0: not built, else what it was built from */
	uint32_t packet_frame;	/* ofgl_frame_id of its last fetch */
	/* The rest. */
	uint16_t light_index[OFGL_WORLD_VERTS];
	const float *verts;
	uint32_t exact;		/* vertices whose position words[] holds exactly */
	uint32_t fine;		/* the others, as far as 0x5D reaches them */
	int lm_shift;		/* see lm_cs */
	uint32_t packet_face;	/* the 0x66 offsets of a lit list */
	/* words[] texcoords are rebased by these whole-texture multiples. */
	int32_t base_s, base_t;
	/* Lightmap unit: (s + lm_cs) >> lm_shift is the page luxel column of
	 * the unrebased stored-texel coordinate s (rows: + lm_ct, plus the
	 * page's first row). lm_shift -1: lit per vertex only. */
	int32_t lm_cs, lm_ct;
	float plane[4];		/* where a * x + b * y + c * z = d; not used for one that is flat along an axis */
	uint32_t raw_frame;	/* ofgl_frame_id when last drawn by the raw worker
				 * (kept only for the dynamic-light passes) */
	uint32_t dl_verts_frame;	/* ofgl_frame_id of dl_verts (CPU-drawn this frame) */
	uint16_t dl_verts;	/* first of its projected vertices in ofgl_dl_pool */
	uint8_t dl_inside;
	uint32_t words[] __attribute__((aligned(64)));
};
_Static_assert(sizeof(void *) != 4 || offsetof(ofgl_world_poly_t, light_index) == 64,
	"a draw reads one line of the record");

static unsigned ofgl_world_packet_words(int count, int fine)
{
	return 1u + (fine ? 6u : 5u) * (unsigned)count + 2u * (unsigned)(count - 2);
}

size_t
OFGL_WorldPolyBytes(int count)
{
	return count >= 3 && count <= OFGL_WORLD_VERTS ?
		sizeof(ofgl_world_poly_t) + count * 5 * sizeof(uint32_t) +
		(2u + ofgl_world_packet_words(count, 1)) * sizeof(uint32_t) + 2 * 64 : 0;
}

/* The model hunk is about to be freed: no queued fetch may still read a
 * world packet in it. */
void
OFGL_WorldStorageRelease(void)
{
	if (ofgl_gpu_pending)
	{
		OFQ2_Finish();
		ofgl_gpu_pending = 0;
	}
}

/* The plane of a polygon's corners. All zero if they give none. */
static void
ofgl_world_plane(ofgl_world_poly_t *p)
{
	float n[3] = {0, 0, 0}, length, dist = 0;
	for (int i = 0; i < p->count; i++)
	{
		const float *a = p->verts + 7 * i, *b = p->verts + 7 * ((i + 1) % p->count);
		n[0] += (a[1] - b[1]) * (a[2] + b[2]);
		n[1] += (a[2] - b[2]) * (a[0] + b[0]);
		n[2] += (a[0] - b[0]) * (a[1] + b[1]);
	}
	length = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
	if (!(length > 0.001f)) return;
	for (int k = 0; k < 3; k++) n[k] /= length;
	for (int i = 0; i < p->count; i++)
	{
		const float *a = p->verts + 7 * i;
		dist += n[0] * a[0] + n[1] * a[1] + n[2] * a[2];
	}
	p->plane[0] = n[0]; p->plane[1] = n[1]; p->plane[2] = n[2];
	p->plane[3] = dist / p->count;
}

ofgl_world_poly_t *
OFGL_BuildWorldPoly(void *storage, const float *verts, int count)
{
	size_t bytes = OFGL_WorldPolyBytes(count);
	if (!storage || !verts || !bytes) return NULL;
	/* On a cache line, inside the storage OFGL_WorldPolyBytes sized. */
	ofgl_world_poly_t *p = (ofgl_world_poly_t *)(((uintptr_t)storage + 63) & ~(uintptr_t)63);
	memset(p, 0, bytes - ((uintptr_t)p - (uintptr_t)storage));
	p->verts = verts;
	p->count = count;
	p->raw_ok = 1;
	p->lm_block = -2;
	p->lm_home = -1;
	float lo[3] = {verts[0], verts[1], verts[2]};
	float hi[3] = {verts[0], verts[1], verts[2]};
	for (int i = 0; i < count; i++)
	{
		const float *v = verts + 7 * i;
		int16_t xyz[3] = {0, 0, 0};
		int exact = 1, reach = 1;
		for (int j = 0; j < 3; j++)
		{
			if (v[j] < lo[j]) lo[j] = v[j];
			if (v[j] > hi[j]) hi[j] = v[j];
			/* Exact quarter-unit positions in a signed 16-bit word. Never
			 * quantize a BSP seam differently on its two adjacent surfaces. */
			float q = v[j] * 4.0f;
			if (!ofgl_finite(q) || q < -32768.0f || q > 32767.0f)
				exact = reach = 0;
			else
			{
				xyz[j] = (int16_t)lrintf(q);
				if ((float)xyz[j] != q) exact = 0;
			}
		}
		/* Per vertex: a fractional corner elsewhere in the surface must not
		 * change the convention on a shared exact-quarter edge. */
		if (exact) p->exact |= 1u << i;
		else if (reach) p->fine |= 1u << i;
		if (!reach) p->raw_ok = 0;
		else if (!exact && p->raw_ok) p->raw_ok = 2;
		p->words[i * 5] = i;
		p->words[i * 5 + 1] = (uint16_t)xyz[0] | ((uint32_t)(uint16_t)xyz[1] << 16);
		p->words[i * 5 + 2] = (uint16_t)xyz[2];
		int x = (int)(v[5] * OFGL_LM_DIM), y = (int)(v[6] * OFGL_LM_DIM);
		if (x < 0) x = 0; else if (x >= OFGL_LM_DIM) x = OFGL_LM_DIM - 1;
		if (y < 0) y = 0; else if (y >= OFGL_LM_DIM) y = OFGL_LM_DIM - 1;
		p->light_index[i] = y * OFGL_LM_DIM + x;
	}
	/* 64-byte aligned, inside the storage OFGL_WorldPolyBytes sized; the
	 * first two words hold a lit list's 0x66 prefix. */
	p->packet = (uint32_t *)(((uintptr_t)(p->words + 5 * count) + 63) & ~(uintptr_t)63);
	p->lm_shift = -1;
	p->flat = 3;
	for (int j = 2; j >= 0; j--)
	{
		if (hi[j] - lo[j] <= 0.002f) p->flat = j;
		p->center[j] = (lo[j] + hi[j]) * 0.5f;
		/* Inflate bounds to cover both float and GPU matrix rounding. */
		p->extent[j] = (hi[j] - lo[j]) * 0.5f + 0.125f + fabsf(p->center[j]) * 0.00001f;
	}
	ofgl_world_plane(p);
	return p;
}

const float *
OFGL_WorldPolyVerts(const ofgl_world_poly_t *poly)
{
	return poly->verts;
}

const uint16_t *
OFGL_WorldPolyLuxels(const ofgl_world_poly_t *poly, int *count)
{
	*count = poly->count;
	return poly->light_index;
}

/* Projected vertices of this frame's CPU-drawn, dynamically lit surfaces,
 * reused by their light passes (same positions, so the same depth). */
#define OFGL_DL_POOL 2048
static ofgl_cvert_t ofgl_dl_pool[OFGL_DL_POOL];
static unsigned ofgl_dl_pool_used;
static uint32_t ofgl_dl_pool_frame;

void
OFGL_SetWorldPolyPage(ofgl_world_poly_t *poly, int texnum)
{
	if (poly)
		poly->lm_home = (int16_t)ofgl_lm_index(texnum);
}

/* The lightmap unit lights a whole batch from the page that is bound. */
int
OFGL_WorldPagesApart(void)
{
	return 0;	/* Quake: the offsets of each surface name its page */
}

void
OFGL_UpdateWorldPolyLight(ofgl_world_poly_t *poly, int texnum,
	const uint32_t *rgba_page, const uint16_t *indices, int count)
{
	int block = ofgl_lm_index(texnum);
	if (!poly || poly->lm_home != block)
		OFGL_UpdateLightmapSamples(texnum, rgba_page, indices, count);
	else if (ofgl_lm_put_samples(block, rgba_page, indices, count))
		poly->lm_block = -2;
}

void
OFGL_SetWorldPolyLight(ofgl_world_poly_t *poly, int texnum, const uint16_t *rgb)
{
	const int block = ofgl_lm_index(texnum);
	uint16_t *page = ofgl_lm_page(block);
	uint32_t changed = 0;

	if (!page) return;
	/* The page stays current for whatever else reads it. */
	for (int i = 0; i < poly->count; i++) page[poly->light_index[i]] = rgb[i];
	if (poly->lm_home != block)
	{
		ofgl_lm_version[block] = ++ofgl_lm_serial;
		return;
	}
	if (poly->lm_block != block || poly->light_version != ofgl_lm_version[block])
	{
		poly->lm_block = -2;	/* other colours: ofgl_world_colours has to look */
		return;
	}
	for (int i = 0; i < poly->count; i++)
	{
		const uint32_t word = (poly->words[i * 5 + 2] & 65535u) | ((uint32_t)rgb[i] << 16);
		changed |= word ^ poly->words[i * 5 + 2];
		poly->words[i * 5 + 2] = word;
	}
	if (changed)
		poly->words_serial++;
}

void
OFGL_WorldPolyLit(ofgl_world_poly_t *poly)
{
	if (poly)
		poly->dl_frame = ofgl_frame_id;
}

int
OFGL_WorldPolysEnabled(void)
{
	return ofgl_world_cv && ofgl_world_cv->value != 0;
}

/* The clip planes in object space, and the absolute values of a, b and c: what
 * half the size of a box adds to the distance of its centre. */
typedef struct { ofgl_plane_t p; float x, y, z, unused; } ofgl_world_plane_t;
static ofgl_world_plane_t ofgl_world_planes[5] __attribute__((aligned(32)));
static float ofgl_world_guard[2];	/* pixels between the view and the guard band */
static unsigned ofgl_world_prepared;
static ofq2_object_state_t ofgl_world_object;
static int ofgl_world_raw_matrix;

/* The object state for the present matrices. The raw worker divides 2^38 by cw
 * for depth, requiring cw = z*256 for the same independent 2^30/z depth used
 * by CPU triangles. Position words are world*4 (or world*256 with six more
 * fraction bits), so coefficients are camera*2^22, translations *256. Fold the
 * fractional viewport scales and half-pixel centres into the matrix. A
 * 1/32-pixel bias makes the worker's floor approximate the CPU's nearest Q12.4
 * rounding. Y's final subtraction rounds upwards.
 * large: the camera space is that many times as large, fold: the position words
 * are. Returns 0 if a word does not fit. */
static int
ofgl_object_state(ofq2_object_state_t *o, float large, float fold)
{
	const float *mv = OFGL_MV;
	memset(o, 0, sizeof(*o));
	o->xscale = 128;
	o->yscale = 2048;
	o->xcenter = (int)floorf(ofgl_pc_xc);
	o->ycenter = (int)lrintf(ofgl_pc_yc * 16.0f);
	o->near_clip = (int)ceilf(ofgl_pc_near * (256.0f * large));
	o->rows = 3;
	float xb = (ofgl_pc_xc - o->xcenter + 0.03125f) / 128.0f;
	float yb = (o->ycenter / 16.0f - ofgl_pc_yc + 0.03125f) / 128.0f;
	for (int j = 0; j < 4; j++)
	{
		float scale = j == 3 ? 256.0f * large : 4194304.0f * large / fold;
		float x = (mv[j * 4] * (ofgl_pc_xs / 128.0f) - mv[j * 4 + 2] * xb) * scale;
		float y = (mv[j * 4 + 1] * (ofgl_pc_ys / 128.0f) - mv[j * 4 + 2] * yb) * scale;
		float z = -mv[j * 4 + 2] * scale;
		if (!ofgl_finite(x) || !ofgl_finite(y) || !ofgl_finite(z) ||
			fabsf(x) > 2147483520.0f || fabsf(y) > 2147483520.0f || fabsf(z) > 2147483520.0f)
			return 0;
		o->matrix[0][j] = (int32_t)lrintf(x);
		o->matrix[1][j] = (int32_t)lrintf(y);
		o->matrix[2][j] = (int32_t)lrintf(z);
	}
	return 1;
}

static void
ofgl_world_prepare(void)
{
	if (ofgl_world_prepared == ofgl_world_epoch) return;
	ofgl_world_prepared = ofgl_world_epoch;
	const int guard = ofgl_guard_cv && ofgl_guard_cv->value;
	ofgl_world_guard[0] = guard ? OFGL_GUARD_X - 1.0f : -1.0f;
	ofgl_world_guard[1] = guard ? OFGL_GUARD_Y - 1.0f : -1.0f;
	const float *mv = OFGL_MV;
	for (int i = 0; i < 5; i++)
	{
		ofgl_plane_t p = ofgl_cplane[i];
		/* The four viewport planes are used for conservative surface culling.
		 * Retain the CPU's one-pixel margin. */
		if (i > 0) p.c -= (i < 3 ? OFGL_GUARD_X : OFGL_GUARD_Y) - 1.0f;
		ofgl_plane_t *out = &ofgl_world_planes[i].p;
		out->a = p.a * mv[0] - p.b * mv[1] - p.c * mv[2];
		out->b = p.a * mv[4] - p.b * mv[5] - p.c * mv[6];
		out->c = p.a * mv[8] - p.b * mv[9] - p.c * mv[10];
		out->e = p.a * mv[12] - p.b * mv[13] - p.c * mv[14] + p.e;
		ofgl_world_planes[i].x = fabsf(out->a);
		ofgl_world_planes[i].y = fabsf(out->b);
		ofgl_world_planes[i].z = fabsf(out->c);
	}

	ofgl_world_raw_matrix = ofgl_object_state(&ofgl_world_object, 1.0f, 1.0f);
	ofgl_world_object.serial = ofgl_world_epoch;
}

/* The convention also covers generic buffered world draws: flowing,
 * translucent, unlightmapped and oversized BSP polygons can share an edge with
 * a raw GPU surface. Attributes and CPU-generated clip intersections stay live. */
static int
ofgl_world_projection_enabled(void)
{
	if (!ofgl_geometry_cv || !ofgl_geometry_cv->value ||
		!OFQ2_Supports(OFQ2_CAP_GEOMETRY) || ofgl_depth_scale != 1.0f) return 0;
	ofgl_world_prepare();
	return ofgl_world_raw_matrix;
}

/* A BSP has polygons with corners off the quarter-unit grid (two in five on some
 * maps), which 0x59 cannot hold. Where the worker has the wide vertex command,
 * it takes them too, rounded to 1/256 unit: 1/50 pixel at most. 0x5D also
 * divides with six more bits, so that a corner may land 1/16 pixel beside its
 * place in 0x59: then all polygons are drawn with it, and corners placed by the
 * CPU follow. (GPU dynamic lights draw a surface a second time from words[],
 * which are 0x59's.) */
static int
ofgl_world_fine(void)
{
	return !ofgl_gpudlights_live && OFQ2_Supports(OFQ2_CAP_WIDE);
}

/* The nearest corner that the worker places, and the CPU as the worker does. */
static float
ofgl_world_nearest(int fine)
{
	return fine ? ofgl_pc_near + 0.03125f : 16.0f;
}

static inline int32_t
ofgl_world_unit(float position)
{
	return (int32_t)lrintf(position * 256.0f);
}

static int
ofgl_geometry_tri(int i0, int i1, int i2, ofgl_cvert_t *a,
	ofgl_cvert_t *b, ofgl_cvert_t *c, float tw, float th)
{
	int indices[3] = {i0, i1, i2};
	ofgl_cvert_t *verts[3] = {a, b, c};
	/* Reject backfaces before uploading their attributes. With positive Z,
	 * this homogeneous determinant has the screen-space winding sign but
	 * needs no perspective divides or viewport projections. */
	if (ofgl_cull_on)
	{
		float bx = b->x * a->z - a->x * b->z;
		float by = b->y * a->z - a->y * b->z;
		float cx = c->x * a->z - a->x * c->z;
		float cy = c->y * a->z - a->y * c->z;
		float area = (bx * cy - cx * by) * (ofgl_pc_xs * ofgl_pc_ys);
		int positive = (ofgl_cull_face == GL_FRONT) == (ofgl_front_face == GL_CCW);
		if (positive ? area <= 0.0f : area >= 0.0f) return 1;
	}
	if (!((i0 ^ i1) & 31) || !((i1 ^ i2) & 31) || !((i0 ^ i2) & 31)) return 0;
	ofgl_world_prepare();
	uint32_t uploads[3 * 8];
	unsigned count = 0;
	float xb = (ofgl_pc_xc - ofgl_world_object.xcenter + 0.03125f) / 128.0f;
	float yb = (ofgl_world_object.ycenter / 16.0f - ofgl_pc_yc + 0.03125f) / 128.0f;
	for (int k = 0; k < 3; k++)
	{
		unsigned slot = indices[k] & 31;
		if ((ofgl_gpu_slots_valid & (1u << slot)) && ofgl_gpu_slots[slot] == indices[k]) continue;
		ofgl_cvert_t *v = verts[k];
		if (!v->attrs_valid) ofgl_fetch_attrs(indices[k], tw, th, v);
		/* zi=256/z is fixed in this cache. The separate depth remains exact,
		 * including the weapon depth-range hack. Limit all derived attributes
		 * to the same magnitude allowed by the CPU's per-triangle scaling. */
		float maxst = fmaxf(1.0f, fmaxf(fabsf(v->s), fabsf(v->t)));
		if (!ofgl_finite(maxst) || !ofgl_finite(v->z) ||
			v->z < 16.0f || v->z < maxst / 32.0f || v->z > 4096.0f || maxst > 32767.0f) return 0;
		float x = (v->x * (ofgl_pc_xs / 128.0f) + v->z * xb) * 256.0f;
		float y = (-v->y * (ofgl_pc_ys / 128.0f) + v->z * yb) * 256.0f;
		if (!ofgl_finite(x) || !ofgl_finite(y) ||
			fabsf(x) > 2147483520.0f || fabsf(y) > 2147483520.0f) return 0;
		float depth = (1.0f / v->z) * (1073741824.0f * ofgl_depth_scale);
		if (depth < 1.0f) depth = 1.0f;
		else if (depth > 2147483520.0f) depth = 2147483520.0f;
		uint32_t *w = uploads + count++ * 8;
		w[0] = slot;
		w[1] = (uint32_t)(int32_t)lrintf(x);
		w[2] = (uint32_t)(int32_t)lrintf(y);
		w[3] = (uint32_t)(int32_t)lrintf(v->z * 256.0f);
		w[4] = (uint32_t)(int32_t)lrintf(v->s * 65536.0f);
		w[5] = (uint32_t)(int32_t)lrintf(v->t * 65536.0f);
		w[6] = v->rgb;
		w[7] = (uint32_t)(int32_t)lrintf(depth);
	}
	unsigned cull = ofgl_cull_on ?
		((ofgl_cull_face == GL_FRONT) == (ofgl_front_face == GL_CCW) ? 1u : 2u) : 0u;
	uint32_t triangle = (i0 & 31) | ((i1 & 31) << 5) | ((i2 & 31) << 10) | (cull << 15);
	if (!ofgl_geometry_state_ready)
	{
		if (!OFQ2_SetObjectState(&ofgl_world_object)) return 0;
		ofgl_geometry_state_ready = 1;
	}
	if (!OFQ2_DrawClipIndexed(uploads, count, triangle)) return 0;
	for (int k = 0; k < 3; k++)
	{
		unsigned slot = indices[k] & 31;
		ofgl_gpu_slots_valid |= 1u << slot;
		ofgl_gpu_slots[slot] = indices[k];
	}
	return 1;
}

/* -1 = wholly outside, 1 = wholly inside, 2 = crosses a side of the view but
 * stays in front of the near plane and inside the guard band: the walker clips
 * it, and the few triangles beyond the side cost it their setup only.
 * 0 = the CPU has to clip.
 *
 * The near plane and `count` sides, a constant: without branches between
 * them the sums of one plane fill the pauses of the others. */
static inline __attribute__((always_inline)) int
ofgl_box_sides(const float center[3], const float extent[3], const uint8_t *sides,
	const int count, float *min_z, float *max_z)
{
	const float cx = center[0], cy = center[1], cz = center[2];
	const float ex = extent[0], ey = extent[1], ez = extent[2];
	const ofgl_world_plane_t *q[5] = {ofgl_world_planes};
	float d[5], r[5], v[5], w[5];
#define OFGL_EACH(i) _Pragma("GCC unroll 5") for (int i = 0; i <= count; i++)
#define OFGL_SIDES(i) _Pragma("GCC unroll 5") for (int i = 1; i <= count; i++)
	OFGL_SIDES(i) q[i] = &ofgl_world_planes[sides[i - 1]];
	OFGL_EACH(i) { d[i] = q[i]->p.a * cx; v[i] = q[i]->p.b * cy; }
	OFGL_EACH(i) { r[i] = q[i]->x * ex; w[i] = q[i]->y * ey; }
	OFGL_EACH(i) { d[i] = d[i] + v[i]; v[i] = q[i]->p.c * cz; }
	OFGL_EACH(i) { r[i] = r[i] + w[i]; w[i] = q[i]->z * ez; }
	OFGL_EACH(i) d[i] = d[i] + v[i];
	OFGL_EACH(i) r[i] = r[i] + w[i];
	OFGL_EACH(i) d[i] = d[i] + q[i]->p.e;
	/* the farthest and the nearest point of the box */
	OFGL_EACH(i) { v[i] = d[i] + r[i]; w[i] = d[i] - r[i]; }
	const float near_z = w[0] + ofgl_pc_near;
	*min_z = near_z;
	*max_z = v[0] + ofgl_pc_near;
	int outside = v[0] < 0.0f;
	OFGL_SIDES(i) outside |= v[i] < 0.0f;
	if (outside) return -1;
	int crosses = 0;
	OFGL_SIDES(i) crosses |= w[i] < 0.0f;
	if (w[0] < 0.0f) return 0;
	if (!crosses) return 1;
	int beyond = 0;
	const float band = fminf(ofgl_band_near + OFGL_BAND_SLOPE * near_z, ofgl_world_band);
	const float guard[2] = {fmaxf(band, ofgl_world_guard[0]) * near_z,
		fmaxf(band, ofgl_world_guard[1]) * near_z};
	OFGL_SIDES(i) beyond |= (w[i] < 0.0f) & (w[i] + guard[sides[i - 1] > 2] < 0.0f);
	return beyond ? 0 : 2;
#undef OFGL_EACH
#undef OFGL_SIDES
}

/* known: bits as in OFGL_DrawWorldPolys, sides that need no test. */
static int OF_FASTTEXT
ofgl_box_bounds(const float center[3], const float extent[3], unsigned known,
	float *min_z, float *max_z)
{
	/* The planes of the other sides, 1 left, 2 right, 3 top, 4 bottom, behind
	 * their number. */
	static const uint8_t others[16][5] = {
		{4, 1, 2, 3, 4}, {3, 2, 3, 4}, {3, 1, 3, 4}, {2, 3, 4},
		{3, 1, 2, 3}, {2, 2, 3}, {2, 1, 3}, {1, 3},
		{3, 1, 2, 4}, {2, 2, 4}, {2, 1, 4}, {1, 4},
		{2, 1, 2}, {1, 2}, {1, 1}, {0}};
	const uint8_t *sides = others[known & 15u];
	switch (sides[0])
	{
	case 0: return ofgl_box_sides(center, extent, sides + 1, 0, min_z, max_z);
	case 1: return ofgl_box_sides(center, extent, sides + 1, 1, min_z, max_z);
	case 2: return ofgl_box_sides(center, extent, sides + 1, 2, min_z, max_z);
	case 3: return ofgl_box_sides(center, extent, sides + 1, 3, min_z, max_z);
	default: return ofgl_box_sides(center, extent, others[0] + 1, 4, min_z, max_z);
	}
}

static int
ofgl_world_bounds(const ofgl_world_poly_t *poly, unsigned known, float *min_z, float *max_z)
{
	return ofgl_box_bounds(poly->center, poly->extent, known, min_z, max_z);
}

static int
ofgl_draw_bounds_region(void)
{
	float min_z, max_z;
	ofgl_world_prepare();
	return ofgl_box_bounds(ofgl_draw_center, ofgl_draw_extent, 0, &min_z, &max_z);
}

/* Luxel offsets of a surface for the lightmap unit (see "per-pixel
 * lightmaps"). The lightmap coordinate L (verts 5, 6, page units) and the
 * texture coordinate (verts 3, 4) are both affine in the same U, so
 * L * 2048 * r - s * tw is one constant for every vertex when r is the
 * texture's stored/original scale. Accept r = 2^k only, checked on every
 * vertex. */
static void
ofgl_world_lm_params(ofgl_world_poly_t *p, float tw, float th)
{
	const float *v = p->verts;
	float ds = 0.0f, dt = 0.0f, rs, rt, r, cs, ct;
	int is = 0, it = 0, k;

	p->lm_shift = -1;
	for (int i = 1; i < p->count; i++)
	{
		float a = fabsf(v[i * 7 + 5] - v[5]), b = fabsf(v[i * 7 + 6] - v[6]);
		if (a > ds) { ds = a; is = i; }
		if (b > dt) { dt = b; it = i; }
	}
	if (!(ds > 1.0e-4f) || !(dt > 1.0e-4f)) return;
	rs = (v[is * 7 + 3] - v[3]) * tw / ((v[is * 7 + 5] - v[5]) * 2048.0f);
	rt = (v[it * 7 + 4] - v[4]) * th / ((v[it * 7 + 6] - v[6]) * 2048.0f);
	if (!ofgl_finite(rs) || !ofgl_finite(rt) || !(rs > 0.1f) || !(rt > 0.1f)) return;
	k = (int)lrintf(log2f(rs));
	if (k < -3 || k > 3 || k != (int)lrintf(log2f(rt))) return;
	r = ldexpf(1.0f, k);
	if (fabsf(rs - r) > 0.01f * r || fabsf(rt - r) > 0.01f * r) return;
	cs = v[5] * 2048.0f * r - v[3] * tw;
	ct = v[6] * 2048.0f * r - v[4] * th;
	if (!ofgl_finite(cs) || !ofgl_finite(ct) || fabsf(cs) > 1.0e6f || fabsf(ct) > 1.0e6f) return;
	for (int i = 1; i < p->count; i++)
	{
		if (fabsf(v[i * 7 + 5] * 2048.0f * r - v[i * 7 + 3] * tw - cs) > 0.125f ||
			fabsf(v[i * 7 + 6] * 2048.0f * r - v[i * 7 + 4] * th - ct) > 0.125f)
			return;
	}
	p->lm_cs = (int32_t)lrintf(cs);
	p->lm_ct = (int32_t)lrintf(ct);
	p->lm_shift = 4 + k;
}

/* The 0x66 offsets of a surface whose words[] are rebased, in lightmap
 * page `block` of the mirror. 16-bit sums: the unit wraps them the same way. */
static inline uint32_t
ofgl_world_face(const ofgl_world_poly_t *p, int block)
{
	uint32_t s_add = (uint32_t)(p->lm_cs + p->base_s);
	uint32_t t_add = (uint32_t)(p->lm_ct + p->base_t) +
		((uint32_t)block * OFGL_LM_DIM << p->lm_shift);
	return ((t_add & 0xffffu) << 16) | (s_add & 0xffffu);
}

static void __attribute__((noinline))
ofgl_world_retexture(ofgl_world_poly_t *p, float tw, float th);

static inline void
ofgl_world_texcoords(ofgl_world_poly_t *p, float tw, float th)
{
	if (p->tex_w != (int)tw || p->tex_h != (int)th)
		ofgl_world_retexture(p, tw, th);
}

static void
ofgl_world_retexture(ofgl_world_poly_t *p, float tw, float th)
{
	{
		p->tex_w = (uint16_t)tw; p->tex_h = (uint16_t)th;
		float bs = p->verts[3], bt = p->verts[4], hs = bs, ht = bt;
		for (int i = 1; i < p->count; i++)
		{
			bs = fminf(bs, p->verts[i * 7 + 3]); hs = fmaxf(hs, p->verts[i * 7 + 3]);
			bt = fminf(bt, p->verts[i * 7 + 4]); ht = fmaxf(ht, p->verts[i * 7 + 4]);
		}
		/* As near to 0 on both sides as whole repeats allow: the worker's
		 * precision goes with the square of the largest coordinate. */
		bs = ceilf((bs + hs) * 0.5f - 0.5f) * tw; bt = ceilf((bt + ht) * 0.5f - 0.5f) * th;
		p->base_s = (int32_t)bs; p->base_t = (int32_t)bt;
		ofgl_world_lm_params(p, tw, th);
		p->max_st = 1.0f;
		for (int i = 0; i < p->count; i++)
		{
			float s = p->verts[i * 7 + 3] * tw - bs;
			float t = p->verts[i * 7 + 4] * th - bt;
			const float larger = fmaxf(fabsf(s), fabsf(t));
			if (!ofgl_finite(s) || !ofgl_finite(t) || larger > 32767.0f)
			{
				p->raw_ok = 0;
				continue;
			}
			p->words[i * 5 + 3] = (uint32_t)(int32_t)lrintf(s * 65536.0f);
			p->words[i * 5 + 4] = (uint32_t)(int32_t)lrintf(t * 65536.0f);
			if (larger > p->max_st) p->max_st = larger;
		}
		p->words_serial++;
	}
}

static int
ofgl_world_lit_shift(ofgl_world_poly_t *p, float tw, float th)
{
	ofgl_world_texcoords(p, tw, th);
	return p->lm_shift;
}

/* Vertex colours of words[] (after ofgl_world_texcoords). */
static void
ofgl_world_colours(ofgl_world_poly_t *p)
{
	/* Lit by the unit: white vertices, whatever the page holds (-3 is that
	 * mode's own key, so leaving it recolours from the page again). */
	int block = ofgl_lmu_draw ? -3 : -1;
	const uint16_t *page = NULL;
	uint16_t colour = 0xffff;
	if (ofgl_lm_active && !ofgl_lmu_draw)
	{
		block = p->lm_home;
		if (block < 0 || !(page = ofgl_lm[block]))
		{
			block = ofgl_lm_index(ofgl_tex_bound[1]);
			page = ofgl_lm_cur;
		}
	}
	if (block == -1 && !ofgl_tint_active &&
		!(ofgl_tex2d_enabled && ofgl_texenv_mode(0) == GL_REPLACE))
	{
		colour = ofgl_rgba_to_565(((uint32_t)(ofgl_cur_color[0] * 255.0f) & 255) |
			(((uint32_t)(ofgl_cur_color[1] * 255.0f) & 255) << 8) |
			(((uint32_t)(ofgl_cur_color[2] * 255.0f) & 255) << 16));
	}
	uint32_t version = block >= 0 ? ofgl_lm_version[block] : colour;
	if (p->lm_block != block || p->light_version != version)
	{
		p->lm_block = block; p->light_version = version;
		uint32_t changed = 0;
		for (int i = 0; i < p->count; i++)
		{
			uint16_t rgb = block >= 0 ? page[p->light_index[i]] : colour;
			uint32_t word = (p->words[i * 5 + 2] & 65535u) | ((uint32_t)rgb << 16);
			changed |= word ^ p->words[i * 5 + 2];
			p->words[i * 5 + 2] = word;
		}
		/* A page version covers every surface on the page: rebuild the
		 * command list only when this surface's own colours changed. */
		if (changed)
			p->words_serial++;
	}
}

/* The polygon as wide vertices. */
static uint32_t *
ofgl_world_fine_words(const ofgl_world_poly_t *p, uint32_t *restrict w)
{
	const float *v = p->verts;
	const uint32_t *r = p->words;
	for (unsigned i = 0, n = p->count; i < n; i++, v += 7, r += 5, w += 6)
	{
		uint32_t rgb = r[2] & 0xffff0000u, s = r[3], t = r[4];
		int32_t x = ofgl_world_unit(v[0]), y = ofgl_world_unit(v[1]), z = ofgl_world_unit(v[2]);
		w[0] = rgb | i;
		w[1] = (uint32_t)x; w[2] = (uint32_t)y; w[3] = (uint32_t)z;
		w[4] = s; w[5] = t;
	}
	return w;
}

static uint32_t *
ofgl_world_fan_words(unsigned n, unsigned cull, uint32_t *w)
{
	for (unsigned i = 1; i + 1 < n; i++)
	{
		*w++ = 0x5b000001u;
		*w++ = (i << 5) | ((i + 1) << 10) | (cull << 15);
	}
	return w;
}

/* Stream the fan. */
static int
ofgl_world_stream(const ofgl_world_poly_t *p, unsigned cull, int fine)
{
	if (!fine) return OFQ2_DrawGeometryFan(p->words, p->count, cull);
	uint32_t *w = OFQ2_WideBatchBegin(p->count, p->count - 2u);
	if (!w) return 0;
	ofgl_world_fan_words(p->count, cull, ofgl_world_fine_words(p, w));
	OFQ2_WideBatchCommit();
	return 1;
}

/* Draw the fan from its command list. The list holds exactly the words
 * ofgl_world_stream would send, so the GPU does the same work. A list that is
 * out of date is rewritten only when no earlier fetch of it can still be in
 * flight; otherwise this draw streams the words. */
static int
ofgl_world_fetch(ofgl_world_poly_t *p, unsigned cull, int lit, uint32_t face, int fine)
{
	uint32_t key = (p->words_serial << 5) | (fine ? 16u : 0u) | (lit ? 8u : 0u) | 4u | cull;
	unsigned n = (unsigned)p->count, words = ofgl_world_packet_words(p->count, fine);

	if (!p->packet || !OFQ2_Supports(OFQ2_CAP_INDEXED_FETCH) ||
		!OFQ2_Supports(OFQ2_CAP_GEOMETRY_WORKER))
	{
		return 0;
	}
	if (p->packet_key != key || (lit && p->packet_face != face))
	{
		if (p->packet_key && (int32_t)(p->packet_frame - ofgl_done_id) > 0)
		{
			return 0;	/* an earlier fetch may be in flight */
		}
		p->packet[0] = 0x66000001u;
		p->packet[1] = face;
		uint32_t *w = p->packet + 2;
		if (fine)
		{
			*w++ = 0x5d000000u | (6u * n);
			w = ofgl_world_fine_words(p, w);
		}
		else
		{
			*w++ = 0x59000000u | (5u * n);
			memcpy(w, p->words, n * 5u * sizeof(uint32_t));
			w += n * 5u;
		}
		ofgl_world_fan_words(n, cull, w);
		OFQ2_CacheClean(p->packet, (2u + words) * sizeof(uint32_t));
		p->packet_key = key;
		p->packet_face = face;
	}
	if (!OFQ2_DrawCommandList(lit ? p->packet : p->packet + 2, lit ? 2u + words : words))
	{
		return 0;
	}
	if (lit)
		OFQ2_LightmapFaceListed(face);
	p->packet_frame = ofgl_frame_id;
	return 1;
}

/* The worker's fixed reciprocal must retain enough UV precision before its
 * common attribute normalization and plane setup. Large texture spans or
 * steep depth ratios keep the adaptive CPU attribute path. */
static int
ofgl_world_precision(int region, float max_st, float min_z, float max_z)
{
	float span = max_st + 1.0f;
	/* The error of the rounded gradients grows with the distance from the
	 * anchor corner, which can be twice as far away in the guard band. (With
	 * wide vertices every polygon gets the limit of those inside: the CPU's
	 * triangles are scaled one bit better at most, not better by the ratio.) */
	return span * span * max_z <= (region == 1 ? 262144.0f : 131072.0f) * min_z;
}

#include "of_world_edge.h"
#include "of_tested.h"

/* The state for a polygon of the world within a draw */
static void
ofgl_world_state(const ofq2_texture_t *tex, int depth, const ofgl_rect_t *patch)
{
	const ofgl_rect_t view = {(short)ofgl_vp_x, (short)ofgl_vp_y, (short)(ofgl_vp_x + ofgl_vp_w), (short)(ofgl_vp_y + ofgl_vp_h)};
	const ofgl_rect_t *r = patch ? patch : &view;
	ofgl_solid_now = depth;
	ofgl_patch = patch;
	if (depth == OFGL_DEPTH_GL ||
		!OFQ2_ChangeTriState(tex, depth == OFGL_DEPTH_NONE ? OFQ2_PARAM_Z_NONE : OFQ2_PARAM_Z_WRITE_ZI,
			r->x0, r->x1, r->y0, r->y1))
		ofgl_setup_tri_state(tex, 255);
}

int
OFGL_WorldMixed(const unsigned short *textures, int count, int switches)
{
	int memory = -1;
	/* The lightmap unit's state depends on the texture, too. */
	if (ofgl_shader_live) return 0;
	if (!OFQ2_HasFastTexMem() || !ofgl_3d_tex_bytes) return 1;
	for (int i = 0; i < count; i++)
	{
		const ofgl_tex_t *t = &ofgl_tex[textures[i]];
		const int now = t->gtex_valid ? (int)(t->gtex.flags & 1u) : 1;	/* _OF_TEX_FAST */
		switches -= memory >= 0 && now != memory;
		memory = now;
	}
	return switches >= 0;
}

static void
ofgl_draw_world(ofgl_world_poly_t *const *polys, const unsigned short *textures, int count)
{
	const ofq2_texture_t *tex;
	float tw, th;
	if (count < 1 || !ofgl_draw_enabled(OFGL_DRAW_INDEXED)) return;
	OFGL_SetWorldDraw(1);
	ofgl_lmu_hint = (ofgl_world_poly_t *)((uintptr_t)polys[0] & ~(uintptr_t)15);
	const int by_poly = ofgl_solid_depth == OFGL_DEPTH_WORLD;
	ofgl_rect_t patch[OFGL_PATCHES];
	int patches = 0, texture = textures ? textures[0] : 0;
	if (by_poly) ofgl_solid_now = OFGL_DEPTH_NONE;
	if (!ofgl_begin3d(&tex, &tw, &th)) return;
	ofgl_world_prepare();
	ofgl_indexed_geometry = 0;
	int geometry = ofgl_batch_world && !ofgl_blend_on;
	const int fetch = ofgl_world_fetch_cv && ofgl_world_fetch_cv->value;
	const int fine = ofgl_batch_world == 2;
	const float nearest = ofgl_world_nearest(fine);
	unsigned cull = ofgl_cull_on ?
		((ofgl_cull_face == GL_FRONT) == (ofgl_front_face == GL_CCW) ? 1u : 2u) : 0u;
	/* Luxels sent since the last lit batch must reach these draws. */
	if (ofgl_lmu_batch)
		ofgl_lmu_flush();
	for (int n = 0; n < count; n++)
	{
		ofgl_world_poly_t *p = (ofgl_world_poly_t *)((uintptr_t)polys[n] & ~(uintptr_t)15);
		float min_z = 0.0f, max_z = 0.0f;
		int inside = ofgl_world_bounds(p, (uintptr_t)polys[n] & 15, &min_z, &max_z);
		if (inside < 0) continue;
		if (textures && textures[n] != texture)
		{
			int scale;
			texture = textures[n];
			tex = ofgl_batch_tex = ofgl_texture(texture, &scale);
			tw = (float)tex->width; th = (float)tex->height;
			ofgl_inv_tw = 1.0f / tw; ofgl_inv_th = 1.0f / th;
			OFQ2_TexBindDomain(tex);
			if (scale != ofgl_batch_scale)
			{
				ofgl_batch_scale = scale;
				ofgl_select_shader();
			}
			ofgl_vmemo_new_batch();
			if (!by_poly) ofgl_setup_tri_state(tex, 255);
		}
		if (by_poly)
		{
			const int depth = ofgl_tested_depth(p, patch, &patches);
			if (!patches) ofgl_world_state(tex, depth, NULL);
		}
		ofgl_world_texcoords(p, tw, th);
		if (ofgl_lmu_batch)
		{
			/* Every surface of the batch shares its texture, so the luxel
			 * ratio (and shift) normally agrees with the first one. */
			int lit = p->lm_shift == ofgl_lmu_shift;
			if (lit != ofgl_lmu_draw)
				ofgl_lmu_select(lit);
		}
		ofgl_world_colours(p);
		int page = p->lm_home >= 0 ? p->lm_home : ofgl_lmu_block;
		uint32_t face = ofgl_lmu_draw ? ofgl_world_face(p, page) : 0u;
		/* First where its depth matters, for the depth; then all of it. (The
		 * colours of a clipped line can be off by one step.) */
		for (int part = patches; part >= 0; part--)
		{
		if (patches)
			ofgl_world_state(tex, part ? OFGL_DEPTH_WRITE : OFGL_DEPTH_NONE, part ? &patch[part - 1] : NULL);
		/* The raw path has fixed zi=256/z. Bound s*zi and t*zi below the
		 * derive saturation threshold. */
		if (geometry && inside && (fine ? p->raw_ok : p->raw_ok == 1) &&
			min_z >= nearest && max_z <= 4096.0f &&
			min_z >= p->max_st / 32.0f &&
			ofgl_world_precision(fine ? 1 : inside, p->max_st, min_z, max_z) &&
			(ofgl_geometry_state_ready || OFQ2_SetObjectState(&ofgl_world_object)) &&
			((fetch && ofgl_world_fetch(p, cull, ofgl_lmu_draw, face, fine)) ||
				((!ofgl_lmu_draw || face == ofgl_lmu_face || OFQ2_LightmapFace(face)) &&
					ofgl_world_stream(p, cull, fine))))
		{
			if (ofgl_lmu_draw)
				ofgl_lmu_face = face;
			/* Matrix state survives both fan and CPU triangle commands.
			 * All surfaces in this batch share it; compare/arm only once. */
			ofgl_geometry_state_ready = 1;
			if (ofgl_gpudlights_live)
				p->raw_frame = ofgl_frame_id;
			continue;
		}
		if (geometry && fine && p->raw_ok && p->count <= OFGL_CUT_VERTS && !ofgl_lmu_draw)
		{
			if (ofgl_draw_enabled(OFGL_DRAW_CLIPPED)) ofgl_world_cut(p, cull, tw, th);
			continue;
		}
		if (ofgl_lmu_draw)
		{
			/* CPU triangles rebase per triangle: emit_ctri adds it. */
			ofgl_lmu_tri = 1;
			ofgl_lmu_cs = p->lm_cs;
			ofgl_lmu_ct = p->lm_ct + (int32_t)((uint32_t)page * OFGL_LM_DIM << p->lm_shift);
		}

		ofgl_world_edge(p, inside == 1, tw, th);
		ofgl_lmu_tri = 0;
		}
	}
	ofgl_lmu_draw = ofgl_lmu_batch = ofgl_lmu_tri = 0;
	if (by_poly)
	{
		ofgl_solid_now = -1;
		ofgl_patch = NULL;
	}
	ofgl_end3d();
}

void
OFGL_DrawWorldPolys(ofgl_world_poly_t *const *polys, int count)
{
	ofgl_draw_world(polys, NULL, count);
}

void
OFGL_DrawWorldMixed(ofgl_world_poly_t *const *polys, const unsigned short *textures, int count)
{
	ofgl_draw_world(polys, textures, count);
}

/* ---- GPU dynamic lights ----------------------------------------------------
 *
 * gl1 adds a dynamic light to the lightmap as (rad - d) * colour (lightmap
 * units, 0..255) for d < rad - 64, rad = intensity - plane distance, d the
 * distance from the light's foot on the surface plane (R_AddDynamicLights).
 * Here the lightmaps stay static and each light is a second pass over the
 * surfaces it marks: a radial falloff texture f = 1 - r/R (zero border,
 * clamped coordinates) mapped so R = rad around the light's foot, times the
 * vertex colour (the surface texture's mean colour x rad / (255 x scale)),
 * times the light colour (TINT), x2/x4, added to the framebuffer (0x60 blend
 * ADD, depth EQUAL, no depth write). That is the mean texel x the light gl1
 * would add, (rad - d) * colour / 255, except: the add is not multiplied by
 * each texel (flat over the texture's detail), it ramps to zero at d = rad
 * instead of stopping at 64, it skips the lightmap's clamp at 255, and its
 * shape is circular rather than gl1's octagon. Each surface is drawn the
 * way the opaque pass drew it (raw worker fan or CPU triangles), so the depth
 * of every pixel matches exactly. */
#define OFGL_DL_TEX 64
static ofq2_texture_t ofgl_falloff_tex;
static int ofgl_falloff_ready;
static uint16_t ofgl_falloff_texels[OFGL_DL_TEX * OFGL_DL_TEX];

static void
ofgl_ensure_falloff_tex(void)
{
	if (ofgl_falloff_ready)
		return;
	for (int y = 0; y < OFGL_DL_TEX; y++)
	for (int x = 0; x < OFGL_DL_TEX; x++)
	{
		float dx = (float)x + 0.5f - OFGL_DL_TEX / 2, dy = (float)y + 0.5f - OFGL_DL_TEX / 2;
		float f = 1.0f - sqrtf(dx * dx + dy * dy) / (OFGL_DL_TEX / 2 - 1);
		uint16_t c = 0;
		if (f > 0.0f && x > 0 && y > 0 && x < OFGL_DL_TEX - 1 && y < OFGL_DL_TEX - 1)
		{
			unsigned r = (unsigned)lrintf(f * 31.0f), g = (unsigned)lrintf(f * 63.0f);
			c = (uint16_t)((r << 11) | (g << 5) | r);
		}
		ofgl_falloff_texels[y * OFGL_DL_TEX + x] = c;
	}
	OFQ2_TexCreate(&ofgl_falloff_tex, ofgl_falloff_texels, OFGL_DL_TEX, OFGL_DL_TEX,
		sizeof(ofgl_falloff_texels));
	ofgl_falloff_ready = 1;
}

void
OFGL_DrawDynamicLight(const float origin[3], const float color[3],
	float intensity, const ofgl_dlight_surface_t *surfaces, int count)
{
	const ofq2_texture_t *tex;
	float tw, th;
	int scale = 2, any = 0;
	float amp_max = 0.0f;

	if (!ofgl_gpudlights_live || !surfaces || count < 1 || !origin || !color ||
		!ofgl_draw_enabled(OFGL_DRAW_INDEXED))
		return;
	/* Surfaces it reaches at all, and whether any texture lacks intensity. */
	for (int n = 0; n < count; n++)
	{
		const ofgl_dlight_surface_t *ds = &surfaces[n];
		float fdist = DotProduct(origin, ds->normal) - ds->dist;
		if (!ds->poly || intensity - fabsf(fdist) < 64.0f)
			continue;
		any = 1;
		float a = (intensity - fabsf(fdist)) / 510.0f *
			((ds->texnum > 0 && ds->texnum < OFGL_MAX_TEX && ofgl_tex[ds->texnum].unscaled) ?
				(float)ofgl_intensity_scale() : 1.0f);
		if (a > amp_max) amp_max = a;
	}
	/* x2 keeps the vertex colour (the amplitude) at twice the precision of
	 * x4; x4 only when a surface needs more than x2 can carry. */
	if (amp_max > 1.0f)
		scale = 4;
	if (!any)
		return;
	ofgl_ensure_falloff_tex();
	{
		float c[3];
		for (int i = 0; i < 3; i++)
			c[i] = color[i] < 0.0f ? 0.0f : color[i] > 1.0f ? 1.0f : color[i];
		ofgl_dl_tint = (uint16_t)(((unsigned)lrintf(c[0] * 31.0f) << 11) |
			((unsigned)lrintf(c[1] * 63.0f) << 5) | (unsigned)lrintf(c[2] * 31.0f));
	}
	ofgl_dl_scale = scale;
	ofgl_dl_pass = 1;
	OFGL_SetWorldDraw(1);
	ofgl_tex_hint = &ofgl_falloff_tex;
	ofgl_vcolor_hint = 1;
	if (!ofgl_begin3d(&tex, &tw, &th))
	{
		ofgl_dl_pass = 0;
		return;
	}
	uint32_t previous = OFQ2_SetFragmentControl(0x80u | (2u << 3) | 2u | (255u << 8));
	ofgl_world_prepare();
	ofgl_indexed_geometry = 0;
	unsigned cull = ofgl_cull_on ?
		((ofgl_cull_face == GL_FRONT) == (ofgl_front_face == GL_CCW) ? 1u : 2u) : 0u;
	ofgl_array_t saved = ofgl_va_vertex;
	for (int n = 0; n < count; n++)
	{
		const ofgl_dlight_surface_t *ds = &surfaces[n];
		ofgl_world_poly_t *p = ds->poly;
		const float *nrm = ds->normal;
		float fdist = DotProduct(origin, nrm) - ds->dist;
		float rad = intensity - fabsf(fdist), min_z = 0.0f, max_z = 0.0f;
		if (!p || rad < 64.0f)
			continue;
		int cached = p->dl_verts_frame == ofgl_frame_id && ofgl_dl_pool_frame == ofgl_frame_id;
		int raw = p->raw_frame == ofgl_frame_id;
		/* Drawn by neither path this frame: outside the view. */
		if (!cached && !raw)
			continue;
		int inside = cached ? p->dl_inside : 1;
		/* An orthonormal basis of the plane, around the light's foot. */
		float foot[3], e1[3], e2[3], a[3] = {0, 0, 0}, k = (OFGL_DL_TEX / 2 - 1) / rad;
		for (int i = 0; i < 3; i++) foot[i] = origin[i] - nrm[i] * fdist;
		a[fabsf(nrm[0]) < 0.9f ? 0 : 1] = 1.0f;
		CrossProduct(nrm, a, e1);
		VectorNormalize(e1);
		CrossProduct(nrm, e1, e2);
		/* mean texel x rad / 255, divided by the material scale */
		uint16_t mean = (ds->texnum > 0 && ds->texnum < OFGL_MAX_TEX) ?
			ofgl_tex[ds->texnum].mean565 : 0xffffu;
		float amp = rad / (255.0f * (float)scale) *
			((ds->texnum > 0 && ds->texnum < OFGL_MAX_TEX && ofgl_tex[ds->texnum].unscaled) ?
				(float)ofgl_intensity_scale() : 1.0f);
		unsigned cr = (unsigned)lrintf((float)(mean >> 11) * amp);
		unsigned cg = (unsigned)lrintf((float)((mean >> 5) & 63) * amp);
		unsigned cb = (unsigned)lrintf((float)(mean & 31) * amp);
		uint16_t rgb = (uint16_t)(((cr > 31 ? 31 : cr) << 11) | ((cg > 63 ? 63 : cg) << 5) |
			(cb > 31 ? 31 : cb));
		if (!rgb)
			continue;
		float st[OFGL_WORLD_VERTS][2];
		for (int i = 0; i < p->count; i++)
		{
			const float *v = p->verts + 7 * i;
			float d[3] = {v[0] - foot[0], v[1] - foot[1], v[2] - foot[2]};
			st[i][0] = OFGL_DL_TEX / 2 + DotProduct(d, e1) * k;
			st[i][1] = OFGL_DL_TEX / 2 + DotProduct(d, e2) * k;
		}
		(void)min_z; (void)max_z;
		if (raw && (ofgl_geometry_state_ready || OFQ2_SetObjectState(&ofgl_world_object)))
		{
			/* The opaque pass took the raw worker: same positions, same
			 * fan, so the same depth. */
			uint32_t words[OFGL_WORLD_VERTS * 5];
			for (int i = 0; i < p->count; i++)
			{
				words[i * 5] = p->words[i * 5];
				words[i * 5 + 1] = p->words[i * 5 + 1];
				words[i * 5 + 2] = (p->words[i * 5 + 2] & 0xffffu) | ((uint32_t)rgb << 16);
				words[i * 5 + 3] = (uint32_t)(int32_t)lrintf(st[i][0] * 65536.0f);
				words[i * 5 + 4] = (uint32_t)(int32_t)lrintf(st[i][1] * 65536.0f);
			}
			ofgl_geometry_state_ready = 1;
			if (OFQ2_DrawGeometryFan(words, (unsigned)p->count, cull))
				continue;
		}
		if (!cached)
			continue;
		ofgl_cvert_t verts[OFGL_WORLD_VERTS];
		memcpy(verts, ofgl_dl_pool + p->dl_verts, (size_t)p->count * sizeof(verts[0]));
		(void)inside;
		for (int i = 0; i < p->count; i++)
		{
			verts[i].s = st[i][0];
			verts[i].t = st[i][1];
			verts[i].rgb = rgb;
			verts[i].a = 255;
			verts[i].attrs_valid = 1;
		}
		for (int i = 1; i + 1 < p->count; i++)
			ofgl_cached_tri(0, i, i + 1, &verts[0], &verts[i], &verts[i + 1], tw, th);
	}
	ofgl_va_vertex = saved;
	ofgl_dl_pass = 0;
	if (previous != ~0u)
		OFQ2_SetFragmentControl(previous);
	ofgl_shader_key[0] = 0;	/* the next batch re-selects its material */
	ofgl_end3d();
}

/* Stream 3D triangles (vtx size 3). idx==NULL => sequential (glDrawArrays). */
static void
ofgl_draw_tris_3d(const GLushort *idx, int count)
{
	const ofq2_texture_t *tex;
	float tw, th;
	int g;

	if (count < 3 || !ofgl_draw_enabled(OFGL_DRAW_INDEXED) ||
		!ofgl_begin3d(&tex, &tw, &th))
	{
		return;
	}
	for (g = 0; g + 3 <= count; g += 3)
	{
		ofgl_tri3d(idx ? idx[g + 0] : g + 0, idx ? idx[g + 1] : g + 1,
			idx ? idx[g + 2] : g + 2, tw, th);
	}
	ofgl_end3d();
}

/* Optional geometry-engine requests keep their original staged source ABI.
 * The setting cannot change between buffer construction and immediate apply. */
int
OFGL_AliasPositionsEnabled(void)
{
	/* Aliases retain CPU projection until indexed hardware and CPU fallback
	 * share one convention; raw world offload does not require seam copies. */
	return 1;
}

/* Alias models on the geometry worker (0x5D, standard os30). The CPU packs
 * each model-space vertex once (six words) and the GPU transforms, projects,
 * culls and sets up every triangle, instead of the CPU projecting each vertex
 * and sending an 18-word 0x4E per front-facing triangle. All or nothing per
 * draw: a model that needs clipping, the weapon's depth hack, varying
 * translucency or attributes outside the worker's precision keeps the CPU
 * path, so the two projection conventions never meet inside one mesh. */
#define OFGL_ALIAS_GPU_VERTS 4096
static uint32_t ofgl_alias_words[OFGL_ALIAS_GPU_VERTS][6];

/* The packet split depends only on a mesh's index list, which is immutable
 * while its model is loaded: build it once. A plan matches by address,
 * length and a hash of every index, so a later mesh at a reused address
 * cannot pick up a stale plan. Layout of `data`: the mesh's distinct vertex
 * ids, then per packet {nverts, ntris, nverts vertex ids, ntris slot words}. */
typedef struct
{
	const unsigned short *indices;
	int count;
	uint32_t hash;
	uint16_t nuniq, npackets;
	uint16_t *data;
} ofgl_alias_plan_t;
#define OFGL_ALIAS_PLANS 64
static ofgl_alias_plan_t ofgl_alias_plans[OFGL_ALIAS_PLANS];
static unsigned ofgl_alias_plan_next;

static void
ofgl_alias_plans_free(void)
{
	for (int i = 0; i < OFGL_ALIAS_PLANS; i++)
		free(ofgl_alias_plans[i].data);
	memset(ofgl_alias_plans, 0, sizeof(ofgl_alias_plans));
	ofgl_alias_plan_next = 0;
}

static uint32_t
ofgl_alias_hash(const unsigned short *indices, int count)
{
	uint32_t h = 2166136261u ^ (uint32_t)count;
	for (int i = 0; i < count; i++)
		h = (h ^ indices[i]) * 16777619u;
	return h;
}

static const ofgl_alias_plan_t *
ofgl_alias_plan(const unsigned short *indices, int count)
{
	static uint16_t tmp[OFGL_ALIAS_GPU_VERTS + 65536 / 3 * 4 + 1024];
	static uint32_t seen[OFGL_ALIAS_GPU_VERTS], member[OFGL_ALIAS_GPU_VERTS], mark;
	static uint8_t slot[OFGL_ALIAS_GPU_VERTS];
	uint32_t hash = ofgl_alias_hash(indices, count);
	for (int i = 0; i < OFGL_ALIAS_PLANS; i++)
	{
		ofgl_alias_plan_t *p = &ofgl_alias_plans[i];
		if (p->indices == indices && p->count == count && p->data)
		{
			if (p->hash == hash) return p;
			free(p->data);
			p->data = NULL;
		}
	}
	if (count > 65535 || count < 3) return NULL;
	if (++mark == 0)
	{
		memset(seen, 0, sizeof(seen));
		memset(member, 0, sizeof(member));
		mark = 1;
	}
	unsigned n = 0, nuniq = 0, npackets = 0;
	for (int g = 0; g < count; g++)
	{
		unsigned i = indices[g];
		if (i >= OFGL_ALIAS_GPU_VERTS) return NULL;
		if (seen[i] != mark) { seen[i] = mark; tmp[n++] = (uint16_t)i; nuniq++; }
	}
	/* Greedy packets in index order: a triangle joins the open packet while
	 * its new vertices fit the worker's 32 slots. Member tags are unique per
	 * packet (mark grows), so no clearing is needed between packets. */
	unsigned nverts = 0, ntris = 0;
	uint16_t verts[32], tris[OFQ2_WIDE_BATCH_TRIANGLES];
	uint32_t packet = 0;
	for (int g = 0; g + 3 <= count + 3; g += 3)
	{
		int last = g + 3 > count;
		unsigned v[3] = {0, 0, 0}, need = 0;
		if (!last)
		{
			v[0] = indices[g]; v[1] = indices[g + 1]; v[2] = indices[g + 2];
			/* Shared indices have zero area; the CPU path rejects them too. */
			if (v[0] == v[1] || v[1] == v[2] || v[0] == v[2]) continue;
			for (int k = 0; k < 3; k++) need += !packet || member[v[k]] != packet;
		}
		if (ntris && (last || nverts + need > 32 || ntris == OFQ2_WIDE_BATCH_TRIANGLES))
		{
			if (n + 2 + nverts + ntris > sizeof(tmp) / sizeof(tmp[0])) return NULL;
			tmp[n++] = (uint16_t)nverts; tmp[n++] = (uint16_t)ntris;
			memcpy(tmp + n, verts, nverts * sizeof(verts[0])); n += nverts;
			memcpy(tmp + n, tris, ntris * sizeof(tris[0])); n += ntris;
			npackets++;
			nverts = ntris = 0;
			packet = 0;
		}
		if (last) break;
		if (!packet)
		{
			if (++mark == 0) return NULL;	/* wrapped: rebuild next draw */
			packet = mark;
		}
		uint16_t tri = 0;
		for (int k = 0; k < 3; k++)
		{
			if (member[v[k]] != packet)
			{
				member[v[k]] = packet;
				slot[v[k]] = (uint8_t)nverts;
				verts[nverts++] = (uint16_t)v[k];
			}
			tri |= (uint16_t)(slot[v[k]] << (5 * k));
		}
		tris[ntris++] = tri;
	}
	if (!npackets) return NULL;
	uint16_t *data = malloc(n * sizeof(*data));
	if (!data) return NULL;
	memcpy(data, tmp, n * sizeof(*data));
	ofgl_alias_plan_t *p = &ofgl_alias_plans[ofgl_alias_plan_next];
	ofgl_alias_plan_next = (ofgl_alias_plan_next + 1) % OFGL_ALIAS_PLANS;
	free(p->data);
	p->indices = indices; p->count = count; p->hash = hash;
	p->nuniq = (uint16_t)nuniq; p->npackets = (uint16_t)npackets; p->data = data;
	return p;
}

static int
ofgl_alias_gpu(const byte *map, int map_stride, const unsigned short *indices,
	int count, float tw, float th)
{
	if (!ofgl_alias_cv || !ofgl_alias_cv->value || ofgl_batch_region < 1 ||
		!OFQ2_Supports(OFQ2_CAP_WIDE) || ofgl_depth_scale != 1.0f ||
		!ofgl_world_raw_matrix)
		return 0;
	float min_z, max_z;
	if (ofgl_box_bounds(ofgl_draw_center, ofgl_draw_extent, 0, &min_z, &max_z) < 1 ||
		!(min_z >= 16.0f && max_z <= 4096.0f))
		return 0;
	const ofgl_alias_plan_t *plan = ofgl_alias_plan(indices, count);
	if (!plan) return 0;

	/* Pack every vertex and validate the whole draw before any command. */
	const uint16_t *uniq = plan->data;
	float max_st = 1.0f;
	int alpha = -1;
	for (unsigned u = 0; u < plan->nuniq; u++)
	{
		unsigned i = uniq[u];
		int xyz = *(const int *)(map + (size_t)i * map_stride);
		const float *pos = (const float *)(ofgl_va_vertex.ptr + (size_t)xyz * ofgl_va_vertex.stride);
		ofgl_cvert_t cv;
		ofgl_fetch_attrs(i, tw, th, &cv);
		if (ofgl_blend_on)
		{
			if (alpha < 0) alpha = cv.a;
			else if (alpha != cv.a) return 0;
		}
		uint32_t *w = ofgl_alias_words[i];
		for (int k = 0; k < 3; k++)
		{
			float q = pos[k] * 256.0f;
			if (!ofgl_finite(q) || fabsf(q) > 1073741824.0f) return 0;
			w[1 + k] = (uint32_t)(int32_t)lrintf(q);
		}
		float m = fmaxf(fabsf(cv.s), fabsf(cv.t));
		if (!ofgl_finite(m) || m > 32767.0f) return 0;
		if (m > max_st) max_st = m;
		w[0] = (uint32_t)cv.rgb << 16;
		w[4] = (uint32_t)(int32_t)lrintf(cv.s * 65536.0f);
		w[5] = (uint32_t)(int32_t)lrintf(cv.t * 65536.0f);
	}
	/* Same limits as raw world surfaces: the worker's fixed zi = 256/z must
	 * keep s*zi and t*zi inside the plane derive. */
	if (min_z < max_st / 32.0f || !ofgl_world_precision(ofgl_batch_region, max_st, min_z, max_z))
		return 0;
	if (alpha == 0)
		return 1;	/* fully faded: the CPU path draws nothing either */
	if (ofgl_blend_on && alpha != ofgl_batch_alpha)
	{
		ofgl_setup_tri_state(ofgl_batch_tex, alpha);
		ofgl_batch_alpha = alpha;
	}
	if (!OFQ2_SetObjectState(&ofgl_world_object))
		return 0;

	const uint32_t cull = (ofgl_cull_on ?
		((ofgl_cull_face == GL_FRONT) == (ofgl_front_face == GL_CCW) ? 1u : 2u) : 0u) << 15;
	const uint16_t *d = uniq + plan->nuniq;
	for (unsigned b = 0; b < plan->npackets; b++)
	{
		unsigned nverts = d[0], ntris = d[1];
		const uint16_t *verts = d + 2, *tris = verts + nverts;
		uint32_t *w = OFQ2_WideBatchBegin(nverts, ntris);
		if (!w) return b != 0;	/* state refused: only possible before the first */
		for (unsigned k = 0; k < nverts; k++, w += 6)
		{
			const uint32_t *src = ofgl_alias_words[verts[k]];
			w[0] = src[0] | k; w[1] = src[1]; w[2] = src[2];
			w[3] = src[3]; w[4] = src[4]; w[5] = src[5];
		}
		for (unsigned k = 0; k < ntris; k++, w += 2)
		{
			w[0] = 0x5b000001u;
			w[1] = tris[k] | cull;
		}
		OFQ2_WideBatchCommit();
		d = tris + ntris;
	}
	return 1;
}

void
OFGL_DrawAliasElements(const int *source_indices, int index_stride,
	const float *positions, const unsigned short *indices, int count)
{
	const ofq2_texture_t *tex;
	float tw, th;
	if (!source_indices || !positions || !indices || count < 3 ||
		!ofgl_draw_enabled(OFGL_DRAW_INDEXED)) return;
	ofgl_array_t saved = ofgl_va_vertex;
	ofgl_va_vertex.ptr = (const byte *)positions;
	ofgl_va_vertex.size = 3;
	ofgl_va_vertex.stride = 4 * sizeof(float);
	if (ofgl_begin3d(&tex, &tw, &th))
	{
		if (!ofgl_alias_gpu((const byte *)source_indices, index_stride,
				indices, count, tw, th))
		for (int g = 0; g + 3 <= count; g += 3)
			ofgl_alias_tri(indices[g], indices[g + 1], indices[g + 2],
				(const byte *)source_indices, index_stride, tw, th);
		ofgl_end3d();
	}
	ofgl_va_vertex = saved;
}

#include "of_alias.h"

#include "of_particles.h"

/* Non-indexed 3D draw (glDrawArrays with a 3-component vertex array): sky box
 * faces, particles, beams and the null-model box all arrive this way. The old
 * code required size == 2 and silently dropped every one of them. */
static void
ofgl_draw_arrays_3d(GLenum mode, int first, int count)
{
	const ofq2_texture_t *tex;
	float tw, th;
	int i;

	if (count < 3 || !ofgl_draw_enabled(OFGL_DRAW_ARRAYS) ||
		!ofgl_begin3d(&tex, &tw, &th))
	{
		return;
	}

	switch (mode)
	{
		case GL_TRIANGLES:
			for (i = 0; i + 3 <= count; i += 3)
			{
				ofgl_tri3d(first + i, first + i + 1, first + i + 2, tw, th);
			}
			break;
		case GL_TRIANGLE_FAN:
			for (i = 1; i + 1 < count; i++)
			{
				ofgl_tri3d(first, first + i, first + i + 1, tw, th);
			}
			break;
		case GL_TRIANGLE_STRIP:
			for (i = 0; i + 2 < count; i++)
			{
				/* swap every other triangle so the winding stays consistent
				 * for the backface test */
				if (i & 1)
				{
					ofgl_tri3d(first + i + 1, first + i, first + i + 2, tw, th);
				}
				else
				{
					ofgl_tri3d(first + i, first + i + 1, first + i + 2, tw, th);
				}
			}
			break;
		default:
			break;		/* GL_POINTS / GL_LINES: no rasteriser for these */
	}
	ofgl_end3d();
}

/* ------------------------------------------------------------------------ *
 *  mini-GL: value-returning queries gl1's init relies on
 * ------------------------------------------------------------------------ */

static const GLubyte *
ofgl_GetString(GLenum name)
{
	switch (name)
	{
		case GL_VENDOR:		return (const GLubyte *)"ThinkElastic";
		case GL_RENDERER:	return (const GLubyte *)"OFQ2 GPU (openfpgaOS)";
		case GL_VERSION:	return (const GLubyte *)"1.1";
		/* Advertise NPOT so gl1 uploads at NATIVE size and leaves the
		 * power-of-two resample to ofgl_TexImage2D, which rounds to the
		 * NEAREST power of two. gl1's own soft path always rounds UP, which
		 * costs memory on every odd-sized skin for no visual gain at 320x240. */
		case GL_EXTENSIONS:	return (const GLubyte *)"GL_OES_texture_npot";
		default:		return (const GLubyte *)"";
	}
}

static GLenum
ofgl_GetError(void)
{
	return GL_NO_ERROR;
}

static void
ofgl_GetFloatv(GLenum pname, GLfloat *params)
{
	int i;

	if (!params)
	{
		return;
	}

	switch (pname)
	{
#ifdef GL_MODELVIEW_MATRIX
		case GL_MODELVIEW_MATRIX:
			/* gl1 reads this into r_world_matrix for entity culling. */
			memcpy(params, OFGL_MV, 16 * sizeof(GLfloat));
			break;
#endif
#ifdef GL_PROJECTION_MATRIX
		case GL_PROJECTION_MATRIX:
			memcpy(params, ofgl_proj, 16 * sizeof(GLfloat));
			break;
#endif
#ifdef GL_TEXTURE_MATRIX
		case GL_TEXTURE_MATRIX:
			for (i = 0; i < 16; i++)
			{
				params[i] = (i % 5 == 0) ? 1.0f : 0.0f;
			}
			break;
#endif
		default:
			params[0] = 0.0f;
			break;
	}
}

static void
ofgl_GetIntegerv(GLenum pname, GLint *params)
{
	if (!params)
	{
		return;
	}

	switch (pname)
	{
		case GL_MAX_TEXTURE_SIZE:
			params[0] = 2048;
			break;
#ifdef GL_MAX_TEXTURE_UNITS
		case GL_MAX_TEXTURE_UNITS:
			params[0] = OFGL_NTMU;	/* unit 1 is tracked, unit 0 is drawn */
			break;
#endif
		default:
			params[0] = 0;
			break;
	}
}

/* ------------------------------------------------------------------------ *
 *  mini-GL: state
 * ------------------------------------------------------------------------ */

static void
ofgl_Enable(GLenum cap)
{
	switch (cap)
	{
		case GL_TEXTURE_2D:	ofgl_tex2d_on[ofgl_active_tmu] = 1; break;
		case GL_BLEND:		ofgl_blend_on = 1; break;
		case GL_CULL_FACE:	ofgl_cull_on = 1; break;
		case GL_DEPTH_TEST:	ofgl_depth_test = 1; break;
		default: break;
	}
}

static void
ofgl_Disable(GLenum cap)
{
	switch (cap)
	{
		case GL_TEXTURE_2D:	ofgl_tex2d_on[ofgl_active_tmu] = 0; break;
		case GL_BLEND:		ofgl_blend_on = 0; break;
		case GL_CULL_FACE:	ofgl_cull_on = 0; break;
		case GL_DEPTH_TEST:	ofgl_depth_test = 0; break;
		default: break;
	}
}

static void
ofgl_TexEnvi(GLenum target, GLenum pname, GLint param)
{
	if (target == GL_TEXTURE_ENV && pname == GL_TEXTURE_ENV_MODE)
	{
		ofgl_texenv[ofgl_active_tmu] = param;
	}
	/* GL_RGB_SCALE (overbright) is ignored here: per-vertex lighting has no
	 * place for it. The material shader applies gl1_overbrightbits to the
	 * per-pixel lightmaps (ofgl_select_shader). */
}

static void
ofgl_DepthMask(GLboolean flag)
{
	ofgl_depth_mask = flag ? 1 : 0;
}

static void
ofgl_CullFace(GLenum mode)
{
	ofgl_cull_face = mode;
}

static void
ofgl_FrontFace(GLenum mode)
{
	ofgl_front_face = mode;
}

static void
ofgl_Color4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{
	ofgl_cur_color[0] = r;
	ofgl_cur_color[1] = g;
	ofgl_cur_color[2] = b;
	ofgl_cur_color[3] = a;
}

/* R_DrawBeam sets its colour through the ubyte entry point; without it the
 * beam took whatever colour the previous batch left in ofgl_cur_color. */
static void
ofgl_Color4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a)
{
	ofgl_cur_color[0] = r * (1.0f / 255.0f);
	ofgl_cur_color[1] = g * (1.0f / 255.0f);
	ofgl_cur_color[2] = b * (1.0f / 255.0f);
	ofgl_cur_color[3] = a * (1.0f / 255.0f);
}

static void
ofgl_ClearColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a)
{
	(void)a;
	ofgl_clear565 = ofgl_rgba_to_565(
		((uint32_t)(r * 255.0f) & 0xff) |
		(((uint32_t)(g * 255.0f) & 0xff) << 8) |
		(((uint32_t)(b * 255.0f) & 0xff) << 16));
}

void
OFGL_WorldFrame(int covers)
{
	/* The diagnostic masks leave surfaces out: keep a clean background. */
	ofgl_world_covers = covers && !(ofgl_clear_cv && ofgl_clear_cv->value) &&
		ofgl_draw_enabled(OFGL_DRAW_INDEXED) && ofgl_draw_enabled(OFGL_DRAW_ARRAYS) &&
		ofgl_draw_enabled(OFGL_DRAW_CLIPPED);
	ofgl_poll_flip();
}

int
OFGL_StrictDepth(int strict)
{
	if (!ofgl_gpu_ok || !OFQ2_Supports(OFQ2_CAP_FRAGMENT) ||
		(ofgl_order_cv && !ofgl_order_cv->value))
		return 0;
	/* Depth function 1 (nearer) or 3 (as near or nearer) of 0x60; the rest
	 * is the state of a solid draw (OFQ2_SetBlendAlpha). */
	OFQ2_SetFragmentControl(0x80u | (strict ? 1u << 3 : 3u << 3) | 5u | (255u << 8));
	return 1;
}

static void
ofgl_Clear(GLbitfield mask)
{
	if (ofgl_gpu_ok && !ofgl_framebuffer && ofgl_flip_fence)
	{
		if (!ofgl_deferred_clear || (mask & GL_COLOR_BUFFER_BIT))
		{
			ofgl_deferred_color = ofgl_clear565;
		}
		ofgl_deferred_clear |= mask;
		ofgl_obj_dirty = 1;
		if (!ofgl_frame_begun)
		{
			ofgl_frame_begun = 1;
			ofgl_frame_id++;
		}
		ofgl_poll_flip();
		return;
	}

	/* gl1 calls glClear at the start of every 3D frame (R_Clear). Use it as the
	 * frame-start hook: bind the GPU to this frame's draw buffer, re-arm the
	 * sticky object state, and force a matrix rebuild. */
	if (ofgl_gpu_ok)
	{
		OFQ2_BindFramebuffer(ofgl_fb(), ofgl_fb_stride);
		ofgl_obj_dirty = 1;
		/* Do NOT clear ofgl_gpu_pending here: RI_EndFrame queues the next
		 * buffer's colour fill on the GPU, so work really can still be in
		 * flight at frame start, and the flag is what makes the first CPU 2D
		 * blit drain before it writes the same pixels. */
	}

	if ((mask & GL_DEPTH_BUFFER_BIT) && ofgl_zbuf)
	{
		if (ofgl_gpu_ok)
		{
			ofgl_clear_depth();
		}
		else
		{
			memset(ofgl_zbuf, 0,
				(size_t)ofgl_fb_width * (size_t)ofgl_fb_height * OFGL_Z_BYTES);
		}
	}

	if (mask & GL_COLOR_BUFFER_BIT)
	{
		ofgl_clear_fb565();
	}
}

static void
ofgl_EnableClientState(GLenum array)
{
	switch (array)
	{
		case GL_VERTEX_ARRAY:		ofgl_va_vertex.enabled = 1; break;
		case GL_TEXTURE_COORD_ARRAY:
			ofgl_va_texcoord_tmu[ofgl_client_tmu].enabled = 1; break;
		case GL_COLOR_ARRAY:		ofgl_va_color.enabled = 1; break;
		default: break;
	}
}

static void
ofgl_DisableClientState(GLenum array)
{
	switch (array)
	{
		case GL_VERTEX_ARRAY:		ofgl_va_vertex.enabled = 0; break;
		case GL_TEXTURE_COORD_ARRAY:
			ofgl_va_texcoord_tmu[ofgl_client_tmu].enabled = 0; break;
		case GL_COLOR_ARRAY:		ofgl_va_color.enabled = 0; break;
		default: break;
	}
}

static void
ofgl_VertexPointer(GLint size, GLenum type, GLsizei stride, const void *ptr)
{
	(void)type;
	ofgl_va_vertex.ptr = (const uint8_t *)ptr;
	ofgl_va_vertex.size = size;
	ofgl_va_vertex.stride = stride;
}

static void
ofgl_TexCoordPointer(GLint size, GLenum type, GLsizei stride, const void *ptr)
{
	(void)type;
	ofgl_va_texcoord_tmu[ofgl_client_tmu].ptr = (const uint8_t *)ptr;
	ofgl_va_texcoord_tmu[ofgl_client_tmu].size = size;
	ofgl_va_texcoord_tmu[ofgl_client_tmu].stride = stride;
}

static void
ofgl_ColorPointer(GLint size, GLenum type, GLsizei stride, const void *ptr)
{
	(void)type;
	ofgl_va_color.ptr = (const uint8_t *)ptr;
	ofgl_va_color.size = size;
	ofgl_va_color.stride = stride;
}

/* ------------------------------------------------------------------------ *
 *  mini-GL: textures
 * ------------------------------------------------------------------------ */

static void
ofgl_BindTexture(GLenum target, GLuint texture)
{
	(void)target;
	ofgl_tex_bound[ofgl_active_tmu] = (int)texture;
}

static void
ofgl_ActiveTexture(GLenum unit)
{
	int u = (int)unit - GL_TEXTURE0;

	ofgl_active_tmu = (u > 0 && u < OFGL_NTMU) ? u : 0;
}

static void
ofgl_ClientActiveTexture(GLenum unit)
{
	int u = (int)unit - GL_TEXTURE0;

	ofgl_client_tmu = (u > 0 && u < OFGL_NTMU) ? u : 0;
}

static void
ofgl_GenTextures(GLsizei n, GLuint *textures)
{
	GLsizei i;

	if (!textures)
	{
		return;
	}
	for (i = 0; i < n; i++)
	{
		textures[i] = ofgl_gen_next++;
	}
}

static void
ofgl_release_tex(ofgl_tex_t *tex)
{
	/* SDRAM textures can still be sampled by commands already in the ring. */
	if (ofgl_gpu_pending)
	{
		OFQ2_Finish();
		ofgl_gpu_pending = 0;
	}
	if (tex->gtex_valid)
	{
		if (tex->gtex.flags & OFQ2_TEX_INDEXED) ofgl_pal[tex->gtex.flags & OFQ2_TEX_SECOND ? 1 : 0].users--;
		OFQ2_TexFree(&tex->gtex, ofgl_tex_size(tex));
	}
	free(tex->texels);
	ofgl_3d_tex_bytes -= tex->heap_bytes;
	memset(tex, 0, sizeof(*tex));
	/* Its HUD copy (if any) was drained above with every other reader. */
	ofgl_hud_free((int)(tex - ofgl_tex));
	ofgl_hud_invalidate((int)(tex - ofgl_tex));
}

/* Memory for the textures of the 3D view: what this texture takes, and what
 * is still free. Without fast texture memory it is a small pool in SDRAM. */
uint32_t
OFGL_TextureBytes(int number)
{
	if (number <= 0 || number >= OFGL_MAX_TEX || !ofgl_tex[number].gtex_valid) return 0;
	return ofgl_tex_size(&ofgl_tex[number]);
}

uint32_t
OFGL_TextureRoom(void)
{
	if (OFQ2_HasFastTexMem()) return OFQ2_TexRoom();
	return ofgl_3d_tex_bytes < OFGL_3D_TEX_BUDGET ? OFGL_3D_TEX_BUDGET - ofgl_3d_tex_bytes : 0;
}

/* A level is loaded: HUD copies that were given up get a new chance. */
void
OFGL_LevelLoaded(void)
{
	for (int i = 0; i < OFGL_MAX_TEX; i++)
	{
		ofgl_hud_tex[i].builds = 0;
		if (ofgl_hud_tex[i].state < 0) ofgl_hud_tex[i].state = 0;
	}
}

static void
ofgl_DeleteTextures(GLsizei n, const GLuint *textures)
{
	GLsizei i;

	if (!textures)
	{
		return;
	}
	for (i = 0; i < n; i++)
	{
		GLuint t = textures[i];

		if (t > 0 && t < OFGL_MAX_TEX)
		{
			ofgl_release_tex(&ofgl_tex[t]);
		}
	}
}

/* One RGBA8888 source texel -> RGB565 + transparent key. */
static inline uint16_t
ofgl_texel565(uint32_t c)
{
	uint16_t px;

	if (((c >> 24) & 0xff) < 0x80)
	{
		return OFGL_TEX_TRANSPARENT;
	}
	px = ofgl_rgba_to_565(c);
	return (px == OFGL_TEX_TRANSPARENT) ? OFGL_TEX_BLACK : px;
}

/* Nearest power of two (geometric mean split), clamped to [1, 2048]. The GPU
 * wraps texture coordinates with a plain bitmask -- `s & (w-1)` -- so a
 * non-power-of-two width drops address bits instead of wrapping and the image
 * collapses into a garbled band. Every texture the GPU samples must therefore
 * be power-of-two; we resample here rather than let gl1's own soft path do it,
 * because gl1 always rounds UP (more memory) and we want the nearest size. */
static int
ofgl_pow2_near(int v)
{
	int lo = 1;

	if (v < 1)
	{
		return 1;
	}
	while (lo * 2 <= v && lo < 2048)
	{
		lo *= 2;
	}
	if (lo >= 2048 || lo == v)
	{
		return lo;
	}
	/* round to whichever neighbour is nearer in log space: v*v vs lo*(2*lo) */
	return (v * v >= lo * lo * 2) ? lo * 2 : lo;
}

/* Box-filter (or point-sample, when magnifying) an RGBA8888 image into an
 * RGB565 buffer of arbitrary destination dims. Load-time only. The per-row and
 * per-column source spans are computed with one divide each, not one per
 * texel, so a full map's worth of odd-sized skins stays cheap. */
static void
ofgl_resample_565(uint16_t *dst, int dw, int dh,
	const uint32_t *src, int sw, int sh)
{
	static uint16_t xlo[2049], xhi[2049];
	int x, y;

	for (x = 0; x < dw; x++)
	{
		int a = (x * sw) / dw;
		int b = ((x + 1) * sw) / dw;

		if (b <= a)
		{
			b = a + 1;
		}
		if (b > sw)
		{
			b = sw;
		}
		xlo[x] = (uint16_t)a;
		xhi[x] = (uint16_t)b;
	}

	for (y = 0; y < dh; y++)
	{
		int y0 = (y * sh) / dh;
		int y1 = ((y + 1) * sh) / dh;
		uint16_t *drow = dst + (size_t)y * dw;

		if (y1 <= y0)
		{
			y1 = y0 + 1;
		}
		if (y1 > sh)
		{
			y1 = sh;
		}

		for (x = 0; x < dw; x++)
		{
			unsigned sa = 0, sr = 0, sg = 0, sb = 0, n = 0;
			int sx, sy;

			for (sy = y0; sy < y1; sy++)
			{
				const uint32_t *p = src + (size_t)sy * sw;

				for (sx = xlo[x]; sx < xhi[x]; sx++)
				{
					uint32_t c = p[sx];

					sr += c & 0xff;
					sg += (c >> 8) & 0xff;
					sb += (c >> 16) & 0xff;
					sa += (c >> 24) & 0xff;
					n++;
				}
			}
			if (!n)
			{
				drow[x] = OFGL_TEX_TRANSPARENT;
				continue;
			}
			drow[x] = ofgl_texel565(((sr / n) & 0xff) |
				(((sg / n) & 0xff) << 8) | (((sb / n) & 0xff) << 16) |
				(((sa / n) & 0xff) << 24));
		}
	}
}

/* Palette indices of the next upload (OFGL_TexImage8); its pixels argument then
 * holds the 256 colours. */
static const uint8_t *ofgl_upload_index;

/* One texel of an 8-bit picture as R_Upload8 expands it: a transparent one
 * takes the colour of a neighbour, so that averages get no dark fringe. */
static uint32_t
ofgl_index_color(const uint8_t *index, int i, int width, int texels,
	const uint32_t *colors)
{
	unsigned p = index[i];

	if (p != 255)
	{
		return colors[p];
	}
	if (i > width && index[i - width] != 255) p = index[i - width];
	else if (i < texels - width && index[i + width] != 255) p = index[i + width];
	else if (i > 0 && index[i - 1] != 255) p = index[i - 1];
	else if (i < texels - 1 && index[i + 1] != 255) p = index[i + 1];
	else p = 0;
	return (colors[255] & 0xff000000u) | (colors[p] & 0x00ffffffu);
}

/* ofgl_resample_565 for palette indices: the same texels. Most of them are one
 * source texel or the average of two; a row that reads the same source rows as
 * the one before is a copy of it. */
static void
ofgl_resample_index(uint16_t *dst, int dw, int dh, const uint8_t *index,
	const uint32_t *colors, int sw, int sh)
{
	static uint16_t xlo[2049], xhi[2049];
	uint16_t texel[256];
	uint32_t lane[256];	/* r << 20 | g << 10 | b, bit 31: transparent */
	int x, y, last_y0 = -1, last_y1 = -1;

	for (x = 0; x < 256; x++)
	{
		uint32_t c = colors[x];

		texel[x] = ofgl_texel565(c);
		lane[x] = ((c & 0xffu) << 20) | ((c & 0xff00u) << 2) |
			((c >> 16) & 0xffu) | ((c >> 24) < 0x80 ? 0x80000000u : 0);
	}
	for (x = 0; x < dw; x++)
	{
		int a = (x * sw) / dw;
		int b = ((x + 1) * sw) / dw;

		if (b <= a)
		{
			b = a + 1;
		}
		if (b > sw)
		{
			b = sw;
		}
		xlo[x] = (uint16_t)a;
		xhi[x] = (uint16_t)b;
	}

	for (y = 0; y < dh; y++)
	{
		int y0 = (y * sh) / dh;
		int y1 = ((y + 1) * sh) / dh;
		uint16_t *drow = dst + (size_t)y * dw;
		const uint8_t *row = index + (size_t)y0 * sw;

		if (y1 <= y0)
		{
			y1 = y0 + 1;
		}
		if (y1 > sh)
		{
			y1 = sh;
		}
		if (y0 == last_y0 && y1 == last_y1)
		{
			memcpy(drow, drow - dw, (size_t)dw * 2);
			continue;
		}
		last_y0 = y0;
		last_y1 = y1;

		for (x = 0; x < dw; x++)
		{
			int a = xlo[x], b = xhi[x];
			unsigned n = (unsigned)(b - a) * (unsigned)(y1 - y0);

			if (n == 1)
			{
				drow[x] = texel[row[a]];
			}
			else if (n == 2)
			{
				uint32_t p = lane[row[a]], q = lane[row[b - a == 2 ? a + 1 : a + sw]];
				uint32_t s = p + q;	/* both halves of every bit field are kept */

				if ((int32_t)(p | q) < 0)
				{
					drow[x] = OFGL_TEX_TRANSPARENT;	/* average alpha 127 or 0 */
					continue;
				}
				s = ((s >> 13) & 0xf800u) | ((s >> 8) & 0x07e0u) | ((s >> 4) & 0x001fu);
				drow[x] = (s == OFGL_TEX_TRANSPARENT) ? OFGL_TEX_BLACK : (uint16_t)s;
			}
			else
			{
				uint32_t sa = 0, sr = 0, sg = 0, sb = 0;

				for (int sy = y0; sy < y1; sy++)
				{
					for (int sx = a; sx < b; sx++)
					{
						uint32_t c = ofgl_index_color(index, sy * sw + sx,
							sw, sw * sh, colors);

						sr += c & 0xff;
						sg += (c >> 8) & 0xff;
						sb += (c >> 16) & 0xff;
						sa += (c >> 24) & 0xff;
					}
				}
				if (n == 4)
				{
					sr >>= 2; sg >>= 2; sb >>= 2; sa >>= 2;
				}
				else
				{
					sr /= n; sg /= n; sb /= n; sa /= n;
				}
				drow[x] = ofgl_texel565(sr | (sg << 8) | (sb << 16) | (sa << 24));
			}
		}
	}
}

/* A picture that keeps its size, with its 256 colours: the GPU can take its
 * indices as they are, half the memory and twice the texels in a line of its
 * cache. Returns 0 if it cannot, or if both palettes hold other colours. */
static int
ofgl_upload_indexed(ofgl_tex_t *t, const uint8_t *index, const uint32_t *colors,
	int width, int height, int unscaled)
{
	uint16_t color[256];
	void *aligned = NULL;
	int palette = -1, made;

	if (!ofgl_palette_cv || !ofgl_palette_cv->value || !OFQ2_Supports(OFQ2_CAP_PALETTE) ||
		OFQ2_Supports(OFQ2_CAP_SHADER)) return 0;	/* its light pass wants mean565 */
	for (int i = 0; i < 256; i++) color[i] = ofgl_texel565(colors[i]);
	for (int i = 1; i >= 0; i--) if (!ofgl_pal[i].users) palette = i;
	for (int i = 1; i >= 0; i--) if (ofgl_pal[i].users && !memcmp(ofgl_pal[i].color, color, sizeof(color))) palette = i;
	if (palette < 0) return 0;
	if ((uintptr_t)index & 3)	/* the upload reads whole words */
	{
		aligned = malloc((size_t)width * height);
		if (!aligned) return 0;
		memcpy(aligned, index, (size_t)width * height);
		index = aligned;
	}
	made = OFQ2_TexCreateIndexed(&t->gtex, index, (uint16_t)width, (uint16_t)height, palette);
	free(aligned);
	if (!made) return 0;
	if (!ofgl_pal[palette].users++)
	{
		memcpy(ofgl_pal[palette].color, color, sizeof(color));
		OFQ2_TexPalette(palette, color);
	}
	t->w = (uint16_t)width;
	t->h = (uint16_t)height;
	t->gtex_valid = 1;
	t->unscaled = (uint8_t)unscaled;
	t->mean565 = 0xffff;
	return 1;
}

static void
ofgl_TexImage2D(GLenum target, GLint level, GLint internalformat,
	GLsizei width, GLsizei height, GLint border, GLenum format,
	GLenum type, const void *pixels)
{
	ofgl_tex_t *t;
	uint16_t *buf;
	size_t n, i;
	/* Uploads target the ACTIVE unit's binding, not unit 0: gl1's lightmap
	 * uploads run with TMU1 selected. */
	int up_tex = ofgl_tex_bound[ofgl_active_tmu];
	int unscaled = ofgl_upload_unscaled;

	ofgl_upload_unscaled = 0;	/* belongs to this upload only */
	(void)internalformat;
	(void)border;
	(void)format;
	(void)type;

	const uint8_t *index = ofgl_upload_index;	/* belongs to this upload only */
	ofgl_upload_index = NULL;

	if (target != GL_TEXTURE_2D || level != 0)
	{
		return;		/* ignore mip levels: 2D pics have none */
	}
	if (ofgl_tex_skip(up_tex))
	{
		/* lightmap page: kept CPU-side for per-vertex sampling, never
		 * handed to the GPU as a texture */
		ofgl_lm_store(ofgl_lm_index(up_tex), 0, 0, width, height,
			(const uint32_t *)pixels);
		return;
	}
	if (up_tex <= 0 || up_tex >= OFGL_MAX_TEX ||
		width <= 0 || height <= 0 || ofgl_tex_skip(up_tex) ||
		(ofgl_store_texture == 0 && up_tex != OFGL_TEXNUM_SCRAPS) ||
		(ofgl_tex_is3d(ofgl_store_texture) && !ofgl_gpu_ok))
	{
		/* lightmaps + non-stored types; and 3D textures only when a GPU path is
		 * live -- otherwise they just waste the heap (OOM). */
		return;
	}

	t = &ofgl_tex[up_tex];
	ofgl_release_tex(t);

	/* Sizing. Textures the GPU samples MUST be power-of-two on both axes (the
	 * sampler wraps with a bitmask), so 3D textures are resampled to the
	 * nearest power of two. When the core has no dedicated fast texture memory
	 * they also live in SDRAM = the app heap, where the full set (~5 MB at
	 * 565) re-triggers the map-load OOM -- so shrink another two octaves there.
	 * With fast texture memory present they upload at native resolution and
	 * cost the heap nothing. 2D pics keep their exact dims: the CPU HUD blit
	 * samples them directly and resampling would only blur the font. */
	{
		int is3d = ofgl_tex_is3d(ofgl_store_texture) &&
			up_tex != OFGL_TEXNUM_SCRAPS;
		int gpu3d = is3d && ofgl_gpu_ok;
		int sw = width, sh = height;
		const uint32_t *src = (const uint32_t *)pixels;

		if (gpu3d)
		{
			sw = ofgl_pow2_near(width);
			sh = ofgl_pow2_near(height);

			if (!OFQ2_HasFastTexMem())
			{
				/* SDRAM-only: 3D textures come out of the tight app heap, which
				 * the historical sky-OOM state proved has ~zero headroom at
				 * half-res. Quarter each axis (1/16 the bytes). */
				int shrink = 4;

				while (shrink > 1 && (sw < shrink * 2 || sh < shrink * 2))
				{
					shrink >>= 1;
				}
				sw /= shrink;
				sh /= shrink;
			}
			if (sw < 1) sw = 1;
			if (sh < 1) sh = 1;
		}

		if (gpu3d && index && sw == width && sh == height &&
			ofgl_upload_indexed(t, index, src, width, height, unscaled)) return;

		/* Heap budget: render flat white rather than risk a fatal map-load OOM. */
		if (gpu3d && !OFQ2_HasFastTexMem() &&
			ofgl_3d_tex_bytes + (uint32_t)((size_t)sw * sh * 2) > OFGL_3D_TEX_BUDGET)
		{
			t->texels = NULL;
			t->w = t->h = 0;
			t->gtex_valid = 0;
			t->heap_bytes = 0;
			return;
		}

		n = (size_t)sw * (size_t)sh;
		buf = (uint16_t *)malloc(n * 2);
		if (!buf)
		{
			t->w = t->h = 0;
			t->heap_bytes = 0;
			return;
		}

		if (!pixels)
		{
			for (i = 0; i < n; i++)
			{
				buf[i] = OFGL_TEX_TRANSPARENT;
			}
		}
		else if (index && (sw != width || sh != height))
		{
			ofgl_resample_index(buf, sw, sh, index, src, width, height);
		}
		else if (index)
		{
			uint16_t texel[256];

			for (i = 0; i < 256; i++)
			{
				texel[i] = ofgl_texel565(src[i]);
			}
			for (i = 0; i < n; i++)
			{
				buf[i] = texel[index[i]];
			}
		}
		else if (sw == width && sh == height)
		{
			for (i = 0; i < n; i++)
			{
				buf[i] = ofgl_texel565(src[i]);
			}
		}
		else
		{
			ofgl_resample_565(buf, sw, sh, src, width, height);
		}

		t->texels = buf;
		t->w = (uint16_t)sw;
		t->h = (uint16_t)sh;
		t->gtex_valid = 0;
		/* The prescale was skipped for this upload (OFGL_ShaderIntensity). */
		t->unscaled = (uint8_t)(gpu3d && unscaled);
		t->mean565 = 0xffff;
		if (gpu3d && ofgl_lmu_base != ~0u && ofgl_shader_cv && ofgl_shader_cv->value != 0 &&
			ofgl_gpudlights_cv && ofgl_gpudlights_cv->value != 0)
		{
			/* At most ~1024 samples: the light pass needs an average only. */
			size_t step = n > 1024 ? n / 1024 : 1;
			uint32_t r = 0, g = 0, b = 0, k = 0;
			for (i = 0; i < n; i += step)
			{
				uint16_t c = buf[i];
				if (!c) continue;
				r += c >> 11; g += (c >> 5) & 63; b += c & 31; k++;
			}
			if (k)
				t->mean565 = (uint16_t)(((r / k) << 11) | ((g / k) << 5) | (b / k));
		}
	}

	/* 3D textures (world/skin/sky/sprite): build the GPU handle now; free the
	 * heap copy if it landed in fast texture memory (the GPU samples it there). */
	if (ofgl_tex_is3d(ofgl_store_texture) &&
		up_tex != OFGL_TEXNUM_SCRAPS && ofgl_gpu_ok)
	{
		OFQ2_TexCreate(&t->gtex, t->texels, t->w, t->h, (uint32_t)(n * 2));
		t->gtex_valid = 1;
		if (t->gtex.flags & 0x1u)	/* _OF_TEX_FAST: lives in CRAM, not the heap */
		{
			free(t->texels);
			t->texels = NULL;
			t->heap_bytes = 0;
		}
		else if (ofgl_3d_tex_bytes + (uint32_t)(n * 2) > OFGL_3D_TEX_BUDGET)
		{
			/* Fast texture memory filled mid-load and this one spilled to
			 * SDRAM past the heap budget. Drop it (renders flat white) rather
			 * than push the map load into an OOM. */
			free(t->texels);
			t->texels = NULL;
			t->w = t->h = 0;
			t->gtex_valid = 0;
			t->heap_bytes = 0;
		}
		else
		{
			t->heap_bytes = (uint32_t)(n * 2);
			ofgl_3d_tex_bytes += t->heap_bytes;
		}
	}
}

int
OFGL_TexImage8(int width, int height, const uint8_t *index,
	const uint32_t *colors)
{
	if (ofgl_tex_skip(ofgl_tex_bound[ofgl_active_tmu]))
	{
		return 0;
	}
	ofgl_upload_index = index;
	ofgl_TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA,
		GL_UNSIGNED_BYTE, colors);
	return 1;
}

static void
ofgl_TexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
	GLsizei width, GLsizei height, GLenum format, GLenum type,
	const void *pixels)
{
	ofgl_tex_t *t;
	const uint32_t *src;
	int row;
	int up_tex = ofgl_tex_bound[ofgl_active_tmu];

	(void)format;
	(void)type;

	if (target != GL_TEXTURE_2D || level != 0 || !pixels)
	{
		return;
	}
	if (ofgl_tex_skip(up_tex))
	{
		/* gl1's per-frame dynamic-light updates land here */
		ofgl_lm_store(ofgl_lm_index(up_tex), xoffset, yoffset, width, height,
			(const uint32_t *)pixels);
		return;
	}
	if (up_tex <= 0 || up_tex >= OFGL_MAX_TEX)
	{
		return;
	}

	t = &ofgl_tex[up_tex];
	/* Sub-uploads address the ORIGINAL texel grid. A 3D texture that was
	 * resampled to power-of-two no longer has that grid, and the only callers
	 * (lightmap blocks) are in the skipped texnum range anyway -- so refuse
	 * rather than scribble at the wrong offsets. */
	if (!t->texels || t->gtex_valid)
	{
		return;
	}

	src = (const uint32_t *)pixels;

	for (row = 0; row < height; row++)
	{
		int dy = yoffset + row;
		int col;

		if (dy < 0 || dy >= t->h)
		{
			continue;
		}
		for (col = 0; col < width; col++)
		{
			int dx = xoffset + col;

			if (dx < 0 || dx >= t->w)
			{
				continue;
			}
			t->texels[(size_t)dy * t->w + dx] =
				ofgl_texel565(src[(size_t)row * width + col]);
		}
	}
	ofgl_hud_invalidate(up_tex);
}

/* ------------------------------------------------------------------------ *
 *  mini-GL: draw
 * ------------------------------------------------------------------------ */

static void
ofgl_DrawArrays(GLenum mode, GLint first, GLsizei count)
{
	float x0, y0, s0, t0, x2, y2, s2, t2, tmp;

	if (!ofgl_va_vertex.enabled || !ofgl_va_vertex.ptr)
	{
		return;
	}
	if (ofgl_va_vertex.size == 3)
	{
		ofgl_draw_arrays_3d(mode, first, count);	/* sky, particles, beams */
		return;
	}
	if (count < 4 || ofgl_va_vertex.size != 2)
	{
		return;
	}

	/* Every 2D primitive is a 4-vertex quad (GL_TRIANGLE_FAN): v0 = ul,
	 * v2 = dr. */
	ofgl_vertex(first + 0, &x0, &y0, &s0, &t0);
	ofgl_vertex(first + 2, &x2, &y2, &s2, &t2);

	if (x2 < x0) { tmp = x0; x0 = x2; x2 = tmp; tmp = s0; s0 = s2; s2 = tmp; }
	if (y2 < y0) { tmp = y0; y0 = y2; y2 = tmp; tmp = t0; t0 = t2; t2 = tmp; }

	ofgl_blit_rect(x0, y0, x2, y2, s0, t0, s2, t2);
}

static void
ofgl_DrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices)
{
	const GLushort *idx = (const GLushort *)indices;
	int g;

	(void)mode;
	if (!ofgl_va_vertex.enabled || !ofgl_va_vertex.ptr ||
		type != GL_UNSIGNED_SHORT || !idx)
	{
		return;
	}
	if (ofgl_va_vertex.size == 3)
	{
		ofgl_draw_tris_3d(idx, count);		/* 3D world (Stage 4) */
		return;
	}
	if (ofgl_va_vertex.size != 2)
	{
		return;
	}

	/* The 2D buffer emits quads as two triangles: idx[g..g+5] =
	 * v, v+1, v+2, v, v+2, v+3 with v0 = ul and v2 = dr. */
	for (g = 0; g + 6 <= count; g += 6)
	{
		float x0, y0, s0, t0, x2, y2, s2, t2, tmp;

		ofgl_vertex(idx[g + 0], &x0, &y0, &s0, &t0);
		ofgl_vertex(idx[g + 2], &x2, &y2, &s2, &t2);

		if (x2 < x0) { tmp = x0; x0 = x2; x2 = tmp; tmp = s0; s0 = s2; s2 = tmp; }
		if (y2 < y0) { tmp = y0; y0 = y2; y2 = tmp; tmp = t0; t0 = t2; t2 = tmp; }

		ofgl_blit_rect(x0, y0, x2, y2, s0, t0, s2, t2);
	}
}

/* ------------------------------------------------------------------------ *
 *  the GLAD loader seam -- gl1 resolves every gl* through here
 * ------------------------------------------------------------------------ */

static void
ofgl_noop(void)
{
}

void *
RI_GetProcAddress(const char *proc)
{
	if (!proc)
	{
		return NULL;
	}

	/* Quake2 probes all three spellings before choosing GL_POINTS. We render
	 * its textured-triangle particle fallback; claiming point support silently
	 * dropped every particle because DrawArrays has no point rasterizer. */
	if (!strncmp(proc, "glPointParameter", 16))
	{
		return NULL;
	}

	/* queries */
	if (!strcmp(proc, "glGetString"))		return (void *)ofgl_GetString;
	if (!strcmp(proc, "glGetError"))		return (void *)ofgl_GetError;
	if (!strcmp(proc, "glGetFloatv"))		return (void *)ofgl_GetFloatv;
	if (!strcmp(proc, "glGetIntegerv"))		return (void *)ofgl_GetIntegerv;

	/* state */
	if (!strcmp(proc, "glEnable"))			return (void *)ofgl_Enable;
	if (!strcmp(proc, "glDisable"))			return (void *)ofgl_Disable;
	if (!strcmp(proc, "glDepthMask"))		return (void *)ofgl_DepthMask;
	if (!strcmp(proc, "glTexEnvi"))			return (void *)ofgl_TexEnvi;
	if (!strcmp(proc, "glCullFace"))		return (void *)ofgl_CullFace;
	if (!strcmp(proc, "glFrontFace"))		return (void *)ofgl_FrontFace;
	if (!strcmp(proc, "glColor4f"))			return (void *)ofgl_Color4f;
	if (!strcmp(proc, "glColor4ub"))		return (void *)ofgl_Color4ub;
	if (!strcmp(proc, "glClearColor"))		return (void *)ofgl_ClearColor;
	if (!strcmp(proc, "glClear"))			return (void *)ofgl_Clear;
	if (!strcmp(proc, "glEnableClientState"))	return (void *)ofgl_EnableClientState;
	if (!strcmp(proc, "glDisableClientState"))	return (void *)ofgl_DisableClientState;
	if (!strcmp(proc, "glVertexPointer"))		return (void *)ofgl_VertexPointer;
	if (!strcmp(proc, "glTexCoordPointer"))		return (void *)ofgl_TexCoordPointer;
	if (!strcmp(proc, "glColorPointer"))		return (void *)ofgl_ColorPointer;

	/* 3D matrix stack + viewport (Stage 4) */
	if (!strcmp(proc, "glMatrixMode"))		return (void *)ofgl_MatrixMode;
	if (!strcmp(proc, "glLoadIdentity"))		return (void *)ofgl_LoadIdentity;
	if (!strcmp(proc, "glLoadMatrixf"))		return (void *)ofgl_LoadMatrixf;
	if (!strcmp(proc, "glMultMatrixf"))		return (void *)ofgl_MultMatrixf;
	if (!strcmp(proc, "glPushMatrix"))		return (void *)ofgl_PushMatrix;
	if (!strcmp(proc, "glPopMatrix"))		return (void *)ofgl_PopMatrix;
	/* GLES1 spellings FIRST -- these are the ones GLAD actually asks for on
	 * this build; the desktop names are kept so the seam works either way. */
	if (!strcmp(proc, "glFrustumf"))		return (void *)ofgl_Frustumf;
	if (!strcmp(proc, "glOrthof"))			return (void *)ofgl_Orthof;
	if (!strcmp(proc, "glDepthRangef"))		return (void *)ofgl_DepthRangef;
	if (!strcmp(proc, "glFrustum"))			return (void *)ofgl_Frustum;
	if (!strcmp(proc, "glOrtho"))			return (void *)ofgl_Ortho;
	if (!strcmp(proc, "glRotatef"))			return (void *)ofgl_Rotatef;
	if (!strcmp(proc, "glTranslatef"))		return (void *)ofgl_Translatef;
	if (!strcmp(proc, "glScalef"))			return (void *)ofgl_Scalef;
	if (!strcmp(proc, "glViewport"))		return (void *)ofgl_Viewport;

	/* textures */
	if (!strcmp(proc, "glBindTexture"))		return (void *)ofgl_BindTexture;
	/* gl1 resolves these to decide gl_config.multitexture; returning real
	 * per-unit setters (not the generic no-op) is what keeps TMU1's lightmap
	 * binds from clobbering TMU0's diffuse texture. */
	if (!strcmp(proc, "glActiveTexture") ||
		!strcmp(proc, "glActiveTextureARB"))	return (void *)ofgl_ActiveTexture;
	if (!strcmp(proc, "glClientActiveTexture") ||
		!strcmp(proc, "glClientActiveTextureARB"))
							return (void *)ofgl_ClientActiveTexture;
	if (!strcmp(proc, "glGenTextures"))		return (void *)ofgl_GenTextures;
	if (!strcmp(proc, "glDeleteTextures"))		return (void *)ofgl_DeleteTextures;
	if (!strcmp(proc, "glTexImage2D"))		return (void *)ofgl_TexImage2D;
	if (!strcmp(proc, "glTexSubImage2D"))		return (void *)ofgl_TexSubImage2D;

	/* draw */
	if (!strcmp(proc, "glDrawArrays"))		return (void *)ofgl_DrawArrays;
	if (!strcmp(proc, "glDrawElements"))		return (void *)ofgl_DrawElements;

	/* everything else: a safe no-op. NEVER return NULL -- gladLoadGLES1Loader
	 * sanity-checks the loader and a NULL glad_gl* would crash on first call. */
	return (void *)ofgl_noop;
}

/* ------------------------------------------------------------------------ *
 *  RI_* window/context glue (replaces gl1_sdl.c's SDL_GL implementation)
 * ------------------------------------------------------------------------ */

int
RI_PrepareForWindow(void)
{
	/* No GL window attributes to request -- the of_video framebuffer is
	 * already up (created by GLimp_InitGraphics). Return 0 = no extra flags. */
	return 0;
}

static int
ofgl_init_context(void *win, int width, int height)
{
	of_video_mode_t want, mode;

	ofgl_fb_clear.fb = NULL;
	(void)win;	/* no SDL_GL context; we bind our own gl* table */

	/* Request the actual scanout format, as the SM64 port does. Verify it
	 * before writing any pixels: an indexed surface cannot hold our RGB565
	 * output, even when its resolution is correct. */
	of_video_init();
	memset(&want, 0, sizeof(want));
	want.width = width;
	want.height = height;
	want.color_mode = OF_VIDEO_MODE_RGB565;
	if (of_video_check_mode(&want, &mode) != 0 || of_video_set_mode(&mode) != 0)
	{
		of_video_set_display_mode(OF_DISPLAY_TERMINAL);
		Com_Printf("of_gl1: failed to set %dx%d RGB565 video mode\n",
			want.width, want.height);
		return false;
	}

	of_video_get_mode(&mode);
	if (mode.color_mode != OF_VIDEO_MODE_RGB565)
	{
		/* Older runtimes applied only the resolution through set_mode. */
		of_video_set_color_mode(OF_VIDEO_MODE_RGB565);
		of_video_get_mode(&mode);
	}
	if (mode.color_mode != OF_VIDEO_MODE_RGB565 ||
		mode.width != want.width || mode.height != want.height ||
		mode.stride < mode.width * 2 || (mode.stride & 1) ||
		mode.stride > OF_VIDEO_MAX_STRIDE)
	{
		of_video_set_display_mode(OF_DISPLAY_TERMINAL);
		Com_Printf("of_gl1: invalid video mode: %dx%d stride=%d color=%d\n",
			mode.width, mode.height, mode.stride, mode.color_mode);
		return false;
	}
	ofgl_fb_width = mode.width;
	ofgl_fb_height = mode.height;
	ofgl_fb_stride = mode.stride;
	ofgl_set_guards(mode.width, mode.height);
	Com_Printf("of_gl1: RGB565 %dx%d stride=%d\n",
		ofgl_fb_width, ofgl_fb_height, ofgl_fb_stride);

	/* Bind gl1's gl* pointers to our mini-GL. No SDL_GL context exists. */
	if (!gladLoadGLES1Loader((GLADloadproc)RI_GetProcAddress))
	{
		of_video_set_display_mode(OF_DISPLAY_TERMINAL);
		Com_Printf("of_gl1: gladLoadGLES1Loader failed\n");
		return false;
	}

	/* Settle the kernel/display swap state with kernel-driven flips,
	 * clearing every back buffer through the UNCACHED alias (the display
	 * scans DRAM directly), before any drawing. Matches the soft renderer's
	 * SWimp_CreateRender; CMD_FLIP was found unreliable without this. */
	{
		int b;

		for (b = 0; b < 3; b++)
		{
			ofgl_refresh_fb();
			uint8_t *fb = ofgl_fb();

			if (!fb)
			{
				of_video_set_display_mode(OF_DISPLAY_TERMINAL);
				Com_Printf("of_gl1: video surface unavailable\n");
				return false;
			}
			memset(fb, 0, (size_t)ofgl_fb_stride * (size_t)ofgl_fb_height);
			of_video_flip();
			of_video_wait_flip();
		}
		ofgl_refresh_fb();
	}

	/* Initialize CPU matrices and the GPU's truecolor screen-space triangle
	 * path. The depth buffer uses the uncached alias for GPU/CPU visibility. */
	/* bisect switches; see the OFGL_DRAW_* notes */
	ofgl_draw_cv = Cvar_Get("ofgl_draw", "15", 0);
	ofgl_texfilter_cv = Cvar_Get("of_texfilter", "1", CVAR_ARCHIVE);
	ofgl_bisect_cv = Cvar_Get("ofgl_bisect", "0", 0);
	ofgl_world_cv = Cvar_Get("ofgl_world", "1", 0);
	ofgl_geometry_cv = Cvar_Get("ofgl_geometry", "1", 0);
	ofgl_alias_cv = Cvar_Get("ofgl_alias", "1", 0);
	ofgl_fragment_cv = Cvar_Get("ofgl_fragment", "1", 0);
	ofgl_hud_gpu_cv = Cvar_Get("ofgl_hud_gpu", "1", 0);
	ofgl_palette_cv = Cvar_Get("ofgl_palette", "1", 0);	/* 0: textures loaded from now on take two bytes a texel */
	ofgl_world_fetch_cv = Cvar_Get("ofgl_world_fetch", "1", 0);
	ofgl_guard_cv = Cvar_Get("ofgl_guard", "1", 0);	/* 0: the CPU clips at the sides of the view */
	/* 1: per-pixel lightmaps, screen blend and constant colours through the
	 * GPU material shader when the core has it; 0: per-vertex, as before. */
	ofgl_shader_cv = Cvar_Get("ofgl_shader", "1", 0);
	ofgl_overbright_cv = Cvar_Get("gl1_overbrightbits", "0", CVAR_ARCHIVE);
	/* With the per-pixel lightmaps: 1 = dynamic lights as additive GPU
	 * passes over static lightmaps, 0 = rebuilt into the lightmaps. */
	ofgl_gpudlights_cv = Cvar_Get("ofgl_gpudlights", "1", 0);
	/* 1 = gl1_intensity (2 or 4) applied by the material instead of a
	 * load-time texture prescale; read as each texture is uploaded. */
	ofgl_shader_intensity_cv = Cvar_Get("ofgl_shader_intensity", "0", 0);
	ofgl_intensity_cv = Cvar_Get("gl1_intensity", "2", CVAR_ARCHIVE);

	ofgl_mat4_identity(ofgl_proj);
	ofgl_mat4_identity(ofgl_mv_stack[0]);
	ofgl_mv_sp = 0;
	ofgl_gpu_ok = 0;

	if (OFQ2_Init(ofgl_fb_stride))
	{
		const struct of_capabilities *c = of_get_caps();

		Com_Printf("of_gl1: GPU caps: VERT_TRI=%d VCOLOR=%d VERT_TRI_RGB=%d "
			"XFORM_RGB=%d CLIP_LOAD=%d COMBINE=%d FASTTEX=%d GEOMETRY=%d WORKER=%d\n",
			OFQ2_Supports(OFQ2_CAP_VERT_TRI), OFQ2_Supports(OFQ2_CAP_VCOLOR),
			OFQ2_Supports(OFQ2_CAP_VERT_TRI_RGB),
			OFQ2_Supports(OFQ2_CAP_XFORM_RGB),
			OFQ2_Supports(OFQ2_CAP_CLIP_LOAD), OFQ2_Supports(OFQ2_CAP_COMBINE),
			OFQ2_HasFastTexMem(), OFQ2_Supports(OFQ2_CAP_GEOMETRY),
			OFQ2_Supports(OFQ2_CAP_GEOMETRY_WORKER));
		ofgl_fragment_blend = OFQ2_Supports(OFQ2_CAP_FRAGMENT) &&
			ofgl_fragment_cv->value != 0;
		Com_Printf("of_gl1: raw GPU hw_features = 0x%08x WIDE=%d FRAGMENT=%d\n",
			c ? c->hw_features : 0u, OFQ2_Supports(OFQ2_CAP_WIDE),
			OFQ2_Supports(OFQ2_CAP_FRAGMENT));

		/* The lightmap mirror, first in the fast tier while the GPU is
		 * idle (its fill needs the upload port). */
		ofgl_lmu_base = ~0u;
		ofgl_lmu_sync = ofgl_lmu_dirty = 0;
		ofgl_shader_key[0] = 0;
		ofgl_shader_live = 0;
		if (OFQ2_Supports(OFQ2_CAP_LIGHTMAP))
		{
			ofgl_lmu_base = OFQ2_FastAlloc(OFGL_LMU_BYTES, OFGL_LMU_FILL);
			/* Keep the mirror from the first page upload of the next map
			 * on, so the first frame needs no rebuild of every page. */
			ofgl_lmu_sync = ofgl_lmu_base != ~0u;
		}
		Com_Printf("of_gl1: GPU shader=%d lightmap unit=%d%s\n",
			OFQ2_Supports(OFQ2_CAP_SHADER), OFQ2_Supports(OFQ2_CAP_LIGHTMAP),
			ofgl_lmu_base != ~0u ? " (per-pixel lightmaps)" : "");

		if (OFQ2_Supports(OFQ2_CAP_VERT_TRI_RGB))
		{
			size_t zbytes = (size_t)ofgl_fb_width * (size_t)ofgl_fb_height * OFGL_Z_BYTES;
			uint8_t *zraw = (uint8_t *)malloc(zbytes + 63);

			if (zraw)
			{
				/* Whole lines of the GPU's render cache. */
				uint8_t *aligned = (uint8_t *)(((uintptr_t)zraw + 63) & ~(uintptr_t)63);

				ofgl_zraw = zraw;
				OFQ2_CacheClean(aligned, zbytes);
				ofgl_zbuf = (uint8_t *)of_uncached(aligned);
				ofgl_z_base = (uint32_t)(uintptr_t)ofgl_zbuf;
				ofgl_z_major = ofgl_fb_width * OFGL_Z_BYTES;
				ofgl_quick_rows = ofgl_count_quick_rows();
				ofgl_depth_parts = 0;
				ofgl_gpu_ok = 1;
			}
		}
	}

	if (!ofgl_gpu_ok)
	{
		of_video_set_display_mode(OF_DISPLAY_TERMINAL);
		Com_Printf("of_gl1: 3D initialization failed: RGB565 GPU or depth buffer unavailable\n");
		OFQ2_Shutdown();
		return false;
	}
	Com_Printf("of_gl1: framebuffer %dx%d RGB565 truecolor; 2D HUD + GPU-raster 3D\n",
		ofgl_fb_width, ofgl_fb_height);
	ofgl_async_flip_cv = Cvar_Get("ofgl_async_flip", "1", 0);
	ofgl_clear_cv = Cvar_Get("ofgl_clear", "0", 0);	/* 1: clear every frame's colours */
	ofgl_tint_cv = Cvar_Get("ofgl_tint", "1", 0);	/* 0: the flash as a pass of its own */
	ofgl_order_cv = Cvar_Get("ofgl_order", "1", 0);	/* see OFGL_FarToNear */
	ofgl_ahead_cv = Cvar_Get("ofgl_ahead", "1", 0);	/* 0: a frame waits for the one before */
	ofgl_flip_fence = ofgl_late.fence = 0;
	ofgl_last_index = -1;
	ofgl_flip_outstanding = 0;
	ofgl_draw_index = -1;
	if (ofgl_async_flip_cv->value && OFQ2_Supports(OFQ2_CAP_FLIP))
	{
		/* After the settling flips above: the kernel names the first
		 * free buffer without waiting. */
		ofgl_draw_index = of_video_acquire_next(-1, 0);
		if (ofgl_draw_index >= 0 && ofgl_draw_index <= 2)
		{
			ofgl_framebuffer = (uint8_t *)of_uncached(of_video_buffer_addr(ofgl_draw_index));
			ofgl_fb_clear.fb = NULL;
		}
		else
		{
			ofgl_draw_index = -1;
			ofgl_refresh_fb();
		}
	}
	Com_Printf("of_gl1: presentation %s\n", ofgl_draw_index >= 0 ? "GPU-queued flips" : "kernel flips");
	return true;
}

/* of_hires is the saved choice, written only after the player has confirmed the
 * picture (videomenu.c). of_mode is the mode of this session: a try that was not
 * confirmed is gone at the next start. */
int
RI_InitContext(void *win)
{
	cvar_t *saved = Cvar_Get("of_hires", "0", CVAR_ARCHIVE);
	cvar_t *mode = Cvar_Get("of_mode",
		saved->value == 2 ? "2" : saved->value != 0 ? "1" : "0", 0);
	int middle = mode->value == 2;	/* 400x300; any other set value is 640x480 */

	if (mode->value != 0)
	{
		if (ofgl_init_context(win, middle ? 400 : 640, middle ? 300 : 480))
		{
			return true;
		}
		Com_Printf("of_gl1: %s failed, back to 320x240\n", middle ? "400x300" : "640x480");
		Cvar_Set("of_mode", "0");
	}
	return ofgl_init_context(win, 320, 240);
}

void
RI_EndFrame(void)
{
	/* GL1 batches the last font/HUD texture until presentation. Flush it onto
	 * this draw buffer before the flip, just as the SDL backend does. */
	extern void R_ApplyGLBuffer(void);
	R_ApplyGLBuffer();
	/* A frame without any draw still shows its cleared buffer. */
	if (ofgl_deferred_clear)
	{
		(void)ofgl_fb();
	}
	ofgl_world_covers = 0;

	/* Present this frame, then clear the new draw buffer (RGB565) so the next
	 * frame starts clean (2D-only frames never call glClear). */

	ofgl_bisect_tick();
	OFQ2_TextureFilter(ofgl_texfilter_cv && ofgl_texfilter_cv->value != 0);
	/* The next frame's 3D starts from the state its own pass armed. */
	OFQ2_RestoreFragment();
	/* A screen blend belongs to the frame that set it. */
	OFGL_SetPolyBlend(NULL);

	if (ofgl_draw_index >= 0)
	{
		/* Nothing was drawn (no draw took a buffer): keep the picture on
		 * screen instead of presenting an empty one. */
		if (!ofgl_framebuffer)
		{
			return;
		}
		/* One swap in flight: the previous one must have happened before
		 * a buffer is queued behind it. Its flip retired at this frame's
		 * acquire, so this waits at most for that vertical blank. Working
		 * ahead, the GPU itself waits for it, at the new flip. */
		if (ofgl_flip_outstanding && !ofgl_ahead_cv->value)
		{
			of_video_wait_flip();
		}
		ofgl_last_index = ofgl_flip_outstanding ? ofgl_flip_index : -1;
		ofgl_flip_index = ofgl_draw_index;
		ofgl_flip_id = ofgl_frame_id;
		ofgl_flip_fence = OFQ2_FlipTo(ofgl_draw_index);
		if (!ofgl_flip_fence)
		{
			Com_Error(ERR_FATAL, "of_gl1: flip submission failed");
		}
		OFQ2_KickNow();
		ofgl_flip_mark = OFQ2_QueueMark();
		ofgl_busy_us = of_time_us();
		ofgl_gpu_pending = 1;
		ofgl_flip_outstanding = 1;
		ofgl_framebuffer = NULL;
		ofgl_fb_clear.fb = NULL;
		return;
	}

	/* Drain any 3D the HUD pass didn't already drain (e.g. a frame with no 2D):
	 * the kernel flip must not present a half-rasterised buffer. */
	if (ofgl_gpu_pending)
	{
		OFQ2_Finish();
		ofgl_gpu_pending = 0;
	}
	ofgl_done_id = ofgl_frame_id++;

	of_video_flip();
	ofgl_refresh_fb();
	/* of_video_surface() now names the next draw buffer; queue its clear on the
	 * GPU and publish it immediately, so the fill overlaps the client frame
	 * instead of costing the CPU a full-screen uncached memset. */
	ofgl_clear_fb565();
	if (ofgl_gpu_pending)
	{
		/* Advisory kicks retain short batches; this clear must start now. */
		OFQ2_KickNow();
	}
}

void
RI_ShutdownContext(void)
{
	/* The renderer is recreated by vid_restart. Drain before freeing any
	 * memory referenced by the GPU, including SDRAM textures and depth. */
	OFQ2_Shutdown();
	ofgl_gpu_pending = 0;
	ofgl_gpu_ok = 0;
	ofgl_draw_index = -1;
	ofgl_flip_fence = ofgl_late.fence = 0;
	ofgl_last_index = -1;
	ofgl_flip_outstanding = 0;
	ofgl_deferred_clear = 0;
	ofgl_frame_begun = ofgl_world_covers = 0;
	ofgl_next_index = -1;
	OFGL_SetDrawBounds(NULL, NULL);
	OFGL_SetWorldDraw(0);
	ofgl_batch_world = 0;
	ofgl_framebuffer = NULL;
	ofgl_fb_clear.fb = NULL;
	for (int i = 0; i < OFGL_MAX_TEX; i++)
	{
		ofgl_release_tex(&ofgl_tex[i]);
	}
	/* The next context restarts the fast texture tier and its generation. */
	memset(ofgl_hud_tex, 0, sizeof(ofgl_hud_tex));
	for (int i = 0; i < OFGL_LM_BLOCKS; i++)
	{
		free(ofgl_lm[i]);
		ofgl_lm[i] = NULL;
	}
	ofgl_lm_bytes = 0;
	ofgl_lm_dropped = 0;
	ofgl_lmu_base = ~0u;
	ofgl_lmu_sync = ofgl_lmu_dirty = 0;
	ofgl_lmu_draw = ofgl_lmu_batch = ofgl_lmu_tri = 0;
	ofgl_lmu_hint = NULL;
	ofgl_tint_active = ofgl_const_hint = ofgl_vcolor_hint = 0;
	ofgl_polyblend_folded = 0;
	ofgl_shader_live = 0;
	ofgl_alias_plans_free();
	ofgl_lm_cur = NULL;
	ofgl_lm_active = 0;
	free(ofgl_zraw);
	ofgl_zraw = ofgl_zbuf = NULL;
	ofgl_z_base = 0;
	ofgl_z_major = 0;
	ofgl_flat_ready = 0;
	ofgl_gen_next = 1;
	ofgl_proj_sp = ofgl_mv_sp = 0;
	ofgl_proj_over = ofgl_mv_over = 0;
	ofgl_mat_mode = GL_MODELVIEW;
	ofgl_obj_dirty = 1;
	ofgl_active_tmu = ofgl_client_tmu = 0;
	memset(ofgl_tex_bound, 0, sizeof(ofgl_tex_bound));
	memset(&ofgl_va_vertex, 0, sizeof(ofgl_va_vertex));
	memset(ofgl_va_texcoord_tmu, 0, sizeof(ofgl_va_texcoord_tmu));
	memset(&ofgl_va_color, 0, sizeof(ofgl_va_color));
	ofgl_tex2d_on[0] = 1;
	ofgl_tex2d_on[1] = 0;
	ofgl_texenv[0] = ofgl_texenv[1] = GL_REPLACE;
	ofgl_depth_test = ofgl_depth_mask = 1;
	ofgl_blend_on = ofgl_cull_on = 0;
	ofgl_depth_scale = 1.0f;
	ofgl_cull_face = GL_FRONT;
	ofgl_front_face = GL_CCW;
	ofgl_Color4f(1, 1, 1, 1);
}

void
RI_SetVsync(void)
{
}

void
RI_UpdateGamma(void)
{
}

qboolean
RI_IsVSyncActive(void)
{
	return false;
}

void
RI_GetDrawableSize(int *width, int *height)
{
	if (width)
	{
		*width = ofgl_fb_width;
	}
	if (height)
	{
		*height = ofgl_fb_height;
	}
}

int
RI_GetSDLVersion(void)
{
	return 0;
}

/* Quake: which of the three buffers this picture goes to (the status bar is
 * redrawn only where it is out of date). */
int
OFGL_BufferIndex(void)
{
	(void)ofgl_fb();
	return ofgl_draw_index;
}
