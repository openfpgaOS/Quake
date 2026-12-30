/* Persistent world surfaces for the openfpga mini-GL renderer. */
#ifndef OPENFPGA_OF_WORLD_H
#define OPENFPGA_OF_WORLD_H

#include <stddef.h>
#include <stdint.h>

typedef struct ofgl_world_poly_s ofgl_world_poly_t;

/* Storage belongs to the model hunk and is released with the BSP. Oversized
 * polygons return zero and continue through the ordinary GL array path. */
size_t OFGL_WorldPolyBytes(int numverts);
ofgl_world_poly_t *OFGL_BuildWorldPoly(void *storage, const float *verts, int numverts);
/* The lightmap page (texture) that lights the polygon. Polygons with one take
 * their light from it, whatever page is bound: surfaces of several pages can
 * share a draw, unless OFGL_WorldPagesApart(). */
void OFGL_SetWorldPolyPage(ofgl_world_poly_t *poly, int texnum);
int OFGL_WorldPagesApart(void);
/* The luxel each of its corners shows, y * 128 + x on the lightmap page. */
const float *OFGL_WorldPolyVerts(const ofgl_world_poly_t *poly);	/* 7 per corner */
const uint16_t *OFGL_WorldPolyLuxels(const ofgl_world_poly_t *poly, int *count);
/* Call before freeing a model hunk that holds world polygons. */
void OFGL_WorldStorageRelease(void);
int OFGL_WorldPolysEnabled(void);
/* Before the first draw of a 3D view: nonzero if the world hides every pixel
 * of the picture, so that its buffer needs no colour clear. */
void OFGL_WorldFrame(int covers);
/* The low bits of a pointer name sides of the view that the polygon is known
 * to be inside of: 1 left, 2 right, 4 bottom, 8 top. */
void OFGL_DrawWorldPolys(ofgl_world_poly_t *const *polys, int count);
/* The same with a texture for each of them; the first one's is bound. */
void OFGL_DrawWorldMixed(ofgl_world_poly_t *const *polys, const unsigned short *textures, int count);
/* Can the backend do that? switches: the most times that it may have to
 * change between the two memories for textures, which stops the GPU. */
int OFGL_WorldMixed(const unsigned short *textures, int count, int switches);
/* The depth test of the next solid draws: nonzero = only nearer than what is
 * there, 0 = as near or nearer (GL_LEQUAL, the test of all other draws).
 * Returns 0 and changes nothing if the GPU has only the normal one or
 * ofgl_order is 0. */
int OFGL_StrictDepth(int strict);

/* The world from far to near (of_tested.h): nonzero if the GPU can and
 * ofgl_order asks for it, 2: with the exact way for particles. */
int OFGL_FarToNear(void);
/* Starts the list of what is drawn after the world with a depth test. sky: no
 * point of the sky is nearer to the eye along the view. The polygons of the
 * world from near to far are given by the first of their pointers (as in
 * OFGL_DrawWorldPolys, or NULL), which lie `stride` bytes apart; they are to
 * be drawn the other way round. */
void OFGL_TestedBegin(const float eye[3], const float right[3], const float up[3],
	const float forward[3], float sky, ofgl_world_poly_t *const *polys, size_t stride, int count);
/* Another surface of the world, for a pointer that is NULL: a box, and the
 * plane normal * x = dist it lies in, the normal on the eye's side */
/* The place on the screen of a box along the axes of the world, box: of a thing, else of
 * a surface. They are apart unless (surface - thing) has all bits of 0x80808080. False: not in front of the eye */
int OFGL_TestedPlace(const float center[3], const float extent[3], int box, unsigned *place);
void OFGL_TestedSurface(int number, const float center[3], const float extent[3],
	const float normal[3], float dist);
/* Adds the points center + a * half[0] + b * half[1] + ... with a, b, ... from
 * -1 to 1 and `margin` units around them. Nonzero: they are all behind the
 * world or outside of the view, and what they stand for must not be drawn.
 * always: it is drawn in any case. */
/* always -1: only asks whether it is hidden, nothing gets its depth for it */
int OFGL_TestedBox(const float center[3], const float half[][3], int halves, float margin, int always);
/* The particles, their origins `stride` bytes apart, as OFGL_DrawParticleBillboards
 * draws them. Returns how many are left without those outside of the view, -1:
 * it cannot tell. exact: without those behind the world too, and with less
 * depth to draw, for more work of the CPU */
int OFGL_TestedParticles(const float *origins, size_t stride, int count, int exact);
/* The same for what has a depth of its own, always in front of the world, and
 * is drawn in any case. scale: how much larger its picture is than with the
 * view's projection, negative if it is mirrored. */
void OFGL_TestedFront(const float center[3], const float half[][3], int halves, float margin, float scale);
/* sky: a part of it is in the view. Returns whether something may be behind it:
 * then it must write its depth. */
int OFGL_TestedEnd(int sky);
/* The depth that such a surface needs */
int OFGL_TestedNeeds(int number);
/* The depth of the next solid draws */
enum
{
	OFGL_DEPTH_GL,		/* as GL says */
	OFGL_DEPTH_NONE,	/* neither tested nor written */
	OFGL_DEPTH_WRITE,	/* written without a test */
	OFGL_DEPTH_WORLD	/* OFGL_DrawWorldPolys looks what each polygon needs */
};
void OFGL_SolidDepth(int mode);

/* An 8-bit picture for the bound texture: palette indices and the 256 final
 * RGBA colours, alpha 255 except for index 255 (0). Gives the texels that
 * glTexImage2D makes of the picture R_Upload8 expands. Returns 0 if the bound
 * texture does not take it (lightmap pages). */
int OFGL_TexImage8(int width, int height, const uint8_t *index,
	const uint32_t *colors);

/* Lightmap copy IDs share one CPU page. Strides are in RGBA pixels. */
void OFGL_UpdateLightmapRect(int texnum, int x, int y, int w, int h,
    const uint32_t *src, int source_stride);
void OFGL_UpdateLightmapSamples(int texnum, const uint32_t *rgba_page,
    const uint16_t *indices, int count);
/* The same for luxels that no other polygon shows: only this one gets new
 * vertex colours, not everything on the page. */
void OFGL_UpdateWorldPolyLight(ofgl_world_poly_t *poly, int texnum,
    const uint32_t *rgba_page, const uint16_t *indices, int count);
/* The same for all its corners, in their order and as rgb565. */
void OFGL_SetWorldPolyLight(ofgl_world_poly_t *poly, int texnum, const uint16_t *rgb);

/* Per-pixel lightmaps (GPU lightmap unit + material shader, cvar ofgl_shader).
 * Call once per frame before updating lightmaps. 0: lighting stays per vertex
 * (the backend samples the CPU pages); 1: the GPU samples a copy of every page,
 * so a changed surface must be rebuilt whole (R_BuildLightMap565 into
 * OFGL_LightmapPage, then OFGL_LightmapPageChanged); 2: as 1, and that copy was just switched on, so
 * every page must be rebuilt and sent once. */
int OFGL_LightmapUnitFrame(void);
/* The backend's RGB565 copy of a lightmap page (128 x 128 luxels), or NULL.
 * After writing luxels into it, report the rectangle. */
uint16_t *OFGL_LightmapPage(int texnum);
void OFGL_LightmapPageChanged(int texnum, int x, int y, int w, int h);

/* GPU dynamic lights (cvar ofgl_gpudlights, needs the per-pixel lightmaps of
 * OFGL_LightmapUnitFrame): world lightmaps stay static (rebuilt only for light
 * style changes, without dynamic lights) and each dynamic light is drawn as
 * an additive pass over the world surfaces it marks. Valid after
 * OFGL_LightmapUnitFrame for the rest of the frame. */
int OFGL_GPUDynamicLights(void);
typedef struct
{
	ofgl_world_poly_t *poly;	/* the surface's only polygon */
	const float *normal;	/* its plane */
	float dist;
	int texnum;		/* its texture, for the pass's colour */
} ofgl_dlight_surface_t;
/* One light over its marked, drawn world surfaces (after the opaque world
 * pass, before anything translucent). */
void OFGL_DrawDynamicLight(const float origin[3], const float color[3],
	float intensity, const ofgl_dlight_surface_t *surfaces, int count);
/* Before the world is drawn: this polygon gets a dynamic-light pass this
 * frame, so keep its projected vertices for it. */
void OFGL_WorldPolyLit(ofgl_world_poly_t *poly);

/* gl1_intensity in the material instead of a load-time prescale (cvar
 * ofgl_shader_intensity, read when a texture is uploaded): 1 = the caller
 * should skip the intensity prescale for the texture it uploads next. */
int OFGL_ShaderIntensity(void);

/* Screen blend (v_blend) folded into every 3D draw's material: returns 1 if
 * the backend applies it; the full-screen R_PolyBlend pass is then skipped
 * while OFGL_PolyBlendFolded() is set. NULL ends it; 2D never gets it. */
int OFGL_SetPolyBlend(const float rgba[4]);
int OFGL_PolyBlendFolded(void);

/* The next draw's colour array holds this one RGBA colour on every vertex
 * (powerup shells). Lets the material take it as a constant; consumed by the
 * next draw. */
void OFGL_SetConstantColor(const unsigned char rgba[4]);

/* Mark one actual generic submission as BSP world geometry so raw GPU surfaces
 * and their CPU neighbours use identical original-vertex screen/depth values.
 * Begin3d consumes the hint even if drawing fails. Clear after submission too. */
void OFGL_SetWorldDraw(int enabled);

/* Conservative model-space bounds for the next explicit submission. Copies
 * the values; NULL,NULL disables the hint. Call only after buffer construction
 * (which can flush earlier draws), then disable immediately after drawing. */
void OFGL_SetDrawBounds(const float mins[3], const float maxs[3]);

/* Source indices identify tightly packed XYZW interpolation entries; UV and
 * color arrays keep their seam indices. Only standalone immediate alias draws
 * may borrow this storage. Raw world offload leaves this CPU alias path active. */
int OFGL_AliasPositionsEnabled(void);
/* A model drawn straight from its two packed frames (of_alias.h). A vertex is
 * four bytes: x, y, z and the number of its normal. */
typedef struct of_alias_pose_s
{
	const uint8_t *front, *back;	/* the frame of now and the one before */
	const uint8_t *normals;	/* the normals that occur in front, each once ... */
	unsigned num_normals;	/* ... or 0: not listed */
	float move[3], frontv[3], backv[3];	/* move + back * backv + front * frontv */
	const float *shadedots;	/* light per normal */
	float shadelight[3], ambient;	/* Quake: ambient + shadelight * shadedots */
	const uint8_t *minlight, *gamma;	/* 256 entries; minlight may be NULL */
	const uint16_t (*rgb565)[256];	/* gamma[minlight[v]] as bits of rgb565: red, green, blue */
	int num_xyz, alpha;
	/* Fills the position and colour arrays of the general path. */
	const float *(*expand)(const struct of_alias_pose_s *pose);
	const void *mesh;
} of_alias_pose_t;
void OFGL_DrawAliasPose(const of_alias_pose_t *pose, void **slot, const void *vertices,
	int numverts, const unsigned short *indices, int count);
/* Optional, while a level loads: makes what the first drawing would make.
 * ordered: for the weapon in the player's hand, else 0. */
void OFGL_PrepareAliasPlan(void **slot, const void *vertices, int numverts,
	const unsigned short *indices, int count, int ordered);
void OFGL_FreeAliasPlan(void *plan);
void OFGL_DrawAliasElements(const int *source_indices, int index_stride,
    const float *positions, const unsigned short *indices, int count);

/* Strided particle fields are consumed synchronously. Uses the same ordered
 * clipping and emission as the generic arrays, with constant UV/color per
 * billboard. tested: only those that OFGL_TestedParticles has left of the same list.
 * Returns zero when the caller should use its ordinary GL path. */
int OFGL_DrawParticleBillboards(const float *origins, const int *colours,
    const float *alphas, size_t stride, int count, const float up[3],
    const float right[3], const float view_origin[3], const float forward[3],
    const uint32_t palette[256], const uint8_t gamma[256], int tested);


#endif
