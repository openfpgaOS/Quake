/* SPDX-License-Identifier: GPL-2.0-or-later
 * World polygons that the geometry worker cannot take as they are: they cross
 * the edge of the view or come too near. Part of of_gl1.c.
 *
 * With wide vertices they are cut in the world's space and the worker places
 * the corners that remain (ofgl_world_cut). Without (ofgl_world_edge), each
 * vertex gets float camera coordinates for clipping. Either way corners that
 * the CPU places have the screen position and depth of the worker, bit for bit,
 * so that an edge shared with a polygon drawn by the worker has no gaps. */

/* 2^38 / cw for cw = 1024..1048576. The float quotient is off by a few units
 * at most, so the remainder fits in 32 bits and corrects it to the exact
 * integer. */
static inline uint32_t
ofgl_world_depth(int32_t cw)
{
	uint32_t depth = (uint32_t)(0x1p38f / (float)cw);
	int32_t rest = (int32_t)(0u - depth * (uint32_t)cw);
	while (rest < 0) { --depth; rest += cw; }
	while (rest >= cw) { ++depth; rest -= cw; }
	return depth;
}

/* Screen position and depth as the worker computes them under the object state
 * `o`, for the position q[3] in 1/256 units, in a 0x5D vertex (`fine`) or a 0x59
 * one, which holds only quarter units. Every GPU-eligible polygon is inside
 * the guard band; outside the 12.4 range the established CPU path remains. */
static inline __attribute__((always_inline)) int
ofgl_worker_corner(const ofq2_object_state_t *o, const int32_t q[3], int32_t cw_min, int fine,
	ofgl_cvert_t *v)
{
	const int32_t (*m)[4] = (const int32_t (*)[4])o->matrix;
	const int32_t q0 = q[0], q1 = q[1], q2 = q[2];
	/* Unsigned addition reproduces RTL wrapping without C overflow. */
#define OFGL_ROW(r) (int32_t)((uint32_t)(((int64_t)m[r][0] * q0 + (int64_t)m[r][1] * q1 + \
		(int64_t)m[r][2] * q2) >> 22) + (uint32_t)m[r][3])
	const int32_t cw = OFGL_ROW(2);
	if ((uint32_t)(cw - cw_min) > (uint32_t)(1048576 - cw_min)) return 0;
	const uint32_t depth = ofgl_world_depth(cw);
	/* 0x59 has only 2^32 / cw for the position. */
	const int32_t zi = (int32_t)(fine ? depth : depth & ~63u);
	const int32_t cx = OFGL_ROW(0), cy = OFGL_ROW(1);
#undef OFGL_ROW
	const int32_t rx = (int32_t)(((int64_t)cx * zi) >> 22);
	const int32_t ry = (int32_t)(((int64_t)cy * zi) >> 22);
	/* The scales of ofgl_world_prepare: 128 * rx >> 12 and 2048 * ry >> 16. */
	const int32_t px = o->xcenter * 16 + (rx >> 5);
	const int32_t py = o->ycenter - (ry >> 5);
	if ((uint32_t)(px + 32752) > 65504u || (uint32_t)(py + 32752) > 65504u) return 0;
	v->px = (int16_t)px;
	v->py = (int16_t)py;
	v->sx = (float)px * (1.0f / 16.0f);
	v->sy = (float)py * (1.0f / 16.0f);
	v->iw = 1.0f / v->z;
	v->depth = o->depth_256 ? (depth < 0x7fffffu ? (int32_t)(depth << 8) : 0x7fffff00) : (int32_t)depth;
	v->projected_valid = 1;
	return 1;
}

/* A fully contained raw polygon's shared edge cannot itself be clipped;
 * intersections made by the clipper stay with ofgl_project_cvert. */
static inline __attribute__((always_inline)) int
ofgl_world_corner(const int32_t q[3], int32_t cw_min, int fine, ofgl_cvert_t *v)
{
	if (!(v->z >= ofgl_world_nearest(fine) && v->z <= 4096.0f)) return 0;
	return ofgl_worker_corner(&ofgl_world_object, q, cw_min, fine, v);
}

static int32_t
ofgl_world_corner_min(int fine)
{
	const int32_t least = fine ? 1024 : 4096;
	return ofgl_world_object.near_clip > least ? ofgl_world_object.near_clip : least;
}

/* The same for generic buffered world draws, which only have the floats. */
static int
ofgl_world_project_original(const float xyz[3], ofgl_cvert_t *v)
{
	const int fine = ofgl_batch_world == 2;
	int32_t q[3];
	int exact = 1;
	for (int j = 0; j < 3; j++)
	{
		float f = xyz[j] * 4.0f;
		if (!ofgl_finite(f) || f < -32768.0f || f > 32767.0f) return 0;
		exact &= (float)(int32_t)f == f;
		q[j] = ofgl_world_unit(xyz[j]);
	}
	if (!exact && !fine) return 0;
	return ofgl_world_corner(q, ofgl_world_corner_min(fine), fine, v);
}

/* ---- Cutting in the world's space ----
 *
 * Each triangle of the fan is cut for itself, as ofgl_clipped_tri does it. The
 * light runs from corner to corner, so other triangles would show another
 * light. Corners that the triangles share are made, sent and placed once. */

typedef struct ofgl_cut_s
{
	float x, y, z, s, t;	/* in the world, texels */
	float cx, cy, cz;	/* before the camera */
	uint32_t rgb;		/* rgb565 << 16 */
	unsigned slot;		/* in the batch, ~0: not in it */
	unsigned code;		/* as in ofgl_world_edge */
} ofgl_cut_t;
#define OFGL_CUT_VERTS 24
#define OFGL_CUT_FRESH 32
#define OFGL_CUT_TRIS 40
typedef struct
{
	unsigned corners, tris, fresh, known;
	unsigned cull;
	float nearest, tw, th;
	const ofgl_cut_t *corner[32];
	uint32_t tri[OFGL_CUT_TRIS];	/* slots, five bits each */
	/* The last new corners and between which ones they are. */
	struct { const ofgl_cut_t *in, *out; ofgl_cut_t *made; unsigned plane; } edge[4];
	ofgl_cut_t pool[OFGL_CUT_VERTS + OFGL_CUT_FRESH];
} ofgl_cutter_t;

/* The corner on plane k between one before it and one behind it. Two polygons
 * with the same edge get the same corner, whichever way round they follow it. */
static ofgl_cut_t *
ofgl_cut_between(ofgl_cutter_t *q, const ofgl_cut_t *in, const ofgl_cut_t *out,
	float din, float dout, unsigned k)
{
	for (unsigned i = 0; i < 4; i++)
		if (q->edge[i].in == in && q->edge[i].out == out && q->edge[i].plane == k)
			return q->edge[i].made;
	const float f = din / (din - dout);
	ofgl_cut_t *restrict v = &q->pool[OFGL_CUT_VERTS + q->fresh++];
	const float x = in->x, y = in->y, z = in->z, s = in->s, t = in->t,
		cx = in->cx, cy = in->cy, cz = in->cz;
	float dx = out->x - x, dy = out->y - y, dz = out->z - z, ds = out->s - s, dt = out->t - t,
		dcx = out->cx - cx, dcy = out->cy - cy, dcz = out->cz - cz;
	dx = dx * f; dy = dy * f; dz = dz * f; ds = ds * f; dt = dt * f;
	dcx = dcx * f; dcy = dcy * f; dcz = dcz * f;
	v->x = x + dx; v->y = y + dy; v->z = z + dz; v->s = s + ds; v->t = t + dt;
	v->cx = cx + dcx; v->cy = cy + dcy; v->cz = cz + dcz;
	uint32_t a = in->rgb, b = out->rgb;
	if (a != b)
	{
		const int ar = (int)(a >> 27), ag = (int)(a >> 21 & 63u), ab = (int)(a >> 16 & 31u);
		const float r = (float)((int)(b >> 27) - ar) * f, g = (float)((int)(b >> 21 & 63u) - ag) * f,
			l = (float)((int)(b >> 16 & 31u) - ab) * f;
		a = (uint32_t)(int)((float)ar + r + 0.5f) << 27 | (uint32_t)(int)((float)ag + g + 0.5f) << 21 |
			(uint32_t)(int)((float)ab + l + 0.5f) << 16;
	}
	v->rgb = a;
	v->slot = ~0u;
	/* Which of the planes behind this one it must not pass (ofgl_reach): only
	 * those that one of the two corners passes, so that all polygons at the edge
	 * agree. Behind the near plane that says nothing. */
	const uint32_t may = !k ? 0xffffu : (in->code | out->code) & (30u << k);
	v->code = 0;
	if (may)
	{
		float gx, gy;
		ofgl_reach(v->cz, &gx, &gy);
		v->code = ofgl_corner_code(v->cx, v->cy, v->cz, 0.0f, gx, gy) & may;
	}
	const unsigned e = q->known++ & 3u;
	q->edge[e].in = in; q->edge[e].out = out; q->edge[e].made = v; q->edge[e].plane = k;
	return v;
}

/* Without the corners that have to go for plane k, in the order of
 * ofgl_clip_plane, so that a fan has the same diagonals. Returns the number of
 * corners. */
static unsigned
ofgl_cut_plane(ofgl_cutter_t *q, ofgl_cut_t **list, unsigned n, unsigned k)
{
	ofgl_cut_t *old[3 + 5];
	float d[3 + 5];
	uint8_t goes[3 + 5];
	const float nearest = q->nearest, side = k < 3 ? ofgl_cplane[k].a : ofgl_cplane[k].b,
		ahead = ofgl_cplane[k].c;
	int beyond = 0, before = 0;
	for (unsigned i = 0; i < n; i++)
	{
		ofgl_cut_t *c = list[i];
		old[i] = c;
		d[i] = k ? side * (k < 3 ? c->cx : c->cy) + ahead * c->cz : c->cz - nearest;
		goes[i] = d[i] < 0.0f && (!k || (c->code >> k & 1u));
		beyond |= goes[i];
		before |= d[i] >= 0.0f;
	}
	if (!before) return 0;	/* nothing of it is seen */
	if (!beyond) return n;	/* what was is gone with another plane */
	unsigned m = 0, crossings = 0, j = n - 1;
	for (unsigned i = 0; i < n; j = i++)
	{
		ofgl_cut_t *a = old[j], *b = old[i];
		if (!goes[j]) list[m++] = a;
		if (goes[j] == goes[i]) continue;
		/* From a corner that stays beside the view the way goes on to the
		 * next one that stays: what lies between is not seen. A convex polygon
		 * crosses a plane twice. What rounding may add to that has no width. */
		const unsigned in = goes[j] ? i : j, out = goes[j] ? j : i;
		if (d[in] >= 0.0f && crossings < 2)
		{
			crossings++;
			list[m++] = ofgl_cut_between(q, old[in], old[out], d[in], d[out], k);
		}
	}
	return m;
}

/* The CPU's way: corners in the worker's places. */
static void __attribute__((noinline))
ofgl_cut_draw(const ofgl_cutter_t *q)
{
	ofgl_cvert_t v[32];
	const int32_t cw_min = ofgl_world_corner_min(1);
	for (unsigned i = 0; i < q->corners; i++)
	{
		const ofgl_cut_t *c = q->corner[i];
		const int32_t u[3] = {ofgl_world_unit(c->x), ofgl_world_unit(c->y), ofgl_world_unit(c->z)};
		v[i].x = c->cx; v[i].y = c->cy; v[i].z = c->cz;
		v[i].s = c->s; v[i].t = c->t;
		v[i].rgb = (uint16_t)(c->rgb >> 16); v[i].a = 255;
		v[i].clipcode = v[i].viewcode = 0;
		v[i].attrs_valid = 1;
		if (!(c->cz <= 4096.0f) || !ofgl_worker_corner(&ofgl_world_object, u, cw_min, 1, &v[i]))
			ofgl_project_cvert(&v[i]);
	}
	for (unsigned i = 0; i < q->tris; i++)
	{
		const uint32_t t = q->tri[i];
		const ofgl_cvert_t *a = &v[t & 31u], *b = &v[t >> 5 & 31u], *c = &v[t >> 10 & 31u];
		if (ofgl_front_visible(a, b, c)) ofgl_emit_ctri(a, b, c, q->tw, q->th);
	}
}

/* Send what has come together. */
static void
ofgl_cut_flush(ofgl_cutter_t *q)
{
	const unsigned n = q->corners;
	if (!q->tris) return;
	const ofgl_cut_t *const *list = q->corner;
	float s0 = list[0]->s, t0 = list[0]->t, lo = list[0]->cz, s1 = s0, t1 = t0, hi = lo;
	for (unsigned i = 1; i < n; i++)
	{
		const float s = list[i]->s, t = list[i]->t, z = list[i]->cz;
		s0 = fminf(s0, s); t0 = fminf(t0, t); lo = fminf(lo, z);
		s1 = fmaxf(s1, s); t1 = fmaxf(t1, t); hi = fmaxf(hi, z);
	}
	/* Whole repeats less, as in ofgl_world_retexture. */
	const float bs = ofgl_uv_floor((s0 + s1) * 0.5f * ofgl_inv_tw + 0.5f) * q->tw,
		bt = ofgl_uv_floor((t0 + t1) * 0.5f * ofgl_inv_th + 0.5f) * q->th;
	const float reach = fmaxf(fmaxf(s1 - bs, bs - s0), fmaxf(t1 - bt, bt - t0));
	uint32_t *w;
	if (!(lo >= q->nearest - 0.01f && hi <= 4096.0f && lo >= reach / 32.0f &&
			ofgl_world_precision(1, reach, lo, hi)) ||
		(!ofgl_geometry_state_ready && !OFQ2_SetObjectState(&ofgl_world_object)) ||
		!(w = OFQ2_WideBatchBegin(n, q->tris)))
		ofgl_cut_draw(q);
	else
	{
		ofgl_geometry_state_ready = 1;
		for (unsigned i = 0; i < n; i++, w += 6)
		{
			const ofgl_cut_t *c = list[i];
			const float s = c->s - bs, t = c->t - bt;
			const int32_t x = ofgl_world_unit(c->x), y = ofgl_world_unit(c->y), z = ofgl_world_unit(c->z);
			const int32_t ts = (int32_t)lrintf(s * 65536.0f), tt = (int32_t)lrintf(t * 65536.0f);
			w[0] = c->rgb | i;
			w[1] = (uint32_t)x; w[2] = (uint32_t)y; w[3] = (uint32_t)z;
			w[4] = (uint32_t)ts; w[5] = (uint32_t)tt;
		}
		for (unsigned i = 0; i < q->tris; i++, w += 2)
		{
			w[0] = 0x5b000001u;
			w[1] = q->tri[i] | q->cull << 15;
		}
		OFQ2_WideBatchCommit();
	}
	for (unsigned i = 0; i < n; i++) ((ofgl_cut_t *)list[i])->slot = ~0u;
	q->corners = q->tris = 0;
}

/* An opaque polygon on a core with wide vertices: cut at the near plane and,
 * where it has corners out of reach (ofgl_reach), at the guard band. The worker
 * takes what remains, unless its texture coordinates are still too steep for it. */
static void __attribute__((noinline))
ofgl_world_cut(const ofgl_world_poly_t *p, unsigned cull, float tw, float th)
{
	ofgl_cutter_t q;
	const float *mv = OFGL_MV;
	const float m0 = mv[0], m1 = mv[1], m2 = mv[2], m4 = mv[4], m5 = mv[5], m6 = mv[6],
		m8 = mv[8], m9 = mv[9], m10 = mv[10], m12 = mv[12], m13 = mv[13], m14 = mv[14];
	const float xs = ofgl_pc_xs, ys = ofgl_pc_ys, nearest = ofgl_world_nearest(1);
	const float left = ofgl_view_left, right = ofgl_view_right,
		top = ofgl_view_top, bottom = ofgl_view_bottom;
	const unsigned count = p->count;
	uint32_t common = 0xffffu;
	const float *v = p->verts;
	const uint32_t *w = p->words;
	q.corners = q.tris = q.fresh = q.known = 0;
	q.cull = cull; q.nearest = nearest; q.tw = tw; q.th = th;
	for (unsigned i = 0; i < 4; i++) q.edge[i].in = NULL;
	for (unsigned i = 0; i < count; i++, v += 7, w += 5)
	{
		ofgl_cut_t *c = &q.pool[i];
		const float wx = v[0], wy = v[1], wz = v[2], vs = v[3], vt = v[4];
		const uint32_t rgb = w[2] & 0xffff0000u;
		float x = m0 * wx, y = m1 * wx, z = m2 * wx;
		const float s = vs * tw, t = vt * th;
		x = x + m4 * wy; y = y + m5 * wy; z = z + m6 * wy;
		c->x = wx; c->y = wy; c->z = wz;
		x = x + m8 * wz; y = y + m9 * wz; z = z + m10 * wz;
		c->s = s; c->t = t; c->rgb = rgb; c->slot = ~0u;
		x = x + m12; y = -(y + m13); z = -(z + m14);
		c->cx = x; c->cy = y; c->cz = z;
		const float px = xs * x, py = ys * y;
		const float l = px + left * z, r = -px + right * z, u = py + top * z, b = -py + bottom * z;
		float gx, gy;
		ofgl_reach(z, &gx, &gy);
		const uint32_t code = (uint32_t)(z < nearest) |
			(uint32_t)(l + gx < 0.0f) << 1 | (uint32_t)(r + gx < 0.0f) << 2 |
			(uint32_t)(u + gy < 0.0f) << 3 | (uint32_t)(b + gy < 0.0f) << 4 |
			/* A one-pixel margin keeps the rejection conservative. */
			(uint32_t)(l + z < 0.0f) << 8 | (uint32_t)(r + z < 0.0f) << 9 |
			(uint32_t)(u + z < 0.0f) << 10 | (uint32_t)(b + z < 0.0f) << 11;
		common &= code;
		c->code = code;
	}
	/* All corners beyond one plane. */
	if (common) return;
	for (unsigned i = 1; i + 1 < count; i++)
	{
		const unsigned c0 = q.pool[0].code, c1 = q.pool[i].code, c2 = q.pool[i + 1].code;
		if (c0 & c1 & c2) continue;
		if (q.fresh + 10 > OFGL_CUT_FRESH)
		{
			/* No room for the ten corners that five planes can make: start
			 * again. (Not behind the last triangle: of that one nothing may
			 * have been left.) */
			ofgl_cut_flush(&q);
			q.fresh = 0;
			for (unsigned k = 0; k < 4; k++) q.edge[k].in = NULL;
		}
		unsigned any = (c0 | c1 | c2) & 31u, n = 3;
		ofgl_cut_t *list[3 + 5] = {&q.pool[0], &q.pool[i], &q.pool[i + 1]};
		if (any & 1u)
		{
			/* What lies behind the player is beyond every side. */
			n = ofgl_cut_plane(&q, list, 3, 0);
			any = 0;
			for (unsigned k = 0; k < n; k++) any |= list[k]->code;
		}
		for (unsigned k = 1; k < 5 && n; k++)
			if (any >> k & 1u) n = ofgl_cut_plane(&q, list, n, k);
		if (n < 3) continue;
		if (q.corners + n > 32 || q.tris + n - 2 > OFGL_CUT_TRIS) ofgl_cut_flush(&q);
		for (unsigned k = 0; k < n; k++)
			if (list[k]->slot == ~0u)
			{
				list[k]->slot = q.corners;
				q.corner[q.corners++] = list[k];
			}
		for (unsigned k = 2; k < n; k++)
			q.tri[q.tris++] = list[0]->slot | list[k - 1]->slot << 5 | list[k]->slot << 10;
	}
	ofgl_cut_flush(&q);
}

static void __attribute__((noinline))
ofgl_world_edge(ofgl_world_poly_t *p, int inside, float tw, float th)
{
	ofgl_cvert_t verts[OFGL_WORLD_VERTS];
	uint16_t codes[OFGL_WORLD_VERTS];
	const int n = p->count;
	const float *mv = OFGL_MV;
	const float m0 = mv[0], m1 = mv[1], m2 = mv[2], m4 = mv[4], m5 = mv[5], m6 = mv[6],
		m8 = mv[8], m9 = mv[9], m10 = mv[10], m12 = mv[12], m13 = mv[13], m14 = mv[14];
	const float *v = p->verts;
	if (inside)
	{
		/* The inflated surface bounds already prove every vertex lies
		 * inside all clip planes. */
		for (int i = 0; i < n; i++, v += 7)
		{
			const float wx = v[0], wy = v[1], wz = v[2];
			float x = m0 * wx, y = m1 * wx, z = m2 * wx;
			x = x + m4 * wy; y = y + m5 * wy; z = z + m6 * wy;
			x = x + m8 * wz; y = y + m9 * wz; z = z + m10 * wz;
			verts[i].x = x + m12; verts[i].y = -(y + m13); verts[i].z = -(z + m14);
			verts[i].clipcode = verts[i].viewcode = 0;
			codes[i] = 0;
		}
	}
	else
	{
		const float xs = ofgl_pc_xs, ys = ofgl_pc_ys, near = ofgl_pc_near;
		const float left = ofgl_view_left, right = ofgl_view_right,
			top = ofgl_view_top, bottom = ofgl_view_bottom;
		uint32_t common = 0xffffu;
		for (int i = 0; i < n; i++, v += 7)
		{
			const float wx = v[0], wy = v[1], wz = v[2];
			float x = m0 * wx, y = m1 * wx, z = m2 * wx;
			x = x + m4 * wy; y = y + m5 * wy; z = z + m6 * wy;
			x = x + m8 * wz; y = y + m9 * wz; z = z + m10 * wz;
			x = x + m12; y = -(y + m13); z = -(z + m14);
			const float px = xs * x, py = ys * y;
			const float l = px + left * z, r = -px + right * z,
				t = py + top * z, b = -py + bottom * z;
			float gx, gy;
			ofgl_reach(z, &gx, &gy);
			const uint32_t code = (uint32_t)(z < near) |
				(uint32_t)(l + gx < 0.0f) << 1 | (uint32_t)(r + gx < 0.0f) << 2 |
				(uint32_t)(t + gy < 0.0f) << 3 | (uint32_t)(b + gy < 0.0f) << 4 |
				/* A one-pixel margin keeps the rejection conservative. */
				(uint32_t)(l + z < 0.0f) << 8 | (uint32_t)(r + z < 0.0f) << 9 |
				(uint32_t)(t + z < 0.0f) << 10 | (uint32_t)(b + z < 0.0f) << 11;
			verts[i].x = x; verts[i].y = y; verts[i].z = z;
			verts[i].clipcode = (uint8_t)code; verts[i].viewcode = (uint8_t)(code >> 8);
			codes[i] = (uint16_t)code;
			common &= code;
		}
		/* All vertices beyond one plane: no triangle of it is drawn. */
		if (common && p->dl_frame != ofgl_frame_id) return;
	}

	const uint8_t alpha = (ofgl_lm_active ||
		(ofgl_tex2d_enabled && ofgl_texenv_mode(0) == GL_REPLACE)) ? 255 :
		(uint8_t)(ofgl_cur_color[3] * 255.0f + 0.5f);
	/* The corners that the worker has a place for. */
	const int fine = ofgl_batch_world == 2;
	const int32_t cw_min = ofgl_world_corner_min(fine);
	uint32_t placed = !ofgl_batch_world ? 0u : fine ? p->exact | p->fine : p->exact;
	const uint32_t *w = p->words;
	v = p->verts;
	for (int i = 0; i < n; i++, v += 7, w += 5, placed >>= 1)
	{
		ofgl_cvert_t *c = &verts[i];
		c->s = v[3] * tw;
		c->t = v[4] * th;
		c->rgb = (uint16_t)(w[2] >> 16);
		c->a = alpha;
		c->attrs_valid = 1;
		c->projected_valid = 0;
		if (placed & 1u)
		{
			const int32_t q[3] = {ofgl_world_unit(v[0]), ofgl_world_unit(v[1]),
				ofgl_world_unit(v[2])};
			ofgl_world_corner(q, cw_min, fine, c);
		}
	}
	for (int i = 1; i + 1 < n; i++)
	{
		ofgl_cvert_t *a = &verts[0], *b = &verts[i], *c = &verts[i + 1];
		const uint32_t ca = codes[0], cb = codes[i], cc = codes[i + 1];
		if (ca & cb & cc) continue;
		if (!a->projected_valid) ofgl_project_cvert(a);
		if (!b->projected_valid) ofgl_project_cvert(b);
		if (!c->projected_valid) ofgl_project_cvert(c);
		if ((ca | cb | cc) & 0xffu)
		{
			if (ofgl_draw_enabled(OFGL_DRAW_CLIPPED)) ofgl_clipped_tri(a, b, c, tw, th);
		}
		else if (ofgl_front_visible(a, b, c))
			ofgl_emit_ctri(a, b, c, tw, th);
	}
	if (p->dl_frame == ofgl_frame_id)
	{
		/* Its dynamic-light pass reuses these projections. */
		if (ofgl_dl_pool_frame != ofgl_frame_id)
		{
			ofgl_dl_pool_frame = ofgl_frame_id;
			ofgl_dl_pool_used = 0;
		}
		if (ofgl_dl_pool_used + (unsigned)n <= OFGL_DL_POOL)
		{
			memcpy(ofgl_dl_pool + ofgl_dl_pool_used, verts, (size_t)n * sizeof(verts[0]));
			p->dl_verts = (uint16_t)ofgl_dl_pool_used;
			p->dl_inside = (uint8_t)inside;
			p->dl_verts_frame = ofgl_frame_id;
			ofgl_dl_pool_used += (unsigned)n;
		}
	}
}
