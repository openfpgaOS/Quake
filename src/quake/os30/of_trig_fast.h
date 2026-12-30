/* Integer evaluation of the bundled musl 1.2.5 sinf/cosf, without soft-double.
 *
 * rv32imafc has no D extension, so musl's float trig spends ~3000 cycles per
 * call in libgcc's generic soft-double (__muldf3/__adddf3/...). This file
 * evaluates the very same reductions and polynomials (musl's constants, the
 * same branch thresholds) in 64-bit fixed point, with an error far below one
 * part in 2^47 of the result. The float rounding of that approximation equals
 * the float rounding of musl's double result unless the approximation lies
 * within a small margin of a rounding midpoint; those rare inputs (and
 * anything outside the handled domain) return 0 so the caller runs the real
 * library.
 *
 * |x| < 2^-12 reproduces musl's early return. Exactness (result bits and
 * raised flags) is established by an exhaustive comparison of all 2^32 inputs
 * against the musl sources compiled for the host (tools/check_quake2_trigfast
 * .py). Only valid in round-to-nearest-even; the caller must check frm. Pure
 * integer code: no FPU state, no errno.
 */
#ifndef OF_TRIG_FAST_H
#define OF_TRIG_FAST_H

#include <stdint.h>

/* High 64 bits of a 64x64 product, truncated low cross terms: the result is
 * below the exact value by less than 3. */
static inline uint64_t
ofq2_mulhi64(uint64_t a, uint64_t b)
{
	uint32_t ah = (uint32_t)(a >> 32), al = (uint32_t)a;
	uint32_t bh = (uint32_t)(b >> 32), bl = (uint32_t)b;
	return (uint64_t)ah * bh + (((uint64_t)ah * bl) >> 32) +
		(((uint64_t)al * bh) >> 32);
}

/* Round a normalized R (bit 63 set) to a float with exponent field
 * field_m1 + 1, if the rounding is unambiguous: musl's double result differs
 * from the exact polynomial by < 2^-51 relative (2^13 units of R) and this
 * evaluation, including the medium-range reduction, by < 2^20 units. */
#ifndef OFQ2_TRIG_MARGIN	/* overridable only for the negative control */
#define OFQ2_TRIG_MARGIN ((uint64_t)1 << 22)
#endif
static inline int
ofq2_trig_pack(uint64_t r, uint32_t field_m1, uint32_t sign, uint32_t *out)
{
	uint64_t rem = r & (((uint64_t)1 << 40) - 1);
	if (rem - (((uint64_t)1 << 39) - OFQ2_TRIG_MARGIN) <= 2 * OFQ2_TRIG_MARGIN)
		return 0;
	uint32_t h = (uint32_t)(r >> 32);
	/* Implicit bit and a rounding carry both add into the exponent. */
	*out = sign | ((field_m1 << 23) + (h >> 8) + ((h >> 7) & 1));
	return 1;
}

/* yn * (1 + T(y^2)): musl __sindf with yn the normalized |y| mantissa. */
static inline uint64_t
ofq2_sin_kernel(uint64_t yn, uint64_t z)
{
	/* -T = z(|S1| - z(S2 - z(|S3| - z S4))), every partial positive. */
	uint64_t p = (0x1a00f9e2cae774ull << 10) -
		(ofq2_mulhi64(z, 0x16cd878c3b46a7ull << 10) >> 6);	/* Q75 */
	p = (0x111110896efbb2ull << 10) - (ofq2_mulhi64(z, p) >> 6);	/* Q69 */
	p = (0x15555554cbac77ull << 10) - (ofq2_mulhi64(z, p) >> 4);	/* Q65 */
	uint64_t negt = ofq2_mulhi64(z, p);				/* Q65 */
	return yn - (ofq2_mulhi64(yn, negt) >> 1);
}

/* 1 + U(y^2): musl __cosdf, as Q63. */
static inline uint64_t
ofq2_cos_kernel(uint64_t z)
{
	/* -U = z(|C0| - z(C1 - z(|C2| - z C3))), every partial positive. */
	uint64_t p = (0x16c087e80f1e27ull << 10) -
		(ofq2_mulhi64(z, 0x199342e0ee5069ull << 10) >> 6);	/* Q72 */
	p = (0x155553e1053a42ull << 10) - (ofq2_mulhi64(z, p) >> 5);	/* Q67 */
	p = (0x1ffffffd0c5e81ull << 10) - (ofq2_mulhi64(z, p) >> 3);	/* Q64 */
	return ((uint64_t)1 << 63) - (ofq2_mulhi64(z, p) >> 1);	/* Q63 */
}

/* op 0 = sinf, 1 = cosf. Returns 0 when the caller must use the library
 * (|x| > 2^16, NaN, or a hard rounding case); otherwise stores musl's result
 * bits and returns 0x100 | the RISC-V fflags musl raises (NX = 1, UF = 2). */
static inline int
ofq2_trig_fast(uint32_t bits, unsigned op, uint32_t *out)
{
	uint32_t ax = bits & 0x7fffffffu;
	if (ax < 0x39800000u)
	{
		/* |x| < 2^-12: sinf returns x, raising inexact unless x is zero
		 * and underflow too for subnormals; cosf returns 1 (inexact
		 * unless x is zero). */
		*out = op ? 0x3f800000u : bits;
		return 0x100 | (ax != 0) | ((!op && ax - 1 < 0x007fffffu) << 1);
	}
	if (ax > 0x47800000u)
		return 0;
	uint32_t m = (ax & 0x7fffffu) | 0x800000u;
	int e = (int)(ax >> 23) - 127;
	unsigned kcos;		/* kernel: 0 = __sindf, 1 = __cosdf */
	uint32_t neg = 0;	/* result negation by the reduction */
	uint32_t yh, yl;	/* |y| in Q62 */
	uint32_t nh, nl;	/* |y| << s, bit 63 set */
	uint32_t sign = 0;	/* sign of y */
	int s;

	if (ax <= 0x3f490fdau)
	{
		/* y = x exactly: |x| = (m << 40) * 2^-(62 + s), s in [2, 13]. */
		kcos = op;
		s = 1 - e;
		nh = m << 8;
		nl = 0;
		yh = nh >> s;
		yl = nh << (32 - s);
	}
	else
	{
	int64_t y;		/* signed reduced argument, Q62 */
	if (ax <= 0x40e231d5u)
	{
		/* musl subtracts k*pi/2 (double) from x: exact in Q52, and the
		 * double result is that exact value. */
		static const int64_t k1 = 0x1921fb54442d18ll;
		int64_t x52 = (int64_t)((uint64_t)(m << (e + 5)) << 24);
		int64_t k;
		if (ax <= 0x4016cbe3u)
		{
			/* sin: C(x - s1); cos: S(s1 - x) */
			k = k1;
			kcos = !op;
			x52 = op ? -x52 : x52;
			k = op ? -k : k;
		}
		else if (ax <= 0x407b53d1u)
		{
			/* sin: S(s2 - x); cos: -C(x - s2) */
			k = k1 << 1;
			kcos = op;
			neg = op;
			x52 = op ? x52 : -x52;
			k = op ? k : -k;
		}
		else if (ax <= 0x40afeddfu)
		{
			/* sin: -C(x - s3); cos: S(x - s3) */
			k = 0x12d97c7f3321d2ll << 2;
			kcos = !op;
			neg = !op;
		}
		else
		{
			/* sin: S(x - s4); cos: C(x - s4) */
			k = k1 << 2;
			kcos = op;
		}
		y = (x52 - k) * 1024;
	}
	else
	{
		/* __rem_pio2f medium path. n = rint(x * invpio2), exact unless
		 * the fraction is within 2^-26 of one half. */
		uint64_t phi = (uint64_t)m * 0x145f30u +
			(((uint64_t)m * 0x6dc9c883u) >> 32);
		uint64_t t32 = e >= 12 ? phi << (e - 12) : phi >> (12 - e);
		uint32_t frac = (uint32_t)t32 - 0x80000000u + 64u;
		if (frac <= 128u)
			return 0;
		uint32_t n = (uint32_t)((t32 + 0x80000000u) >> 32);
		/* y = (x - n*pio2_1) - n*pio2_1t; the first difference is exact
		 * (Q24), the second term is truncated to Q62. */
		int64_t a = (int64_t)((uint64_t)m << (e + 1)) -
			(int64_t)n * 0x1921fb5;
		uint64_t b = (((uint64_t)n * 0x1110b4u) << 16) +
			(((uint64_t)n * 0x611a6263u) >> 16);
		y = a * ((int64_t)1 << 38) - (int64_t)b;
		/* sin: S, C, -S, -C; cos: C, -S, -C, S */
		unsigned q = (n + op) & 3;
		kcos = q & 1;
		neg = q >> 1;
	}

	uint64_t yq = (uint64_t)y;
	if (y < 0)
	{
		yq = -yq;
		sign = 0x80000000u;
	}
	yh = (uint32_t)(yq >> 32);
	yl = (uint32_t)yq;
	if (yh < 0x10000u)
		return 0;	/* |y| < 2^-14: leave the tiny case to musl */
	/* Branch-free leading zero count of yh in [2, 15]. */
	uint32_t v = yh, t;
	t = (v < 0x01000000u) << 3; s = t; v <<= t;
	t = (v < 0x10000000u) << 2; s += t; v <<= t;
	t = (v < 0x40000000u) << 1; s += t; v <<= t;
	s += v < 0x80000000u;
	nh = (yh << s) | (yl >> (32 - s));
	nl = yl << s;
	}

	/* z = y^2 in Q64, low-order cross terms truncated (< 2^-59). */
	uint64_t z = (((uint64_t)yh * yh) << 4) + (((uint64_t)yh * yl) >> 27);
	if (kcos)
	{
		/* (0.69, 1) as Q63, below 2^63 unless z underflowed Q64
		 * (|y| < 2^-31), where musl's double is within 2^-62 of 1 and
		 * rounds to 1.0f. Otherwise normalize by one bit. */
		if (!ofq2_trig_pack(ofq2_cos_kernel(z) << 1, 125, 0, out))
			return 0;
	}
	else
	{
		/* |y| = yn * 2^-(62 + s); the result keeps yn's top bit or
		 * loses one (1 + T >= 0.897). */
		uint64_t r = ofq2_sin_kernel((uint64_t)nh << 32 | nl, z);
		uint32_t top = (uint32_t)(r >> 63);
		r <<= 1 - top;
		if (!ofq2_trig_pack(r, 126 - s + top, sign, out))
			return 0;
	}
	/* sinf is odd, cosf even; musl reduces |x| symmetrically. */
	*out ^= (neg << 31) ^ (op ? 0 : (bits & 0x80000000u));
	return 0x101;	/* inexact only: checked for every accepted input */
}

#endif /* OF_TRIG_FAST_H */
