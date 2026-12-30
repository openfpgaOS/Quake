// SPDX-License-Identifier: Apache-2.0
// Fragment state, lightmap unit and material shader of the Pocket os30 GPU.
//
// Include in the one translation unit that owns the of_gpu.h command stream.
// Every call returns 0 without emitting anything when the core lacks the
// unit, so the caller keeps its fallback path:
//
//   of_gpu_fragment_available()  GPU_STATUS bit 12   0x60 fragment state
//   of_gpu_lightmap_available()  GPU_STATUS bit 19   0x66 lightmap unit
//   of_gpu_shader_available()    GPU_STATUS bit 21   0x69 shader, 0x61 fog
//                                (also OF_HW_GPU_SHADER in of_get_caps())
//
// State is cached like of_gpu_set_framebuffer(): repeating a setting emits
// nothing. GPU init, shutdown, a raw command-stream submission or a GPU
// reset invalidate the cache, so the next call emits again. Don't mix these
// calls with hand-built 0x60/0x66/0x69 words in the same stream.
#ifndef OF_GPU_SHADER_H
#define OF_GPU_SHADER_H

#include "of_gpu.h"

#define OF_GPU_STATE_FRAGMENT (1u << 2)
#define OF_GPU_STATE_LIGHTMAP (1u << 3)
#define OF_GPU_STATE_LM_FACE  (1u << 4)
#define OF_GPU_STATE_SHADER   (1u << 5)
#define OF_GPU_STATE_FOG      (1u << 6)

static inline int _gpu_hlp_status_bit(int *cache, unsigned bit) {
#ifdef OF_PC
    (void)cache; (void)bit;
    return 0;
#else
    /* The bitstream is fixed for the lifetime of the app. Calls before
     * of_gpu_init() do not cache a result. */
    if (!_gpu_base) return 0;
    if (!*cache) *cache = (GPU_STATUS & (1u << bit)) ? 1 : -1;
    return *cache > 0;
#endif
}
static inline int of_gpu_fragment_available(void) {
    static int c; return _gpu_hlp_status_bit(&c, 12);
}
static inline int of_gpu_lightmap_available(void) {
    static int c; return of_gpu_fragment_available() && _gpu_hlp_status_bit(&c, 19);
}
static inline int of_gpu_shader_available(void) {
    static int c; return _gpu_hlp_status_bit(&c, 21);
}

/* ---- Fragment state (0x60) ------------------------------------------------
 * Enables the late fragment stage: depth function, framebuffer blend and a
 * constant alpha. Needed by the lightmap unit and the shader. */
#define OF_GPU_FRAG_ENABLE        0x80u
#define OF_GPU_FRAG_DEPTH(fn)     (((unsigned)(fn) & 7u) << 3)
#define OF_GPU_FRAG_ALPHA(a)      (((unsigned)(a) & 255u) << 8)
/* Depth functions, in GL order (GL_NEVER + n). */
#define OF_GPU_DEPTH_NEVER    0u
#define OF_GPU_DEPTH_LESS     1u
#define OF_GPU_DEPTH_EQUAL    2u
#define OF_GPU_DEPTH_LEQUAL   3u
#define OF_GPU_DEPTH_GREATER  4u
#define OF_GPU_DEPTH_NOTEQUAL 5u
#define OF_GPU_DEPTH_GEQUAL   6u
#define OF_GPU_DEPTH_ALWAYS   7u
/* Framebuffer blends. NONE with the tri-state blend flag is source-over
 * with OF_GPU_FRAG_ALPHA. */
#define OF_GPU_FRAG_BLEND_NONE      0u
#define OF_GPU_FRAG_BLEND_ADD_ALPHA 1u   /* src * alpha + dst */
#define OF_GPU_FRAG_BLEND_ADD       2u   /* src + dst */
#define OF_GPU_FRAG_BLEND_MUL       3u   /* src * dst */
#define OF_GPU_FRAG_BLEND_MUL2X     4u   /* 2 * src * dst */

static uint32_t _gpu_frag_control __attribute__((unused));

/* control = OF_GPU_FRAG_ENABLE | DEPTH(fn) | ALPHA(a) | BLEND_*, or 0. */
static inline int of_gpu_set_fragment_state(uint32_t control) {
#ifdef OF_PC
    (void)control;
    return 0;
#else
    if (!of_gpu_fragment_available()) return 0;
    control &= 0xffffu & ~0x40u;  /* bit 6 is the retired optical-depth fog */
    if ((_gpu_state_valid & OF_GPU_STATE_FRAGMENT) && _gpu_frag_control == control)
        return 1;
    _gpu_stream_reserve_words(4);
    uint32_t *w = _gpu_ring_claim();
    w[0] = 0x60000003u; w[1] = control; w[2] = 0; w[3] = 0;
    _gpu_ring_commit(4);
    _gpu_frag_control = control;
    _gpu_state_valid |= OF_GPU_STATE_FRAGMENT;
    return 1;
#endif
}

/* ---- Lightmap unit (0x66) -------------------------------------------------
 * Samples an RGB565 lightmap for every pixel of draws whose tri state sets
 * OF_GPU_SPAN_COLORMAP, while fragment state is enabled. The luxel address is
 *   ls = (s + s_add) >> shift,   lt = (t + t_add) >> shift
 *   addr + 2 * ((lt << pitch_log2) | ls)
 * from the pixel's integer texel coordinate (low 12 bits of ls/lt). The map
 * lives in memory the texture cache reads (SDRAM or fast texture memory);
 * flush it with of_cache_flush_range() after CPU writes. The legacy result
 * is 2 * texel * luxel; with the shader the source and scale are chosen by
 * OF_GPU_SHADER_LIGHTMAP and DOUBLE/QUAD. The unit shares a texture-cache
 * port with the alpha plane: one or the other per draw. */
static uint32_t _gpu_lm_addr __attribute__((unused)), _gpu_lm_control __attribute__((unused)),
                _gpu_lm_face __attribute__((unused));

static inline int _gpu_lightmap_emit(uint32_t addr, uint32_t control) {
#ifdef OF_PC
    (void)addr; (void)control;
    return 0;
#else
    if (!of_gpu_lightmap_available()) return 0;
    addr &= 0x03fffffeu;
    uint32_t face = (_gpu_state_valid & OF_GPU_STATE_LM_FACE) ? _gpu_lm_face : 0;
    if ((_gpu_state_valid & OF_GPU_STATE_LIGHTMAP) &&
        _gpu_lm_addr == addr && _gpu_lm_control == control)
        return 1;
    _gpu_stream_reserve_words(4);
    uint32_t *w = _gpu_ring_claim();
    w[0] = 0x66000003u; w[1] = addr; w[2] = face; w[3] = control;
    _gpu_ring_commit(4);
    _gpu_lm_addr = addr; _gpu_lm_control = control; _gpu_lm_face = face;
    _gpu_state_valid |= OF_GPU_STATE_LIGHTMAP | OF_GPU_STATE_LM_FACE;
    return 1;
#endif
}
/* pitch_log2: luxels per row as a power of two (0..15). shift: texels per
 * luxel as a power of two (0..7; Quake-style 16:1 lightmaps use 4). */
static inline int of_gpu_bind_lightmap(uint32_t addr, unsigned pitch_log2, unsigned shift) {
    return _gpu_lightmap_emit(addr, 0x80u | ((shift & 7u) << 4) | (pitch_log2 & 15u));
}
static inline int of_gpu_unbind_lightmap(void) {
    return _gpu_lightmap_emit(_gpu_lm_addr, 0);
}
/* Per-face texel offsets; base and control stay bound. */
static inline int of_gpu_set_lightmap_offset(int s_add, int t_add) {
#ifdef OF_PC
    (void)s_add; (void)t_add;
    return 0;
#else
    if (!(_gpu_state_valid & OF_GPU_STATE_LIGHTMAP)) return 0;
    uint32_t face = ((uint32_t)(uint16_t)t_add << 16) | (uint16_t)s_add;
    if ((_gpu_state_valid & OF_GPU_STATE_LM_FACE) && _gpu_lm_face == face) return 1;
    _gpu_stream_reserve_words(2);
    uint32_t *w = _gpu_ring_claim();
    w[0] = 0x66000001u; w[1] = face;
    _gpu_ring_commit(2);
    _gpu_lm_face = face;
    _gpu_state_valid |= OF_GPU_STATE_LM_FACE;
    return 1;
#endif
}

/* ---- Material shader (0x69) -----------------------------------------------
 * Per pixel, in this order (RGB565 channels, M = 31/63/31):
 *   c = texel, times the vertex color unless RAW
 *   c = min(M, round(c * source * scale / M) + add)
 *       source: WHITE, TINT (constant) or LIGHTMAP (0x66 luxel; white when
 *       the unit is off); scale 1, 2 (DOUBLE) or 4 (QUAD)
 *   c = lerp(c, target, weight / 256), or with FOG a visibility curve over
 *       stored inverse depth (of_gpu_shader_fog_table)
 *   c = lerp(c, post_target, post_weight / 256)      (optional)
 * then the alpha plane/test, depth and framebuffer blend as before.
 * DISCARD_ZERO drops pixels whose original texel is 0x0000. */
#define OF_GPU_SHADER_WHITE        0u
#define OF_GPU_SHADER_TINT         (1u << 16)
#define OF_GPU_SHADER_LIGHTMAP     (2u << 16)
#define OF_GPU_SHADER_DOUBLE       (1u << 18)
#define OF_GPU_SHADER_RAW          (1u << 19)
#define OF_GPU_SHADER_DISCARD_ZERO (1u << 20)
#define OF_GPU_SHADER_QUAD         (1u << 22)
#define OF_GPU_SHADER_FOG          (1u << 9)

typedef struct {
    uint32_t flags;              /* One source plus optional flags. */
    uint16_t tint, add, target;  /* RGB565. target is the fog color with FOG. */
    uint16_t weight;             /* 0..256 toward target. FOG overrides it. */
    uint16_t post_target;        /* RGB565 applied after fog (screen tint). */
    uint16_t post_weight;        /* 0..256 toward post_target. 0 = off. */
} of_gpu_shader_t;

static uint32_t _gpu_shader_words[5] __attribute__((unused));

/* NULL restores legacy shading. A rejected request leaves the stream alone. */
static inline int of_gpu_set_shader(const of_gpu_shader_t *s) {
#ifdef OF_PC
    (void)s;
    return 0;
#else
    if (!of_gpu_shader_available()) return 0;
    uint32_t flags = s ? s->flags : 0;
    if ((flags & ~(0x5f0000u | OF_GPU_SHADER_FOG)) ||
        (flags & 0x30000u) == 0x30000u ||
        (flags & (OF_GPU_SHADER_DOUBLE | OF_GPU_SHADER_QUAD)) ==
            (OF_GPU_SHADER_DOUBLE | OF_GPU_SHADER_QUAD)) return 0;
    uint32_t w[5] = {0, 0, 0, (1u << 24), 0};
    unsigned n = 3;
    if (s) {
        unsigned weight = s->weight > 256u ? 256u : s->weight;
        w[0] = (1u << 21) | (flags & 0x5f0000u) | s->tint;
        w[1] = ((uint32_t)s->target << 16) | s->add;
        w[2] = (flags & OF_GPU_SHADER_FOG) | weight;
        unsigned pw = s->post_weight > 256u ? 256u : s->post_weight;
        if (pw) {
            /* lerp(lerp(c, T, v), P, w) = lerp(c, T, v * (1 - w)) + w * (P - T):
             * scale the visibility and add a signed bias in 1/256 steps. */
            const unsigned sh[3] = {11, 5, 0}, mask[3] = {31, 63, 31};
            int32_t bias[3];
            for (unsigned i = 0; i < 3; ++i)
                bias[i] = (int32_t)pw * ((int32_t)((s->post_target >> sh[i]) & mask[i]) -
                                         (int32_t)((s->target >> sh[i]) & mask[i]));
            w[3] = ((256u - pw) << 16) | (uint16_t)bias[0];
            w[4] = ((uint32_t)(uint16_t)bias[2] << 16) | (uint16_t)bias[1];
            n = 5;
        }
    }
    if ((_gpu_state_valid & OF_GPU_STATE_SHADER) &&
        _gpu_shader_words[0] == w[0] && _gpu_shader_words[1] == w[1] &&
        _gpu_shader_words[2] == w[2] && _gpu_shader_words[3] == w[3] &&
        _gpu_shader_words[4] == w[4])
        return 1;
    _gpu_stream_reserve_words(1 + n);
    uint32_t *r = _gpu_ring_claim();
    r[0] = 0x69000000u | n;
    for (unsigned i = 0; i < n; ++i) r[1 + i] = w[i];
    _gpu_ring_commit(1 + n);
    for (unsigned i = 0; i < 5; ++i) _gpu_shader_words[i] = w[i];
    _gpu_state_valid |= OF_GPU_STATE_SHADER;
    return 1;
#endif
}

/* ---- Fog curve (0x61) -----------------------------------------------------
 * 512 entries of base | (rise << 9), visibility in 1/256. Stored depth z is
 * the compressed inverse depth of the Z test; entry z >> 7 gives
 *   visibility = min(256, base + ((rise * (z & 127) + 64) >> 7)).
 * Entry i covers inverse depths 2^(i>>4) * (1 + (i&15)/16) up to the next
 * entry. Until the whole table is loaded visibility reads 256 (no fog). A GPU
 * reset clears it: reload when of_gpu_shader_fog_loaded() returns 0. */
static inline int of_gpu_shader_fog_table(const uint32_t table[512]) {
#ifdef OF_PC
    (void)table;
    return 0;
#else
    if (!table || !of_gpu_shader_available()) return 0;
    for (unsigned i = 0; i < 512; i += 32) {
        _gpu_stream_reserve_words(34);
        uint32_t *w = _gpu_ring_claim();
        w[0] = 0x61000021u;
        w[1] = i;
        for (unsigned j = 0; j < 32; ++j) w[2+j] = table[i+j];
        _gpu_ring_commit(34);
    }
    _gpu_state_valid |= OF_GPU_STATE_FOG;
    return 1;
#endif
}
static inline int of_gpu_shader_fog_loaded(void) {
#ifdef OF_PC
    return 0;
#else
    return (_gpu_state_valid & OF_GPU_STATE_FOG) != 0;
#endif
}

#define OF_GPU_FOG_LINEAR 0u
#define OF_GPU_FOG_EXP    1u
#define OF_GPU_FOG_EXP2   2u

/* GL-style fog factor (1 = no fog) at eye distance d. */
static inline float _gpu_fog_factor(unsigned mode, float density, float start,
                                    float end, float d) {
    float f;
    if (mode == OF_GPU_FOG_LINEAR)
        f = end > start ? (end - d) / (end - start) : (d < end ? 1.0f : 0.0f);
    else {
        float x = density * d;
        f = __builtin_expf(-(mode == OF_GPU_FOG_EXP2 ? x * x : x));
    }
    return f < 0.0f ? 0.0f : f > 1.0f ? 1.0f : f;
}
/* Build a curve for eye distance = distance_scale / inverse_depth, where
 * inverse_depth is the value the depth test compares before compression
 * (0x30000000-style fixed point). Run once per fog change, not per frame. */
static inline void of_gpu_shader_fog_build(uint32_t table[512], unsigned mode,
                                           float density, float start, float end,
                                           float distance_scale) {
    for (unsigned i = 0; i < 512; ++i) {
        float step = __builtin_ldexpf(1.0f, (int)(i >> 4)) * (1.0f / 16.0f);
        float lo = step * (float)(16u + (i & 15u)), hi = lo + step;
        unsigned a = (unsigned)(_gpu_fog_factor(mode, density, start, end, distance_scale / lo) * 256.0f + 0.5f);
        unsigned b = (unsigned)(_gpu_fog_factor(mode, density, start, end, distance_scale / hi) * 256.0f + 0.5f);
        table[i] = a | ((b > a ? b - a : 0u) << 9);
    }
}

#endif
