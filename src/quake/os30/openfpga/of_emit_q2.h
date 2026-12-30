/*
 * Quake II openfpgaOS GPU submit layer.
 *
 * Only openfpga/of_emit_q2.c includes of_gpu.h. Renderer translation units use
 * this narrow mirror API so the SDK's file-static GPU ring state has exactly
 * one owner.
 */

#ifndef OPENFPGA_OF_EMIT_Q2_H
#define OPENFPGA_OF_EMIT_Q2_H

#include <stdint.h>

#define OFQ2_EMIT_COLORMAP  (1 << 0)
#define OFQ2_EMIT_BLEND     (1 << 1)	/* OF_GPU_SPAN_BLEND: src-over by const_alpha */
#define OFQ2_EMIT_SKIP_ZERO (1 << 2)
#define OFQ2_EMIT_PERSP     (1 << 5)
#define OFQ2_EMIT_TRANSLUC  (1 << 6)
#define OFQ2_EMIT_TRUECOLOR (1 << 7)	/* OF_GPU_SPAN_TRUECOLOR: RGB565 direct color */

#define OFQ2_PARAM_ATTR_AFFINE    0
#define OFQ2_PARAM_ATTR_PERSP     1
#define OFQ2_PARAM_ATTR_SOLID     2
#define OFQ2_PARAM_ATTR_PERSP_Q29 3

#define OFQ2_PARAM_AXIS_X 0
#define OFQ2_PARAM_AXIS_Y 1

#define OFQ2_PARAM_Z_NONE       0
#define OFQ2_PARAM_Z_WRITE_ZI   1
#define OFQ2_PARAM_Z_TEST_ZI    2
#define OFQ2_PARAM_Z_TEST_WRITE 3

#define OFQ2_PARAM_SPAN_MAX_RECORDS 512u

typedef struct ofq2_param_span_record_s {
	uint16_t u;
	uint16_t v;
	uint16_t count;
} ofq2_param_span_record_t;

typedef struct ofq2_param_span_list_s {
	uint32_t fb_base;
	int32_t fb_major_step;
	int32_t fb_minor_step;

	uint32_t tex_addr;
	uint16_t tex_width;
	uint16_t tex_w_mask;
	uint16_t tex_h_mask;

	uint8_t flags;
	uint8_t colormap_id;
	uint8_t attr_mode;
	uint8_t span_axis;
	uint8_t z_mode;
	uint8_t q29_attr_shift;
	uint8_t reserved[2];

	int32_t attr_origin[3];
	int32_t attr_du[3];
	int32_t attr_dv[3];

	int32_t light_origin;
	int32_t light_du;
	int32_t light_dv;

	int32_t clamp_min[3];
	int32_t clamp_max[3];

	uint32_t z_base;
	int32_t z_major_step;
	int32_t z_minor_step;
} ofq2_param_span_list_t;

/* Mirror of of_texture_t (of_texture.h) — an opaque GPU texture handle the
 * renderer embeds in image_t. Layout MUST match of_texture_t; of_emit_q2.c
 * static-asserts it and casts between them. The renderer reads only `addr`
 * (the GPU byte address for tex_addr records) and treats the rest as opaque;
 * all state-mutating ops go through the OFQ2_Tex* wrappers below, because the
 * of_texture manager — like of_gpu — is header-only static and must be driven
 * from the single of_emit_q2.c translation unit. */
typedef struct ofq2_texture_s {
	uint16_t width;
	uint16_t height;
	uint32_t addr;      /* GPU byte address (fast offset or SDRAM GPU addr) */
	const void *src;
	uint8_t  flags;     /* the SDK's bits 0 and 1, and OFQ2_TEX_FORMAT */
} ofq2_texture_t;

/* One byte a texel (OFQ2_CAP_PALETTE), and the second palette instead of the
 * first: bits 14 and 11 of the 0x4A control word, eight places lower. */
#define OFQ2_TEX_INDEXED 0x40u
#define OFQ2_TEX_SECOND  0x08u
#define OFQ2_TEX_FORMAT  (OFQ2_TEX_INDEXED | OFQ2_TEX_SECOND)

/* Mirror of of_gpu_tri_state_t — sticky per-skin surface state for the
 * hardware vertex-triangle path (CMD_SET_TRI_STATE / CMD_DRAW_VERT_TRI).
 * The GPU derives all four planes from the raw per-vertex values, so
 * there is no attr/light plane or q29 shift here. */
typedef struct ofq2_tri_state_s {
	uint32_t fb_base;
	int32_t fb_major_step;
	int32_t fb_minor_step;

	uint32_t tex_addr;
	uint16_t tex_width;
	uint16_t tex_w_mask;
	uint16_t tex_h_mask;

	uint8_t flags;
	uint8_t colormap_id;
	uint8_t z_mode;

	int32_t clamp_min[2];
	int32_t clamp_max[2];

	uint32_t z_base;
	int32_t z_major_step;
	int32_t z_minor_step;

	int16_t clip_x0, clip_x1;
	int16_t clip_y0, clip_y1;

	/* sticky attr mode: 0 = PERSP (default; REQUIRED for the 0x4B
	 * vert-tri path, whose derivation emits plain persp planes),
	 * 1 = PERSP_Q29 (for the 0x4D records path with CPU-solved Q29
	 * planes; the per-triangle shift rides in the 0x4D payload, only
	 * the MODE bit is sticky).  memset-zero keeps the old behavior. */
	uint8_t attr_q29;

	/* Truecolor extras — 0x4A control bits 28..31 plus payload word 16.
	 * These mirror the like-named of_gpu_tri_state_t fields ONE FOR ONE and
	 * MUST all be forwarded: the SDK builds the control word from them, so a
	 * field left unset here lands as a live GPU mode bit.  (Historic bug: the
	 * emit layer built its of_gpu_tri_state_t field-by-field on the stack and
	 * these five were never written, so mirror/combine/subpixel-Y were driven
	 * by whatever the stack held — random texture mirroring and a texel*C+D
	 * combine reading payload words that were never sent.) */
	uint8_t mirror_s, mirror_t;	/* G_TX_MIRROR-style reflect addressing; ignored
					 * (always off) on the standard os30 core */
	uint8_t const_alpha;		/* src alpha 0..255 for OFQ2_EMIT_BLEND */
	uint8_t cd_combine;		/* 1 = clamp(texel*C + D); needs the 22-word 0x4E
					 * and OFQ2_CAP_COMBINE (absent on standard os30) */
	uint8_t subpix_y;		/* 1 = vertex y is Q12.4, not an integer scanline */
	uint8_t tex_format;		/* the texture's flags & OFQ2_TEX_FORMAT */
} ofq2_tri_state_t;

#define OFQ2_CAP_SPAN             (1u << 0)
#define OFQ2_CAP_PERSP            (1u << 1)
#define OFQ2_CAP_ALPHA            (1u << 2)
#define OFQ2_CAP_FLIP             (1u << 3)
#define OFQ2_CAP_PARAM_SPAN_LIST  (1u << 4)
#define OFQ2_CAP_PARAM_SPAN_Z     (1u << 5)
#define OFQ2_CAP_PARAM_SPAN_ZTEST (1u << 6)
#define OFQ2_CAP_Q29_SCALE        (1u << 7)
#define OFQ2_CAP_PARAM_TRI        (1u << 8)
#define OFQ2_CAP_VERT_TRI         (1u << 9)
#define OFQ2_CAP_PARAM_TRI_RECS   (1u << 10)
#define OFQ2_CAP_XFORM_TRI        (1u << 11)
#define OFQ2_CAP_VCOLOR           (1u << 12)	/* per-vertex RGB565 truecolor */
#define OFQ2_CAP_XFORM_RGB        (1u << 13)	/* 0x52 xform_tri_rgb truecolor cluster */
#define OFQ2_CAP_VERT_TRI_RGB     (1u << 14)	/* 0x4E vert_tri_rgb: screen-space truecolor tri */
#define OFQ2_CAP_CLIP_LOAD        (1u << 15)	/* 0x56 load_vert_clip + 0x54 draw_indexed_tri */
#define OFQ2_CAP_COMBINE          (1u << 16)	/* texel*C+D combiner (22-word 0x4E) */
#define OFQ2_CAP_GEOMETRY         (1u << 17)	/* packed raw geometry, 0x59 + 0x5B */
#define OFQ2_CAP_GEOMETRY_WORKER  (1u << 18)	/* independent worker: up to 32 raw vertices/packet */
/* Half-Life profile extension (standard os30 since core 0.9.7), advertised in
 * GPU_STATUS rather than the caps word; implies the worker it extends. */
#define OFQ2_CAP_WIDE             (1u << 19)	/* 0x5D: Q24.8 raw vertices, six words (status bit 14) */
#define OFQ2_CAP_FRAGMENT         (1u << 20)	/* 0x60 fragment state (status bit 12) */
#define OFQ2_CAP_FETCH            (1u << 21)	/* 0x5F fan fetch (status bit 16, needs WIDE) */
#define OFQ2_CAP_INDEXED_FETCH    (1u << 22)	/* 0x65 command-list fetch (status bit 17) */
/* Lightmap unit (0x66, status bit 19) with the in-stream fast-tier upload
 * (0x67, status bit 18) and a fast texture tier to hold the map: the unit
 * reads through the texture port, which the fast tier owns while world
 * textures live there. Needs OFQ2_CAP_FRAGMENT. */
#define OFQ2_CAP_LIGHTMAP         (1u << 23)
/* Material shader (0x69, status bit 21; OS30_SHADER cores only). */
#define OFQ2_CAP_SHADER           (1u << 24)
/* 0x60 control bit 6: one colour mixed over every pixel (status bit 22). */
#define OFQ2_CAP_TINT             (1u << 25)
/* Vertices without texture coordinates (0x6A, 0x6C), which come from a command
 * list (0x6B), one 0x5B for several triangles, 0x60 with its first word alone,
 * and the depth factor of 0x50 (status bit 23). Implies INDEXED_FETCH. */
#define OFQ2_CAP_BARE             (1u << 26)
/* A clear with OFQ2_CLEAR_GPU_ONLY takes no time if its rows are whole 64-byte
 * lines without a gap: up to 15 a row and 255 rows. The cores that can do that
 * have no bit for it, but they came with bit 22. */
#define OFQ2_CAP_QUICK_CLEAR      OFQ2_CAP_TINT
/* The same for 20 lines a row and 511 rows (status bit 24). */
#define OFQ2_CAP_LARGE_CLEAR      (1u << 27)
/* Textures of one byte a texel: an entry of a palette of 512 RGB565 colours in
 * the GPU (0x6D, status bit 25). Here it is two palettes of 256. */
#define OFQ2_CAP_PALETTE          (1u << 28)

/* Mirror of of_gpu_shader_t (of_gpu_shader.h): per pixel
 *   c = texel (times the vertex colour unless RAW)
 *   c = min(M, round(c * source * scale / M) + add)
 *   c = lerp(c, target, weight / 256), then lerp(c, post_target, post_weight / 256)
 * with source WHITE, TINT (constant) or LIGHTMAP (the 0x66 luxel). */
#define OFQ2_SHADER_WHITE    0u
#define OFQ2_SHADER_TINT     (1u << 16)
#define OFQ2_SHADER_LIGHTMAP (2u << 16)
#define OFQ2_SHADER_DOUBLE   (1u << 18)
#define OFQ2_SHADER_RAW      (1u << 19)
#define OFQ2_SHADER_QUAD     (1u << 22)
typedef struct {
	uint32_t flags;
	uint16_t tint, add, target;
	uint16_t weight;
	uint16_t post_target;
	uint16_t post_weight;
} ofq2_shader_t;

/* Select the material for the following draws (state-cached); NULL restores
 * legacy shading. Returns 0 without OFQ2_CAP_SHADER. */
int OFQ2_SetShader(const ofq2_shader_t *shader);

/* Fast-tier memory for the lightmap unit. Alloc takes `nbytes` from the fast
 * texture allocator and fills it with `fill` through the upload port, which
 * needs an idle GPU (call it right after OFQ2_Init). Returns the GPU address
 * (fast-tier offset), or ~0u. Upload stores words through the command stream
 * (0x67): ordered with the draws around it, no drain. `flush` drops the
 * texture cache after the last word, so later draws read them. */
uint32_t OFQ2_FastAlloc(uint32_t nbytes, uint16_t fill);
int OFQ2_FastUpload(uint32_t gpu_addr, const void *src, uint32_t nbytes, int flush);
/* `rows` rows of `row_words` (1..254) words, one 0x67 each, in one ring
 * reservation: from `src` (stride src_pitch bytes) to gpu_addr (stride
 * dst_pitch bytes). Both addresses word-aligned. */
int OFQ2_FastUploadRect(uint32_t gpu_addr, uint32_t dst_pitch, const void *src,
	uint32_t src_pitch, uint32_t row_words, uint32_t rows);

/* Bind a lightmap at `gpu_addr`: luxel row pitch 2^pitch_log2, 2^shift
 * texels per luxel. Arms the fragment state the unit needs. Draws whose tri
 * state carries OFQ2_EMIT_COLORMAP are then lit per pixel. */
int OFQ2_LightmapBind(uint32_t gpu_addr, unsigned pitch_log2, unsigned shift);
/* Per-face texel offsets {t_add << 16 | s_add} for the following draws. */
int OFQ2_LightmapFace(uint32_t face);
void OFQ2_LightmapOff(void);
/* A command list (OFQ2_DrawCommandList) holding 0x66000001, `face` was just
 * queued: the GPU will hold this face. Keeps the state cache exact. */
void OFQ2_LightmapFaceListed(uint32_t face);

/* Have the GPU read `count` (1..1024) command words from `words` and execute
 * them in place of this command, exactly as if they had been streamed.
 * The list must be written back from the D-cache (OFQ2_CacheClean) and must
 * not change until every draw that names it has retired. */
int OFQ2_DrawCommandList(const uint32_t *words, unsigned count);

/* Translucency through the 0x60 fragment state (OFQ2_CAP_FRAGMENT): source
 * over destination as (src * a + dst * (255 - a) + 127) / 255 per channel,
 * replacing the plain pipeline's 6-bit, 4x4-dithered const_alpha blend for
 * every OFQ2_EMIT_BLEND draw until the next call. A 4-word command, so a new
 * alpha no longer needs a new 0x4A surface state. Returns 0 without the cap. */
int OFQ2_SetBlendAlpha(int alpha);
void OFQ2_SetFragment2D(void);
void OFQ2_SetFragment2DAlpha(int alpha);
/* Mix an RGB565 colour over every pixel of the 3D draws from here on, as a
 * blended rectangle with this alpha over the finished view would. Alpha 0
 * ends it; 2D draws never get it. Returns 0 without OFQ2_CAP_TINT. */
int OFQ2_SetTint(uint16_t rgb, int alpha);
void OFQ2_RestoreFragment(void);
/* Arm any 0x60 control (OF_GPU_FRAG_* layout: blend[2:0], depth function
 * [5:3] in GL order, enable[7], alpha[15:8]) for the following 3D draws;
 * returns the control it replaces, or ~0u without OFQ2_CAP_FRAGMENT. */
uint32_t OFQ2_SetFragmentControl(uint32_t control);

/* Up to 32 packed vertices, five words each: slot, signed XY, signed Z/RGB,
 * S, T. Fan indices and culling are submitted in one ring reservation.
 * Large upload packets require the separately advertised worker capability;
 * inline geometry cores retain their three-vertex packet limit. */
int OFQ2_DrawGeometryFan(const uint32_t *vertices, unsigned count, unsigned cull);

/* Wide raw vertices (OFQ2_CAP_WIDE), six words each: slot | RGB565 << 16,
 * X, Y, Z (signed Q24.8 object units), S, T (Q16.16 texels). The worker
 * transforms them with the armed 0x50 object state exactly like 0x59, with
 * 64 times finer positions. A packet is one 0x5D upload of `count` (3..32)
 * vertices into slots 0..count-1 followed by `triangle_count` 0x5B indices.
 * Begin reserves it and returns where the caller writes 6 * count vertex
 * words, then triangle_count pairs {0x5B000001, slot0 | slot1 << 5 |
 * slot2 << 10 | cull << 15}; Commit publishes it. NULL = not available (no
 * capability, or 0x4A / 0x50 not armed). Nothing else may emit in between. */
#define OFQ2_WIDE_BATCH_TRIANGLES 64u
uint32_t *OFQ2_WideBatchBegin(unsigned count, unsigned triangle_count);
void OFQ2_WideBatchCommit(void);
/* The same with triangles from a command list (OFQ2_DrawCommandList), which
 * needs OFQ2_CAP_INDEXED_FETCH. */
uint32_t *OFQ2_WideListBegin(unsigned count);
void OFQ2_WideListCommit(const uint32_t *list, unsigned words);
/* The same without texture coordinates (OFQ2_CAP_BARE): the list brings them,
 * {0x6B000000 | 2 * count, s0, t0, s1, t1, ...}, in front of the triangles.
 * vertex_words 2: Y << 16 | X, RGB565 << 16 | Z, signed 8.8 object units, for
 * the slots 0 to count-1 in order. vertex_words 4: the first four words of a
 * wide vertex. The result is that of the wide vertex. */
#define OFQ2_TEXCOORDS(count) (0x6b000000u | 2u * (count))
#define OFQ2_TRIANGLES(count) (0x5b000000u | (count))	/* up to 127 */
uint32_t *OFQ2_BareListBegin(unsigned count, unsigned vertex_words);
/* Triangles (slot0 | slot1 << 5 | slot2 << 10 | cull << 15, up to 127) between
 * corners that are in the slots already (OFQ2_CAP_BARE). */
int OFQ2_DrawSlots(const uint32_t *triangles, unsigned count);

/* Eight words per changed slot: slot, clip X/Y/W, S/T, RGB565, depth.
 * The packed index word includes the two hardware winding-rejection bits. */
int OFQ2_DrawClipIndexed(const uint32_t *vertices, unsigned count, uint32_t triangle);

/* Transform-stage object state (CMD_SET_OBJECT_STATE 0x50): sticky matrix +
 * projection consts.  Mirrors of_gpu_object_state_t.  Emitted on top of an
 * OFQ2_SetTriState() surface; feeds OFQ2_DrawXformTri(). */
typedef struct {
	int32_t matrix[5][4];	/* row-major Q16.16; rows 0-2 cam, 3-4 s/t (N=5) */
	int32_t xcenter, ycenter;
	int32_t xscale, yscale;
	int32_t near_clip;	/* Q16.16 min cam.z */
	uint8_t rows;		/* 3 (alias) or 5 (world) */
	uint8_t q29_en;		/* world: Q29-scale the derived planes */
	uint8_t q29_shift;	/* CPU conservative magnitude shift (0..31) */
	uint8_t depth_256;	/* depth of raw vertices * 256 (OFQ2_CAP_BARE), at most
				 * 0x7fffff00: of a camera space 16 times as large, the
				 * depth of a weapon (OFGL depth scale 16) */
	uint32_t serial;	/* not sent: 0, or a number that names these contents */
} ofq2_object_state_t;

int OFQ2_Init(int fb_stride);
void OFQ2_Shutdown(void);
int OFQ2_Supports(uint32_t cap);
/* 1 if the GPU has dedicated fast texture memory (CRAM); 0 = SDRAM-only, where
 * GPU textures consume the app heap in place. */
int OFQ2_HasFastTexMem(void);
/* Dithered texture filter for the 3D view; waits for the GPU on a change. */
void OFQ2_TextureFilter(int on);

void OFQ2_BindFramebuffer(uint8_t *fb, int stride);
void OFQ2_Kick(void);
/* Publish immediately; leaves pending work for the existing Finish barriers. */
void OFQ2_KickNow(void);
void OFQ2_Finish(void);
void OFQ2_QueueFrame(int drain);
/* Microseconds that the CPU waited for room for its commands since the last call */
uint32_t OFQ2_RoomWaited(void);
uint32_t OFQ2_QueueMark(void);
void OFQ2_QueueDrainTo(uint32_t mark);
void OFQ2_PrepareForCPU(void);
void OFQ2_TextureCacheFlush(void);

/* GPU-queued page flip (CMD_FLIP): returns the fence token to pass to
 * of_video_acquire_next(). Call OFQ2_NotifyFlipRetired() once acquire
 * succeeds — the retired flip proves all earlier raster work retired. */
uint32_t OFQ2_FlipTo(int idx);
/* Read the completion register once without flushing or pumping the queue. */
int OFQ2_FlipReached(uint32_t token);
void OFQ2_NotifyFlipRetired(void);

void OFQ2_CacheClean(const void *addr, uint32_t size);
void OFQ2_CacheCleanOnce(const void *addr, uint32_t size);
void OFQ2_CacheCleanForget(const void *addr, uint32_t size);

int OFQ2_DrawParamSpanList(const ofq2_param_span_list_t *params,
		const ofq2_param_span_record_t *records, uint32_t record_count);

/* Hardware triangle edge walker (CMD_DRAW_PARAM_TRI): same plane/
 * control/z header as a span list, but the GPU generates the
 * per-scanline records from three vertices. vx[] is signed Q12.4
 * subpixel x, vy[] is the signed integer scanline. Clips to
 * [clip_x0, clip_x1) x [clip_y0, clip_y1), ceil fill both edges.
 * One triangle = 37 ring words. Gate on OFQ2_CAP_PARAM_TRI.
 *
 * When OFQ2_CAP_PARAM_TRI_RECS is present and the attr mode is
 * PERSP/PERSP_Q29, this transparently lowers to the records-only form
 * (0x4A sticky surface state + 17-word 0x4D per triangle) and only
 * re-arms the 0x4A when a surface-relevant field or the clip rect
 * changed — the cmdlog/stat/return contract is unchanged. */
int OFQ2_DrawParamTri(const ofq2_param_span_list_t *params,
		const int16_t vx[3], const int16_t vy[3],
		int16_t clip_x0, int16_t clip_x1,
		int16_t clip_y0, int16_t clip_y1);

/* ---- Fast-texture management (wraps of_texture.h; driven from of_emit_q2.c).
 * Portable: on a target without dedicated fast texture memory (e.g. MiSTer,
 * tex_fast_size == 0) every texture stays in SDRAM and `addr` is the same
 * GPU-space value the renderer derived from raw pointers before — no #ifdef. */

/* Once, after OFQ2_Init()/GPU init (OFQ2_Init calls this internally). */
void OFQ2_TexInit(void);

/* Per-level reset of the fast allocator + colormap; bumps the generation so
 * stale handles can be detected and lazily re-created. Call after D_FlushCaches. */
void OFQ2_TexReset(void);

/* Give back the fast memory of a texture that was created with nbytes and
 * clear its handle; textures in SDRAM are the caller's. The caller has waited
 * for the draws that use it. OFQ2_TexRoom: the fast memory that is free now,
 * in all (0 on a target without it). */
void OFQ2_TexFree(ofq2_texture_t *t, uint32_t nbytes);
uint32_t OFQ2_TexRoom(void);

/* Current generation; image_t stores the gen its ftex was built in so a
 * cache-hit image whose gen is stale can be re-created (R_FindImage). */
uint32_t OFQ2_TexGeneration(void);

/* Create/refresh a STATIC texture handle from a contiguous pixel+mip block
 * (nbytes). Packs into fast memory if it fits, else points at SDRAM in place
 * (pixels must stay resident). Idempotent to call again after a reset. */
void OFQ2_TexCreate(ofq2_texture_t *t, const void *pixels,
		uint16_t w, uint16_t h, uint32_t nbytes);

/* The same with one byte a texel and the colours of a palette (0 or 1), for fast
 * memory only; index is aligned to four bytes. Returns 0 and leaves t alone
 * without OFQ2_CAP_PALETTE or without room. */
int OFQ2_TexCreateIndexed(ofq2_texture_t *t, const uint8_t *index,
		uint16_t w, uint16_t h, int palette);

/* Set the 256 colours of a palette, for the draws that follow. A colour of 0 is
 * the transparent texel. Returns 0 without OFQ2_CAP_PALETTE. */
int OFQ2_TexPalette(int palette, const uint16_t *colors);

/* Set the active colormap (palookup); co-locates it in fast + SDRAM and
 * programs GPU_PALOOKUP_BASE for the active domain. Replaces OFQ2_PalookupUpload
 * for the single-slot (vid_colormap) case. `cm` must be SDRAM. */
void OFQ2_TexSetColormap(const void *cm, uint32_t nbytes);

/* Route the GPU fetch domain to where this texture lives (fast vs SDRAM),
 * moving the colormap with it; drains only when the domain actually changes.
 * Call once per render phase that switches tiers (statics packed together =
 * one flip). Safe no-op on SDRAM-only targets. */
void OFQ2_TexBind(const ofq2_texture_t *t);

/* Domain-only variant for renderers that pack tex_addr directly into span/tri
 * RECORDS (and read of_texture_gpu_addr/.addr): routes the fetch domain + moves
 * the colormap, but emits NO SET_TEXTURE. Drains only on an actual tier change,
 * so it is a cheap no-op when called per-surface within one domain. */
void OFQ2_TexBindDomain(const ofq2_texture_t *t);

/* Route the fetch domain back to SDRAM (and the SDRAM colormap copy). Call
 * after a fast-memory render phase so subsequent SDRAM-addressed draws (e.g.
 * legacy raw-pointer tex_addr) fetch correctly. No-op on SDRAM-only targets. */
void OFQ2_TexDomainSDRAM(void);

/* Hardware vertex-triangle path (CMD_DRAW_VERT_TRI): the GPU derives
 * the four perspective planes (s*zi, t*zi, zi, light) from raw
 * per-vertex values — no CPU plane solve and no CPU edge walk. Set the
 * sticky surface state once per skin via OFQ2_SetTriState, then stream
 * triangles. OFQ2_SetTriState is idempotent: it re-emits the GPU state
 * only when the descriptor changed or another command type dirtied the
 * sticky state. Returns 0 (no draw) if the cap is absent.
 *
 * Per vertex: x Q12.4 subpixel, y integer scanline, s/t/zi signed
 * Q16.16 RAW, light Q6 colormap row (0..63).
 *
 * OFQ2_DrawVertTri (0x4B) is only reachable from the soft renderer, which is
 * not linked. The standard os30 core (0.9.7, GC_NO_VERT_TRI_CI) drains 0x4B
 * without drawing although it still sets OF_HW_GPU_VERT_TRI for 0x4A/0x4E;
 * the gl1 renderer draws every triangle with 0x4E or the geometry worker. */
int OFQ2_SetTriState(const ofq2_tri_state_t *st);
/* The state that is set, for another texture, depth mode and clip rectangle.
 * 0: none is, use OFQ2_SetTriState. */
int OFQ2_ChangeTriState(const ofq2_texture_t *tex, uint8_t z_mode, int16_t x0, int16_t x1, int16_t y0, int16_t y1);
int OFQ2_DrawVertTri(const int16_t x[3], const int16_t y[3],
		const int32_t s[3], const int32_t t[3],
		const int32_t zi[3], const uint8_t light[3]);

/* Transform-stage triangle (CMD_DRAW_XFORM_TRI 0x51): the GPU does the M*v
 * transform + perspective projection + plane derive.  Hand RAW model/world
 * verts (signed Q16.16) instead of screen verts.  Needs OFQ2_SetObjectState()
 * (matrix/proj) + OFQ2_SetTriState() (surface) armed.  s/t are passthrough for
 * rows==3 (alias); ignored (matrix-computed) for rows==5 (world).  light[] Q6
 * rows (0..63).  Returns 0 (no draw) if the cap is absent / state not armed. */
int OFQ2_SetObjectState(const ofq2_object_state_t *st);
/* Invalidate the 0x50 object-state shadow (call once per frame at the start of
 * the world tri pass) so the next SetObjectState re-arms the sticky HW. */
void OFQ2_ObjectStateReset(void);
int OFQ2_DrawXformTri(const int32_t vx[3], const int32_t vy[3],
		const int32_t vz[3], const int32_t s[3], const int32_t t[3],
		const uint8_t light[3]);
/* Truecolor sibling (0x52): per-vertex RGB565 instead of an 8-bit light row.
 * Same armed-state contract; gate on OFQ2_CAP_XFORM_RGB. */
int OFQ2_DrawXformTriRGB(const int32_t vx[3], const int32_t vy[3],
		const int32_t vz[3], const int32_t s[3], const int32_t t[3],
		const uint16_t rgb[3]);

/* Screen-space truecolor triangle (0x4E vert_tri_rgb): the CPU has already
 * projected to screen space. x Q12.4 subpixel, y integer scanline, s/t Q16.16
 * raw texel, zi=1/z Q16.16 (perspective), rgb[3] RGB565, depth=1/w*2^30 (z
 * test). Needs a 0x4A surface state armed; gate on OFQ2_CAP_VERT_TRI_RGB. */
/* Final 17-word 0x4E payload; all words are required. */
int OFQ2_DrawVertTriRGBPacked(const uint32_t words[17]);
/* ... written in place: 18 words, w[0] is set, w[1..17] are the payload. */
/* Vertices whose number is known only at the end: up to max_count (32), six
 * words each, and up to max_words words of commands right behind the last
 * one, which the caller writes too. Commit both numbers. */
uint32_t *OFQ2_WideVerticesBegin(unsigned max_count, unsigned max_words);
void OFQ2_WideVerticesCommit(unsigned count, unsigned words);
/* The same with OFQ2_CAP_BARE and four words a vertex: the slots keep the
 * texture coordinates of the last 0x6B. */
uint32_t *OFQ2_BareVerticesBegin(unsigned max_count, unsigned max_words);
void OFQ2_BareVerticesCommit(unsigned count, unsigned words);
/* The command (four words) of OFQ2_SetBlendAlpha for a caller that changes
 * the alpha within its own packet: w[1] is for alpha 0, add alpha << 8. Set an
 * alpha the usual way first, and tell which one was the last in the end. With
 * OFQ2_CAP_BARE {0x60000001, w[1]} does the same: the rest stays in the GPU. */
void OFQ2_BlendAlphaWords(uint32_t w[4]);
void OFQ2_BlendAlphaSent(int alpha);
int OFQ2_VertTriReady(void);
uint32_t *OFQ2_VertTriBegin(void);
void OFQ2_VertTriCommit(void);
int OFQ2_DrawVertTriRGB(const int16_t x[3], const int16_t y[3],
		const int32_t s[3], const int32_t t[3], const int32_t zi[3],
		const uint16_t rgb[3], const int32_t depth[3]);
/* color: 8 bits, plus OFQ2_CLEAR_GPU_ONLY (= OF_GPU_CLEAR_GPU_ONLY) for a whole
 * depth buffer. */
#define OFQ2_CLEAR_GPU_ONLY 0x100u
void OFQ2_ClearRect(uint8_t *dst, int stride, int w, int h, uint32_t color);

/* Upload a 64x256 colormap (16 KB) into GPU palookup slot 0-15 so span
 * lists with OFQ2_EMIT_COLORMAP can resolve palookup[light>>16][texel]
 * in hardware. Drains pending GPU work first; safe to call mid-frame. */
void OFQ2_PalookupUpload(int slot, const void *data, uint32_t size);

/* Affine blit through one parametric span list (one record per row).
 * (s_origin, t_origin) and (sstep, tstep) are 16.16 texel coords into
 * `src` (`src_pitch` bytes per row).  When `skip_transparent` is set,
 * source bytes equal to 0xFF are discarded (ref_soft TRANSPARENT_COLOR
 * matches the GPU's SKIP_ZERO key).  Caller clips and cache-cleans the
 * source.  Returns rows submitted (0 = caller must use the CPU path). */
int OFQ2_StretchBlit(uint8_t *dst, int dst_stride, int dst_w, int dst_h,
		const void *src, int src_pitch,
		int32_t s_origin, int32_t t_origin,
		int32_t sstep, int32_t tstep,
		int skip_transparent);
int OFQ2_Blit(uint8_t *dst, int dst_stride, int w, int h,
		const void *src, int src_pitch, int skip_transparent);

int OFQ2_HasPendingWork(void);

/* dump the last 8 GPU submissions (used by the .text watchdog) */
void OFQ2_CmdLogDump(void);

/* perf forensics, read+reset by the renderer heartbeat */
extern uint32_t ofq2_stat_sync_us;
extern uint32_t ofq2_stat_lists;
extern uint32_t ofq2_stat_records;
extern uint8_t ofq2_sync_tag;	/* 0 cpu-draw, 1 2d, 2 turb, 3 present */
extern uint32_t ofq2_stat_sync_site[4];
extern uint32_t ofq2_stat_2d;
extern uint32_t ofq2_stat_verttri;
extern uint32_t ofq2_stat_trirecs;	/* records-only (0x4D) triangles */
extern uint32_t ofq2_stat_tristate;	/* sticky 0x4A (re-)arms emitted */
extern uint32_t ofq2_stat_2d_us;
void OFQ2_RingStats(uint32_t *waits, uint32_t *spins,
	uint32_t *dma_waits, uint32_t *dma_spins);

#if OFQ2_GPU_PROFILE
void OFQ2_GPUProfileToggle(void);
void OFQ2_GPUProfileFrame(int gameplay);
const char *OFQ2_GPUProfileLine(unsigned line);
#endif

#endif
