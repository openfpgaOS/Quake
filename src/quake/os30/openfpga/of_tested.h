/* SPDX-License-Identifier: GPL-2.0-or-later
 * The depth of a world drawn from far to near. Part of of_gl1.c.
 *
 * In that order the last polygon of a pixel is the visible one: the world needs
 * no depth test, and the GPU spares two of its three accesses per pixel. What
 * is drawn after it (models, doors, particles, water one can look through)
 * does compare its depth with the world's, but only where it is. Each of these
 * things is a box, which the eye sees within a rectangle.
 *
 * From near to far, the polygons in front of the box take their shapes out of
 * the rectangle. If nothing is left, the world hides the thing: it need not be
 * drawn. If not, these polygons must have their depth where they took something
 * away: they are drawn a second time for it, clipped to that part of the
 * screen, or as a whole with it if they are small. A polygon whose plane goes
 * through the box can be in front of a part of it: it needs its depth, too, but
 * takes nothing away. */

#define OFGL_TESTED_POLYS 1024
#define OFGL_TESTED_NEEDS 2048
#define OFGL_TESTED_LINES 2048
#define OFGL_PATCHES 8

/* In pixels drawn with depth: what another state and the set-up of the
 * triangles cost. And what depth adds to a pixel, for the 65% of its rectangle
 * that a polygon fills on average. */
#define OFGL_PATCH_PIXELS 80
#define OFGL_PATCH_DEPTH (0.3f * 0.65f)

/* What the GPU's 1 / z can be wrong by */
#define OFGL_INV_STEPS (8.0f / 65536.0f)
#define OFGL_INV_PART (1.0f / 1024.0f)

/* A polygon of the world, or another surface of it */
typedef struct
{
	uint32_t place;		/* where it is on the screen, see ofgl_tested_place */
	float d;		/* its plane: normal * x = d, the normal towards the eye */
	uint8_t side;		/* the normal: +x, -x, +y, -y, +z, -z; 6: ofgl_facing_normal */
	uint8_t corners;	/* 0: its shape is not known */
	uint8_t close;		/* the near plane could cut a hole into it */
	uint8_t beyond;		/* reaches as far as the sky */
	uint16_t lines;		/* its edges: 1 + number of the first, 0: not made yet */
	uint16_t need;		/* where its depth is needed: 1 + number, 0: nowhere */
} ofgl_facing_t;
#define OFGL_NEED_WHOLE 0xffffu

typedef struct { ofgl_rect_t rect; uint16_t poly, next; int pixels; } ofgl_need_t;

/* left, right, bottom, top at the distance 1 */
typedef struct { float x0, x1, y0, y1; } ofgl_frame_t;

/* What is left of a rectangle: convex pieces */
#define OFGL_PIECES 12
#define OFGL_PIECE_POOL 48
#define OFGL_PIECE_CORNERS 12
typedef struct { uint32_t place; int count; ofgl_frame_t frame; float at[OFGL_PIECE_CORNERS][2]; } ofgl_piece_t;

static ofgl_facing_t ofgl_facing[OFGL_TESTED_POLYS];
static float ofgl_facing_normal[OFGL_TESTED_POLYS][3];
static float ofgl_facing_ahead[OFGL_TESTED_POLYS];	/* the eye's distance from its plane */
static float ofgl_facing_near[OFGL_TESTED_POLYS];	/* 1 / z of its nearest point at most, 0: not in the view */
static ofgl_need_t ofgl_need[OFGL_TESTED_NEEDS];
static ofgl_piece_t ofgl_piece[OFGL_PIECE_POOL];
/* a * x + b * y + c on the screen, positive on the polygon's side of the edge;
 * the fourth is the value that counts as nothing */
static float ofgl_tested_line[OFGL_TESTED_LINES][4];

static struct
{
	float eye[3], axis[3][3], size[3][3];	/* right, up, forward; their absolute values */
	ofgl_frame_t view;
	float to_x, to_y;	/* pixels at the distance 1 */
	float near;		/* a plane as far away as this is nowhere cut off by the near plane */
	float sky;		/* nothing nearer than this can be behind the sky */
	ofgl_world_poly_t *const *polys;	/* the world from near to far, `stride` bytes apart */
	size_t stride;
	int count, at, needs, lines;
	int all;		/* no room: everything needs its depth */
	int beyond;		/* something may be behind the sky */
} ofgl_tested;

static int ofgl_solid_depth;	/* OFGL_DEPTH_ */
static int ofgl_solid_now = -1;	/* that of the polygon being drawn, -1: none is */

/* The depth of a solid draw */
static int
ofgl_solid_mode(void)
{
	if (ofgl_solid_now >= 0) return ofgl_solid_now;
	return ofgl_solid_depth == OFGL_DEPTH_WORLD ? OFGL_DEPTH_WRITE : ofgl_solid_depth;
}

/* A box as the eye sees it, from its middle and half its size along the axes of
 * the view. Returns how far it reaches, 0: it is behind the near plane.
 * inv, unless NULL: 1 / z of its nearest point */
static inline float
ofgl_tested_frame(const float at[3], const float reach[3], ofgl_frame_t *frame, float *inv)
{
	const float far = at[2] + reach[2];
	if (!(far > 4.0f)) return 0.0f;
	const float near = fmaxf(at[2] - reach[2], 4.0f), both = 1.0f / (near * far);
	const float to_near = both * far, to_far = both * near;
	if (inv) *inv = to_near;
	const float x0 = at[0] - reach[0], x1 = at[0] + reach[0];
	const float y0 = at[1] - reach[1], y1 = at[1] + reach[1];
	frame->x0 = fminf(x0 * to_near, x0 * to_far);
	frame->x1 = fmaxf(x1 * to_near, x1 * to_far);
	frame->y0 = fminf(y0 * to_near, y0 * to_far);
	frame->y1 = fmaxf(y1 * to_near, y1 * to_far);
	return far;
}

/* A box along the axes of the world */
static inline float
ofgl_tested_bounds(const float center[3], const float extent[3], ofgl_frame_t *frame, float *inv)
{
	const float x = center[0] - ofgl_tested.eye[0], y = center[1] - ofgl_tested.eye[1],
		z = center[2] - ofgl_tested.eye[2];
	float at[3], reach[3];
	for (int k = 0; k < 3; k++)
	{
		const float *n = ofgl_tested.axis[k], *a = ofgl_tested.size[k];
		at[k] = __builtin_fmaf(z, n[2], __builtin_fmaf(y, n[1], x * n[0]));
		reach[k] = __builtin_fmaf(extent[2], a[2], __builtin_fmaf(extent[1], a[1], extent[0] * a[0]));
	}
	return ofgl_tested_frame(at, reach, frame, inv);
}

/* A place is a rectangle in 1/128 of the view: four numbers of 7 bits, a byte
 * each. A polygon has x1, y1, 127 - x0, 127 - y0 with bit 7 set, a box x0, y0,
 * 127 - x1, 127 - y1. The difference of the two keeps all bits 7 if and only
 * if the rectangles meet. */
#define OFGL_PLACE_BITS 0x80808080u
#define OFGL_PLACE_NONE 0x7f7f7f7fu	/* a polygon that meets no box */
#define OFGL_APART(polygon, box) (~((polygon) - (box)) & OFGL_PLACE_BITS)
static inline uint32_t
ofgl_tested_place(const ofgl_frame_t *frame, int box)
{
	const float x = ofgl_proj[0] * 64.0f, y = ofgl_proj[5] * 64.0f;
	const uint32_t x0 = (uint32_t)(int)fminf(fmaxf(frame->x0 * x + 64.0f, 0.0f), 127.0f);
	const uint32_t x1 = (uint32_t)(int)fminf(fmaxf(frame->x1 * x + 64.0f, 0.0f), 127.0f);
	const uint32_t y0 = (uint32_t)(int)fminf(fmaxf(frame->y0 * y + 64.0f, 0.0f), 127.0f);
	const uint32_t y1 = (uint32_t)(int)fminf(fmaxf(frame->y1 * y + 64.0f, 0.0f), 127.0f);
	return box ? x0 | y0 << 8 | (127u - x1) << 16 | (127u - y1) << 24 :
		(x1 | y1 << 8 | (127u - x0) << 16 | (127u - y0) << 24) | OFGL_PLACE_BITS;
}

static inline const ofgl_world_poly_t *
ofgl_tested_poly(int number)
{
	ofgl_world_poly_t *p = *(ofgl_world_poly_t *const *)((const byte *)ofgl_tested.polys + number * ofgl_tested.stride);
	return (const ofgl_world_poly_t *)((uintptr_t)p & ~(uintptr_t)15);
}

void
OFGL_TestedBegin(const float eye[3], const float right[3], const float up[3],
	const float forward[3], float sky, ofgl_world_poly_t *const *polys, size_t stride, int count)
{
	const float *axis[3] = {right, up, forward};
	for (int k = 0; k < 3; k++)
	{
		ofgl_tested.eye[k] = eye[k];
		for (int i = 0; i < 3; i++)
		{
			ofgl_tested.axis[k][i] = axis[k][i];
			ofgl_tested.size[k][i] = fabsf(axis[k][i]);
		}
	}
	const float wide = 1.0f / ofgl_proj[0], high = 1.0f / ofgl_proj[5];
	ofgl_tested.view = (ofgl_frame_t){-wide, wide, -high, high};
	ofgl_tested.to_x = 0.5f * ofgl_vp_w * ofgl_proj[0];
	ofgl_tested.to_y = 0.5f * ofgl_vp_h * ofgl_proj[5];
	ofgl_tested.near = 4.1f * sqrtf(1.0f + wide * wide + high * high);
	ofgl_tested.sky = sky;
	ofgl_tested.polys = polys;
	ofgl_tested.stride = stride;
	ofgl_tested.count = ofgl_tested.at = count;
	ofgl_tested.needs = ofgl_tested.lines = 0;
	ofgl_tested.all = count > OFGL_TESTED_POLYS || ofgl_fb_height > OFGL_BANDS * OFGL_BAND_ROWS;
	ofgl_tested.beyond = 0;
	for (int i = 0; i < OFGL_BANDS; i++) ofgl_depth_span[i] = (ofgl_span_t){32767, 0};
	if (ofgl_tested.all) return;

	ofgl_facing_t *f = ofgl_facing;
	for (int n = 0; n < count; n++, f++)
	{
		const ofgl_world_poly_t *p = ofgl_tested_poly(n);
		ofgl_frame_t frame;
		float inv;
		f->need = f->lines = 0;
		ofgl_facing_near[n] = 0.0f;
		f->corners = 0;
		f->place = OFGL_PLACE_NONE;
		if (!p) continue;	/* see OFGL_TestedSurface */
		const float far = ofgl_tested_bounds(p->center, p->extent, &frame, &inv);
		if (far == 0.0f) continue;
		ofgl_facing_near[n] = inv * (1.0f + OFGL_INV_PART) + OFGL_INV_STEPS;
		f->beyond = far > sky;
		f->place = ofgl_tested_place(&frame, 0);
		f->corners = p->count;
		const int k = p->flat;
		float ahead;	/* the eye's distance from the plane */
		if (k < 3)
		{
			const int minus = eye[k] < p->center[k];
			f->side = (uint8_t)(2 * k + minus);
			f->d = minus ? -p->center[k] : p->center[k];
			ahead = fabsf(eye[k] - p->center[k]);
		}
		else
		{
			const float *plane = p->plane;
			float *normal = ofgl_facing_normal[n];
			ahead = plane[0] * eye[0] + plane[1] * eye[1] + plane[2] * eye[2] - plane[3];
			const float sign = ahead < 0.0f ? -1.0f : 1.0f;
			f->side = 6;
			normal[0] = plane[0] * sign; normal[1] = plane[1] * sign; normal[2] = plane[2] * sign;
			f->d = plane[3] * sign;
			ahead = fabsf(ahead);
		}
		f->close = ahead < ofgl_tested.near;
		ofgl_facing_ahead[n] = ahead;
	}
}

int
OFGL_TestedPlace(const float center[3], const float extent[3], int box, unsigned *place)
{
	ofgl_frame_t frame;
	if (ofgl_tested_bounds(center, extent, &frame, NULL) == 0.0f) return 0;
	*place = ofgl_tested_place(&frame, box);
	return 1;
}

void
OFGL_TestedSurface(int number, const float center[3], const float extent[3], const float normal[3], float dist)
{
	ofgl_frame_t frame;
	float inv;
	if (ofgl_tested.all) return;
	ofgl_facing_t *f = &ofgl_facing[number];
	const float far = ofgl_tested_bounds(center, extent, &frame, &inv);
	if (far == 0.0f) return;
	ofgl_facing_near[number] = inv * (1.0f + OFGL_INV_PART) + OFGL_INV_STEPS;
	f->beyond = far > ofgl_tested.sky;
	f->place = ofgl_tested_place(&frame, 0);
	f->side = 6;
	memcpy(ofgl_facing_normal[number], normal, sizeof(ofgl_facing_normal[number]));
	f->d = dist;
	ofgl_facing_ahead[number] = normal[0] * ofgl_tested.eye[0] + normal[1] * ofgl_tested.eye[1] +
		normal[2] * ofgl_tested.eye[2] - dist;
}

typedef const float (*ofgl_lines_t)[4];

/* The edges of a polygon on the screen. Its corners go round clockwise. */
static __attribute__((noinline)) ofgl_lines_t
ofgl_tested_lines(ofgl_facing_t *f)
{
	static float spare[OFGL_WORLD_VERTS][4];
	const float *eye = ofgl_tested.eye, *r = ofgl_tested.axis[0], *u = ofgl_tested.axis[1], *w = ofgl_tested.axis[2];
	float (*line)[4] = spare;

	if (f->lines) return (ofgl_lines_t)&ofgl_tested_line[f->lines - 1];
	const int lines = (f->corners + 3) & ~3;	/* room for ofgl_place_lines */
	if (ofgl_tested.lines + lines <= OFGL_TESTED_LINES)
	{
		line = &ofgl_tested_line[ofgl_tested.lines];
		f->lines = (uint16_t)(ofgl_tested.lines + 1);
		ofgl_tested.lines += lines;
	}
	const ofgl_world_poly_t *p = ofgl_tested_poly(f - ofgl_facing);
	const float *v = p->verts + 7 * (p->count - 1);
	float x = v[0] - eye[0], y = v[1] - eye[1], z = v[2] - eye[2];
	float ax = __builtin_fmaf(z, r[2], __builtin_fmaf(y, r[1], x * r[0]));
	float ay = __builtin_fmaf(z, u[2], __builtin_fmaf(y, u[1], x * u[0]));
	float az = __builtin_fmaf(z, w[2], __builtin_fmaf(y, w[1], x * w[0]));
	v = p->verts;
	for (int i = 0; i < p->count; i++, v += 7)
	{
		x = v[0] - eye[0]; y = v[1] - eye[1]; z = v[2] - eye[2];
		const float bx = __builtin_fmaf(z, r[2], __builtin_fmaf(y, r[1], x * r[0]));
		const float by = __builtin_fmaf(z, u[2], __builtin_fmaf(y, u[1], x * u[0]));
		const float bz = __builtin_fmaf(z, w[2], __builtin_fmaf(y, w[1], x * w[0]));
		const float a = az * by - ay * bz, b = ax * bz - az * bx, c = ay * bx - ax * by;
		line[i][0] = a; line[i][1] = b; line[i][2] = c;
		line[i][3] = (fabsf(a) + fabsf(b)) * 0.00007f;	/* 1/40 pixel of 640 */
		ax = bx; ay = by; az = bz;
	}
	return (ofgl_lines_t)line;
}

/* Cuts a piece along the edges of a polygon; `in` grows to hold the part
 * inside. The parts outside go to out[], up to `room`. Returns their number, -1: they do not fit, OFGL_PIECE_BESIDE: all of the
 * piece is outside. */
#define OFGL_PIECE_BESIDE 99
static __attribute__((noinline)) int
ofgl_piece_cut(const ofgl_piece_t *piece, ofgl_lines_t line, int lines,
	ofgl_piece_t *out, int room, ofgl_frame_t *in)
{
	const float x0 = piece->frame.x0, x1 = piece->frame.x1, y0 = piece->frame.y0, y1 = piece->frame.y1;
	ofgl_piece_t part[2];
	const ofgl_piece_t *now = piece;
	uint8_t cross[OFGL_WORLD_VERTS];
	int made = 0, crossing = 0;

	/* The rectangle around the piece settles most of the edges. */
	for (int e = 0; e < lines; e++)
	{
		const float ax = line[e][0] * x0, bx = line[e][0] * x1, ay = line[e][1] * y0, by = line[e][1] * y1;
		const float c = line[e][2], nothing = line[e][3];
		if (fmaxf(ax, bx) + fmaxf(ay, by) + c <= nothing) return OFGL_PIECE_BESIDE;
		cross[crossing] = (uint8_t)e;
		crossing += fminf(ax, bx) + fminf(ay, by) + c < -nothing;
	}
	if (!crossing)
	{
		in->x0 = fminf(in->x0, x0); in->x1 = fmaxf(in->x1, x1);
		in->y0 = fminf(in->y0, y0); in->y1 = fmaxf(in->y1, y1);
		return 0;
	}
	for (int k = 0; k < crossing; k++)
	{
		const int e = cross[k];
		const float a = line[e][0], b = line[e][1], c = line[e][2], nothing = line[e][3];
		const int count = now->count;
		float d[OFGL_PIECE_CORNERS], most = -1.0e30f, least = 1.0e30f;
		for (int i = 0; i < count; i++)
		{
			const float v = __builtin_fmaf(b, now->at[i][1], __builtin_fmaf(a, now->at[i][0], c));
			d[i] = v;
			most = fmaxf(most, v);
			least = fminf(least, v);
		}
		if (most <= nothing) return OFGL_PIECE_BESIDE;
		if (least >= -nothing) continue;
		if (count + 2 > OFGL_PIECE_CORNERS || made >= room) return -1;
		ofgl_piece_t *rest = &part[now == part], *o = &out[made++];
		ofgl_frame_t frame = {1.0e9f, -1.0e9f, 1.0e9f, -1.0e9f};
		int n = 0, m = 0;
		for (int i = 0; i < count; i++)
		{
			const int j = i + 1 < count ? i + 1 : 0;
			const float *p = now->at[i], *q = now->at[j];
			if (d[i] >= 0.0f) { rest->at[n][0] = p[0]; rest->at[n++][1] = p[1]; }
			if (d[i] <= 0.0f)
			{
				frame.x0 = fminf(frame.x0, p[0]); frame.x1 = fmaxf(frame.x1, p[0]);
				frame.y0 = fminf(frame.y0, p[1]); frame.y1 = fmaxf(frame.y1, p[1]);
				o->at[m][0] = p[0]; o->at[m++][1] = p[1];
			}
			if ((d[i] > 0.0f && d[j] < 0.0f) || (d[i] < 0.0f && d[j] > 0.0f))
			{
				const float t = d[i] / (d[i] - d[j]);
				const float x = p[0] + (q[0] - p[0]) * t, y = p[1] + (q[1] - p[1]) * t;
				rest->at[n][0] = x; rest->at[n++][1] = y;
				frame.x0 = fminf(frame.x0, x); frame.x1 = fmaxf(frame.x1, x);
				frame.y0 = fminf(frame.y0, y); frame.y1 = fmaxf(frame.y1, y);
				o->at[m][0] = x; o->at[m++][1] = y;
			}
		}
		rest->count = n;
		o->count = m;
		o->frame = frame;
		o->place = ofgl_tested_place(&frame, 1);
		now = rest;
	}
	for (int i = 0; i < now->count; i++)
	{
		in->x0 = fminf(in->x0, now->at[i][0]); in->x1 = fmaxf(in->x1, now->at[i][0]);
		in->y0 = fminf(in->y0, now->at[i][1]); in->y1 = fmaxf(in->y1, now->at[i][1]);
	}
	return made;
}

/* Takes polygon f away from the pieces with the numbers list[0 to left - 1];
 * `in` grows to hold what it covered. The numbers of the pieces after that go
 * to next[]; returns how many, -1: there would be too many. */
static __attribute__((noinline)) int
ofgl_tested_hide(ofgl_facing_t *f, const uint8_t *list, int left, uint8_t *next, int *pool, ofgl_frame_t *in)
{
	ofgl_lines_t line = NULL;
	int count = 0, used = *pool;

	for (int m = 0; m < left; m++)
	{
		const int i = list[m];
		int more = OFGL_PIECE_BESIDE;
		if (!OFGL_APART(f->place, ofgl_piece[i].place))
		{
			if (!line) line = ofgl_tested_lines(f);
			more = ofgl_piece_cut(&ofgl_piece[i], line, f->corners, &ofgl_piece[used], OFGL_PIECE_POOL - used, in);
			if (more < 0) return -1;
		}
		if (count + (more == OFGL_PIECE_BESIDE ? 1 : more) > OFGL_PIECES) return -1;
		if (more == OFGL_PIECE_BESIDE) next[count++] = (uint8_t)i;
		else while (more--) next[count++] = (uint8_t)used++;
	}
	*pool = used;
	return count;
}

static inline void
ofgl_tested_common(ofgl_frame_t *a, const ofgl_frame_t *b)
{
	a->x0 = fmaxf(a->x0, b->x0); a->x1 = fminf(a->x1, b->x1);
	a->y0 = fmaxf(a->y0, b->y0); a->y1 = fminf(a->y1, b->y1);
}

/* `in` grows to hold all pieces as far as they are within the rectangle `part` */
static inline void
ofgl_tested_cover(const uint8_t *list, int left, const ofgl_frame_t *part, ofgl_frame_t *in)
{
	for (int m = 0; m < left; m++)
	{
		ofgl_frame_t both = ofgl_piece[list[m]].frame;
		ofgl_tested_common(&both, part);
		if (!(both.x0 < both.x1 && both.y0 < both.y1)) continue;
		in->x0 = fminf(in->x0, both.x0); in->x1 = fmaxf(in->x1, both.x1);
		in->y0 = fminf(in->y0, both.y0); in->y1 = fmaxf(in->y1, both.y1);
	}
}

/* The rectangle of a polygon's place */
static inline void
ofgl_tested_cells(uint32_t p, ofgl_frame_t *frame)
{
	const float x = ofgl_tested.view.x1 * (1.0f / 64.0f), y = ofgl_tested.view.y1 * (1.0f / 64.0f);
	frame->x0 = (float)(63 - (int)(p >> 16 & 127u)) * x; frame->x1 = (float)((int)(p & 127u) - 63) * x;
	frame->y0 = (float)(63 - (int)(p >> 24 & 127u)) * y; frame->y1 = (float)((int)(p >> 8 & 127u) - 63) * y;
}

/* The pixels of a part of the view */
static inline void
ofgl_tested_rect(const ofgl_frame_t *in, ofgl_rect_t *rect)
{
	const float w = 0.5f * ofgl_vp_w, h = 0.5f * ofgl_vp_h;
	/* The GPU's corners can be half a pixel away from ours. */
	rect->x0 = (short)(ofgl_vp_x + (int)fmaxf(0.0f, w + ofgl_tested.to_x * in->x0 - 1.0f));
	rect->x1 = (short)(ofgl_vp_x + (int)fminf(2.0f * w, w + ofgl_tested.to_x * in->x1 + 2.0f));
	rect->y0 = (short)(ofgl_vp_y + (int)fmaxf(0.0f, h - ofgl_tested.to_y * in->y1 - 1.0f));
	rect->y1 = (short)(ofgl_vp_y + (int)fminf(2.0f * h, h - ofgl_tested.to_y * in->y0 + 2.0f));
}

/* Notes that polygon `number` needs its depth in a part of the screen */
static void
ofgl_tested_note(int number, const ofgl_frame_t *in)
{
	if (ofgl_tested.needs == OFGL_TESTED_NEEDS)
	{
		ofgl_tested.all = 1;
		return;
	}
	ofgl_need_t *need = &ofgl_need[ofgl_tested.needs++];
	need->poly = (uint16_t)number;
	ofgl_tested_rect(in, &need->rect);
}

/* Something will read the depth in a part of the screen: it must be cleared. */
static void
ofgl_tested_clear(const ofgl_rect_t *r)
{
	for (int i = r->y0 / OFGL_BAND_ROWS; i * OFGL_BAND_ROWS < r->y1; i++)
	{
		ofgl_span_t *s = &ofgl_depth_span[i];
		if (r->x0 < s->x0) s->x0 = r->x0;
		if (r->x1 > s->x1) s->x1 = r->x1;
	}
}

static void
ofgl_tested_read(const ofgl_frame_t *in)
{
	ofgl_rect_t r;

	ofgl_tested_rect(in, &r);
	ofgl_tested_clear(&r);
}

static inline int
ofgl_rect_area(const ofgl_rect_t *r)
{
	return (r->x1 - r->x0) * (r->y1 - r->y0);
}

/* The notes from number `first` on hold: hands them to their polygons */
static void
ofgl_tested_keep(int first)
{
	int kept = first;
	const float cell = ofgl_vp_w * ofgl_vp_h * (OFGL_PATCH_DEPTH / 16384.0f);
	for (int i = first; i < ofgl_tested.needs; i++)
	{
		ofgl_need_t *need = &ofgl_need[kept];
		*need = ofgl_need[i];
		ofgl_facing_t *f = &ofgl_facing[need->poly];
		if (f->need == OFGL_NEED_WHOLE) continue;
		const uint32_t p = f->place;
		const int wide = (int)(p & 127u) + (int)(p >> 16 & 127u) - 126, high = (int)(p >> 8 & 127u) + (int)(p >> 24 & 127u) - 126;
		need->pixels = ofgl_rect_area(&need->rect) + OFGL_PATCH_PIXELS + (f->need ? ofgl_need[f->need - 1].pixels : 0);
		if (need->pixels > (float)(wide * high) * cell)
		{
			f->need = OFGL_NEED_WHOLE;
			continue;
		}
		need->next = f->need;
		f->need = (uint16_t)++kept;
	}
	ofgl_tested.needs = kept;
}

int
OFGL_TestedBox(const float center[3], const float half[][3], int halves, float margin, int always)
{
	static const ofgl_frame_t none = {1.0e9f, -1.0e9f, 1.0e9f, -1.0e9f};
	uint8_t list[2][OFGL_PIECES] = {{0}};
	ofgl_frame_t frame;
	float at[3], reach[3], extent[3], low[6], high[6];
	int left = 1, now = 0, pool = 1;
	const int first = ofgl_tested.needs;

	if (ofgl_tested.all) return 0;
	const float x = center[0] - ofgl_tested.eye[0], y = center[1] - ofgl_tested.eye[1],
		z = center[2] - ofgl_tested.eye[2];
	for (int k = 0; k < 3; k++)
	{
		const float *n = ofgl_tested.axis[k];
		at[k] = x * n[0] + y * n[1] + z * n[2];
		reach[k] = extent[k] = margin;
		for (int i = 0; i < halves; i++)
		{
			reach[k] += fabsf(half[i][0] * n[0] + half[i][1] * n[1] + half[i][2] * n[2]);
			extent[k] += fabsf(half[i][k]);
		}
		high[2 * k] = extent[k] + center[k]; low[2 * k] = center[k] - extent[k];
		high[2 * k + 1] = extent[k] - center[k]; low[2 * k + 1] = -center[k] - extent[k];
	}
	const float far = ofgl_tested_frame(at, reach, &frame, NULL);
	if (far == 0.0f) return 1;
	/* Three pixels of 640 around it */
	frame.x0 -= 0.01f; frame.x1 += 0.01f; frame.y0 -= 0.01f; frame.y1 += 0.01f;
	ofgl_tested_common(&frame, &ofgl_tested.view);
	if (!(frame.x0 < frame.x1 && frame.y0 < frame.y1)) return 1;

	const uint32_t place = ofgl_tested_place(&frame, 1);
	ofgl_piece[0].place = place;
	ofgl_piece[0].frame = frame;
	ofgl_piece[0].count = 4;
	ofgl_piece[0].at[0][0] = ofgl_piece[0].at[3][0] = frame.x0;
	ofgl_piece[0].at[1][0] = ofgl_piece[0].at[2][0] = frame.x1;
	ofgl_piece[0].at[0][1] = ofgl_piece[0].at[1][1] = frame.y0;
	ofgl_piece[0].at[2][1] = ofgl_piece[0].at[3][1] = frame.y1;

	ofgl_facing_t *f = ofgl_facing;
	for (const ofgl_facing_t *end = f + ofgl_tested.count; f != end; f++)
	{
		if (OFGL_APART(f->place, place)) continue;
		float near_side, far_side;
		if (f->side < 6) { near_side = high[f->side]; far_side = low[f->side]; }
		else
		{
			const float *q = ofgl_facing_normal[f - ofgl_facing];
			const float middle = q[0] * center[0] + q[1] * center[1] + q[2] * center[2];
			const float size = fabsf(q[0]) * extent[0] + fabsf(q[1]) * extent[1] + fabsf(q[2]) * extent[2];
			near_side = middle + size; far_side = middle - size;
		}
		if (far_side >= f->d) continue;		/* all of the box is in front of it */

		ofgl_frame_t in = none, part;
		if (near_side < f->d && !f->close && f->corners)
		{
			const int more = ofgl_tested_hide(f, list[now], left, list[now ^ 1], &pool, &in);
			if (more >= 0)
			{
				if (in.x0 > in.x1) continue;
				now ^= 1;
				left = more;
				if (f->need != OFGL_NEED_WHOLE && always >= 0) ofgl_tested_note(f - ofgl_facing, &in);
				if (!left) break;
				continue;
			}
			in = none;	/* Too many pieces: they stay as they are. */
		}
		if (f->need == OFGL_NEED_WHOLE || always < 0) continue;
		ofgl_tested_cells(f->place, &part);
		ofgl_tested_common(&part, &frame);
		if (near_side >= f->d && f->side < 6)
		{
			/* Only the part of the box behind the plane */
			ofgl_frame_t behind;
			float c[3] = {center[0], center[1], center[2]}, e[3] = {extent[0], extent[1], extent[2]};
			const int k = f->side >> 1;
			c[k] = (far_side + f->d) * (f->side & 1 ? -0.5f : 0.5f);
			e[k] = (f->d - far_side) * 0.5f;
			if (ofgl_tested_bounds(c, e, &behind, NULL) == 0.0f) continue;
			behind.x0 -= 0.01f; behind.x1 += 0.01f; behind.y0 -= 0.01f; behind.y1 += 0.01f;
			ofgl_tested_common(&part, &behind);
		}
		if (!(part.x0 < part.x1 && part.y0 < part.y1)) continue;
		ofgl_tested_cover(list[now], left, &part, &in);
		if (in.x0 > in.x1) continue;
		ofgl_tested_note(f - ofgl_facing, &in);
	}
	if (always < 0) return !left;
	if (!left && !always)
	{
		ofgl_tested.needs = first;
		return 1;
	}
	ofgl_tested.beyond |= far > ofgl_tested.sky;
	ofgl_tested_keep(first);
	ofgl_tested_read(&frame);
	return 0;
}

/* Particles cover a few pixels each and are far apart: a box around many of
 * them would want the depth of half the world. So the screen is divided into
 * cells, and what counts are those with particles.
 *
 * The coarse way: a polygon that meets such cells and is not behind all of
 * their particles draws its depth in the rectangle around these cells.
 *
 * The exact way costs the CPU much more, but draws hardly any depth, and no
 * particle that the world hides. A cell lists the polygons that can be in front
 * of one of its particles, from near to far, up to the first that covers all of
 * the cell: no particle there can touch what is behind that one. It heads the
 * list, because most particles that are hidden are behind it.
 *
 * A particle has the same distance everywhere, so two limits for 1 / z settle
 * many of them. Above `free` it is in front of all these polygons. Below
 * `hide` it is behind the one that covers the cell. The others are compared
 * with the plane and the edges of each polygon in the list.
 *
 * What is behind the world is not drawn. For what is in front of it the depth
 * is only cleared. Around the others of a cell, the polygons that can be in
 * front of one draw theirs. */
#define OFGL_CELL_BITS 2	/* a cell has 4 x 4 places, see ofgl_tested_place */
#define OFGL_CELL_PLACES (1 << OFGL_CELL_BITS)
#define OFGL_CELLS (128 >> OFGL_CELL_BITS)
#define OFGL_CELL_EDGE 2	/* so many places around a cell count as part of it */
#define OFGL_CELL_ITEMS 4096
#define OFGL_SPOTS 4096

/* Places in this file part are those of ofgl_tested_place plus OFGL_CELL_EDGE. */
#define OFGL_PLACE_MIDDLE (float)(64 + OFGL_CELL_EDGE)

/* A polygon in a cell: with a larger 1 / z than `front` a particle is in front
 * of it. poly: its number, + OFGL_ITEM_NEED if it needs depth here,
 * + OFGL_ITEM_COVERS if it covers all of the cell */
typedef struct { float front; uint16_t poly, next; } ofgl_item_t;
#define OFGL_ITEM_NEED 0x8000u
#define OFGL_ITEM_COVERS 0x4000u
/* far: 1 / z of the farthest particle; first, last: items, 0: none */
typedef struct { float far, free, hide; uint16_t first, last; } ofgl_cell_t;
/* The plane of a polygon: 1 / z = x * px + y * py + c at the place px, py. In a
 * square around it, half as large as h at the distance 1, it is no more than
 * size * h + slack away from that. */
typedef struct { float x, y, c, size, slack; } ofgl_facet_t;
/* A particle in the view, for the exact way: the place of its middle, 1 / z, its
 * cell. cx = 255: it is near and may meet several cells. */
typedef struct { float x, y, inv; uint8_t cx, cy; } ofgl_spot_t;
/* The particles of a cell that a polygon can be in front of: 1 / z of the
 * nearest, the places of their middles, the cell's first item */
typedef struct { float near, x0, x1, y0, y1; uint16_t first; } ofgl_doubt_t;
/* A particle to draw: its distance, its number in the list */
typedef struct { float z; int number; } ofgl_shown_t;

static ofgl_item_t ofgl_item[OFGL_CELL_ITEMS];
static ofgl_cell_t ofgl_cell[OFGL_CELLS][OFGL_CELLS];
static ofgl_facet_t ofgl_facet[OFGL_TESTED_POLYS];
/* The edges of ofgl_tested_line for places. In such a square they differ by
 * the fourth value times h. */
static float ofgl_place_line[OFGL_TESTED_LINES][4];
static ofgl_shown_t ofgl_shown[OFGL_SPOTS + 1];
static ofgl_spot_t ofgl_spot[OFGL_SPOTS];
static ofgl_doubt_t ofgl_doubt[OFGL_CELLS * OFGL_CELLS];

/* The number of the lowest bit */
static inline int
ofgl_bit_number(unsigned bits)
{
	static const uint8_t number[32] = {0, 1, 28, 2, 29, 14, 24, 3, 30, 22, 20, 15, 25, 17, 4, 8,
		31, 27, 13, 23, 21, 19, 16, 7, 26, 12, 18, 6, 11, 5, 10, 9};
	return number[(bits & -bits) * 0x077cb531u >> 27];
}

/* The bits a to b */
static inline unsigned
ofgl_bits(int a, int b)
{
	return (2u << b) - (1u << a);
}

static inline int
ofgl_place_cell(int place)
{
	return (place < 0 ? 0 : place > 127 ? 127 : place) >> OFGL_CELL_BITS;
}

/* The same for places as they are below */
#define OFGL_CELL4(n) (n) - 1, (n) - 1, n, n
#define OFGL_CELL16(n) OFGL_CELL4(n), OFGL_CELL4((n) + 1), OFGL_CELL4((n) + 2), OFGL_CELL4((n) + 3)
static const uint8_t ofgl_cell_of[128 + 2 * OFGL_CELL_EDGE] = {
	0, 0, 0, 0, OFGL_CELL4(1), OFGL_CELL4(2), OFGL_CELL4(3), OFGL_CELL16(4), OFGL_CELL16(8), OFGL_CELL16(12),
	OFGL_CELL16(16), OFGL_CELL16(20), OFGL_CELL16(24), OFGL_CELL16(28), 31, 31, 31, 31};

/* Where a square around a place is, half as large as h: 0: beside the polygon,
 * 1: partly inside, 2: inside. across[]: b * y + c of the edges. Four edges at
 * a time fill each other's pauses. */
static inline int
ofgl_place_side(ofgl_lines_t line, const float *across, int corners, float x, float h)
{
	int inside = 1;
	for (int e = 0; e < corners; e += 4, line += 4, across += 4)
	{
		const float v0 = __builtin_fmaf(line[0][0], x, across[0]), v1 = __builtin_fmaf(line[1][0], x, across[1]);
		const float v2 = __builtin_fmaf(line[2][0], x, across[2]), v3 = __builtin_fmaf(line[3][0], x, across[3]);
		const float t0 = line[0][3] * h, t1 = line[1][3] * h, t2 = line[2][3] * h, t3 = line[3][3] * h;
		if ((v0 < -t0) | (v1 < -t1) | (v2 < -t2) | (v3 < -t3)) return 0;
		inside &= (v0 > t0) & (v1 > t1) & (v2 > t2) & (v3 > t3);
	}
	return 1 + inside;
}

/* The same for one place */
static inline int
ofgl_place_inside(ofgl_lines_t line, int corners, float x, float y, float h)
{
	int inside = 1;
	do
	{
		const float a0 = line[0][0], a1 = line[1][0], a2 = line[2][0], a3 = line[3][0];
		float v0 = __builtin_fmaf(line[0][1], y, line[0][2]), v1 = __builtin_fmaf(line[1][1], y, line[1][2]);
		float v2 = __builtin_fmaf(line[2][1], y, line[2][2]), v3 = __builtin_fmaf(line[3][1], y, line[3][2]);
		const float t0 = line[0][3] * h, t1 = line[1][3] * h, t2 = line[2][3] * h, t3 = line[3][3] * h;
		v0 = __builtin_fmaf(a0, x, v0); v1 = __builtin_fmaf(a1, x, v1);
		v2 = __builtin_fmaf(a2, x, v2); v3 = __builtin_fmaf(a3, x, v3);
		if ((v0 < -t0) | (v1 < -t1) | (v2 < -t2) | (v3 < -t3)) return 0;
		inside &= (v0 > t0) & (v1 > t1) & (v2 > t2) & (v3 > t3);
		line += 4; corners -= 4;
	} while (corners > 0);
	return 1 + inside;
}

static inline void
ofgl_place_across(ofgl_lines_t line, int corners, float y, float *across)
{
	for (int e = 0; e < corners; e += 4, line += 4, across += 4)
	{
		across[0] = __builtin_fmaf(line[0][1], y, line[0][2]);
		across[1] = __builtin_fmaf(line[1][1], y, line[1][2]);
		across[2] = __builtin_fmaf(line[2][1], y, line[2][2]);
		across[3] = __builtin_fmaf(line[3][1], y, line[3][2]);
	}
}

/* The edges of a polygon for places, NULL: there is no room for them. Up to
 * three that everything is inside of make their number a multiple of four. */
static __attribute__((noinline)) ofgl_lines_t
ofgl_place_lines(ofgl_facing_t *f)
{
	const float ux = ofgl_tested.view.x1 * (1.0f / 64.0f), uy = ofgl_tested.view.y1 * (1.0f / 64.0f);
	ofgl_lines_t from = ofgl_tested_lines(f);

	if (!f->lines) return NULL;
	float (*const line)[4] = &ofgl_place_line[f->lines - 1];
	int e = 0;
	for (; e < f->corners; e++)
	{
		const float a = from[e][0] * ux, b = from[e][1] * uy;
		line[e][0] = a; line[e][1] = b;
		line[e][2] = from[e][2] - OFGL_PLACE_MIDDLE * (a + b);
		line[e][3] = fabsf(from[e][0]) + fabsf(from[e][1]);
	}
	for (; e & 3; e++)
	{
		line[e][0] = line[e][1] = line[e][3] = 0.0f;
		line[e][2] = 1.0f;
	}
	return (ofgl_lines_t)line;
}

static __attribute__((noinline)) void
ofgl_place_facet(int n, ofgl_facet_t *at)
{
	const float *r = ofgl_tested.axis[0], *u = ofgl_tested.axis[1], *w = ofgl_tested.axis[2];
	const float ux = ofgl_tested.view.x1 * (1.0f / 64.0f), uy = ofgl_tested.view.y1 * (1.0f / 64.0f);
	const float ahead = ofgl_facing_ahead[n];
	const int side = ofgl_facing[n].side;
	float a, b, c;

	/* On the ray through x, y at the distance 1 the plane is at
	 * 1 / z = (a * x + b * y + c) / ahead. */
	if (side < 6)
	{
		const int k = side >> 1;
		const float sign = side & 1 ? 1.0f : -1.0f;
		a = r[k] * sign; b = u[k] * sign; c = w[k] * sign;
	}
	else
	{
		const float *q = ofgl_facing_normal[n];
		a = -(q[0] * r[0] + q[1] * r[1] + q[2] * r[2]);
		b = -(q[0] * u[0] + q[1] * u[1] + q[2] * u[2]);
		c = -(q[0] * w[0] + q[1] * w[1] + q[2] * w[2]);
	}
	if (!(ahead > 0.1f))	/* seen from its edge: nothing is known */
	{
		*at = (ofgl_facet_t){0.0f, 0.0f, 0.0f, 0.0f, 1.0e9f};
		return;
	}
	const float scale = 1.0f / ahead, x = a * ux * scale, y = b * uy * scale;
	at->x = x; at->y = y;
	at->c = c * scale - OFGL_PLACE_MIDDLE * (x + y);
	at->size = (fabsf(a) + fabsf(b)) * scale;
	at->slack = 0.006f * scale + OFGL_INV_STEPS;
}

/* The rows and columns of cells that something at the place p meets */
static inline unsigned
ofgl_place_rows(uint32_t p)
{
	return ofgl_bits(ofgl_place_cell(127 - OFGL_CELL_EDGE - (int)(p >> 24 & 127u)),
		ofgl_place_cell((int)(p >> 8 & 127u) + OFGL_CELL_EDGE));
}

static inline unsigned
ofgl_place_columns(uint32_t p)
{
	return ofgl_bits(ofgl_place_cell(127 - OFGL_CELL_EDGE - (int)(p >> 16 & 127u)),
		ofgl_place_cell((int)(p & 127u) + OFGL_CELL_EDGE));
}

/* 1 / z of the farthest particle in each row of cells, and of all */
static inline float
ofgl_cells_far(const unsigned open[OFGL_CELLS], float far[OFGL_CELLS], unsigned *rows)
{
	float farthest = 1.0e9f;
	*rows = 0;
	for (int y = 0; y < OFGL_CELLS; y++)
	{
		if (!open[y]) continue;
		float most = 1.0e9f;
		for (unsigned cells = open[y]; cells; cells &= cells - 1)
			most = fminf(most, ofgl_cell[y][ofgl_bit_number(cells)].far);
		far[y] = most;
		farthest = fminf(farthest, most);
		*rows |= 1u << y;
	}
	return farthest;
}

/* The pixels from the first to the last of the cells, with what counts as part
 * of them */
static inline void
ofgl_cells_rect(unsigned cells, int y0, int y1, ofgl_rect_t *rect)
{
	const float ux = ofgl_tested.view.x1 * (1.0f / 64.0f), uy = ofgl_tested.view.y1 * (1.0f / 64.0f);
	const int x0 = ofgl_bit_number(cells);
	int x1 = x0;
	for (cells >>= x0; cells >>= 1; ) x1++;
	const ofgl_frame_t in = {
		(float)((x0 << OFGL_CELL_BITS) - OFGL_CELL_EDGE - 64) * ux, (float)(((x1 + 1) << OFGL_CELL_BITS) + OFGL_CELL_EDGE - 64) * ux,
		(float)((y0 << OFGL_CELL_BITS) - OFGL_CELL_EDGE - 64) * uy, (float)(((y1 + 1) << OFGL_CELL_BITS) + OFGL_CELL_EDGE - 64) * uy};
	ofgl_tested_rect(&in, rect);
}

/* The depth will be read in the cells marked in seen[]. */
static void
ofgl_cells_clear(const unsigned seen[OFGL_CELLS])
{
	for (int y = 0; y < OFGL_CELLS; y++)
	{
		ofgl_rect_t rect;
		if (!seen[y]) continue;
		ofgl_cells_rect(seen[y], y, y, &rect);
		ofgl_tested_clear(&rect);
	}
}

/* The coarse way for the cells marked in open[]. Returns 1 / z of the farthest
 * particle. */
static __attribute__((noinline)) float
ofgl_cells_note(const unsigned open[OFGL_CELLS])
{
	const int first = ofgl_tested.needs;
	float far[OFGL_CELLS];
	unsigned rows;
	const float farthest = ofgl_cells_far(open, far, &rows);

	ofgl_cells_clear(open);
	for (int n = 0; n < ofgl_tested.count; n++)
	{
		const float nearest = ofgl_facing_near[n];
		if (nearest < farthest || ofgl_facing[n].need == OFGL_NEED_WHOLE) continue;
		const uint32_t p = ofgl_facing[n].place;
		const unsigned columns = ofgl_place_columns(p);
		unsigned cells = 0;
		int y0 = -1, y1 = 0;
		for (unsigned in = rows & ofgl_place_rows(p); in; in &= in - 1)
		{
			const int y = ofgl_bit_number(in);
			const unsigned meets = open[y] & columns;
			if (!meets || nearest < far[y]) continue;
			cells |= meets;
			y1 = y;
			if (y0 < 0) y0 = y;
		}
		if (!cells) continue;
		if (ofgl_tested.needs == OFGL_TESTED_NEEDS)
		{
			ofgl_tested.all = 1;
			break;
		}
		ofgl_need_t *need = &ofgl_need[ofgl_tested.needs++];
		need->poly = (uint16_t)n;
		ofgl_cells_rect(cells, y0, y1, &need->rect);
	}
	ofgl_tested_keep(first);
	return farthest;
}

/* Lists the polygons of the cells marked in open[]. Returns 0 if they are too
 * many. */
static __attribute__((noinline)) int
ofgl_cells_fill(unsigned open[OFGL_CELLS])
{
	/* half a cell with what counts as part of it */
	const float h = fmaxf(ofgl_tested.view.x1, ofgl_tested.view.y1) * ((0.5f * OFGL_CELL_PLACES + OFGL_CELL_EDGE) / 64.0f);
	float far[OFGL_CELLS];
	unsigned rows;
	const float farthest = ofgl_cells_far(open, far, &rows);
	int items = 1;

	for (int n = 0; n < ofgl_tested.count; n++)
	{
		const float nearest = ofgl_facing_near[n];
		if (nearest < farthest) continue;
		ofgl_facing_t *f = &ofgl_facing[n];
		const unsigned columns = ofgl_place_columns(f->place);
		unsigned in = rows & ofgl_place_rows(f->place);
		float front_x = 0, front_y = 0, front_c = 0, gap = 0;	/* the nearest it can be in a cell */
		ofgl_lines_t line = NULL;
		int corners = f->corners, ready = 0;

		for (; in; in &= in - 1)
		{
			const int y = ofgl_bit_number(in);
			unsigned cells = open[y] & columns;
			float across[(OFGL_WORLD_VERTS + 3) & ~3];
			int begun = 0;

			if (!cells || nearest < far[y]) continue;
			if (!ready)
			{
				ofgl_facet_t *at = &ofgl_facet[n];
				ofgl_place_facet(n, at);
				front_x = at->x * (1.0f + OFGL_INV_PART);
				front_y = at->y * (1.0f + OFGL_INV_PART);
				front_c = (at->c + at->size * h) * (1.0f + OFGL_INV_PART) + at->slack;
				gap = 2.02f * (at->size * h + at->slack);
				ready = 1;
			}
			const float middle_y = (float)((y << OFGL_CELL_BITS) + OFGL_CELL_PLACES / 2 + OFGL_CELL_EDGE);
			const float row = __builtin_fmaf(front_y, middle_y, front_c);
			do
			{
				const int x = ofgl_bit_number(cells);
				const float middle_x = (float)((x << OFGL_CELL_BITS) + OFGL_CELL_PLACES / 2 + OFGL_CELL_EDGE);
				const float front = __builtin_fmaf(front_x, middle_x, row);
				ofgl_cell_t *cell = &ofgl_cell[y][x];
				int side = 1;

				cells &= cells - 1;
				if (front < cell->far) continue;	/* behind all of its particles */
				if (corners)
				{
					if (!begun)
					{
						if (!line && !(line = ofgl_place_lines(f))) corners = 0;
						ofgl_place_across(line, corners, middle_y, across);
						begun = 1;
					}
					if (corners) side = ofgl_place_side(line, across, corners, middle_x, h);
					if (!side) continue;
				}
				if (items == OFGL_CELL_ITEMS) return 0;
				cell->free = fmaxf(cell->free, front);
				if (side == 2 && !f->close)
				{
					ofgl_item[items] = (ofgl_item_t){front, (uint16_t)(n | OFGL_ITEM_COVERS), cell->first};
					cell->first = (uint16_t)items++;
					cell->hide = front * (1.0f - 2.0f * OFGL_INV_PART) - gap;
					open[y] &= ~(1u << x);
					continue;
				}
				ofgl_item[items] = (ofgl_item_t){front, (uint16_t)n, 0};
				if (cell->first) ofgl_item[cell->last].next = (uint16_t)items;
				else cell->first = (uint16_t)items;
				cell->last = (uint16_t)items++;
			} while (cells);
			if (!open[y]) rows &= ~(1u << y);
		}
	}
	return 1;
}

static inline void
ofgl_cell_mark(unsigned open[OFGL_CELLS], int x, int y, float inv)
{
	ofgl_cell_t *cell = &ofgl_cell[y][x];
	const unsigned row = open[y], bit = 1u << x;
	if (row & bit)
	{
		cell->far = fminf(cell->far, inv);
		return;
	}
	open[y] = row | bit;
	cell->far = inv;
	cell->free = cell->hide = 0.0f;
	cell->first = 0;
}

/* The cells that a near particle meets */
static void
ofgl_spot_cells(const ofgl_spot_t *s, float to_x, float to_y, int cells[4])
{
	const float half = 0.75f * s->inv + 0.006f;
	const float rx = half * to_x + 1.0f, ry = half * to_y + 1.0f;	/* a place more */
	cells[0] = ofgl_place_cell((int)floorf(s->x - rx) - OFGL_CELL_EDGE);
	cells[1] = ofgl_place_cell((int)floorf(s->x + rx) - OFGL_CELL_EDGE);
	cells[2] = ofgl_place_cell((int)floorf(s->y - ry) - OFGL_CELL_EDGE);
	cells[3] = ofgl_place_cell((int)floorf(s->y + ry) - OFGL_CELL_EDGE);
}

/* Compares a particle, half as large as h at the distance 1, with the polygons
 * of a cell. within: it is nowhere outside of the cell. Returns -1: it is
 * hidden, 0: polygons with a note can be in front of a part of it, 1: none can. */
static int
ofgl_spot_look(const ofgl_spot_t *s, int first, float h, int within)
{
	const float x = s->x, y = s->y, inv = s->inv;
	ofgl_item_t *cover = NULL;
	int ahead = 1;

	for (int i = first; i; i = ofgl_item[i].next)
	{
		ofgl_item_t *item = &ofgl_item[i];
		const unsigned covers = item->poly & OFGL_ITEM_COVERS;
		if (inv > item->front) continue;
		const int n = item->poly & (OFGL_ITEM_COVERS - 1);
		const ofgl_facet_t *at = &ofgl_facet[n];
		const float base = __builtin_fmaf(at->x, x, __builtin_fmaf(at->y, y, at->c));
		const float reach = __builtin_fmaf(at->size, h, __builtin_fmaf(inv, OFGL_INV_PART, at->slack));
		if (inv > base + reach) continue;	/* in front of its plane */
		int side = 2;
		if (!covers || !within)
		{
			const ofgl_facing_t *f = &ofgl_facing[n];
			side = !f->lines ? 1 :
				ofgl_place_inside((ofgl_lines_t)&ofgl_place_line[f->lines - 1], f->corners, x, y, h);
			if (!side) continue;
			if (f->close) side = 1;
		}
		if (side == 2 && inv < base - reach) return -1;
		if (covers)
		{
			cover = item;	/* behind the others */
			continue;
		}
		item->poly |= OFGL_ITEM_NEED;
		if (side == 2) return 0;	/* it hides those behind it */
		ahead = 0;
	}
	if (!cover) return ahead;
	cover->poly |= OFGL_ITEM_NEED;
	return 0;
}

/* Adds a particle to those of a cell that a polygon can be in front of */
static inline int
ofgl_cell_doubt(unsigned known[OFGL_CELLS], int doubts, int x, int y, const ofgl_spot_t *s)
{
	ofgl_cell_t *cell = &ofgl_cell[y][x];
	const unsigned row = known[y], bit = 1u << x;
	if (row & bit)
	{
		ofgl_doubt_t *d = &ofgl_doubt[cell->last];
		d->near = fmaxf(d->near, s->inv);
		d->x0 = fminf(d->x0, s->x); d->x1 = fmaxf(d->x1, s->x);
		d->y0 = fminf(d->y0, s->y); d->y1 = fmaxf(d->y1, s->y);
		return doubts;
	}
	known[y] = row | bit;
	cell->last = (uint16_t)doubts;
	ofgl_doubt[doubts] = (ofgl_doubt_t){s->inv, s->x, s->x, s->y, s->y, cell->first};
	return doubts + 1;
}

/* Around them, the polygons with a note need their depth, and the GPU clears it
 * before. */
static __attribute__((noinline)) void
ofgl_doubts_end(int doubts)
{
	const float ux = ofgl_tested.view.x1 * (1.0f / 64.0f), uy = ofgl_tested.view.y1 * (1.0f / 64.0f);
	const int first = ofgl_tested.needs;

	for (const ofgl_doubt_t *d = ofgl_doubt, *end = d + doubts; d != end; d++)
	{
		const float half = 0.75f * d->near + 0.003f;
		const ofgl_frame_t in = {
			(d->x0 - OFGL_PLACE_MIDDLE) * ux - half, (d->x1 - OFGL_PLACE_MIDDLE) * ux + half,
			(d->y0 - OFGL_PLACE_MIDDLE) * uy - half, (d->y1 - OFGL_PLACE_MIDDLE) * uy + half};
		ofgl_rect_t rect;

		ofgl_tested_rect(&in, &rect);
		if (rect.x0 >= rect.x1 || rect.y0 >= rect.y1) continue;
		ofgl_tested_clear(&rect);
		for (int i = d->first; i; i = ofgl_item[i].next)
		{
			const unsigned poly = ofgl_item[i].poly, n = poly & (OFGL_ITEM_COVERS - 1);
			if (!(poly & OFGL_ITEM_NEED) || ofgl_facing[n].need == OFGL_NEED_WHOLE) continue;
			if (ofgl_tested.needs == OFGL_TESTED_NEEDS)
			{
				ofgl_tested.all = 1;
				return;
			}
			ofgl_need_t *need = &ofgl_need[ofgl_tested.needs++];
			need->poly = (uint16_t)n;
			need->rect = rect;
		}
	}
	ofgl_tested_keep(first);
}

int
OFGL_TestedParticles(const float *origins, size_t stride, int count, int exact)
{
	unsigned open[OFGL_CELLS] = {0}, known[OFGL_CELLS] = {0}, seen[OFGL_CELLS] = {0};
	const float *mv = OFGL_MV;
	/* The corners of a particle are its origin, one above it and one to the
	 * right, both 1.5 * (1 + 0.004 * z) away, 1.5 if nearer than 20. This makes
	 * the place of its middle: */
	const float to_x = 64.0f / ofgl_tested.view.x1, to_y = 64.0f / ofgl_tested.view.y1, plus = OFGL_PLACE_MIDDLE;
	const float x0 = mv[0] * to_x, x1 = mv[4] * to_x, x2 = mv[8] * to_x, x3 = (mv[12] + 0.75f) * to_x, x4 = plus + 0.003f * to_x;
	const float y0 = mv[1] * to_y, y1 = mv[5] * to_y, y2 = mv[9] * to_y, y3 = (mv[13] + 0.75f) * to_y, y4 = plus + 0.003f * to_y;
	const float z0 = -mv[2], z1 = -mv[6], z2 = -mv[10], z3 = -mv[14];
	/* Farther away it is no larger than OFGL_CELL_EDGE to each side, with one and
	 * a half pixels more: the GPU's corners can be half a pixel away from ours. */
	const float pixels = 1.5f / fminf(ofgl_tested.to_x, ofgl_tested.to_y);
	const float room = OFGL_CELL_EDGE / fmaxf(to_x, to_y) - pixels - 0.003f;
	const float large = room > 0.0f ? fmaxf(0.75f / room, 20.0f) : 1.0e9f;
	/* What is farther away may be behind the sky. */
	const float sky = ofgl_tested.sky > 9.0f ? (1.0f + OFGL_INV_PART) / (ofgl_tested.sky - 8.0f) + OFGL_INV_STEPS : 1.0f;
	const byte *p = (const byte *)origins;
	ofgl_shown_t *s = ofgl_shown;
	ofgl_spot_t *spot = ofgl_spot;
	int n = 0, doubts = 0;

	if (count > OFGL_SPOTS) ofgl_tested.all = 1;
	if (ofgl_tested.all) return -1;
	/* What is in front of the near plane. The distance word for word as in
	 * ofgl_particles_worker. */
	for (; n + 4 <= count; n += 4, p += 4 * stride)
	{
		const float *a = (const float *)p, *b = (const float *)(p + stride),
			*c = (const float *)(p + 2 * stride), *d = (const float *)(p + 3 * stride);
		float za = z0 * a[0], zb = z0 * b[0], zc = z0 * c[0], zd = z0 * d[0];
		za = za + z1 * a[1]; zb = zb + z1 * b[1]; zc = zc + z1 * c[1]; zd = zd + z1 * d[1];
		za = za + z2 * a[2]; zb = zb + z2 * b[2]; zc = zc + z2 * c[2]; zd = zd + z2 * d[2];
		za = za + z3; zb = zb + z3; zc = zc + z3; zd = zd + z3;
		s->z = za; s->number = n; s += za > 3.9f;
		s->z = zb; s->number = n + 1; s += zb > 3.9f;
		s->z = zc; s->number = n + 2; s += zc > 3.9f;
		s->z = zd; s->number = n + 3; s += zd > 3.9f;
	}
	for (; n < count; n++, p += stride)
	{
		const float *a = (const float *)p;
		float za = z0 * a[0];
		za = za + z1 * a[1]; za = za + z2 * a[2]; za = za + z3;
		s->z = za; s->number = n; s += za > 3.9f;
	}
	if (s == ofgl_shown) return 0;

	/* Where they are. The sums of one run while the one before is entered. */
	const ofgl_shown_t *in = ofgl_shown, *const last = s;
	const float *o = (const float *)((const byte *)origins + in->number * stride);
	float x = __builtin_fmaf(x2, o[2], __builtin_fmaf(x1, o[1], __builtin_fmaf(x0, o[0], x3)));
	float y = __builtin_fmaf(y2, o[2], __builtin_fmaf(y1, o[1], __builtin_fmaf(y0, o[0], y3)));
	float inv = 1.0f / in->z;
	s->z = 1.0f; s->number = 0;
	s = ofgl_shown;
	while (in != last)
	{
		const float z = in->z, now = inv, px = __builtin_fmaf(x, now, x4), py = __builtin_fmaf(y, now, y4);
		const int number = in->number;

		in++;
		o = (const float *)((const byte *)origins + in->number * stride);
		inv = 1.0f / in->z;
		x = __builtin_fmaf(x2, o[2], __builtin_fmaf(x1, o[1], __builtin_fmaf(x0, o[0], x3)));
		y = __builtin_fmaf(y2, o[2], __builtin_fmaf(y1, o[1], __builtin_fmaf(y0, o[0], y3)));
		if (__builtin_expect(z < large, 0))
		{
			const float half = 0.75f * now + 0.01f;
			int at[4];
			if (fabsf(px - plus) > 64.0f + half * to_x || fabsf(py - plus) > 64.0f + half * to_y) continue;
			const ofgl_spot_t near = {px, py, now, 255, 0};
			if (exact) *spot++ = near;
			ofgl_spot_cells(&near, to_x, to_y, at);
			for (int j = at[2]; j <= at[3]; j++) for (int i = at[0]; i <= at[1]; i++) ofgl_cell_mark(open, i, j, now);
		}
		else
		{
			const unsigned ix = (unsigned)(int)px, iy = (unsigned)(int)py;
			if ((ix >= sizeof(ofgl_cell_of)) | (iy >= sizeof(ofgl_cell_of))) continue;
			const uint8_t cx = ofgl_cell_of[ix], cy = ofgl_cell_of[iy];
			if (exact) *spot++ = (ofgl_spot_t){px, py, now, cx, cy};
			ofgl_cell_mark(open, cx, cy, now);
		}
		*s++ = (ofgl_shown_t){z, number};
	}
	if (s == ofgl_shown) return 0;
	if (!exact)
	{
		ofgl_tested.beyond |= ofgl_cells_note(open) < sky;
		return ofgl_tested.all ? -1 : s - ofgl_shown;
	}

	if (!ofgl_cells_fill(open))
	{
		ofgl_tested.all = 1;
		return -1;
	}

	const ofgl_shown_t *const end = s;
	ofgl_shown_t *shown = ofgl_shown;
	float farthest = 1.0e9f;
	spot = ofgl_spot;
	for (s = ofgl_shown; s != end; s++)
	{
		const ofgl_spot_t now = *spot++;
		const float half = 0.75f * now.inv + 0.003f + pixels;
		int ahead = 1;

		if (__builtin_expect(now.cx != 255, 1))
		{
			const ofgl_cell_t *cell = &ofgl_cell[now.cy][now.cx];
			if (now.inv <= cell->free)
			{
				if (now.inv < cell->hide) continue;
				ahead = ofgl_spot_look(&now, cell->first, half, 1);
				if (ahead < 0) continue;
			}
			if (ahead) seen[now.cy] |= 1u << now.cx;
			else doubts = ofgl_cell_doubt(known, doubts, now.cx, now.cy, &now);
		}
		else
		{
			int at[4];
			ofgl_spot_cells(&now, to_x, to_y, at);
			for (int j = at[2]; j <= at[3] && ahead >= 0; j++)
				for (int i = at[0]; i <= at[1] && ahead >= 0; i++)
				{
					const int look = ofgl_spot_look(&now, ofgl_cell[j][i].first, half + 0.003f, 0);
					ahead = look < 0 ? -1 : ahead & look;
				}
			if (ahead < 0) continue;
			for (int j = at[2]; j <= at[3]; j++)
				for (int i = at[0]; i <= at[1]; i++)
				{
					if (ahead) seen[j] |= 1u << i;
					else doubts = ofgl_cell_doubt(known, doubts, i, j, &now);
				}
		}
		farthest = fminf(farthest, now.inv);
		*shown++ = *s;
	}
	ofgl_tested.beyond |= farthest < sky;
	ofgl_cells_clear(seen);
	ofgl_doubts_end(doubts);
	return shown - ofgl_shown;
}
void
OFGL_TestedFront(const float center[3], const float half[][3], int halves, float margin, float scale)
{
	ofgl_frame_t frame;
	float at[3], reach[3];

	for (int k = 0; k < 3; k++)
	{
		const float *n = ofgl_tested.axis[k];
		at[k] = (center[0] - ofgl_tested.eye[0]) * n[0] + (center[1] - ofgl_tested.eye[1]) * n[1] +
			(center[2] - ofgl_tested.eye[2]) * n[2];
		reach[k] = margin;
		for (int i = 0; i < halves; i++)
			reach[k] += fabsf(half[i][0] * n[0] + half[i][1] * n[1] + half[i][2] * n[2]);
	}
	if (scale < 0.0f) at[0] = -at[0];
	if (ofgl_tested_frame(at, reach, &frame, NULL) == 0.0f) return;
	scale = fabsf(scale);
	frame.x0 = frame.x0 * scale - 0.01f; frame.x1 = frame.x1 * scale + 0.01f;
	frame.y0 = frame.y0 * scale - 0.01f; frame.y1 = frame.y1 * scale + 0.01f;
	ofgl_tested_common(&frame, &ofgl_tested.view);
	if (frame.x0 < frame.x1 && frame.y0 < frame.y1) ofgl_tested_read(&frame);
}

int
OFGL_TestedEnd(int sky)
{
	int beyond = sky && (ofgl_tested.beyond || ofgl_tested.all);
	for (int n = 0; sky && !beyond && n < ofgl_tested.count; n++)
		beyond = ofgl_facing[n].place != OFGL_PLACE_NONE && ofgl_facing[n].beyond;
	/* A core that marks the whole buffer has nothing to spare. */
	ofgl_depth_parts = !beyond && !ofgl_tested.all && ofgl_quick_rows < ofgl_fb_height;
	return ofgl_tested.beyond = beyond;
}

int
OFGL_TestedNeeds(int number)
{
	if (ofgl_tested.all) return ofgl_tested.beyond ? OFGL_DEPTH_GL : OFGL_DEPTH_WRITE;
	if (ofgl_tested.beyond && ofgl_facing[number].beyond) return OFGL_DEPTH_GL;
	return ofgl_facing[number].need ? OFGL_DEPTH_WRITE : OFGL_DEPTH_NONE;
}

/* Adds a rectangle to a list, joined with one of them where that costs few
 * pixels: every rectangle is a state and a draw. */
static int
ofgl_patch_add(ofgl_rect_t *patch, int count, ofgl_rect_t add)
{
	int best = -1, least = OFGL_PATCH_PIXELS;
	for (int i = 0; i < count; i++)
	{
		const ofgl_rect_t *r = &patch[i];
		const ofgl_rect_t both = {r->x0 < add.x0 ? r->x0 : add.x0, r->y0 < add.y0 ? r->y0 : add.y0,
			r->x1 > add.x1 ? r->x1 : add.x1, r->y1 > add.y1 ? r->y1 : add.y1};
		const int more = ofgl_rect_area(&both) - ofgl_rect_area(r) - ofgl_rect_area(&add);
		if (more < least || (count == OFGL_PATCHES && best < 0))
		{
			best = i;
			least = more;
		}
	}
	if (best < 0)
	{
		patch[count] = add;
		return count + 1;
	}
	ofgl_rect_t *r = &patch[best];
	if (add.x0 < r->x0) r->x0 = add.x0;
	if (add.y0 < r->y0) r->y0 = add.y0;
	if (add.x1 > r->x1) r->x1 = add.x1;
	if (add.y1 > r->y1) r->y1 = add.y1;
	return count;
}

/* The depth of the next polygon drawn, OFGL_DEPTH_. Up to OFGL_PATCHES
 * rectangles in patch[] need their depth first. */
static int
ofgl_tested_depth(const ofgl_world_poly_t *p, ofgl_rect_t *patch, int *patches)
{
	int k = ofgl_tested.at;
	*patches = 0;
	/* They come in the order of the list. */
	do
	{
		if (--k < 0) return ofgl_tested.beyond ? OFGL_DEPTH_GL : OFGL_DEPTH_WRITE;
	} while (ofgl_tested_poly(k) != p);
	ofgl_tested.at = k;
	const ofgl_facing_t *f = &ofgl_facing[k];
	if (ofgl_tested.beyond && (ofgl_tested.all || f->beyond)) return OFGL_DEPTH_GL;
	if (ofgl_tested.all || f->need == OFGL_NEED_WHOLE) return OFGL_DEPTH_WRITE;
	for (int i = f->need; i; i = ofgl_need[i - 1].next) *patches = ofgl_patch_add(patch, *patches, ofgl_need[i - 1].rect);
	return OFGL_DEPTH_NONE;
}

/* ofgl_order 0: the world image by image, then the models; 1: the models
 * first, then the world from near to far, or this order in a large picture
 * while the CPU waits for the GPU; 2: always this one, with the exact way for
 * particles; 3: never; 4: as 2 with the coarse way. */
int
OFGL_FarToNear(void)
{
	const int order = ofgl_order_cv ? (int)ofgl_order_cv->value : 0;

	const int way = order == 1 && ofgl_vp_w * ofgl_vp_h > 100000 ? ofgl_far_to_near : order == 2 ? 2 : order == 4;

	return ofgl_gpu_ok && OFQ2_Supports(OFQ2_CAP_FRAGMENT) && !ofgl_gpudlights_live ? way : 0;
}

void
OFGL_SolidDepth(int mode)
{
	ofgl_solid_depth = mode;
}
