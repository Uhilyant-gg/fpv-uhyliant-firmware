/* A small baseline JPEG writer for the tests of uh_mjpeg_core (never in the image): any colour layout USB cameras
 * use, restart markers, with or without the Huffman tables in the file. */
#ifndef UH_JPEG_ENC_H
#define UH_JPEG_ENC_H

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
	uint32_t w, h;
	int quality;         /* 1…100 */
	int hs, vs;          /* the luma's factors; the colour's are chs x cvs */
	int chs, cvs;
	int gray;
	uint32_t restart;    /* blocks between restart markers, 0 = none */
	int no_dht;          /* the standard tables left out, as many USB cameras do */
	int no_eoi;
	uint32_t extra_h;    /* the header says this many rows more than h (1080 → 1088) */
} JpegOpt;

typedef struct {
	uint8_t *d;
	size_t n, cap;
	uint32_t acc;
	int bits;
} JpegOut;

static const uint8_t JE_ZZ[64] = {0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34,
	27, 20, 13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38,
	31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
static const uint8_t JE_QY[64] = {16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57,
	69, 56, 14, 17, 22, 29, 51, 87, 80, 62, 18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92, 49, 64,
	78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};
static const uint8_t JE_QC[64] = {17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99,
	99, 99, 47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99};
/* ITU T.81 annex K, typed in here on their own: a slip in the decoder's copy shows */
static const uint8_t JE_DCN[2][16] = {
	{0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0}, {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0}};
static const uint8_t JE_ACN[2][16] = {{0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d},
	{0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77}};
static const char *const JE_ACS[2] = {
	"01020300041105122131410613516107227114328191a1082342b1c11552d1f02433627282090a161718191a25262728292a3435363738"
	"393a434445464748494a535455565758595a636465666768696a737475767778797a838485868788898a92939495969798999aa2a3a4a5"
	"a6a7a8a9aab2b3b4b5b6b7b8b9bac2c3c4c5c6c7c8c9cad2d3d4d5d6d7d8d9dae1e2e3e4e5e6e7e8e9eaf1f2f3f4f5f6f7f8f9fa",
	"0001020311040521310612415107617113223281081442"
	"91a1b1c109233352f0156272d10a162434e125f11718191a262728292a35363738393a434445464748494a535455565758595a63646566"
	"6768696a737475767778797a82838485868788898a92939495969798999aa2a3a4a5a6a7a8a9aab2b3b4b5b6b7b8b9bac2c3c4c5c6c7c8"
	"c9cad2d3d4d5d6d7d8d9dae2e3e4e5e6e7e8e9eaf2f3f4f5f6f7f8f9fa"};

static void je_byte(JpegOut *o, int v)
{
	if (o->n == o->cap) {
		o->cap = o->cap ? o->cap * 2 : 65536;
		o->d = realloc(o->d, o->cap);
	}
	o->d[o->n++] = (uint8_t)v;
}
static void je_word(JpegOut *o, int v)
{
	je_byte(o, v >> 8);
	je_byte(o, v & 255);
}
static void je_bits(JpegOut *o, uint32_t v, int n)
{
	while (n--) {
		o->acc = (o->acc << 1) | ((v >> n) & 1u);
		if (++o->bits == 8) {
			je_byte(o, (int)(o->acc & 255u));
			if ((o->acc & 255u) == 255u)
				je_byte(o, 0);
			o->bits = 0;
			o->acc = 0;
		}
	}
}
static void je_flush(JpegOut *o)
{
	while (o->bits)
		je_bits(o, 1, 1);
}

typedef struct {
	uint16_t code[256];
	uint8_t len[256];
	uint8_t sym[256];
	int n;
} JeHuff;

static void je_huff(JeHuff *h, int ac, int chroma)
{
	const uint8_t *count = ac ? JE_ACN[chroma] : JE_DCN[chroma];
	uint32_t code = 0;
	memset(h, 0, sizeof(*h));
	for (int l = 1; l <= 16; l++, code <<= 1)
		for (int i = 0; i < count[l - 1]; i++, code++) {
			int s = h->n;
			if (ac) {
				const char *x = JE_ACS[chroma] + 2 * h->n;
				s = (x[0] <= '9' ? x[0] - '0' : x[0] - 'a' + 10) * 16 + (x[1] <= '9' ? x[1] - '0' : x[1] - 'a' + 10);
			}
			h->sym[h->n++] = (uint8_t)s;
			h->code[s] = (uint16_t)code;
			h->len[s] = (uint8_t)l;
		}
}

static void je_put(JpegOut *o, const JeHuff *h, int s)
{
	je_bits(o, h->code[s], h->len[s]);
}

/* 8x8 samples (level shifted) → quantized, coded */
static void je_block(JpegOut *o, const float *px, const uint16_t *q, int *pred, const JeHuff *dc, const JeHuff *ac)
{
	static float C[8][8];
	float t[64], f[64];
	int z[64], run = 0, v, s;
	if (C[0][0] == 0)
		for (int u = 0; u < 8; u++)
			for (int x = 0; x < 8; x++)
				C[u][x] = (u ? 0.5f : 0.35355339f) * cosf((2 * x + 1) * u * 3.14159265f / 16);
	for (int y = 0; y < 8; y++)
		for (int u = 0; u < 8; u++) {
			t[y * 8 + u] = 0;
			for (int x = 0; x < 8; x++)
				t[y * 8 + u] += C[u][x] * px[y * 8 + x];
		}
	for (int u = 0; u < 8; u++)
		for (int x = 0; x < 8; x++) {
			f[u * 8 + x] = 0;
			for (int y = 0; y < 8; y++)
				f[u * 8 + x] += C[u][y] * t[y * 8 + x];
		}
	for (int k = 0; k < 64; k++)
		z[k] = (int)lrintf(f[JE_ZZ[k]] / q[k]);
	v = z[0] - *pred;
	*pred = z[0];
	for (s = 0; (v < 0 ? -v : v) >> s; s++)
		;
	je_put(o, dc, s);
	je_bits(o, (uint32_t)(v < 0 ? v + (1 << s) - 1 : v), s);
	for (int k = 1; k < 64; k++) {
		v = z[k];
		if (!v) {
			run++;
			continue;
		}
		for (; run > 15; run -= 16)
			je_put(o, ac, 0xF0);
		for (s = 0; (v < 0 ? -v : v) >> s; s++)
			;
		je_put(o, ac, run * 16 + s);
		je_bits(o, (uint32_t)(v < 0 ? v + (1 << s) - 1 : v), s);
		run = 0;
	}
	if (run)
		je_put(o, ac, 0);
}

static float je_mean(const uint8_t *p, uint32_t w, uint32_t h, uint32_t x, uint32_t y, uint32_t rx, uint32_t ry)
{
	uint32_t sum = 0;
	for (uint32_t j = 0; j < ry; j++)
		for (uint32_t i = 0; i < rx; i++) {
			uint32_t px = x * rx + i, py = y * ry + j;
			sum += p[(py < h ? py : h - 1) * w + (px < w ? px : w - 1)];
		}
	return (float)sum / (float)(rx * ry) - 128.0f;
}

/* ycc: three full-size planes, w x h each. The caller frees the result. */
static uint8_t *jpeg_write(const uint8_t *const ycc[3], const JpegOpt *opt, size_t *len)
{
	JpegOut o = {0};
	JeHuff dc[2], ac[2];
	uint16_t q[2][64];
	int s = opt->quality < 50 ? 5000 / opt->quality : 200 - 2 * opt->quality, nc = opt->gray ? 1 : 3, pred[3] = {0, 0, 0};
	int hs = opt->gray ? 1 : opt->hs, vs = opt->gray ? 1 : opt->vs;
	uint32_t H = opt->h + opt->extra_h, mx = (opt->w + 8 * (uint32_t)hs - 1) / (8 * (uint32_t)hs);
	uint32_t my = (H + 8 * (uint32_t)vs - 1) / (8 * (uint32_t)vs), done = 0;
	for (int c = 0; c < 2; c++) {
		je_huff(&dc[c], 0, c);
		je_huff(&ac[c], 1, c);
		for (int k = 0; k < 64; k++) {
			int v = ((c ? JE_QC : JE_QY)[JE_ZZ[k]] * s + 50) / 100;
			q[c][k] = (uint16_t)(v < 1 ? 1 : (v > 255 ? 255 : v));
		}
	}
	je_word(&o, 0xFFD8);
	for (int c = 0; c < (nc > 1 ? 2 : 1); c++) {
		je_word(&o, 0xFFDB);
		je_word(&o, 67);
		je_byte(&o, c);
		for (int k = 0; k < 64; k++)
			je_byte(&o, q[c][k]);
	}
	je_word(&o, 0xFFC0);
	je_word(&o, 8 + 3 * nc);
	je_byte(&o, 8);
	je_word(&o, (int)H);
	je_word(&o, (int)opt->w);
	je_byte(&o, nc);
	for (int c = 0; c < nc; c++) {
		je_byte(&o, c + 1);
		je_byte(&o, c ? opt->chs * 16 + opt->cvs : hs * 16 + vs);
		je_byte(&o, c ? 1 : 0);
	}
	if (!opt->no_dht)
		for (int c = 0; c < (nc > 1 ? 2 : 1); c++)
			for (int a = 0; a < 2; a++) {
				const JeHuff *h = a ? &ac[c] : &dc[c];
				je_word(&o, 0xFFC4);
				je_word(&o, 19 + h->n);
				je_byte(&o, a * 16 + c);
				for (int i = 0; i < 16; i++)
					je_byte(&o, (a ? JE_ACN : JE_DCN)[c][i]);
				for (int i = 0; i < h->n; i++)
					je_byte(&o, h->sym[i]);
			}
	if (opt->restart) {
		je_word(&o, 0xFFDD);
		je_word(&o, 4);
		je_word(&o, (int)opt->restart);
	}
	je_word(&o, 0xFFDA);
	je_word(&o, 6 + 2 * nc);
	je_byte(&o, nc);
	for (int c = 0; c < nc; c++) {
		je_byte(&o, c + 1);
		je_byte(&o, c ? 0x11 : 0);
	}
	je_byte(&o, 0);
	je_byte(&o, 63);
	je_byte(&o, 0);
	for (uint32_t m = 0; m < mx * my; m++) {
		if (opt->restart && m && m % opt->restart == 0) {
			je_flush(&o);
			je_word(&o, 0xFFD0 + (int)(done++ & 7u));
			pred[0] = pred[1] = pred[2] = 0;
		}
		for (int c = 0; c < nc; c++) {
			uint32_t ch = c ? (uint32_t)opt->chs : (uint32_t)hs, cv = c ? (uint32_t)opt->cvs : (uint32_t)vs;
			uint32_t rx = (uint32_t)hs / ch, ry = (uint32_t)vs / cv;
			for (uint32_t b = 0; b < ch * cv; b++) {
				float px[64];
				uint32_t bx = ((m % mx) * ch + b % ch) * 8, by = ((m / mx) * cv + b / ch) * 8;
				for (uint32_t i = 0; i < 64; i++)
					px[i] = je_mean(ycc[c], opt->w, opt->h, bx + i % 8, by + i / 8, rx, ry);
				je_block(&o, px, q[c ? 1 : 0], &pred[c], &dc[c ? 1 : 0], &ac[c ? 1 : 0]);
			}
		}
	}
	je_flush(&o);
	if (!opt->no_eoi)
		je_word(&o, 0xFFD9);
	*len = o.n;
	return o.d;
}

/* A made-up scene seen by a thermal core: a warm horizon, a few hot things with sharp edges, the sensor's noise and its
 * fixed columns; colour = 0: white-hot (no colour), 1: a palette. */
static void scene(uint8_t *ycc[3], uint32_t w, uint32_t h, int noise, int colour)
{
	uint32_t r = 7;
	for (uint32_t y = 0; y < h; y++)
		for (uint32_t x = 0; x < w; x++) {
			float fx = (float)x / (float)w, fy = (float)y / (float)h;
			float v = 70 + 60 * fy + 18 * sinf(fx * 21 + fy * 7) + 10 * sinf(fy * 55 + 3 * sinf(fx * 30));
			if (fy > 0.55f && ((x / (w / 16)) & 1u) && fy < 0.8f)
				v += 45; /* houses, trees */
			if ((fx - 0.3f) * (fx - 0.3f) + (fy - 0.4f) * (fy - 0.4f) < 0.004f)
				v = 225; /* something hot */
			v += (float)((x * 7919u) % 5u) - 2.0f;
			r = r * 1664525u + 1013904223u;
			v += (float)((int)(r >> 24) - 128) * (float)noise / 128.0f;
			v = v < 0 ? 0 : (v > 255 ? 255 : v);
			ycc[0][y * w + x] = (uint8_t)v;
			ycc[1][y * w + x] = (uint8_t)(colour ? 128 + (128 - v) * 0.4f : 128);
			ycc[2][y * w + x] = (uint8_t)(colour ? 128 + (v - 100) * 0.4f : 128);
		}
}
#endif
