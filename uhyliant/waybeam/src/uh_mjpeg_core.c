/*
 * FPV Uhyliant: MJPG of a USB camera into NV12 on the camera's CPU — see include/uh_mjpeg_core.h.
 */
#include "uh_mjpeg_core.h"

#include <stdlib.h>
#include <string.h>

/* UH_MJPEG_PLAIN_C: the plain C on the camera's processor too, for the test that both give the same bytes */
#if (defined(__ARM_NEON) || defined(__ARM_NEON__)) && !defined(UH_MJPEG_PLAIN_C)
#include <arm_neon.h>
#define UH_NEON 1
#else
#define UH_NEON 0
#endif

/* Waybeam is built with -Os; this is the one place where the CPU's time counts. */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O3")
#endif

#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)

#define LOOK 9        /* bits looked up at once */
#define PAD 512       /* zeros after the coded bits: one block takes at most (16 + 15) * 64 bits = 248 bytes */
#define T_VALUE 0x80u /* a table entry with the code and its value: bits 0-4 length, 8-15 skip, 16-31 value */
#define T_CODE 0x40u  /* … with the code only: bits 0-4 length, 8-15 the symbol */

typedef struct {
	uint32_t look[1 << LOOK];
	int32_t maxcode[18]; /* the last code of each length, left-aligned to 16 bits, + 1; 0 = none */
	int32_t delta[17];   /* symbol index - code */
	uint8_t count[17], sym[256];
	int nsym;
	int built;
} Huff;

typedef struct {
	uint8_t hs, vs, tq, td, ta;
	int pred;
} Comp;

struct UhMjpeg {
	Huff huff[2][4]; /* [0 = DC, 1 = AC][id] */
	uint8_t have_huff[2][4];
	uint16_t quant[4][64]; /* zigzag order, as they came */
	uint8_t have_quant[4];
	int32_t scaled[3][64]; /* of each component: zigzag order, with the inverse transform's own factors, * 256 */
	int ncomp;
	Comp comp[3];
	uint32_t jw, jh;
	uint32_t restart;
	uint8_t *bits; /* our copy of the coded bits, stuffing removed */
	size_t bits_cap;
	uint8_t *pic; /* NV12 */
	uint32_t pic_w, pic_h, pic_gray;
	size_t pic_cap;
};

static const uint8_t ZIGZAG[64] = {0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34,
	27, 20, 13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38,
	31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

/* ── The standard Huffman tables (ITU T.81 annex K): most USB cameras do not send any ────────────────────────── */
static const uint8_t STD_DC_COUNT[2][16] = {
	{0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0}, {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0}};
static const uint8_t STD_DC_SYM[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static const uint8_t STD_AC_COUNT[2][16] = {{0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d},
	{0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77}};
static const uint8_t STD_AC_SYM[2][162] = {
	{0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14,
		0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82,
		0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38,
		0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a,
		0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84,
		0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4,
		0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4,
		0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3,
		0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa},
	{0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32,
		0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a,
		0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37,
		0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
		0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82,
		0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2,
		0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2,
		0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2,
		0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa}};

/* The value's bits after its code → the signed value (T.81 F.12); size 1…15. */
static inline int32_t extend(uint32_t bits, uint32_t size)
{
	return bits < (1u << (size - 1)) ? (int32_t)bits - (int32_t)((1u << size) - 1u) : (int32_t)bits;
}

/* The table of one DHT entry; the same bytes as before (every picture repeats them): nothing to do. */
static int huff_build(Huff *h, int ac, const uint8_t *count16, const uint8_t *sym, int nsym)
{
	uint32_t code = 0;
	int k = 0;
	if (h->built && h->nsym == nsym && !memcmp(h->count + 1, count16, 16) && !memcmp(h->sym, sym, (size_t)nsym))
		return 0;
	h->built = 0;
	memset(h->look, 0, sizeof(h->look));
	memcpy(h->count + 1, count16, 16);
	memcpy(h->sym, sym, (size_t)nsym);
	h->nsym = nsym;
	for (int len = 1; len <= 16; len++) {
		h->delta[len] = k - (int32_t)code;
		for (int i = 0; i < count16[len - 1]; i++, k++, code++) {
			uint32_t s = sym[k], size = s & 15u, run = s >> 4;
			if (code >= (1u << len))
				return -1; /* more codes than this length has */
			if (!ac && s > 15)
				return -1;
			if (len > LOOK)
				continue;
			for (uint32_t rest = 0; rest < (1u << (LOOK - len)); rest++) {
				uint32_t at = (code << (LOOK - len)) | rest, e;
				if (!size) /* no value: DC «no change», AC «16 zeros» (F0) or «the rest are zeros» */
					e = T_VALUE | (uint32_t)len | ((!ac ? 0u : (run == 15 ? 16u : 64u)) << 8);
				else if ((uint32_t)len + size <= LOOK) {
					uint32_t bits = (rest >> (LOOK - (uint32_t)len - size)) & ((1u << size) - 1u);
					e = T_VALUE | ((uint32_t)len + size) | (run << 8) |
					    ((uint32_t)(uint16_t)extend(bits, size) << 16);
				} else
					e = T_CODE | (uint32_t)len | (s << 8);
				h->look[at] = e;
			}
		}
		h->maxcode[len] = count16[len - 1] ? (int32_t)(code << (16 - len)) : 0;
		code <<= 1;
	}
	h->maxcode[17] = 0;
	h->built = 1;
	return 0;
}

static int huff_std(Huff *h, int ac, int chroma)
{
	return ac ? huff_build(h, 1, STD_AC_COUNT[chroma], STD_AC_SYM[chroma], 162)
		  : huff_build(h, 0, STD_DC_COUNT[chroma], STD_DC_SYM, 12);
}

/* A code longer than LOOK bits: v = the next bits, left-aligned. 0 = found. */
static __attribute__((noinline)) int huff_long(const Huff *h, uint32_t v, uint32_t *len, uint32_t *sym)
{
	int32_t top = (int32_t)(v >> 16);
	for (uint32_t n = LOOK + 1; n <= 16; n++)
		if (h->maxcode[n] && top < h->maxcode[n]) {
			int32_t i = (top >> (16 - n)) + h->delta[n];
			if (i < 0 || i >= h->nsym)
				return -1;
			*len = n;
			*sym = h->sym[i];
			return 0;
		}
	return -1;
}

/* ── Coded bits → coefficients ───────────────────────────────────────────────────────────────────────────────── */
/* At least 25 good bits at pos, left-aligned. pos never passes the end by more than one block (PAD). */
static inline uint32_t peek(const uint8_t *d, uint32_t pos)
{
	uint32_t x;
	memcpy(&x, d + (pos >> 3), 4);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	x = __builtin_bswap32(x);
#endif
	return x << (pos & 7);
}

/* One 8x8 block: coefficients times q (the average: dc_add more) into b (natural order, b all zero before). Returns the
 * last zigzag place filled (0 = only the average), -1 = not a code. */
static inline int read_block(const uint8_t *d, uint32_t *ppos, const Huff *dc, const Huff *ac, const int32_t *q, int dc_add,
	int *pred, int16_t *b)
{
	uint32_t pos = *ppos, v = peek(d, pos), e = dc->look[v >> (32 - LOOK)], k = 1, last = 0;
	if (LIKELY(e & T_VALUE)) {
		pos += e & 31u;
		*pred += (int32_t)e >> 16;
	} else {
		uint32_t len, size;
		if (e) {
			len = e & 31u;
			size = (e >> 8) & 255u;
		} else if (huff_long(dc, v, &len, &size))
			return -1;
		pos += len;
		if (size) {
			*pred += extend(peek(d, pos) >> (32 - size), size);
			pos += size;
		}
	}
	*pred = (int16_t)*pred;
	b[0] = (int16_t)((int32_t)((uint32_t)*pred * (uint32_t)q[0] + (uint32_t)dc_add) >> 8); /* (unsigned: wild data may wrap) */
	while (k < 64) {
		int32_t val;
		v = peek(d, pos);
		e = ac->look[v >> (32 - LOOK)];
		if (LIKELY(e & T_VALUE)) {
			pos += e & 31u;
			k += (e >> 8) & 255u;
			val = (int32_t)e >> 16;
			if (!val)
				continue; /* 16 zeros, or 64: the end of the block */
		} else {
			uint32_t len, sym, size;
			if (LIKELY(e)) {
				len = e & 31u;
				sym = (e >> 8) & 255u;
			} else if (huff_long(ac, v, &len, &sym))
				return -1;
			size = sym & 15u;
			pos += len;
			if (!size) {
				k += sym == 0xF0 ? 16u : 64u;
				continue;
			}
			k += sym >> 4;
			v = len + size <= 25 ? v << len : peek(d, pos);
			val = extend(v >> (32 - size), size);
			pos += size;
		}
		if (UNLIKELY(k > 63))
			return -1;
		b[ZIGZAG[k]] = (int16_t)((int32_t)((uint32_t)val * (uint32_t)q[k]) >> 8);
		last = k++;
	}
	*ppos = pos;
	return (int)last;
}

/* ── Coefficients → pixels: the AAN inverse transform in 16 bits (libjpeg's «ifast»), 2 bits of fraction; the picture
 * goes into an H.265 encoder at 0.1–6 Mbit/s right after, its ±1 is nothing there. The NEON rows and the plain C give
 * the same bytes (tested under qemu). ─────────────────────────────────────────────────────────────────────────── */
#define C_0414 13573 /* 0.414213562 * 32768 */
#define C_0848 27779 /* 0.847759065 */
#define C_0082 2700  /* 0.082392200 */
#define C_0613 20091 /* 0.613125930 */

/* The factors of row/column u, * 4096; half: a 4-point transform of the lowest coefficients. */
static const uint16_t AAN[8] = {4096, 5681, 5352, 4816, 4096, 3218, 2217, 1130};
static const uint16_t HALF[8] = {4096, 5352, 4096, 5352, 0, 0, 0, 0};

/* A JPEG's brightness is 0…255, its colour the same; the stream to the station is 16…235 and 16…240 as every other
 * USB picture's (nothing in it says otherwise: the darkest and the brightest would be cut off at the station). Done
 * by the same factors, so it costs nothing. */
#define RANGE_Y 56283 /* 219 / 255 * 65536 */
#define RANGE_C 57569 /* 224 / 255 */
/* The middle of the brightness is 125.93 then, not 128: that much less, * 32 (3 bits of the transform, 2 of fraction)
 * * 256, and a half to round. */
#define DC_ADD_Y (-16962 + 128)
#define DC_ADD_C 128

static void scale_quant(int32_t *out, const uint16_t *q, int half, uint32_t range)
{
	const uint16_t *f = half ? HALF : AAN;
	for (int k = 0; k < 64; k++) {
		/* 24 bits of factor + 16 of range - 2 of fraction - 8 kept in the table */
		uint64_t v = (uint64_t)q[k] * f[ZIGZAG[k] >> 3] * f[ZIGZAG[k] & 7] * range;
		out[k] = (int32_t)((v + (1u << 29)) >> 30);
	}
}

#define IDCT8(T, ADD, SUB, MUL, x0, x1, x2, x3, x4, x5, x6, x7)                                                      \
	do {                                                                                                           \
		T a0 = ADD(x0, x4), a1 = SUB(x0, x4), a3 = ADD(x2, x6), a2 = SUB(x2, x6);                                    \
		T e0, e1, e2, e3, z13 = ADD(x5, x3), z10 = SUB(x5, x3), z11 = ADD(x1, x7), z12 = SUB(x1, x7);                \
		T t4, t5, t6, t7, m, z5;                                                                                    \
		a2 = SUB(ADD(a2, MUL(a2, C_0414)), a3);                                                                     \
		e0 = ADD(a0, a3);                                                                                           \
		e3 = SUB(a0, a3);                                                                                           \
		e1 = ADD(a1, a2);                                                                                           \
		e2 = SUB(a1, a2);                                                                                           \
		t7 = ADD(z11, z13);                                                                                         \
		m = SUB(z11, z13);                                                                                          \
		m = ADD(m, MUL(m, C_0414));                                                                                 \
		z5 = ADD(z10, z12);                                                                                         \
		z5 = ADD(z5, MUL(z5, C_0848));                                                                              \
		t6 = SUB(SUB(SUB(z5, ADD(z10, z10)), MUL(z10, C_0613)), t7);                                                \
		t5 = SUB(m, t6);                                                                                            \
		t4 = ADD(SUB(ADD(z12, MUL(z12, C_0082)), z5), t5);                                                          \
		x0 = ADD(e0, t7);                                                                                           \
		x7 = SUB(e0, t7);                                                                                           \
		x1 = ADD(e1, t6);                                                                                           \
		x6 = SUB(e1, t6);                                                                                           \
		x2 = ADD(e2, t5);                                                                                           \
		x5 = SUB(e2, t5);                                                                                           \
		x4 = ADD(e3, t4);                                                                                           \
		x3 = SUB(e3, t4);                                                                                           \
	} while (0)

#define IDCT4(T, ADD, SUB, MUL, x0, x1, x2, x3)                                                                       \
	do {                                                                                                           \
		T e0 = ADD(x0, x2), e1 = SUB(x0, x2), o0 = ADD(x1, MUL(x3, C_0414)), o1 = SUB(MUL(x1, C_0414), x3);          \
		x0 = ADD(e0, o0);                                                                                           \
		x3 = SUB(e0, o0);                                                                                           \
		x1 = ADD(e1, o1);                                                                                           \
		x2 = SUB(e1, o1);                                                                                           \
	} while (0)

static inline uint8_t pixel(int16_t v)
{
	int32_t x = ((int32_t)v + 16) >> 5;
	return (uint8_t)((x < -128 ? -128 : (x > 127 ? 127 : x)) + 128);
}

/* Four bytes at any address, one store (a memcpy of 4 or 8 bytes is a call when Waybeam is built with -Os). */
typedef struct {
	uint32_t v;
} __attribute__((packed, may_alias)) Any32;

static inline void put4(uint8_t *dst, uint32_t v)
{
	((Any32 *)(void *)dst)->v = v;
}

/* n x n pixels of one value, n = 8 or 4 */
static inline void fill(uint8_t *dst, uint32_t stride, uint32_t n, uint8_t v)
{
	const uint32_t four = v * 0x01010101u;
	for (uint32_t y = 0; y < n; y++, dst += stride) {
		put4(dst, four);
		if (n == 8)
			put4(dst + 4, four);
	}
}

static inline void clear(int16_t *b)
{
#if UH_NEON
	const int16x8_t zero = vdupq_n_s16(0);
	for (int i = 0; i < 64; i += 8)
		vst1q_s16(b + i, zero);
#else
	memset(b, 0, 64 * sizeof(*b));
#endif
}

#if UH_NEON
#define V_ADD8 vaddq_s16
#define V_SUB8 vsubq_s16
#define V_MUL8(a, c) vqdmulhq_n_s16(a, c)
#define V_ADD4 vadd_s16
#define V_SUB4 vsub_s16
#define V_MUL4(a, c) vqdmulh_n_s16(a, c)

static inline void transpose8(int16x8_t *r)
{
	int16x8x2_t a = vtrnq_s16(r[0], r[1]), b = vtrnq_s16(r[2], r[3]), c = vtrnq_s16(r[4], r[5]), d = vtrnq_s16(r[6], r[7]);
	int32x4x2_t e = vtrnq_s32(vreinterpretq_s32_s16(a.val[0]), vreinterpretq_s32_s16(b.val[0]));
	int32x4x2_t f = vtrnq_s32(vreinterpretq_s32_s16(a.val[1]), vreinterpretq_s32_s16(b.val[1]));
	int32x4x2_t g = vtrnq_s32(vreinterpretq_s32_s16(c.val[0]), vreinterpretq_s32_s16(d.val[0]));
	int32x4x2_t h = vtrnq_s32(vreinterpretq_s32_s16(c.val[1]), vreinterpretq_s32_s16(d.val[1]));
#define LO(p, q) vreinterpretq_s16_s32(vcombine_s32(vget_low_s32(p), vget_low_s32(q)))
#define HI(p, q) vreinterpretq_s16_s32(vcombine_s32(vget_high_s32(p), vget_high_s32(q)))
	r[0] = LO(e.val[0], g.val[0]);
	r[1] = LO(f.val[0], h.val[0]);
	r[2] = LO(e.val[1], g.val[1]);
	r[3] = LO(f.val[1], h.val[1]);
	r[4] = HI(e.val[0], g.val[0]);
	r[5] = HI(f.val[0], h.val[0]);
	r[6] = HI(e.val[1], g.val[1]);
	r[7] = HI(f.val[1], h.val[1]);
#undef LO
#undef HI
}

/* Columns → rows of 8-bit pixels, written out. */
static inline void store8(const int16x8_t *c, uint8_t *dst, uint32_t stride)
{
	const uint8x8_t mid = vdup_n_u8(0x80);
	uint8x8_t r[8];
	uint8x8x2_t a, b, d, e;
	uint16x4x2_t p, q, s, t;
	uint32x2x2_t w, x, y, z;
	for (int i = 0; i < 8; i++)
		r[i] = veor_u8(vreinterpret_u8_s8(vqrshrn_n_s16(c[i], 5)), mid);
	a = vtrn_u8(r[0], r[1]);
	b = vtrn_u8(r[2], r[3]);
	d = vtrn_u8(r[4], r[5]);
	e = vtrn_u8(r[6], r[7]);
	p = vtrn_u16(vreinterpret_u16_u8(a.val[0]), vreinterpret_u16_u8(b.val[0]));
	q = vtrn_u16(vreinterpret_u16_u8(a.val[1]), vreinterpret_u16_u8(b.val[1]));
	s = vtrn_u16(vreinterpret_u16_u8(d.val[0]), vreinterpret_u16_u8(e.val[0]));
	t = vtrn_u16(vreinterpret_u16_u8(d.val[1]), vreinterpret_u16_u8(e.val[1]));
	w = vtrn_u32(vreinterpret_u32_u16(p.val[0]), vreinterpret_u32_u16(s.val[0]));
	x = vtrn_u32(vreinterpret_u32_u16(q.val[0]), vreinterpret_u32_u16(t.val[0]));
	y = vtrn_u32(vreinterpret_u32_u16(p.val[1]), vreinterpret_u32_u16(s.val[1]));
	z = vtrn_u32(vreinterpret_u32_u16(q.val[1]), vreinterpret_u32_u16(t.val[1]));
	vst1_u8(dst, vreinterpret_u8_u32(w.val[0]));
	vst1_u8(dst + stride, vreinterpret_u8_u32(x.val[0]));
	vst1_u8(dst + 2 * stride, vreinterpret_u8_u32(y.val[0]));
	vst1_u8(dst + 3 * stride, vreinterpret_u8_u32(z.val[0]));
	vst1_u8(dst + 4 * stride, vreinterpret_u8_u32(w.val[1]));
	vst1_u8(dst + 5 * stride, vreinterpret_u8_u32(x.val[1]));
	vst1_u8(dst + 6 * stride, vreinterpret_u8_u32(y.val[1]));
	vst1_u8(dst + 7 * stride, vreinterpret_u8_u32(z.val[1]));
}

static void idct8(const int16_t *b, int last, uint8_t *dst, uint32_t stride)
{
	int16x8_t r[8];
	const int16x8_t zero = vdupq_n_s16(0);
	if (last < 10) { /* only the first 4 columns and rows (most blocks) */
		int16x4_t x0 = vld1_s16(b), x1 = vld1_s16(b + 8), x2 = vld1_s16(b + 16), x3 = vld1_s16(b + 24);
		int16x4_t x4 = vdup_n_s16(0), x5 = x4, x6 = x4, x7 = x4;
		int16x4x2_t a, c, e, g;
		int32x2x2_t p, q, s, t;
		IDCT8(int16x4_t, V_ADD4, V_SUB4, V_MUL4, x0, x1, x2, x3, x4, x5, x6, x7);
		a = vtrn_s16(x0, x1);
		c = vtrn_s16(x2, x3);
		e = vtrn_s16(x4, x5);
		g = vtrn_s16(x6, x7);
		p = vtrn_s32(vreinterpret_s32_s16(a.val[0]), vreinterpret_s32_s16(c.val[0]));
		q = vtrn_s32(vreinterpret_s32_s16(a.val[1]), vreinterpret_s32_s16(c.val[1]));
		s = vtrn_s32(vreinterpret_s32_s16(e.val[0]), vreinterpret_s32_s16(g.val[0]));
		t = vtrn_s32(vreinterpret_s32_s16(e.val[1]), vreinterpret_s32_s16(g.val[1]));
		r[0] = vreinterpretq_s16_s32(vcombine_s32(p.val[0], s.val[0]));
		r[1] = vreinterpretq_s16_s32(vcombine_s32(q.val[0], t.val[0]));
		r[2] = vreinterpretq_s16_s32(vcombine_s32(p.val[1], s.val[1]));
		r[3] = vreinterpretq_s16_s32(vcombine_s32(q.val[1], t.val[1]));
		r[4] = r[5] = r[6] = r[7] = zero;
	} else {
		for (int i = 0; i < 8; i++)
			r[i] = vld1q_s16(b + 8 * i);
		IDCT8(int16x8_t, V_ADD8, V_SUB8, V_MUL8, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
		transpose8(r);
	}
	IDCT8(int16x8_t, V_ADD8, V_SUB8, V_MUL8, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
	store8(r, dst, stride);
}

static inline void transpose4(int16x4_t *x)
{
	int16x4x2_t a = vtrn_s16(x[0], x[1]), b = vtrn_s16(x[2], x[3]);
	int32x2x2_t p = vtrn_s32(vreinterpret_s32_s16(a.val[0]), vreinterpret_s32_s16(b.val[0]));
	int32x2x2_t q = vtrn_s32(vreinterpret_s32_s16(a.val[1]), vreinterpret_s32_s16(b.val[1]));
	x[0] = vreinterpret_s16_s32(p.val[0]);
	x[1] = vreinterpret_s16_s32(q.val[0]);
	x[2] = vreinterpret_s16_s32(p.val[1]);
	x[3] = vreinterpret_s16_s32(q.val[1]);
}

static void idct4(const int16_t *b, uint8_t *dst, uint32_t stride)
{
	int16x4_t x[4] = {vld1_s16(b), vld1_s16(b + 8), vld1_s16(b + 16), vld1_s16(b + 24)};
	uint8x8_t lo, hi;
	uint32_t row[4];
	IDCT4(int16x4_t, V_ADD4, V_SUB4, V_MUL4, x[0], x[1], x[2], x[3]);
	transpose4(x);
	IDCT4(int16x4_t, V_ADD4, V_SUB4, V_MUL4, x[0], x[1], x[2], x[3]);
	transpose4(x);
	lo = veor_u8(vreinterpret_u8_s8(vqrshrn_n_s16(vcombine_s16(x[0], x[1]), 5)), vdup_n_u8(0x80));
	hi = veor_u8(vreinterpret_u8_s8(vqrshrn_n_s16(vcombine_s16(x[2], x[3]), 5)), vdup_n_u8(0x80));
	vst1_u32(row, vreinterpret_u32_u8(lo));
	vst1_u32(row + 2, vreinterpret_u32_u8(hi));
	for (int i = 0; i < 4; i++, dst += stride)
		put4(dst, row[i]);
}
#else
#define S_ADD(a, b) ((int16_t)((a) + (b)))
#define S_SUB(a, b) ((int16_t)((a) - (b)))
#define S_MUL(a, c) ((int16_t)(((int32_t)(a) * (c)) >> 15))

static void idct8(const int16_t *b, int last, uint8_t *dst, uint32_t stride)
{
	int16_t t[64];
	(void)last;
	memcpy(t, b, sizeof(t));
	for (int i = 0; i < 8; i++)
		IDCT8(int16_t, S_ADD, S_SUB, S_MUL, t[i], t[i + 8], t[i + 16], t[i + 24], t[i + 32], t[i + 40], t[i + 48], t[i + 56]);
	for (int i = 0; i < 64; i += 8) {
		IDCT8(int16_t, S_ADD, S_SUB, S_MUL, t[i], t[i + 1], t[i + 2], t[i + 3], t[i + 4], t[i + 5], t[i + 6], t[i + 7]);
		for (int x = 0; x < 8; x++)
			dst[(uint32_t)(i / 8) * stride + (uint32_t)x] = pixel(t[i + x]);
	}
}

static void idct4(const int16_t *b, uint8_t *dst, uint32_t stride)
{
	int16_t t[16];
	for (int i = 0; i < 16; i++)
		t[i] = b[(i / 4) * 8 + i % 4];
	for (int i = 0; i < 4; i++)
		IDCT4(int16_t, S_ADD, S_SUB, S_MUL, t[i], t[i + 4], t[i + 8], t[i + 12]);
	for (int i = 0; i < 16; i += 4) {
		IDCT4(int16_t, S_ADD, S_SUB, S_MUL, t[i], t[i + 1], t[i + 2], t[i + 3]);
		for (int x = 0; x < 4; x++)
			dst[(uint32_t)(i / 4) * stride + (uint32_t)x] = pixel(t[i + x]);
	}
}
#endif

/* The block into n x n pixels (8, or 4 for the half-size picture); b is all zero again afterwards. */
static inline void put_block(int16_t *b, int last, uint32_t n, uint8_t *dst, uint32_t stride)
{
	if (last == 0) {
		fill(dst, stride, n, pixel(b[0]));
		b[0] = 0;
		return;
	}
	if (n == 8)
		idct8(b, last, dst, stride);
	else
		idct4(b, dst, stride);
	clear(b);
}

/* One colour block pair (n x n each, rows of 8 bytes) into the NV12 colour plane at its own place: rx, ry = how many
 * pixels of the picture one colour sample covers (2, 2 = as NV12 has it). */
static void put_chroma(const uint8_t *u, const uint8_t *v, uint32_t n, uint32_t rx, uint32_t ry, uint8_t *dst, uint32_t stride)
{
	uint32_t rows = ry == 2 ? n : n / 2;
#if UH_NEON
	if (rx == 2 && n == 8) {
		for (uint32_t y = 0; y < rows; y++) {
			uint8x8x2_t p;
			if (ry == 2) {
				p.val[0] = vld1_u8(u + y * 8);
				p.val[1] = vld1_u8(v + y * 8);
			} else {
				p.val[0] = vrhadd_u8(vld1_u8(u + y * 16), vld1_u8(u + y * 16 + 8));
				p.val[1] = vrhadd_u8(vld1_u8(v + y * 16), vld1_u8(v + y * 16 + 8));
			}
			vst2_u8(dst + y * stride, p);
		}
		return;
	}
#endif
	for (uint32_t y = 0; y < rows; y++) {
		const uint8_t *u0 = u + (ry == 2 ? y : 2 * y) * 8, *u1 = ry == 2 ? u0 : u0 + 8;
		const uint8_t *v0 = v + (ry == 2 ? y : 2 * y) * 8, *v1 = ry == 2 ? v0 : v0 + 8;
		uint8_t *o = dst + y * stride;
		if (rx == 1) {
			for (uint32_t x = 0; x < n; x += 2, o += 2) {
				o[0] = (uint8_t)((u0[x] + u0[x + 1] + u1[x] + u1[x + 1] + 2) >> 2);
				o[1] = (uint8_t)((v0[x] + v0[x + 1] + v1[x] + v1[x + 1] + 2) >> 2);
			}
			continue;
		}
		for (uint32_t x = 0; x < n; x++)
			for (uint32_t twice = 0; twice < rx / 2; twice++, o += 2) {
				o[0] = (uint8_t)((u0[x] + u1[x] + 1) >> 1);
				o[1] = (uint8_t)((v0[x] + v1[x] + 1) >> 1);
			}
	}
}

/* ── The file's parts ────────────────────────────────────────────────────────────────────────────────────────── */
static int read_dqt(UhMjpeg *m, const uint8_t *p, size_t n)
{
	while (n) {
		uint32_t wide = p[0] >> 4, id = p[0] & 15u;
		size_t need = 1 + 64u * (wide + 1);
		if (wide > 1 || id > 3 || n < need)
			return UH_MJPEG_BAD;
		for (int k = 0; k < 64; k++) {
			uint32_t v = wide ? ((uint32_t)p[1 + 2 * k] << 8) | p[2 + 2 * k] : p[1 + k];
			m->quant[id][k] = (uint16_t)v;
		}
		m->have_quant[id] = 1;
		p += need;
		n -= need;
	}
	return UH_MJPEG_OK;
}

static int read_dht(UhMjpeg *m, const uint8_t *p, size_t n)
{
	while (n) {
		uint32_t cls = p[0] >> 4, id = p[0] & 15u;
		int total = 0;
		if (cls > 1 || id > 3 || n < 17)
			return UH_MJPEG_BAD;
		for (int i = 0; i < 16; i++)
			total += p[1 + i];
		if (total > 256 || n < 17u + (size_t)total)
			return UH_MJPEG_BAD;
		if (huff_build(&m->huff[cls][id], (int)cls, p + 1, p + 17, total))
			return UH_MJPEG_BAD;
		m->have_huff[cls][id] = 1;
		p += 17 + total;
		n -= 17u + (size_t)total;
	}
	return UH_MJPEG_OK;
}

static int read_sof(UhMjpeg *m, const uint8_t *p, size_t n, uint8_t *ids)
{
	if (n < 6 || p[0] != 8)
		return n < 6 ? UH_MJPEG_BAD : UH_MJPEG_UNSUPPORTED;
	m->jh = ((uint32_t)p[1] << 8) | p[2];
	m->jw = ((uint32_t)p[3] << 8) | p[4];
	m->ncomp = p[5];
	if (m->ncomp != 1 && m->ncomp != 3) {
		m->ncomp = 0;
		return UH_MJPEG_UNSUPPORTED;
	}
	if (n < 6u + 3u * (size_t)m->ncomp) {
		m->ncomp = 0;
		return UH_MJPEG_BAD;
	}
	for (int i = 0; i < m->ncomp; i++) {
		Comp *c = &m->comp[i];
		ids[i] = p[6 + 3 * i];
		c->hs = p[7 + 3 * i] >> 4;
		c->vs = p[7 + 3 * i] & 15u;
		c->tq = p[8 + 3 * i];
		if (!c->hs || !c->vs || c->hs > 4 || c->vs > 4 || c->tq > 3) {
			m->ncomp = 0;
			return UH_MJPEG_BAD;
		}
	}
	return UH_MJPEG_OK;
}

static int read_sos(UhMjpeg *m, const uint8_t *p, size_t n, const uint8_t *ids)
{
	if (!m->ncomp || n < 1 || n < 4u + 2u * (size_t)p[0])
		return UH_MJPEG_BAD;
	if (p[0] != m->ncomp)
		return UH_MJPEG_UNSUPPORTED; /* the colours in passes of their own */
	for (int i = 0; i < m->ncomp; i++) {
		Comp *c = &m->comp[i];
		if (p[1 + 2 * i] != ids[i])
			return UH_MJPEG_UNSUPPORTED;
		c->td = p[2 + 2 * i] >> 4;
		c->ta = p[2 + 2 * i] & 15u;
		if (c->td > 3 || c->ta > 3 || !m->have_quant[c->tq])
			return UH_MJPEG_BAD;
		for (int ac = 0; ac < 2; ac++) {
			int id = ac ? c->ta : c->td;
			if (m->have_huff[ac][id])
				continue;
			if (id > 1 || huff_std(&m->huff[ac][id], ac, id))
				return UH_MJPEG_BAD;
			m->have_huff[ac][id] = 1;
		}
	}
	return UH_MJPEG_OK;
}

/* The coded bits up to the next restart marker or the end, without the stuffing, into m->bits (+ PAD zeros). Returns
 * how many bytes; *pp goes on past the marker, *mark = 0xD0…0xD7, 0 = no more after this. */
static size_t next_segment(UhMjpeg *m, const uint8_t **pp, const uint8_t *end, uint8_t *mark)
{
	const uint8_t *p = *pp;
	uint8_t *o = m->bits;
	*mark = 0;
	while (p < end) {
		const uint8_t *ff = memchr(p, 0xFF, (size_t)(end - p));
		size_t n = (size_t)((ff ? ff : end) - p);
		memcpy(o, p, n);
		o += n;
		p += n;
		if (!ff || p + 1 >= end) {
			p = end;
			break;
		}
		if (p[1] == 0) {
			*o++ = 0xFF;
			p += 2;
		} else if (p[1] == 0xFF) {
			p++;
		} else {
			if (p[1] >= 0xD0 && p[1] <= 0xD7) {
				*mark = p[1];
				p += 2;
			} else {
				p = end;
			}
			break;
		}
	}
	*pp = p;
	memset(o, 0, PAD);
	return (size_t)(o - m->bits);
}

/* Memory for the coded bits and the picture (whole blocks of w x h). */
static int make_room(UhMjpeg *m, size_t len, uint32_t w, uint32_t h)
{
	size_t need = (size_t)w * h * 3 / 2;
	uint32_t gray = m->ncomp == 1;
	if (len + PAD > m->bits_cap) {
		size_t cap = len + len / 4 + PAD;
		free(m->bits);
		m->bits_cap = 0;
		m->bits = malloc(cap);
		if (!m->bits)
			return -1;
		m->bits_cap = cap;
	}
	if (m->pic && m->pic_w == w && m->pic_h == h && m->pic_gray == gray)
		return 0;
	if (need > m->pic_cap) {
		free(m->pic);
		m->pic_cap = 0;
		m->pic_w = m->pic_h = 0;
		m->pic = malloc(need);
		if (!m->pic)
			return -1;
		m->pic_cap = need;
	}
	memset(m->pic, 16, (size_t)w * h);
	memset(m->pic + (size_t)w * h, 0x80, (size_t)w * h / 2);
	m->pic_w = w;
	m->pic_h = h;
	m->pic_gray = gray;
	return 0;
}

/* The coded picture → m->pic. Returns the whole blocks (MCU) that did not come. */
static uint32_t read_picture(UhMjpeg *m, const uint8_t *p, const uint8_t *end, uint32_t mcux, uint32_t mcuy, uint32_t hmax,
	uint32_t vmax, int half)
{
	const uint32_t n = half ? 4 : 8, total = mcux * mcuy, stride = m->pic_w;
	uint8_t *uvp = m->pic + (size_t)stride * m->pic_h;
	uint32_t at = 0, good = 0, expect = 0;
	int16_t block[64] __attribute__((aligned(16)));
	uint8_t ctmp[2][4][64]; /* Cb, Cr: at most 2x2 blocks each */
	memset(block, 0, sizeof(block));
	while (at < total) {
		uint8_t mark;
		uint32_t bits = (uint32_t)next_segment(m, &p, end, &mark) * 8u, pos = 0;
		uint32_t stop = m->restart && m->restart < total - at ? at + m->restart : total;
		uint32_t mx = at % mcux, my = at / mcux;
		for (int c = 0; c < m->ncomp; c++)
			m->comp[c].pred = 0;
		for (uint32_t i = at; i < stop; i++) {
			int bad = 0;
			for (int c = 0; c < m->ncomp && !bad; c++) {
				Comp *cp = &m->comp[c];
				const Huff *dc = &m->huff[0][cp->td], *ac = &m->huff[1][cp->ta];
				const int32_t *q = m->scaled[c];
				const int dc_add = c ? DC_ADD_C : DC_ADD_Y;
				for (uint32_t b = 0; b < (uint32_t)cp->hs * cp->vs; b++) {
					uint32_t bx = b % cp->hs, by = b / cp->hs;
					int last = read_block(m->bits, &pos, dc, ac, q, dc_add, &cp->pred, block);
					if (UNLIKELY(last < 0 || pos > bits)) {
						memset(block, 0, sizeof(block));
						bad = 1;
						break;
					}
					if (c == 0)
						put_block(block, last, n,
							m->pic + (size_t)(my * cp->vs + by) * n * stride + (mx * cp->hs + bx) * n, stride);
					else
						put_block(block, last, n, ctmp[c - 1][b], 8);
				}
			}
			if (bad)
				break;
			if (m->ncomp == 3) {
				const Comp *cp = &m->comp[1];
				uint32_t rx = hmax / cp->hs, ry = vmax / cp->vs;
				for (uint32_t b = 0; b < (uint32_t)cp->hs * cp->vs; b++) {
					uint32_t x = (mx * cp->hs + b % cp->hs) * n * rx, y = (my * cp->vs + b / cp->hs) * n * ry / 2;
					put_chroma(ctmp[0][b], ctmp[1][b], n, rx, ry, uvp + (size_t)y * stride + x, stride);
				}
			}
			good++;
			if (++mx == mcux) {
				mx = 0;
				my++;
			}
		}
		at = stop;
		if (!mark || !m->restart)
			break;
		/* restart markers count 0…7: some lost with their blocks = go on at the right place */
		at += ((mark - 0xD0u - expect) & 7u) * m->restart;
		expect = (mark - 0xD0u + 1u) & 7u;
	}
	return total - good;
}

UhMjpeg *uh_mjpeg_new(void)
{
	return calloc(1, sizeof(UhMjpeg));
}

void uh_mjpeg_free(UhMjpeg *m)
{
	if (!m)
		return;
	free(m->bits);
	free(m->pic);
	free(m);
}

int uh_mjpeg_decode(UhMjpeg *m, const uint8_t *jpg, size_t len, uint32_t w, uint32_t h, int half, UhMjpegPic *out)
{
	const uint8_t *p = jpg, *end = jpg + len;
	uint8_t ids[3] = {0, 0, 0};
	uint32_t hmax = 1, vmax = 1, mcux, mcuy, missing, n = half ? 4 : 8;
	int r;

	memset(out, 0, sizeof(*out));
	if (!m || !jpg || w < 16 || h < 16 || w > UH_MJPEG_MAX_W || h > UH_MJPEG_MAX_H)
		return UH_MJPEG_BAD;
	if (len < 4 || len > (size_t)UH_MJPEG_MAX_W * UH_MJPEG_MAX_H * 2 || p[0] != 0xFF || p[1] != 0xD8)
		return UH_MJPEG_BAD;
	p += 2;
	m->ncomp = 0;
	m->restart = 0;
	memset(m->have_huff, 0, sizeof(m->have_huff));
	memset(m->have_quant, 0, sizeof(m->have_quant));
	for (;;) {
		uint8_t mark;
		size_t n_seg;
		while (p < end && *p != 0xFF) /* bytes between the parts: skipped */
			p++;
		while (p < end && *p == 0xFF)
			p++;
		if (p >= end)
			return UH_MJPEG_CUT;
		mark = *p++;
		if (mark == 0 || mark == 0x01 || (mark >= 0xD0 && mark <= 0xD8))
			continue;
		if (mark == 0xD9)
			return UH_MJPEG_CUT;
		if (end - p < 2)
			return UH_MJPEG_CUT;
		n_seg = ((size_t)p[0] << 8) | p[1];
		if (n_seg < 2)
			return UH_MJPEG_BAD;
		if ((size_t)(end - p) < n_seg)
			return UH_MJPEG_CUT;
		r = UH_MJPEG_OK;
		if (mark == 0xDB)
			r = read_dqt(m, p + 2, n_seg - 2);
		else if (mark == 0xC4)
			r = read_dht(m, p + 2, n_seg - 2);
		else if (mark == 0xC0 || mark == 0xC1)
			r = m->ncomp ? UH_MJPEG_BAD : read_sof(m, p + 2, n_seg - 2, ids);
		else if (mark >= 0xC2 && mark <= 0xCF)
			r = UH_MJPEG_UNSUPPORTED; /* progressive, lossless, arithmetic */
		else if (mark == 0xDD)
			m->restart = n_seg >= 4 ? ((uint32_t)p[2] << 8) | p[3] : 0;
		else if (mark == 0xDA) {
			r = read_sos(m, p + 2, n_seg - 2, ids);
			if (r == UH_MJPEG_OK) {
				p += n_seg;
				break;
			}
		}
		if (r != UH_MJPEG_OK)
			return r;
		p += n_seg;
	}
	/* the size agreed with the device: anything else is a broken header (whole blocks may add up to 15) */
	if (m->jw < w || m->jw >= w + 16 || m->jh < h || m->jh >= h + 16)
		return UH_MJPEG_BAD;
	if (m->ncomp == 1) {
		m->comp[0].hs = m->comp[0].vs = 1; /* one component: its factors mean nothing */
	} else {
		const Comp *c = m->comp;
		hmax = c[0].hs;
		vmax = c[0].vs;
		if (c[1].hs != c[2].hs || c[1].vs != c[2].vs || hmax == 3 || vmax > 2 || c[1].hs > 2 || c[1].vs > 2 ||
		    hmax % c[1].hs || vmax % c[1].vs)
			return UH_MJPEG_UNSUPPORTED;
	}
	mcux = (m->jw + 8 * hmax - 1) / (8 * hmax);
	mcuy = (m->jh + 8 * vmax - 1) / (8 * vmax);
	/* an even number of rows and columns in both planes, whatever the blocks are */
	if (make_room(m, (size_t)(end - p), (mcux * hmax * n + 15u) & ~15u, (mcuy * vmax * n + 15u) & ~15u))
		return UH_MJPEG_MEMORY;
	for (int c = 0; c < m->ncomp; c++)
		scale_quant(m->scaled[c], m->quant[m->comp[c].tq], half, c ? RANGE_C : RANGE_Y);
	missing = read_picture(m, p, end, mcux, mcuy, hmax, vmax, half);
	if (missing * 16u > mcux * mcuy)
		return UH_MJPEG_CUT; /* more than 1/16 is not there: the picture before stays on the screen */
	out->y = m->pic;
	out->uv = m->pic + (size_t)m->pic_w * m->pic_h;
	out->stride = m->pic_w;
	out->w = half ? w / 2 : w;
	out->h = half ? h / 2 : h;
	out->patched = missing;
	return UH_MJPEG_OK;
}

/* ── What the CPU can carry ──────────────────────────────────────────────────────────────────────────────────── */
void uh_mjpeg_gov_start(UhMjpegGov *g)
{
	memset(g, 0, sizeof(*g));
	g->fps = UH_MJPEG_FPS_START;
	g->others = -1;
	g->wait = UH_MJPEG_UP_FIRST_S;
}

int uh_heat_level(int was, int temp)
{
	static const int AT[4] = {0, UH_MJPEG_WARM_C, UH_MJPEG_HOT_C, UH_MJPEG_STOP_C};
	if (temp <= 0)
		return was;
	while (was < 3 && temp >= AT[was + 1])
		was++;
	while (was > 0 && temp <= AT[was] - UH_MJPEG_BACK_C)
		was--;
	return was;
}

uint32_t uh_heat_raw_fps(int level, uint32_t want)
{
	if (level >= 3)
		return 0;
	return level == 2 && want > UH_MJPEG_HOT_FPS ? UH_MJPEG_HOT_FPS : want;
}

/* Steady by design (bench 2.1.49: 747 changes of rate and bitrate in 43 min, the picture jerked; the camera's own
 * service programs load the core in bursts every second). The rest of the core is taken smoothed over some seconds;
 * the rate moves only by a real step (UH_MJPEG_BAND_*), down after the lower level held UH_MJPEG_DOWN_S looks, up
 * after the higher one held UH_MJPEG_UP_S. At once, as before: a core that is full (two looks), the heat's levels,
 * a preset or link that wants fewer. The decoding thread is niced: the main video has the core first in every one of
 * these seconds anyway, so UH_MJPEG_FPS_MIN pictures go on whatever the load is.
 *
 * Judged by now, not by a minute ago (owner 2026-12-24; bench 2.1.50): once the load it fell for is gone
 * (UH_MJPEG_GONE % less: the start, a link that came back), nothing of it is remembered and the way up is quick. The
 * way up is careful only while the others' load stays as it was, so that our own pictures would fill the core again. */
static uint32_t band_down(uint32_t fps)
{
	return fps / 8 > UH_MJPEG_BAND_MIN ? fps / 8 : UH_MJPEG_BAND_MIN;
}

static uint32_t band_up(uint32_t fps)
{
	return fps < 12 ? 3 : fps / 4;
}

/* The busiest of the last seconds. */
static double busiest(const UhMjpegGov *g)
{
	int n = g->wait > UH_MJPEG_UP_FIRST_S ? UH_MJPEG_PEAK_S : UH_MJPEG_PEAK_FIRST_S;
	double most = 0;
	for (int i = 0; i < n && i < g->late_n; i++) {
		double v = g->late[(g->late_at + UH_MJPEG_PEAK_S - 1 - i) % UH_MJPEG_PEAK_S];
		most = v > most ? v : most;
	}
	return most;
}

static void gov_step(UhMjpegGov *g, const UhMjpegLook *l)
{
	static const uint32_t HEAT_FPS[4] = {1000, UH_MJPEG_WARM_FPS, UH_MJPEG_HOT_FPS, 0};
	double carry = 1000, up = 1000;
	uint32_t cap, least, target, room, step;
	int full_now = 0;

	if (l->tried) {
		double ms = (double)l->cpu_ms / l->tried;
		g->ms = ms > g->ms ? ms : (g->ms * 3 + ms) / 4; /* a dearer scene counts at once, a cheaper one slowly */
	}
	if (l->busy >= 0) {
		double now = l->busy - 100.0 * l->cpu_ms / l->ms;
		if (now < 0)
			now = 0;
		/* a core full for two looks counts as it is; anything else is one of the last seconds, an eighth of the sum
		 * (a quarter on the quick way up) */
		full_now = l->busy >= 97 && g->full;
		g->others = g->others < 0 || full_now ? now
			: g->others + (now - g->others) / (now < g->others && g->wait == UH_MJPEG_UP_FIRST_S ? 4 : 8);
		g->late[g->late_at] = (float)now;
		g->late_at = (g->late_at + 1) % UH_MJPEG_PEAK_S;
		if (g->late_n < UH_MJPEG_PEAK_S)
			g->late_n++;
		g->peak = busiest(g); /* the way up stops where such a second would fill the core */
		g->full = l->busy >= 97;
		if (g->wait > UH_MJPEG_UP_FIRST_S && g->others <= g->fell - UH_MJPEG_GONE) {
			g->wait = UH_MJPEG_UP_FIRST_S; /* the load we fell for is gone: it was somebody else's */
			g->top = 0;
			g->peak = busiest(g);
		}
	}
	if (g->ms > 0 && g->others >= 0) {
		carry = (UH_MJPEG_BUSY_MAX - g->others) * 10.0 / g->ms;
		up = (UH_MJPEG_PEAK_MAX - g->peak) * 10.0 / g->ms;
	}
	g->heat = uh_heat_level(g->heat, l->temp);
	cap = HEAT_FPS[g->heat] < l->want ? HEAT_FPS[g->heat] : l->want;
	least = cap < UH_MJPEG_FPS_MIN ? cap : UH_MJPEG_FPS_MIN;
	target = carry <= 0 ? 0 : (carry < cap ? (uint32_t)carry : cap);
	if (target < least)
		target = least; /* never none for the processor's sake */
	g->why = target >= l->want ? UH_MJPEG_FREE : (target < cap ? UH_MJPEG_CPU : UH_MJPEG_HEAT);
	if (g->fps > cap) { /* the heat, the preset or the link want fewer: at once */
		if (g->fps > l->want && l->want <= HEAT_FPS[g->heat] && !g->kept)
			g->kept = g->fps; /* (not the processor's doing: it could carry this) */
		g->fps = cap;
		g->good = g->low = 0;
	}
	if (target < g->fps) {
		g->good = 0;
		/* at once: a full core. Else only a real step that held */
		if (!full_now) {
			if (g->fps - target < band_down(g->fps)) {
				g->low = 0;
				return;
			}
			if (++g->low < UH_MJPEG_DOWN_S)
				return;
		}
		g->low = 0;
		g->wait = UH_MJPEG_UP_S; /* it was too much: the way up is slow while the others' load stays like this */
		g->fell = g->others;
		if (full_now && g->fps > UH_MJPEG_FPS_MIN) { /* …and ends under the rate that filled the core, for a while */
			g->top = g->fps - band_up(g->fps);
			g->top_age = 0;
		}
		g->kept = 0;
		g->fps = target;
		return;
	}
	g->low = 0;
	room = up <= 0 ? 0 : (up < target ? (uint32_t)up : target); /* the way up: with the busiest second in mind */
	if (g->top && ++g->top_age >= UH_MJPEG_TOP_S) {
		g->top += band_up(g->top); /* tried a step higher again now and then… */
		if (g->top > 60)
			g->top = 0; /* …until it is no ceiling any more */
		g->top_age = 0;
	}
	if (g->top && room > g->top && g->top < cap)
		room = g->top > g->fps ? g->top : g->fps;
	if (g->kept && l->want > g->fps) { /* the link or the preset wants more again */
		uint32_t back = g->kept < room ? g->kept : room;
		if (l->want >= g->kept)
			g->kept = 0;
		if (back > g->fps) {
			g->fps = back;
			g->good = 0;
			return;
		}
	}
	if (g->fps < least) { /* the overheated chip has cooled down */
		g->fps = least;
		g->good = 0;
		return;
	}
	if (room <= g->fps) {
		g->good = 0;
		return;
	}
	target = room;
	if (target < cap && target - g->fps < band_up(g->fps)) {
		g->good = 0; /* not a step's worth of room */
		return;
	}
	if (++g->good < g->wait)
		return;
	g->good = 0;
	step = band_up(g->fps);
	if (g->wait == UH_MJPEG_UP_FIRST_S && step < g->fps)
		step = g->fps;
	g->fps = target < g->fps + step ? target : g->fps + step;
}

void uh_mjpeg_gov_look(UhMjpegGov *g, const UhMjpegLook *l)
{
	if (!l->ms)
		return;
	gov_step(g, l);
	if (g->fps >= l->want)
		g->why = UH_MJPEG_FREE; /* a step not taken: nothing holds it under the wanted */
}

uint32_t uh_mjpeg_even_fps(uint32_t src_fps, uint32_t fps)
{
	uint32_t n;
	if (!src_fps || !fps || fps >= src_fps)
		return fps;
	n = (src_fps + fps - 1) / fps; /* every nth picture… */
	return (src_fps + n - 1) / n;  /* …asked a little faster than it comes: none is missed for a hair's breadth */
}
