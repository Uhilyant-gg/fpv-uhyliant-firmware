/* Host tests of the camera's target tracker (uh_track_core.c): the station tracker's own cases (zone_tracker tests)
 * on made-up ground. Build: see .github/workflows/build.yml. */
#include "uh_track_core.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 324
#define H 182
#define G 1200

static int failures;
#define CHECK(c, ...)                                                                                          \
	do {                                                                                                     \
		if (!(c)) {                                                                                          \
			failures++;                                                                                      \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                             \
			fprintf(stderr, __VA_ARGS__);                                                                    \
			fprintf(stderr, "\n");                                                                           \
		}                                                                                                    \
	} while (0)

static uint32_t rng = 12345;
static float frand(void)
{
	rng = rng * 1664525u + 1013904223u;
	return (float)(rng >> 8) / (float)(1u << 24);
}
static float gauss(void)
{
	float u = frand() + 1e-7f, v = frand();
	return sqrtf(-2.0f * logf(u)) * cosf(6.2831853f * v);
}

static float *ground;

/* Smoothed noise of a few scales (a field from above), 0..255. */
static void make_ground(int dark)
{
	float *tmp = malloc(sizeof(float) * G * G);
	free(ground);
	ground = malloc(sizeof(float) * G * G);
	for (int i = 0; i < G * G; i++)
		ground[i] = 0;
	for (int s = 2; s <= 32; s *= 2) {
		for (int i = 0; i < G * G; i++)
			tmp[i] = gauss();
		/* box blur of width s each way, twice */
		for (int pass = 0; pass < 2; pass++) {
			for (int y = 0; y < G; y++) {
				float acc = 0, row[G];
				for (int x = 0; x < G; x++)
					row[x] = tmp[y * G + x];
				for (int x = 0; x < G; x++) {
					acc += row[x] - (x >= s ? row[x - s] : 0);
					tmp[y * G + x] = acc / s;
				}
			}
			for (int x = 0; x < G; x++) {
				float acc = 0, *col = malloc(sizeof(float) * G);
				for (int y = 0; y < G; y++)
					col[y] = tmp[y * G + x];
				for (int y = 0; y < G; y++) {
					acc += col[y] - (y >= s ? col[y - s] : 0);
					tmp[y * G + x] = acc / s;
				}
				free(col);
			}
		}
		for (int i = 0; i < G * G; i++)
			ground[i] += tmp[i] * (float)s;
	}
	{
		float lo = 1e9f, hi = -1e9f;
		for (int i = 0; i < G * G; i++) {
			lo = fminf(lo, ground[i]);
			hi = fmaxf(hi, ground[i]);
		}
		for (int i = 0; i < G * G; i++)
			ground[i] = (ground[i] - lo) / (hi - lo) * 255.0f;
	}
	if (dark) {  /* zone_tracker test: dim boxes lit by one lamp, a small printed ring at (600, 600) */
		for (int y = 0; y < G; y++)
			for (int x = 0; x < G; x++) {
				float v = ground[y * G + x] / 255.0f * 30.0f + 10.0f;
				float lamp = 1.0f + 4.0f * expf(-((x - 760.0f) * (x - 760.0f) + (y - 520.0f) * (y - 520.0f)) /
					(2 * 140.0f * 140.0f));
				v *= lamp;
				if (y >= 590 && y < 610 && x >= 588 && x < 612)
					v += 35.0f;
				if (y >= 596 && y < 604 && x >= 594 && x < 606)
					v -= 20.0f;
				ground[y * G + x] = fminf(255.0f, fmaxf(0.0f, v));
			}
	}
	free(tmp);
}

static float ground_at(float x, float y)
{
	int ix = (int)floorf(x), iy = (int)floorf(y);
	float fx = x - (float)ix, fy = y - (float)iy;
	if (ix < 0 || iy < 0 || ix >= G - 1 || iy >= G - 1)
		return 128.0f;
	return ground[iy * G + ix] * (1 - fx) * (1 - fy) + ground[iy * G + ix + 1] * fx * (1 - fy) +
		ground[(iy + 1) * G + ix] * (1 - fx) * fy + ground[(iy + 1) * G + ix + 1] * fx * fy;
}

/* The camera's view: the frame's middle over ground (cx, cy), 1 working px = 1 ground px; smeared along `step`,
 * exposure scaled, noise added. */
static void view(uint8_t *out, float cx, float cy, float sx, float sy, float exposure, float noise)
{
	int n = (int)fmaxf(1.0f, roundf(hypotf(sx, sy)));
	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++) {
			float s = 0;
			for (int k = 0; k < n; k++) {
				float tt = ((float)k + 0.5f) / (float)n - 0.5f;
				s += ground_at(cx + sx * tt + (float)x - W / 2.0f, cy + sy * tt + (float)y - H / 2.0f);
			}
			s = s / (float)n * exposure + (noise > 0 ? gauss() * noise : 0.0f);
			out[y * W + x] = (uint8_t)fminf(255.0f, fmaxf(0.0f, s + 0.5f));
		}
}

/* where ground point (gx, gy) lies in the view centred on (cx, cy) */
static void where(float gx, float gy, float cx, float cy, float *x, float *y)
{
	*x = gx - cx + W / 2.0f;
	*y = gy - cy + H / 2.0f;
}

static uint8_t frame[W * H];

static void test_follows_drifting_ground(void)
{
	UhTrack t;
	float cx = 600, cy = 600, gx = 620, gy = 590, x, y, worst = 0;
	CHECK(uh_track_init(&t, W, H) == 0, "init");
	view(frame, cx, cy, 0, 0, 1, 1.0f);
	uh_track_frame(&t, frame, W);
	where(gx, gy, cx, cy, &x, &y);
	CHECK(uh_track_lock(&t, x, y) == 0, "lock on textured ground");
	for (int i = 1; i <= 120; i++) {
		cx += 2.5f * cosf((float)i / 15.0f);
		cy += 1.5f * sinf((float)i / 11.0f);
		view(frame, cx, cy, 0, 0, 1, 1.0f);
		uh_track_frame(&t, frame, W);
		CHECK(uh_track_step(&t) == UH_TRACK_HOLD, "held at %d", i);
		where(gx, gy, cx, cy, &x, &y);
		worst = fmaxf(worst, hypotf(t.x - x, t.y - y));
	}
	CHECK(worst < 1.5f, "within 1.5 px, worst %.2f", worst);
	printf("drifting ground: worst %.2f px, last work %.2f M\n", worst, (double)t.work / 1e6);
	uh_track_free(&t);
}

static void test_plain_ground_is_not_captured(void)
{
	UhTrack t;
	memset(frame, 120, sizeof(frame));
	CHECK(uh_track_init(&t, W, H) == 0, "init");
	uh_track_frame(&t, frame, W);
	CHECK(uh_track_lock(&t, W / 2.0f, H / 2.0f) == -1, "plain ground: nothing to follow");
	CHECK(t.state == UH_TRACK_NONE, "state none");
	uh_track_free(&t);
}

/* zone_tracker test_holds_a_small_target_on_a_lamp_lit_wall_through_jolts */
static void test_lamp_lit_wall_through_jolts(void)
{
	UhTrack t;
	float cx = 600, cy = 600, x, y, calm[200], jolts[20];
	int nc = 0, nj = 0;
	make_ground(1);
	CHECK(uh_track_init(&t, W, H) == 0, "init");
	rng = 11;
	view(frame, cx, cy, 0, 0, 1, 2.0f);
	uh_track_frame(&t, frame, W);
	CHECK(uh_track_lock(&t, W / 2.0f, H / 2.0f) == 0, "lock on the small ring");
	for (int i = 1; i <= 120; i++) {
		float sx, sy, e = 1.0f;
		if (i % 12 == 0) {
			float a = frand() * 6.2831853f, m = 12 + frand() * 18;
			sx = m * cosf(a);
			sy = m * sinf(a);
			e = frand() < 0.5f ? 0.6f : 1.6f;
		} else {
			sx = frand() * 3 - 1.5f;
			sy = frand() * 3 - 1.5f;
		}
		cx = fminf(640, fmaxf(560, cx + sx));
		cy = fminf(630, fmaxf(570, cy + sy));
		view(frame, cx, cy, sx, sy, e, 2.0f);
		uh_track_frame(&t, frame, W);
		uh_track_step(&t);
		where(600, 600, cx, cy, &x, &y);
		if (i % 12 == 0)
			jolts[nj++] = hypotf(t.x - x, t.y - y);
		else
			calm[nc++] = hypotf(t.x - x, t.y - y);
	}
	CHECK(t.state == UH_TRACK_HOLD, "held, state %d", t.state);
	{
		int over = 0;
		float worst = 0;
		for (int i = 0; i < nc; i++)
			over += calm[i] > 1.0f;
		for (int i = 0; i < nj; i++)
			worst = fmaxf(worst, jolts[i]);
		CHECK(over <= nc / 20, "calm frames off by > 1 px: %d of %d", over, nc);
		CHECK(worst < 10.0f, "smeared frames within 10 px, worst %.1f", worst);
		printf("lamp-lit wall: calm frames > 1 px %d/%d, worst jolt %.1f px\n", over, nc, worst);
	}
	uh_track_free(&t);
	make_ground(0);
}

static void test_out_of_the_frame_then_back(void)
{
	UhTrack t;
	float cx = 600, cy = 600, gx = 600, gy = 600, x, y;
	int out = 0, back = 0;
	CHECK(uh_track_init(&t, W, H) == 0, "init");
	view(frame, cx, cy, 0, 0, 1, 1.0f);
	uh_track_frame(&t, frame, W);
	CHECK(uh_track_lock(&t, W / 2.0f, H / 2.0f) == 0, "lock");
	for (int i = 1; i <= 80; i++) {  /* the camera turns right: the target leaves on the left */
		cx += 4;
		view(frame, cx, cy, 0, 0, 1, 1.0f);
		uh_track_frame(&t, frame, W);
		if (uh_track_step(&t) == UH_TRACK_OUT)
			out = 1;
	}
	CHECK(out && t.state == UH_TRACK_OUT, "out of the frame, state %d", t.state);
	for (int i = 1; i <= 80 && !back; i++) {  /* and back */
		cx -= 4;
		view(frame, cx, cy, 0, 0, 1, 1.0f);
		uh_track_frame(&t, frame, W);
		if (uh_track_step(&t) == UH_TRACK_HOLD)
			back = 1;
	}
	where(gx, gy, cx, cy, &x, &y);
	CHECK(back, "taken up again when it came back");
	CHECK(hypotf(t.x - x, t.y - y) < 2.0f, "on it again: %.1f px off", hypotf(t.x - x, t.y - y));
	uh_track_free(&t);
}

static void test_lost_inside_the_frame_is_searched_for(void)
{
	UhTrack t;
	float cx = 600, cy = 600, x, y;
	int found = 0;
	CHECK(uh_track_init(&t, W, H) == 0, "init");
	view(frame, cx, cy, 0, 0, 1, 1.0f);
	uh_track_frame(&t, frame, W);
	CHECK(uh_track_lock(&t, W / 2.0f, H / 2.0f) == 0, "lock");
	memset(frame, 30, sizeof(frame));  /* a dark frames' run (a lamp went off) */
	for (int i = 0; i < 10; i++) {
		uh_track_frame(&t, frame, W);
		uh_track_step(&t);
	}
	CHECK(t.state == UH_TRACK_SEARCH, "searched for, not released: state %d", t.state);
	cx += 30;  /* the drone moved meanwhile */
	for (int i = 0; i < 10 && !found; i++) {
		view(frame, cx, cy, 0, 0, 1, 1.0f);
		uh_track_frame(&t, frame, W);
		found = uh_track_step(&t) == UH_TRACK_HOLD;
	}
	where(600, 600, cx, cy, &x, &y);
	CHECK(found, "found again");
	CHECK(hypotf(t.x - x, t.y - y) < 2.0f, "found right: %.1f px off", hypotf(t.x - x, t.y - y));
	uh_track_free(&t);
}

/* The pilot clicked a frame 8 frames old (the station's delay): captured there, followed to now. */
static void test_capture_on_the_frame_the_pilot_saw(void)
{
	UhTrack t;
	UhTrackRing r;
	float cx = 600, cy = 600, path[12][2], x, y;
	int s;
	CHECK(uh_track_init(&t, W, H) == 0 && uh_track_ring_init(&r, W, H) == 0, "init");
	for (int i = 0; i < 12; i++) {
		cx += 6;
		cy -= 3;
		path[i][0] = cx;
		path[i][1] = cy;
		view(frame, cx, cy, 0, 0, 1, 1.0f);
		uh_track_ring_push(&r, frame, W, (uint64_t)i * 33333u);
	}
	CHECK(uh_track_ring_find(&r, 3 * 33333u + 1000) == 3, "the frame at that time");
	where(640, 610, path[3][0], path[3][1], &x, &y);
	s = uh_track_lock_past(&t, &r, 3, x, y, 4);
	where(640, 610, path[11][0], path[11][1], &x, &y);
	CHECK(s == UH_TRACK_HOLD, "held after catching up: %d", s);
	CHECK(hypotf(t.x - x, t.y - y) < 1.5f, "where it is now: %.1f px off", hypotf(t.x - x, t.y - y));
	uh_track_ring_free(&r);
	uh_track_free(&t);
}

static void test_resample_and_signature(void)
{
	static uint8_t big[648 * 364], small[W * H], crop[W * H];
	int16_t a[UH_TRACK_SIG], b[UH_TRACK_SIG], c[UH_TRACK_SIG];
	for (int y = 0; y < 364; y++)
		for (int x = 0; x < 648; x++)
			big[y * 648 + x] = (uint8_t)ground_at(300 + x, 300 + y);
	uh_track_resample(big, 648, 0, 0, 648, 364, small, W, H);
	CHECK(abs((int)small[50 * W + 50] - (int)((big[100 * 648 + 100] + big[100 * 648 + 101] + big[101 * 648 + 100] +
		big[101 * 648 + 101] + 2) / 4)) <= 1, "area average");
	uh_track_resample(big, 648, 240, 140, 162, 91, crop, W, H);  /* a ×4 crop */
	uh_track_signature(small, W, H, W, a);
	view(frame, 300 + 324 + 3, 300 + 182 + 2, 0, 0, 1, 0);  /* the whole field a moment later, a little moved */
	{
		static uint8_t f2[W * H];
		static uint8_t big2[648 * 364];
		for (int y = 0; y < 364; y++)
			for (int x = 0; x < 648; x++)
				big2[y * 648 + x] = (uint8_t)ground_at(303 + x, 302 + y);
		uh_track_resample(big2, 648, 0, 0, 648, 364, f2, W, H);
		uh_track_signature(f2, W, H, W, b);
	}
	uh_track_signature(crop, W, H, W, c);
	CHECK(uh_track_signature_alike(a, b) > 0.9f, "whole fields alike: %.2f", uh_track_signature_alike(a, b));
	CHECK(uh_track_signature_alike(a, c) < 0.6f, "a crop is not the whole field: %.2f", uh_track_signature_alike(a, c));
}

/* The area average exactly as first written (64-bit bounds per pixel, a division per pixel): the fast one must give
 * the same bytes (2026-12-15: the per-pixel 64-bit divisions made the tracker ×10 slower on the camera). */
static void resample_reference(const uint8_t *src, int sstride, int cx, int cy, int cw, int ch, uint8_t *dst, int dw,
	int dh)
{
	for (int y = 0; y < dh; y++) {
		int sy0 = cy + (int)((int64_t)y * ch / dh), sy1 = cy + (int)((int64_t)(y + 1) * ch / dh);
		if (sy1 <= sy0)
			sy1 = sy0 + 1;
		for (int x = 0; x < dw; x++) {
			int sx0 = cx + (int)((int64_t)x * cw / dw), sx1 = cx + (int)((int64_t)(x + 1) * cw / dw);
			uint32_t s = 0, n;
			if (sx1 <= sx0)
				sx1 = sx0 + 1;
			for (int yy = sy0; yy < sy1; yy++)
				for (int xx = sx0; xx < sx1; xx++)
					s += src[(size_t)yy * (size_t)sstride + xx];
			n = (uint32_t)((sy1 - sy0) * (sx1 - sx0));
			dst[(size_t)y * (size_t)dw + x] = (uint8_t)((s + n / 2) / n);
		}
	}
}

static void test_resample_is_exact(void)
{
	static uint8_t src[1280 * 720], a[700 * 400], b[700 * 400];
	static const int cases[][6] = {
		{0, 0, 648, 364, 324, 182}, {0, 0, 384, 216, 324, 182}, {0, 0, 1280, 720, 324, 182},
		{240, 140, 162, 91, 324, 182}, {0, 0, 300, 170, 324, 182}, {10, 20, 324, 182, 64, 36},
		{0, 0, 1280, 720, 64, 36}, {0, 0, 1280, 720, 9, 5}, {3, 1, 640, 360, 648, 364}, {0, 0, 1280, 720, 700, 400},
	};
	for (int i = 0; i < 1280 * 720; i++) {
		rng = rng * 1664525u + 1013904223u;
		src[i] = (uint8_t)(i % 7 == 0 ? 255 : rng >> 24);  /* full-scale bytes too: the sums at their largest */
	}
	for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
		const int *k = cases[c];
		memset(a, 0, sizeof(a));
		memset(b, 1, sizeof(b));
		uh_track_resample(src, 1280, k[0], k[1], k[2], k[3], a, k[4], k[5]);
		resample_reference(src, 1280, k[0], k[1], k[2], k[3], b, k[4], k[5]);
		CHECK(!memcmp(a, b, (size_t)k[4] * (size_t)k[5]), "resample %dx%d -> %dx%d differs from the reference", k[2],
			k[3], k[4], k[5]);
	}
}

int main(void)
{
	make_ground(0);
	test_follows_drifting_ground();
	test_plain_ground_is_not_captured();
	test_out_of_the_frame_then_back();
	test_lost_inside_the_frame_is_searched_for();
	test_capture_on_the_frame_the_pilot_saw();
	test_resample_and_signature();
	test_resample_is_exact();
	test_lamp_lit_wall_through_jolts();
	free(ground);
	if (failures) {
		fprintf(stderr, "%d failure(s)\n", failures);
		return 1;
	}
	printf("uh_track_core: all tests passed\n");
	return 0;
}
