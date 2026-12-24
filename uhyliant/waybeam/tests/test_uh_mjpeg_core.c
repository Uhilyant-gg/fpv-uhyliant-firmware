/* Host tests of uh_mjpeg_core: a USB camera's MJPG into NV12, on whole, cut, bent and random data, and how many
 * pictures the CPU is given. Run with the address and undefined-behaviour sanitizers in CI; under qemu (the camera's
 * Cortex-A7) every picture is decoded twice, by the NEON rows and by the plain C (UH_MJPEG_TWIN): the same bytes.
 *
 *   test_uh_mjpeg_core                            all of it
 *   test_uh_mjpeg_core <rounds> <seed>            …with more broken pictures, others than usual
 *   test_uh_mjpeg_core <jpg> <ppm> <w> <h> <half> <dB>   a JPEG libjpeg wrote, against the picture libjpeg makes */
#include "uh_mjpeg_core.h"
#include "uh_jpeg_enc.h"

#include <stdio.h>

static int failures;
#define CHECK(c, ...)                                                                                                  \
	do {                                                                                                           \
		if (!(c)) {                                                                                             \
			failures++;                                                                                     \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                             \
			fprintf(stderr, __VA_ARGS__);                                                                   \
			fprintf(stderr, "\n");                                                                          \
		}                                                                                                      \
	} while (0)

#ifdef UH_MJPEG_TWIN
UhMjpeg *plain_new(void);
void plain_free(UhMjpeg *m);
int plain_decode(UhMjpeg *m, const uint8_t *jpg, size_t len, uint32_t w, uint32_t h, int half, UhMjpegPic *out);
static UhMjpeg *twin;
#endif

/* Everything goes through here: the file in a buffer of exactly its size (a read past the end is caught). */
static int decode(UhMjpeg *m, const uint8_t *jpg, size_t len, uint32_t w, uint32_t h, int half, UhMjpegPic *out)
{
	uint8_t *exact = malloc(len ? len : 1);
	int r;
	memcpy(exact, jpg, len);
	r = uh_mjpeg_decode(m, exact, len, w, h, half, out);
#ifdef UH_MJPEG_TWIN
	{
		UhMjpegPic p;
		int r2 = plain_decode(twin, exact, len, w, h, half, &p);
		CHECK(r == r2 && out->w == p.w && out->patched == p.patched, "NEON %d, C %d", r, r2);
		if (r == UH_MJPEG_OK && r2 == UH_MJPEG_OK)
			for (uint32_t y = 0; y < p.h; y++)
				if (memcmp(out->y + y * out->stride, p.y + y * p.stride, p.w) ||
				    (y < p.h / 2 && memcmp(out->uv + y * out->stride, p.uv + y * p.stride, p.w & ~1u))) {
					CHECK(0, "NEON and C differ in row %u", y);
					break;
				}
	}
#endif
	if (r == UH_MJPEG_OK) { /* every byte given out can be read */
		uint32_t sum = 0;
		for (uint32_t y = 0; y < out->h; y++)
			sum += out->y[y * out->stride + out->w - 1];
		for (uint32_t y = 0; y < out->h / 2; y++)
			sum += out->uv[y * out->stride + (out->w & ~1u) - 1];
		CHECK(sum != 1, "never");
	}
	free(exact);
	return r;
}

/* What a value 0…255 of a JPEG is in the stream: 16…235, colours 16…240 around 128. */
static double limited(double v, int colour)
{
	return colour ? 128 + (v - 128) * 224 / 255 : 16 + v * 219 / 255;
}

/* How close a plane of the picture (every = 2: a colour's) is to what the camera saw (dB); step = pixels of the scene
 * to one of the plane. */
static double close_to(const uint8_t *got, uint32_t stride, uint32_t every, const uint8_t *want, uint32_t w, uint32_t h,
	uint32_t step)
{
	double e = 0;
	uint32_t n = 0;
	for (uint32_t y = 0; y + step <= h; y += step)
		for (uint32_t x = 0; x + step <= w; x += step, n++) {
			double s = 0, d;
			for (uint32_t j = 0; j < step; j++)
				for (uint32_t i = 0; i < step; i++)
					s += want[(y + j) * w + x + i];
			d = limited(s / (step * step), every == 2) - got[y / step * stride + x / step * every];
			e += d * d;
		}
	return e == 0 ? 99 : 10 * log10(65025.0 * n / e);
}

static uint8_t *planes[3];
static void see(uint32_t w, uint32_t h, int noise, int colour)
{
	for (int i = 0; i < 3; i++) {
		free(planes[i]);
		planes[i] = malloc((size_t)w * h);
	}
	scene(planes, w, h, noise, colour);
}
static uint8_t *write_it(const JpegOpt *o, size_t *len)
{
	return jpeg_write((const uint8_t *const *)planes, o, len);
}

static void test_every_layout(UhMjpeg *m)
{
	/* what USB cameras send: 4:2:0, 4:2:2 (most webcams), 4:4:4, 4:4:0, 4:1:1, 4:2:2 written as 2x2 + 1x2, no colour */
	static const int L[][5] = {{2, 2, 1, 1, 0}, {2, 1, 1, 1, 0}, {1, 1, 1, 1, 0}, {1, 2, 1, 1, 0}, {4, 1, 1, 1, 0},
		{2, 2, 1, 2, 0}, {2, 2, 2, 1, 0}, {1, 1, 1, 1, 1}};
	static const uint32_t S[][2] = {{640, 512}, {384, 288}, {250, 188}, {72, 56}};
	for (size_t s = 0; s < sizeof(S) / sizeof(S[0]); s++)
		for (size_t i = 0; i < sizeof(L) / sizeof(L[0]); i++)
			for (int half = 0; half < 2; half++) {
				JpegOpt o = {.w = S[s][0], .h = S[s][1], .quality = 85, .hs = L[i][0], .vs = L[i][1],
					.chs = L[i][2], .cvs = L[i][3], .gray = L[i][4], .restart = i % 3 == 1 ? 7 : 0,
					.no_dht = i % 2 == 0};
				size_t len;
				uint8_t *j;
				UhMjpegPic p;
				uint32_t step = half ? 2 : 1;
				int r;
				double y, u, v;
				see(o.w, o.h, 2, 1);
				j = write_it(&o, &len);
				r = decode(m, j, len, o.w, o.h, half, &p);
				CHECK(r == 0 && p.w == o.w / step && p.h == o.h / step && !p.patched, "%ux%u layout %zu half %d: %d", o.w,
					o.h, i, half, r);
				if (r == 0) {
					y = close_to(p.y, p.stride, 1, planes[0], o.w, o.h, step);
					u = o.gray ? 99 : close_to(p.uv, p.stride, 2, planes[1], o.w, o.h, 2 * step);
					v = o.gray ? 99 : close_to(p.uv + 1, p.stride, 2, planes[2], o.w, o.h, 2 * step);
					CHECK(y > 34 && u > 32 && v > 32, "%ux%u layout %zu half %d: %.1f %.1f %.1f dB", o.w, o.h, i, half, y,
						u, v);
					if (o.gray)
						CHECK(p.uv[0] == 0x80 && p.uv[p.stride + 1] == 0x80, "no colour = grey");
				}
				free(j);
			}
}

static void test_qualities(UhMjpeg *m)
{
	/* the short transform in 16 bits: good enough from the poorest to the finest picture, black and white kept */
	static const int Q[] = {10, 50, 75, 95, 100};
	double last = 0;
	see(320, 240, 0, 0);
	for (int i = 0; i < 5; i++) {
		JpegOpt o = {.w = 320, .h = 240, .quality = Q[i], .hs = 2, .vs = 2, .chs = 1, .cvs = 1};
		size_t len;
		uint8_t *j = write_it(&o, &len);
		UhMjpegPic p;
		double y;
		CHECK(decode(m, j, len, 320, 240, 0, &p) == 0, "quality %d", Q[i]);
		y = close_to(p.y, p.stride, 1, planes[0], 320, 240, 1);
		CHECK(y > last - 1 && (Q[i] < 95 || y > 40), "quality %d: %.1f dB after %.1f", Q[i], y, last);
		last = y;
		free(j);
	}
	for (int v = 0; v < 256; v += 255) {
		JpegOpt o = {.w = 320, .h = 240, .quality = 90, .hs = 2, .vs = 1, .chs = 1, .cvs = 1};
		size_t len;
		uint8_t *j;
		UhMjpegPic p;
		memset(planes[0], v, 320 * 240);
		j = write_it(&o, &len);
		int is = v ? 235 : 16;
		CHECK(decode(m, j, len, 320, 240, 0, &p) == 0 && abs(p.y[5000] - is) <= 1 && p.uv[100] == 128, "flat %d: %d", v,
			p.y[5000]);
		CHECK(decode(m, j, len, 320, 240, 1, &p) == 0 && abs(p.y[5000] - is) <= 1, "flat %d, half: %d", v, p.y[5000]);
		free(j);
	}
}

static void test_sizes_and_kinds(UhMjpeg *m)
{
	JpegOpt o = {.w = 320, .h = 180, .quality = 80, .hs = 2, .vs = 2, .chs = 1, .cvs = 1, .extra_h = 12, .no_eoi = 1};
	size_t len;
	uint8_t *j;
	UhMjpegPic p;
	see(320, 180, 2, 1);
	/* the header says whole blocks (1080 → 1088), no end marker: taken, the agreed size given out */
	j = write_it(&o, &len);
	CHECK(decode(m, j, len, 320, 180, 0, &p) == 0 && p.h == 180 && p.w == 320, "whole blocks in the header");
	CHECK(decode(m, j, len, 320, 176, 0, &p) == UH_MJPEG_BAD, "16 rows more: not the agreed size");
	CHECK(decode(m, j, len, 640, 480, 0, &p) == UH_MJPEG_BAD, "another size");
	CHECK(decode(m, j, len, 304, 180, 0, &p) == UH_MJPEG_BAD, "another width");
	CHECK(decode(m, j, len, 8, 8, 0, &p) == UH_MJPEG_BAD && decode(m, j, len, 4000, 180, 0, &p) == UH_MJPEG_BAD, "no");
	CHECK(decode(m, j, 0, 320, 180, 0, &p) == UH_MJPEG_BAD && decode(m, j, 3, 320, 180, 0, &p) == UH_MJPEG_BAD, "nothing");
	for (size_t i = 0; i + 1 < len; i++)
		if (j[i] == 0xFF && j[i + 1] == 0xC0) {
			j[i + 1] = 0xC2;
			CHECK(decode(m, j, len, 320, 180, 0, &p) == UH_MJPEG_UNSUPPORTED, "progressive");
			j[i + 1] = 0xC9;
			CHECK(decode(m, j, len, 320, 180, 0, &p) == UH_MJPEG_UNSUPPORTED, "arithmetic");
			j[i + 1] = 0xC0;
			j[i + 4] = 12;
			CHECK(decode(m, j, len, 320, 180, 0, &p) == UH_MJPEG_UNSUPPORTED, "12 bit");
			j[i + 4] = 8;
			break;
		}
	CHECK(decode(m, j, len, 320, 180, 0, &p) == 0, "a good one after the bad ones");
	free(j);
	/* Full HD, half: a webcam with nothing smaller */
	o = (JpegOpt){.w = 1920, .h = 1080, .quality = 60, .hs = 2, .vs = 1, .chs = 1, .cvs = 1, .extra_h = 8, .no_dht = 1};
	see(1920, 1080, 1, 1);
	j = write_it(&o, &len);
	CHECK(decode(m, j, len, 1920, 1080, 1, &p) == 0 && p.w == 960 && p.h == 540, "Full HD, half");
	CHECK(close_to(p.y, p.stride, 1, planes[0], 1920, 1080, 2) > 34, "Full HD, half: like the scene");
	free(j);
}

static void test_cut(UhMjpeg *m)
{
	/* a cut picture: nothing given out until (nearly) all of it came, then the rest shows the picture before */
	JpegOpt o = {.w = 640, .h = 512, .quality = 80, .hs = 2, .vs = 2, .chs = 1, .cvs = 1};
	for (int rst = 0; rst < 2; rst++) {
		size_t len;
		uint8_t *j;
		UhMjpegPic p;
		o.restart = rst ? 40 : 0;
		see(640, 512, 2, 0);
		j = write_it(&o, &len);
		CHECK(decode(m, j, len, 640, 512, 0, &p) == 0, "whole");
		CHECK(decode(m, j, len / 2, 640, 512, 0, &p) == UH_MJPEG_CUT, "half of it");
		CHECK(decode(m, j, len * 9 / 10, 640, 512, 0, &p) == UH_MJPEG_CUT, "nine tenths");
		CHECK(decode(m, j, len, 640, 512, 0, &p) == 0, "whole again");
		CHECK(decode(m, j, len - len / 100, 640, 512, 0, &p) == 0 && p.patched > 0 && p.patched <= 80,
			"the last hundredth missing: %u blocks", p.patched);
		CHECK(close_to(p.y, p.stride, 1, planes[0], 640, 512, 1) > 34, "patched from the one before");
		for (size_t cut = 0; cut < 700; cut++) /* every place in the header */
			CHECK(decode(m, j, cut, 640, 512, 0, &p) != 0, "cut in the header at %zu", cut);
		if (rst) {
			/* one part between two markers lost: the rest stays in its place */
			size_t a = 0, b = 0;
			uint8_t *k = malloc(len);
			for (size_t i = 700; i + 1 < len; i++)
				if (j[i] == 0xFF && j[i + 1] >= 0xD0 && j[i + 1] <= 0xD7) {
					if (!a)
						a = i;
					else {
						b = i;
						break;
					}
				}
			memcpy(k, j, a);
			memcpy(k + a, j + b, len - b);
			CHECK(decode(m, k, len - (b - a), 640, 512, 0, &p) == 0 && p.patched == 40, "one row of blocks lost: %u",
				p.patched);
			CHECK(close_to(p.y, p.stride, 1, planes[0], 640, 512, 1) > 34, "the others in their places");
			free(k);
		}
		free(j);
	}
}

static uint32_t rng = 2026;
static uint32_t rnd(uint32_t n)
{
	rng ^= rng << 13;
	rng ^= rng >> 17;
	rng ^= rng << 5;
	return rng % n;
}

static void test_broken_data(UhMjpeg *m, int rounds)
{
	/* bent bits, swapped and missing pieces, wild lengths and tables: any answer but a crash (the sanitizers watch) */
	JpegOpt base[] = {{.w = 160, .h = 128, .quality = 80, .hs = 2, .vs = 2, .chs = 1, .cvs = 1},
		{.w = 160, .h = 120, .quality = 60, .hs = 2, .vs = 1, .chs = 1, .cvs = 1, .restart = 10, .no_dht = 1},
		{.w = 88, .h = 72, .quality = 95, .hs = 4, .vs = 1, .chs = 1, .cvs = 1},
		{.w = 80, .h = 60, .quality = 90, .hs = 1, .vs = 1, .chs = 1, .cvs = 1, .restart = 3},
		{.w = 96, .h = 96, .quality = 90, .hs = 2, .vs = 2, .chs = 1, .cvs = 2}, {.w = 64, .h = 64, .quality = 80, .gray = 1}};
	int taken = 0, refused = 0;
	for (size_t f = 0; f < sizeof(base) / sizeof(base[0]); f++) {
		size_t len;
		uint8_t *j, *k;
		see(base[f].w, base[f].h, 6, 1);
		j = write_it(&base[f], &len);
		k = malloc(len * 2 + 64);
		for (int i = 0; i < rounds; i++) {
			UhMjpegPic p;
			size_t n = len, head = len < 700 ? len : 700;
			memcpy(k, j, len);
			switch (rnd(6)) {
			case 0: /* a few bits anywhere */
				for (uint32_t c = 1 + rnd(8); c; c--)
					k[rnd((uint32_t)len)] ^= (uint8_t)(1u << rnd(8));
				break;
			case 1: /* in the header: sizes, tables, factors */
				for (uint32_t c = 1 + rnd(4); c; c--)
					k[2 + rnd((uint32_t)head - 2)] = (uint8_t)rnd(256);
				break;
			case 2: /* a piece missing */
			{
				size_t a = rnd((uint32_t)len), b = a + rnd(600);
				b = b > len ? len : b;
				memmove(k + a, k + b, len - b);
				n = len - (b - a);
				break;
			}
			case 3: /* a piece of noise */
				for (size_t a = rnd((uint32_t)len), e = a + rnd(900); a < e && a < len; a++)
					k[a] = (uint8_t)rnd(256);
				break;
			case 4: /* cut, and markers where there should be none */
				n = rnd((uint32_t)len) + 1;
				k[n - 1] = 0xFF;
				if (n > 700)
					k[600 + rnd((uint32_t)n - 600)] = 0xFF;
				break;
			default: /* noise all over behind a good start */
				for (size_t a = 2 + rnd((uint32_t)head); a < len; a++)
					k[a] = (uint8_t)rnd(256);
			}
			if (decode(m, k, n, base[f].w, base[f].h, (int)rnd(2), &p) == 0)
				taken++;
			else
				refused++;
		}
		{
			UhMjpegPic p;
			CHECK(decode(m, j, len, base[f].w, base[f].h, 0, &p) == 0 && !p.patched &&
				close_to(p.y, p.stride, 1, planes[0], base[f].w, base[f].h, 1) > 30, "a good one after all that");
		}
		free(j);
		free(k);
	}
	CHECK(taken > 0 && refused > 0, "%d taken, %d refused", taken, refused);
	printf("broken data: %d taken, %d refused, no crash\n", taken, refused);
}

/* The camera for `s` seconds: a picture costs `ms`, everything else takes `others` % of the core. */
static void fly(UhMjpegGov *g, int s, double ms, int others, int temp, uint32_t want)
{
	while (s--) {
		double own = g->fps * ms / 10;
		UhMjpegLook l = {.want = want, .ms = 1000, .tried = g->fps, .cpu_ms = (uint32_t)(g->fps * ms), .temp = temp,
			.busy = others + own > 100 ? 100 : (int)(others + own)};
		uh_mjpeg_gov_look(g, &l);
	}
}

static void test_gov(void)
{
	UhMjpegGov g;
	uint32_t prev;
	uh_mjpeg_gov_start(&g);
	CHECK(g.fps == UH_MJPEG_FPS_START, "a careful start");
	fly(&g, 20, 9, 45, 70, 25); /* room for all: 45 + 22 % */
	CHECK(g.fps == 25 && g.why == UH_MJPEG_FREE, "all 25: %u", g.fps);
	fly(&g, 2, 9, 70, 70, 25); /* the main video needs more: two seconds of it move nothing (bench 2.1.49)… */
	CHECK(g.fps == 25 && g.why == UH_MJPEG_FREE, "two seconds later: %u", g.fps);
	fly(&g, 40, 9, 70, 70, 25); /* …for longer: fewer pictures, 15 % left = 16 */
	CHECK(g.fps >= 14 && g.fps <= 19 && g.why == UH_MJPEG_CPU, "fewer pictures: %u", g.fps);
	/* bench 2.1.48 bug 3: one busy second (96 %) stopped the thermal camera for 15 s, three times in ten minutes */
	fly(&g, 1, 9, 96, 70, 25);
	CHECK(g.fps >= UH_MJPEG_FPS_MIN, "one busy second is no pause: %u", g.fps);
	fly(&g, 8, 9, 60, 70, 25);
	CHECK(g.fps >= 14, "and forgotten in seconds: %u", g.fps);
	fly(&g, 3, 9, 88, 70, 25); /* nothing left: the least first… */
	CHECK(g.fps == UH_MJPEG_FPS_MIN && g.why == UH_MJPEG_CPU, "the least first: %u", g.fps);
	for (int i = 0; i < 600; i++) { /* …and it stays: never a pause for the processor (owner 2026-12-24) */
		fly(&g, 1, 9, 88, 70, 25);
		CHECK(g.fps == UH_MJPEG_FPS_MIN && g.why == UH_MJPEG_CPU, "the least for as long as it takes: %u", g.fps);
	}
	fly(&g, 100, 9, 60, 70, 25); /* (slower than it fell: the rate that filled the core is neared with care) */
	CHECK(g.fps == 25, "back by itself: %u", g.fps);
	fly(&g, 3, 9, 96, 70, 25); /* a full core: the main video gets all but the least within three seconds */
	CHECK(g.fps == UH_MJPEG_FPS_MIN, "a full core: %u", g.fps);
	fly(&g, 600, 9, 100, 70, 25);
	CHECK(g.fps == UH_MJPEG_FPS_MIN, "a core full for ten minutes: %u", g.fps);
	/* a cheaper picture (a small thermal core) on a busy camera: all its frames */
	uh_mjpeg_gov_start(&g);
	fly(&g, 20, 3, 72, 70, 25);
	CHECK(g.fps == 25, "a small picture: %u", g.fps);
	/* twice as dear as expected on the PC: still something, never over the limit */
	uh_mjpeg_gov_start(&g);
	for (int i = 0; i < 60; i++) {
		fly(&g, 1, 20, 62, 70, 25);
		CHECK(i < 1 || 62 + g.fps * 2 <= 87, "over the limit in second %d: %u", i, g.fps);
	}
	CHECK(g.fps >= 9 && g.fps <= 12, "20 ms a picture: %u", g.fps);
	/* steady: the same load does not make it swing */
	prev = g.fps;
	for (int i = 0; i < 60; i++) {
		fly(&g, 1, 20, 62, 70, 25);
		CHECK(g.fps == prev, "swings: %u after %u", g.fps, prev);
	}
	/* bench 2.1.49: the camera's service programs load the core in bursts, 68-80 % by the second, 8,5 ms a picture:
	 * the old guard moved the rate (and the encoder's bitrate with it) every 3,5 s. Now: it settles and stays */
	uh_mjpeg_gov_start(&g);
	{
		unsigned seed = 7, changes = 0;
		uint32_t lo = 100, hi = 0;
		for (int i = 0; i < 2580; i++) {
			seed = seed * 1103515245u + 12345u;
			prev = g.fps;
			fly(&g, 1, 8.5, 68 + (int)((seed >> 16) % 13), 70, 25);
			if (i >= 30) {
				changes += g.fps != prev;
				lo = g.fps < lo ? g.fps : lo;
				hi = g.fps > hi ? g.fps : hi;
			}
		}
		printf("bursts 68-80 %%: %u changes in 43 min, %u-%u fps\n", changes, lo, hi);
		CHECK(changes <= 20, "the rate moved %u times in 43 min (747 on the bench)", changes);
		CHECK(lo >= 9 && hi <= 18, "%u-%u fps", lo, hi);
	}
	/* a slow drift is followed: 60 -> 76 % over a minute, and back */
	uh_mjpeg_gov_start(&g);
	fly(&g, 30, 8.5, 60, 70, 25);
	CHECK(g.fps == 25, "room for all: %u", g.fps);
	for (int i = 0; i <= 16; i++)
		fly(&g, 4, 8.5, 60 + i, 70, 25);
	fly(&g, 30, 8.5, 76, 70, 25);
	CHECK(g.fps >= 9 && g.fps <= 12 && g.why == UH_MJPEG_CPU, "followed down: %u", g.fps);
	fly(&g, 60, 8.5, 60, 70, 25);
	CHECK(g.fps == 25 && g.why == UH_MJPEG_FREE, "and up again: %u", g.fps);
	/* heat: fewer, then the one real stop, back a few degrees lower */
	uh_mjpeg_gov_start(&g);
	fly(&g, 20, 6, 40, 85, 25);
	CHECK(g.fps == 25, "85 C: %u", g.fps);
	fly(&g, 1, 6, 40, 87, 25);
	CHECK(g.fps == UH_MJPEG_WARM_FPS && g.why == UH_MJPEG_HEAT, "87 C: %u", g.fps);
	fly(&g, 20, 6, 40, 84, 25);
	CHECK(g.fps == UH_MJPEG_WARM_FPS, "84 C: not yet");
	fly(&g, 1, 6, 40, 93, 25);
	CHECK(g.fps == UH_MJPEG_HOT_FPS, "93 C: %u", g.fps);
	fly(&g, 1, 6, 40, 101, 25);
	CHECK(g.fps == 0 && g.why == UH_MJPEG_HEAT, "101 C: stopped");
	fly(&g, 30, 6, 40, 97, 25);
	CHECK(g.fps == 0 && g.why == UH_MJPEG_HEAT, "97 C: still stopped");
	fly(&g, 1, 6, 40, 96, 25);
	CHECK(g.fps >= UH_MJPEG_FPS_MIN && g.fps <= UH_MJPEG_HOT_FPS && g.why == UH_MJPEG_HEAT, "96 C: again, slowly: %u", g.fps);
	fly(&g, 40, 6, 40, 75, 25);
	CHECK(g.fps == 25 && g.why == UH_MJPEG_FREE, "cool again: %u", g.fps);
	/* the link takes the pictures away and gives them back: at once, not step by step */
	uh_mjpeg_gov_start(&g);
	fly(&g, 20, 9, 45, 70, 25);
	fly(&g, 60, 9, 45, 70, 5);
	CHECK(g.fps == 5 && g.why == UH_MJPEG_FREE, "the link wants 5: %u", g.fps);
	fly(&g, 1, 9, 45, 70, 25);
	CHECK(g.fps == 25, "the link is back: %u", g.fps);
	fly(&g, 30, 9, 72, 70, 5);
	fly(&g, 1, 9, 72, 70, 25); /* …only as far as there is room by now */
	CHECK(g.fps < 25 && g.fps >= 5, "the link is back, the core busier: %u", g.fps);
	/* a camera 2 with a raw picture: only the hot levels touch it */
	CHECK(uh_heat_raw_fps(uh_heat_level(0, 91), 25) == 25 && uh_heat_raw_fps(uh_heat_level(0, 92), 25) == 8 &&
		uh_heat_raw_fps(2, 5) == 5 && uh_heat_raw_fps(uh_heat_level(2, 100), 25) == 0 &&
		uh_heat_raw_fps(uh_heat_level(3, 97), 25) == 0 && uh_heat_raw_fps(uh_heat_level(3, 96), 25) == 8 &&
		uh_heat_level(1, 0) == 1, "heat, a raw picture");
	/* the preset wants 15, the device gives 9: no more than that, and not «held back» */
	uh_mjpeg_gov_start(&g);
	fly(&g, 20, 6, 40, 70, 9);
	CHECK(g.fps == 9 && g.why == UH_MJPEG_FREE, "a slow core: %u", g.fps);
	fly(&g, 5, 6, 40, 70, 3); /* …even slower than the least */
	CHECK(g.fps == 3, "3 a second is all there is: %u", g.fps);
	/* nothing known (no /proc, no sensor): the start's pace holds */
	uh_mjpeg_gov_start(&g);
	uh_mjpeg_gov_look(&g, &(UhMjpegLook){.want = 8, .ms = 1000, .busy = -1});
	CHECK(g.fps == 8, "nothing known: %u", g.fps);
	uh_mjpeg_gov_look(&g, &(UhMjpegLook){.want = 8});
	CHECK(g.fps == 8, "no time passed");
	/* even steps of what the device gives */
	CHECK(uh_mjpeg_even_fps(50, 25) == 25 && uh_mjpeg_even_fps(50, 20) == 17 && uh_mjpeg_even_fps(25, 20) == 13, "even");
	CHECK(uh_mjpeg_even_fps(30, 9) == 8 && uh_mjpeg_even_fps(25, 25) == 25 && uh_mjpeg_even_fps(0, 9) == 9 &&
		uh_mjpeg_even_fps(25, 0) == 0, "even");
}

/* Recorded on E3822A with 2.1.50 (bench 2026-12-24, /proc/stat every 10 s: % of the core without camera 2; the first
 * seconds are the camera's own log, «the rest of the core 93 %»). 2.1.50 paused or starved camera 2 in every one. */
typedef struct {
	const char *name;
	int first_s, first;  /* the peak: so many seconds at so many % */
	int n, others[8];    /* then every 10 s */
	double ms;
	int was_paused;      /* s, on the bench */
} Trace;

static void test_traces(void)
{
	static const Trace T[] = {
		{"power-on 5 (09:06)", 7, 93, 8, {76, 55, 49, 49, 52, 49, 34, 38}, 8.5, 63},
		{"power-on 2 (09:01)", 8, 88, 7, {81, 52, 56, 48, 57, 54, 55}, 8.3, 51},
		{"power-on 3 (09:03)", 7, 84, 6, {67, 44, 49, 49, 45, 48}, 8.2, 45},
		{"camera restart (08:57)", 7, 86, 7, {79, 42, 45, 46, 47, 43, 53}, 8.6, 36},
		{"after a 5 s outage (09:51)", 6, 92, 4, {73, 36, 35, 35}, 8.3, 45},
		/* not paused, but held at about 5 pictures a second for more than 70 s (their peaks are not in the log: 90 %) */
		{"power-on 4 (09:04)", 7, 90, 5, {84, 64, 60, 53, 45}, 8.5, 0},
		{"camera restart (10:02)", 7, 90, 6, {62, 45, 33, 34, 34, 37}, 8.5, 0},
	};
	for (size_t t = 0; t < sizeof(T) / sizeof(T[0]); t++) {
		UhMjpegGov g;
		uint32_t least = 100;
		int all_at = -1, s = 0, changes = 0;
		uh_mjpeg_gov_start(&g);
		for (; s < T[t].first_s + T[t].n * 10; s++) {
			uint32_t was = g.fps;
			fly(&g, 1, T[t].ms, s < T[t].first_s ? T[t].first : T[t].others[(s - T[t].first_s) / 10], 63, 25);
			least = g.fps < least ? g.fps : least;
			changes += g.fps != was;
			if (g.fps == 25 && all_at < 0)
				all_at = s + 1 - T[t].first_s;
		}
		printf("%s: never under %u fps, all 25 %d s after the peak, %d changes (2.1.50: %d s without a picture)\n",
			T[t].name, least, all_at, changes, T[t].was_paused);
		CHECK(least >= UH_MJPEG_FPS_MIN, "%s: %u fps", T[t].name, least);
		CHECK(all_at >= 0 && all_at <= 25, "%s: all frames %d s after the peak", T[t].name, all_at);
		CHECK(g.fps == 25, "%s: ends at %u", T[t].name, g.fps);
		CHECK(changes <= 8, "%s: %d changes", T[t].name, changes);
	}
}

/* Another program's JPEG, and the picture (PPM) another program makes of it: ours as good as the same, colours too. */
static int against(char **v)
{
	uint32_t w = (uint32_t)atoi(v[3]), h = (uint32_t)atoi(v[4]);
	int half = atoi(v[5]);
	double least = atof(v[6]), db[3] = {0, 0, 0};
	size_t px = (size_t)w * h, len;
	uint8_t *j = malloc(1u << 23), *rgb = malloc(px * 3);
	FILE *f = fopen(v[1], "rb"), *q = fopen(v[2], "rb");
	UhMjpeg *m = uh_mjpeg_new();
	UhMjpegPic p;
	int gw = 0, gh = 0, r;
	len = f ? fread(j, 1, 1u << 23, f) : 0;
	r = uh_mjpeg_decode(m, j, len, w, h, half, &p);
	if (r == 0 && q && fscanf(q, "P6 %d %d 255", &gw, &gh) == 2 && fgetc(q) != EOF && gw == (int)w && gh == (int)h &&
	    fread(rgb, 1, px * 3, q) == px * 3) {
		uint8_t *yuv = malloc(px * 3);
		for (size_t i = 0; i < px; i++) {
			double R = rgb[i * 3], G = rgb[i * 3 + 1], B = rgb[i * 3 + 2];
			yuv[i] = (uint8_t)(0.299 * R + 0.587 * G + 0.114 * B + 0.5);
			yuv[px + i] = (uint8_t)(128 - 0.168736 * R - 0.331264 * G + 0.5 * B + 0.5);
			yuv[2 * px + i] = (uint8_t)(128 + 0.5 * R - 0.418688 * G - 0.081312 * B + 0.5);
		}
		db[0] = close_to(p.y, p.stride, 1, yuv, w, h, half ? 2 : 1);
		db[1] = close_to(p.uv, p.stride, 2, yuv + px, w, h, half ? 4 : 2);
		db[2] = close_to(p.uv + 1, p.stride, 2, yuv + 2 * px, w, h, half ? 4 : 2);
		free(yuv);
	}
	printf("%s %ux%u half %d: %d, %u patched, from the other decoder Y %.1f Cb %.1f Cr %.1f dB\n", v[1], w, h, half, r,
		p.patched, db[0], db[1], db[2]);
	if (f)
		fclose(f);
	if (q)
		fclose(q);
	free(j);
	free(rgb);
	uh_mjpeg_free(m);
	return r == 0 && !p.patched && db[0] >= least && db[1] >= least && db[2] >= least ? 0 : 1;
}

int main(int c, char **v)
{
	UhMjpeg *m;
	if (c == 7)
		return against(v);
	if (c == 3)
		rng = (uint32_t)atoi(v[2]) * 2u + 1u; /* never 0 */
	m = uh_mjpeg_new();
#ifdef UH_MJPEG_TWIN
	twin = plain_new();
#endif
	test_every_layout(m);
	test_qualities(m);
	test_sizes_and_kinds(m);
	test_cut(m);
	test_broken_data(m, c >= 2 ? atoi(v[1]) : 2000);
	test_gov();
	test_traces();
	uh_mjpeg_free(m);
#ifdef UH_MJPEG_TWIN
	plain_free(twin);
#endif
	for (int i = 0; i < 3; i++)
		free(planes[i]);
	if (failures) {
		fprintf(stderr, "%d failure(s)\n", failures);
		return 1;
	}
	puts("uh_mjpeg_core: all passed");
	return 0;
}
