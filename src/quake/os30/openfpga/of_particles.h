/* SPDX-License-Identifier: GPL-2.0-or-later
 * Particles: three-cornered billboards from the client's list to GPU
 * commands in one loop. Part of of_gl1.c.
 *
 * The general path makes three complete vertices of every particle, tests
 * each against nine planes, tests the winding, and reduces the texture
 * coordinates. All corners of a particle lie within a few units of its
 * origin, so one transformed point settles this for all but the few at the
 * edge of the view: outside (nothing to do), inside (the corners need no
 * tests), or neither (the general path, ofgl_particle_edge).
 *
 * The commands are the same, word for word: every float expression has the
 * operands and the order of the general path.
 *
 * With the geometry worker (ofgl_particles_worker) the GPU transforms the
 * corners. The CPU's point only tells which particles are in the view; what
 * crosses its edge is clipped by the edge walker. With OFQ2_CAP_BARE the
 * texture coordinates, the same for all, come from memory once. */

/* rgb565 << 16 of the 256 particle colours. The low half names the draw a
 * colour was made for. */
static uint32_t ofgl_particle_rgb[256];
static uint16_t ofgl_particle_now;

static uint32_t __attribute__((noinline))
ofgl_particle_new_colour(uint32_t c, const uint8_t gamma[256])
{
	return (uint32_t)ofgl_rgba_to_565(gamma[c & 255u] |
		((uint32_t)gamma[(c >> 8) & 255u] << 8) |
		((uint32_t)gamma[(c >> 16) & 255u] << 16)) << 16;
}

static inline uint32_t
ofgl_particle_colour(unsigned colour, const uint32_t palette[256], const uint8_t gamma[256])
{
	if (__builtin_expect(colour > 255u, 0)) return ofgl_particle_new_colour(palette[colour], gamma);
	uint32_t rgb = ofgl_particle_rgb[colour] ^ ofgl_particle_now;
	if (__builtin_expect(rgb & 0xffffu, 0))
	{
		rgb = ofgl_particle_new_colour(palette[colour], gamma);
		ofgl_particle_rgb[colour] = rgb | ofgl_particle_now;
	}
	return rgb;
}

/* A particle at the edge of the view, or any particle in a state the loop
 * below does not cover. */
static void __attribute__((noinline))
ofgl_particle_edge(const float *origin, float scale, const float up[3], const float right[3],
	uint32_t rgb, int alpha, float tw, float th)
{
	const float s[3] = {0.0625f * tw, 1.0625f * tw, 0.0625f * tw};
	const float t[3] = {0.0625f * th, 0.0625f * th, 1.0625f * th};
	float positions[3][3];
	for (int k = 0; k < 3; ++k)
	{
		positions[0][k] = origin[k];
		positions[1][k] = origin[k] + up[k] * scale;
		positions[2][k] = origin[k] + right[k] * scale;
	}
	ofgl_va_vertex.ptr = (const byte *)positions;
	ofgl_cvert_t vertices[3];
	for (int k = 0; k < 3; ++k)
	{
		ofgl_fetch_position(k, &vertices[k]);
		ofgl_classify_cvert(&vertices[k]);
		vertices[k].s = s[k]; vertices[k].t = t[k];
		vertices[k].rgb = (uint16_t)(rgb >> 16); vertices[k].a = (uint8_t)alpha;
		vertices[k].attrs_valid = 1;
	}
	ofgl_cached_tri(0, 1, 2, vertices, vertices + 1, vertices + 2, tw, th);
}

/* The two tests of a particle's origin in camera space, as limits for
 * |xs * x| and |ys * y| that are linear in z. */
typedef struct
{
	float near_out, near_in;	/* z below: outside; z above: inside */
	float ox, orx, oy, ory;		/* |x| > ox * z + orx: outside */
	float ix, irx, iy, iry;		/* |x| < ix * z - irx: inside */
} ofgl_particle_limits_t;

/* What the loop relies on. The corners are the origin, one straight above
 * and one straight to the right, both 1.5 * scale away, where scale is
 * 1 + 0.004 * (distance along the view direction). Rounding errors are far
 * below the 1/8 unit and the 0.2 in scale that are allowed for here. */
static int
ofgl_particle_limits(ofgl_particle_limits_t *l, const float up[3], const float right[3],
	const float view_origin[3], const float forward[3], float tw, float th)
{
	const float *mv = OFGL_MV;
	const float xs = ofgl_pc_xs, ys = ofgl_pc_ys;
	if (!ofgl_blend_on || ofgl_depth_scale != 1.0f || ofgl_pc_near < 1.0f || ofgl_lmu_tri ||
		ofgl_dl_pass || ofgl_indexed_geometry || tw < 8.0f || th < 8.0f ||
		(ofgl_bisect_cv && ofgl_bisect_cv->value) || !(xs > 0.0f) || !(ys > 0.0f)) return 0;
	float u[3], r[3];
	for (int i = 0; i < 3; i++)
	{
		u[i] = mv[i] * up[0] + mv[4 + i] * up[1] + mv[8 + i] * up[2];
		r[i] = mv[i] * right[0] + mv[4 + i] * right[1] + mv[8 + i] * right[2];
		/* The camera's depth is the distance that scale is made from. */
		if (fabsf(mv[2 + 4 * i] + forward[i]) > 0.001f) return 0;
	}
	if (fabsf(mv[14] - (view_origin[0] * forward[0] + view_origin[1] * forward[1] +
		view_origin[2] * forward[2])) > 8.0f) return 0;
	if (fabsf(u[0]) > 0.01f || fabsf(u[1] - 1.5f) > 0.01f || fabsf(u[2]) > 0.001f ||
		fabsf(r[0] - 1.5f) > 0.01f || fabsf(r[1]) > 0.01f || fabsf(r[2]) > 0.001f) return 0;
	/* Up, then right: the area is positive on the screen (y points down). */
	if (ofgl_cull_on && (ofgl_cull_face == GL_FRONT) != (ofgl_front_face == GL_CCW)) return 0;

	const float size0 = 1.6f * 1.2f + 0.125f, size1 = 1.6f * 0.0041f, dz = 0.25f;
	const float out_x = fmaxf(ofgl_view_left, ofgl_view_right) + 1.0f;
	const float out_y = fmaxf(ofgl_view_top, ofgl_view_bottom) + 1.0f;
	const float in_x = fminf(ofgl_view_left, ofgl_view_right) + 1.0f;
	const float in_y = fminf(ofgl_view_top, ofgl_view_bottom) + 1.0f;
	l->near_out = ofgl_pc_near - dz; l->near_in = ofgl_pc_near + dz;
	l->ox = out_x + xs * size1; l->orx = xs * size0 + out_x * dz;
	l->oy = out_y + ys * size1; l->ory = ys * size0 + out_y * dz;
	l->ix = in_x - xs * size1; l->irx = xs * size0 + in_x * dz;
	l->iy = in_y - ys * size1; l->iry = ys * size0 + in_y * dz;
	return 1;
}

#define OFGL_PARTICLE_BATCH 10	/* three of the 32 vertex slots each */

/* The texture coordinates of a full batch as a command list. */
static uint32_t ofgl_particle_coords[1 + 6 * OFGL_PARTICLE_BATCH] __attribute__((aligned(64)));

static int __attribute__((noinline))
ofgl_particles_load_coords(uint32_t s0, uint32_t s1, uint32_t t0, uint32_t t2)
{
	uint32_t *c = ofgl_particle_coords;
	if (!c[0] || c[1] != s0 || c[2] != t0 || c[3] != s1 || c[6] != t2)
	{
		OFGL_WorldStorageRelease();	/* the GPU may still have to read them */
		*c++ = OFQ2_TEXCOORDS(3 * OFGL_PARTICLE_BATCH);
		for (int i = 0; i < OFGL_PARTICLE_BATCH; i++, c += 6)
		{
			c[0] = s0; c[1] = t0; c[2] = s1; c[3] = t0; c[4] = s0; c[5] = t2;
		}
		OFQ2_CacheClean(ofgl_particle_coords, sizeof(ofgl_particle_coords));
	}
	return OFQ2_DrawCommandList(ofgl_particle_coords, 1 + 6 * OFGL_PARTICLE_BATCH);
}

/* The triangles of a batch, w: right behind its vertices. Nearly every
 * particle has an alpha of its own. */
static inline void __attribute__((always_inline))
ofgl_particles_send(uint32_t *restrict w, unsigned count, const uint8_t alpha[OFGL_PARTICLE_BATCH],
	const int bare)
{
	uint32_t *const first = w, blend[4];
	uint32_t triangle = 0u | 1u << 5 | 2u << 10;
	unsigned last = (unsigned)ofgl_batch_alpha;
	OFQ2_BlendAlphaWords(blend);
	for (unsigned i = 0; i < count; i++, triangle += 3u | 3u << 5 | 3u << 10)
	{
		if (alpha[i] != last)
		{
			last = alpha[i];
			w[0] = bare ? 0x60000001u : blend[0]; w[1] = blend[1] + (last << 8);
			if (!bare) { w[2] = blend[2]; w[3] = blend[3]; }
			w += bare ? 2 : 4;
		}
		w[0] = 0x5b000001u; w[1] = triangle;
		w += 2;
	}
	if (bare) OFQ2_BareVerticesCommit(3 * count, (unsigned)(w - first));
	else OFQ2_WideVerticesCommit(3 * count, (unsigned)(w - first));
	if (last != (unsigned)ofgl_batch_alpha)
	{
		ofgl_batch_alpha = (int)last;
		OFQ2_BlendAlphaSent((int)last);
	}
}

static void __attribute__((noinline))
ofgl_particles_send_wide(uint32_t *w, unsigned count, const uint8_t alpha[OFGL_PARTICLE_BATCH])
{
	ofgl_particles_send(w, count, alpha, 0);
}
static void __attribute__((noinline))
ofgl_particles_send_bare(uint32_t *w, unsigned count, const uint8_t alpha[OFGL_PARTICLE_BATCH])
{
	ofgl_particles_send(w, count, alpha, 1);
}

/* Every particle in the view and from 16 to 4096 units away, the range of
 * the worker's reciprocal. The others go the general way. bare: vertices
 * without texture coordinates (OFQ2_CAP_BARE). shown: those that
 * OFGL_TestedParticles has left, NULL: it was not asked. */
static inline void __attribute__((always_inline))
ofgl_particles_worker(const ofgl_particle_limits_t *l, const float *origins,
	ptrdiff_t to_colour, ptrdiff_t to_alpha, size_t stride, int count,
	const float up[3], const float right[3], const uint32_t palette[256],
	const uint8_t gamma[256], float tw, float th, const ofgl_shown_t *shown, const int bare)
{
	void (*const send)(uint32_t *, unsigned, const uint8_t *) =
		bare ? ofgl_particles_send_bare : ofgl_particles_send_wide;
	const unsigned words = bare ? 4 : 6;	/* a vertex */
	int loaded = 0;	/* the vertex slots hold the texture coordinates */
	/* The point in the view, x and y in units in which the sides of the view
	 * are at distance z: outside is |x| - z > side_x or |y| - z > side_y. */
	const float *mv = OFGL_MV;
	const float kx = ofgl_pc_xs / l->ox, ky = ofgl_pc_ys / l->oy;
	const float side_x = l->orx / l->ox, side_y = l->ory / l->oy, near_out = l->near_out;
	const float x0 = mv[0] * kx, x1 = mv[4] * kx, x2 = mv[8] * kx, x3 = mv[12] * kx;
	const float y0 = mv[1] * ky, y1 = mv[5] * ky, y2 = mv[9] * ky, y3 = mv[13] * ky;
	const float z0 = -mv[2], z1 = -mv[6], z2 = -mv[10], z3 = -mv[14];
	const float ux = up[0], uy = up[1], uz = up[2], rx = right[0], ry = right[1], rz = right[2];
	const uint32_t s0w = (uint32_t)(int32_t)lrintf(0.0625f * tw * 65536.0f),
		s1w = (uint32_t)(int32_t)lrintf(1.0625f * tw * 65536.0f),
		t0w = (uint32_t)(int32_t)lrintf(0.0625f * th * 65536.0f),
		t2w = (uint32_t)(int32_t)lrintf(1.0625f * th * 65536.0f);
	uint8_t alphas[OFGL_PARTICLE_BATCH];
	uint32_t *restrict w = NULL;
	unsigned n = 0;
	int solid = 0;

	for (int i = 0; i < count; i++)
	{
		const byte *const p = (const byte *)origins + (size_t)(shown ? shown[i].number : i) * stride;
		const float *origin = (const float *)p;
		const float wx = origin[0], wy = origin[1], wz = origin[2];
		float z;
		if (shown) z = shown[i].z;	/* the same as below */
		else
		{
			float x = x0 * wx, y = y0 * wx;
			z = z0 * wx;
			x = x + x1 * wy; y = y + y1 * wy; z = z + z1 * wy;
			x = x + x2 * wz; y = y + y2 * wz; z = z + z2 * wz;
			x = x + x3; y = y + y3; z = z + z3;
			/* Without branches between them the sums and the tests overlap. */
			if ((z < near_out) | (fabsf(x) - z > side_x) | (fabsf(y) - z > side_y)) continue;
		}

		const unsigned alpha = (uint8_t)(*(const float *)(p + to_alpha) * 255.0f);
		const float scale = z < 20.0f ? 1.0f : 1.0f + z * 0.004f;
		const uint32_t rgb = ofgl_particle_colour(*(const unsigned *)(p + to_colour), palette, gamma);
		if (__builtin_expect(!(z >= 16.25f && z <= 4095.0f), 0))
		{
			if (w) send(w, n, alphas);
			w = NULL; n = 0;
			ofgl_particle_edge(origin, scale, up, right, rgb, (int)alpha, tw, th);
			loaded = 0;
			continue;
		}
		if (alpha == 0) continue;
		/* Between translucent particles only the alpha changes; a solid one
		 * needs another state, which must not come within a packet. */
		if (__builtin_expect(w && solid != (alpha == 255), 0))
		{
			send(w, n, alphas);
			w = NULL; n = 0;
		}
		if (!w)
		{
			solid = alpha == 255;
			if (solid ? ofgl_batch_alpha != 255 : (unsigned)ofgl_batch_alpha - 1u >= 254u)
				ofgl_batch_set_alpha((int)alpha);
			if (bare && !loaded && !(loaded = ofgl_particles_load_coords(s0w, s1w, t0w, t2w))) return;
			w = bare ? OFQ2_BareVerticesBegin(3 * OFGL_PARTICLE_BATCH, 4 * OFGL_PARTICLE_BATCH) :
				OFQ2_WideVerticesBegin(3 * OFGL_PARTICLE_BATCH, 6 * OFGL_PARTICLE_BATCH);
			if (!w) return;
		}
		const float k = scale * 256.0f;
		const float fx = wx * 256.0f, fy = wy * 256.0f, fz = wz * 256.0f;
		const float dux = ux * k, duy = uy * k, duz = uz * k, drx = rx * k, dry = ry * k, drz = rz * k;
		const int32_t ix = (int32_t)lrintf(fx), iy = (int32_t)lrintf(fy), iz = (int32_t)lrintf(fz);
		const uint32_t corner = rgb | 3 * n;
		uint32_t *restrict u = w + words, *restrict v = u + words;
		w[0] = corner; w[1] = (uint32_t)ix; w[2] = (uint32_t)iy; w[3] = (uint32_t)iz;
		if (!bare) { w[4] = s0w; w[5] = t0w; }
		u[0] = corner + 1;
		u[1] = (uint32_t)(ix + (int32_t)lrintf(dux));
		u[2] = (uint32_t)(iy + (int32_t)lrintf(duy));
		u[3] = (uint32_t)(iz + (int32_t)lrintf(duz));
		if (!bare) { u[4] = s1w; u[5] = t0w; }
		v[0] = corner + 2;
		v[1] = (uint32_t)(ix + (int32_t)lrintf(drx));
		v[2] = (uint32_t)(iy + (int32_t)lrintf(dry));
		v[3] = (uint32_t)(iz + (int32_t)lrintf(drz));
		if (!bare) { v[4] = s0w; v[5] = t2w; }
		w += 3 * words;
		alphas[n] = (uint8_t)alpha;
		if (++n == OFGL_PARTICLE_BATCH)
		{
			send(w, n, alphas);
			w = NULL; n = 0;
		}
	}
	if (w) send(w, n, alphas);
}

int
OFGL_DrawParticleBillboards(const float *origins, const int *colours,
	const float *alphas, size_t stride, int count, const float up[3],
	const float right[3], const float view_origin[3], const float forward[3],
	const uint32_t palette[256], const uint8_t gamma[256], int tested)
{
	const ofgl_shown_t *shown = tested ? ofgl_shown : NULL;

	if (!origins || !colours || !alphas || !up || !right ||
		!view_origin || !forward || !palette || !gamma || count < 1 ||
		!ofgl_draw_enabled(OFGL_DRAW_ARRAYS) || !ofgl_tex2d_enabled ||
		ofgl_tex2d_on[1] || ofgl_texenv_mode(0) != GL_MODULATE) return 0;
	ofgl_array_t saved = ofgl_va_vertex;
	ofgl_va_vertex.ptr = (const byte *)origins;
	ofgl_va_vertex.size = 3;
	ofgl_va_vertex.stride = 3 * sizeof(float);
	const ofq2_texture_t *tex;
	float tw, th;
	ofgl_vcolor_hint = 1;	/* each billboard carries its own colour */
	if (!ofgl_begin3d(&tex, &tw, &th))
	{
		ofgl_va_vertex = saved;
		return 0;
	}
	if (++ofgl_particle_now == 0)
	{
		memset(ofgl_particle_rgb, 0, sizeof(ofgl_particle_rgb));
		ofgl_particle_now = 1;
	}
	ofgl_particle_limits_t l;
	const int direct = ofgl_particle_limits(&l, up, right, view_origin, forward, tw, th);
	const float *mv = OFGL_MV;
	const float m0 = mv[0], m1 = mv[1], m2 = mv[2], m4 = mv[4], m5 = mv[5], m6 = mv[6],
		m8 = mv[8], m9 = mv[9], m10 = mv[10], m12 = mv[12], m13 = mv[13], m14 = mv[14];
	const float xc = ofgl_pc_xc, yc = ofgl_pc_yc, xs = ofgl_pc_xs, ys = ofgl_pc_ys;
	const float s1 = 1.0625f * tw, t2 = 1.0625f * th;
	const uint32_t s0w = (uint32_t)(int32_t)lrintf(0.0625f * tw * 65536.0f),
		s1w = (uint32_t)(int32_t)lrintf(s1 * 65536.0f),
		t0w = (uint32_t)(int32_t)lrintf(0.0625f * th * 65536.0f),
		t2w = (uint32_t)(int32_t)lrintf(t2 * 65536.0f);
	const ptrdiff_t to_colour = (const byte *)colours - (const byte *)origins;
	const ptrdiff_t to_alpha = (const byte *)alphas - (const byte *)origins;
	int ready = 0;

	if (direct && ofgl_alias_cv && ofgl_alias_cv->value && ofgl_fragment_blend &&
		OFQ2_Supports(OFQ2_CAP_WIDE))
	{
		ofgl_world_prepare();
		if (ofgl_world_raw_matrix && OFQ2_SetObjectState(&ofgl_world_object))
		{
			if (!OFQ2_Supports(OFQ2_CAP_BARE))
				ofgl_particles_worker(&l, origins, to_colour, to_alpha, stride, count,
					up, right, palette, gamma, tw, th, shown, 0);
			else if (!shown)	/* a loop of its own, without the list */
				ofgl_particles_worker(&l, origins, to_colour, to_alpha, stride, count,
					up, right, palette, gamma, tw, th, NULL, 1);
			else
				ofgl_particles_worker(&l, origins, to_colour, to_alpha, stride, count,
					up, right, palette, gamma, tw, th, ofgl_shown, 1);
			count = 0;
		}
	}

	for (int i = 0; i < count; i++)
	{
		const byte *const p = (const byte *)origins + (size_t)(shown ? shown[i].number : i) * stride;
		const float *origin = (const float *)p;
		const float wx = origin[0], wy = origin[1], wz = origin[2];
		float distance = (wx - view_origin[0]) * forward[0] +
			(wy - view_origin[1]) * forward[1] + (wz - view_origin[2]) * forward[2];
		float x0 = m0 * wx, y0 = m1 * wx, z0 = m2 * wx;
		x0 = x0 + m4 * wy; y0 = y0 + m5 * wy; z0 = z0 + m6 * wy;
		x0 = x0 + m8 * wz; y0 = y0 + m9 * wz; z0 = z0 + m10 * wz;
		x0 = x0 + m12; y0 = -(y0 + m13); z0 = -(z0 + m14);
		const float px0 = xs * x0, py0 = ys * y0;
		const float ax = fabsf(px0), ay = fabsf(py0);
		if (direct && (z0 < l.near_out || ax > l.ox * z0 + l.orx || ay > l.oy * z0 + l.ory)) continue;

		const int colour = *(const int *)(p + to_colour);
		const int alpha = (uint8_t)(*(const float *)(p + to_alpha) * 255.0f);
		const float scale = distance < 20.0f ? 1.0f : 1.0f + distance * 0.004f;
		const uint32_t rgb = ofgl_particle_colour((unsigned)colour, palette, gamma);
		if (!direct || !(z0 > l.near_in && ax < l.ix * z0 - l.irx && ay < l.iy * z0 - l.iry) ||
			!ofgl_finite(z0))
		{
			ofgl_particle_edge(origin, scale, up, right, rgb, alpha, tw, th);
			continue;
		}
		if (alpha == 0) continue;
		if (alpha != ofgl_batch_alpha) ofgl_batch_set_alpha(alpha);
		if (!ready && !(ready = OFQ2_VertTriReady())) break;

		const float ux = wx + up[0] * scale, uy = wy + up[1] * scale, uz = wz + up[2] * scale;
		const float rx = wx + right[0] * scale, ry = wy + right[1] * scale, rz = wz + right[2] * scale;
		float x1 = m0 * ux, y1 = m1 * ux, z1 = m2 * ux;
		float x2 = m0 * rx, y2 = m1 * rx, z2 = m2 * rx;
		x1 = x1 + m4 * uy; y1 = y1 + m5 * uy; z1 = z1 + m6 * uy;
		x2 = x2 + m4 * ry; y2 = y2 + m5 * ry; z2 = z2 + m6 * ry;
		x1 = x1 + m8 * uz; y1 = y1 + m9 * uz; z1 = z1 + m10 * uz;
		x2 = x2 + m8 * rz; y2 = y2 + m9 * rz; z2 = z2 + m10 * rz;
		x1 = x1 + m12; y1 = -(y1 + m13); z1 = -(z1 + m14);
		x2 = x2 + m12; y2 = -(y2 + m13); z2 = -(z2 + m14);
		const float iw0 = 1.0f / z0, iw1 = 1.0f / z1, iw2 = 1.0f / z2;
		const float sx0 = xc + px0 * iw0, sy0 = yc + py0 * iw0;
		const float sx1 = xc + xs * x1 * iw1, sy1 = yc + ys * y1 * iw1;
		const float sx2 = xc + xs * x2 * iw2, sy2 = yc + ys * y2 * iw2;
		/* The largest attribute is s of the second or t of the third corner. */
		const float zi = 65536.0f * (OFGL_ZI_TARGET / fmaxf(s1 * iw1, t2 * iw2));
		uint32_t *restrict w = OFQ2_VertTriBegin();
		w[1] = ((uint32_t)lrintf(sy0 * 16.0f) << 16) | (uint16_t)lrintf(sx0 * 16.0f);
		w[2] = ((uint32_t)lrintf(sy1 * 16.0f) << 16) | (uint16_t)lrintf(sx1 * 16.0f);
		w[3] = ((uint32_t)lrintf(sy2 * 16.0f) << 16) | (uint16_t)lrintf(sx2 * 16.0f);
		w[4] = s0w; w[5] = s1w; w[6] = s0w;
		w[7] = t0w; w[8] = t0w; w[9] = t2w;
		w[13] = rgb | rgb >> 16; w[14] = rgb >> 16;
		w[10] = (uint32_t)(int32_t)lrintf(iw0 * zi);
		w[11] = (uint32_t)(int32_t)lrintf(iw1 * zi);
		w[12] = (uint32_t)(int32_t)lrintf(iw2 * zi);
		w[15] = (uint32_t)(int32_t)lrintf(iw0 * 1073741824.0f);
		w[16] = (uint32_t)(int32_t)lrintf(iw1 * 1073741824.0f);
		w[17] = (uint32_t)(int32_t)lrintf(iw2 * 1073741824.0f);
		OFQ2_VertTriCommit();
	}
	ofgl_va_vertex = saved;
	ofgl_end3d();
	return 1;
}
