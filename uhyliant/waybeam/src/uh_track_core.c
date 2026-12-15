/*
 * FPV Uhyliant target tracking on the camera — see include/uh_track_core.h.
 *
 * A port of the station's zone_tracker.ZoneTracker (fpv-uhyliant-updates, 2026-12-11) to fixed-size C: the same rules
 * and constants (working px of a ≈320-wide picture), the station's FFT correlation replaced by direct sums over small
 * regions (NEON on the camera), coarse-to-fine where the station searched wide at full size. The camera's picture has
 * no overlay in it, so the station's mask of the zone window (and its coasting under it) is not needed here.
 */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O3")  /* Waybeam builds -Os; these loops are the tracker's whole cost (as its QR cascade) */
#endif
#include "uh_track_core.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define UH_TRACK_NEON 1
#endif

/* zone_tracker.py's constants (working px of the ≈320-wide picture) */
#define PATCH UH_TRACK_PATCH
#define RADIUS 32
#define GOOD 0.8f
#define WEAK 0.65f
#define LOST_AFTER 4
#define FIND_AGAIN 0.85f
#define FIND_EVERY 3
#define LEARN 0.12f
#define STILL_GAIN 0.03f
#define ERROR_IN 3.0f
#define ERROR_OUT 5.0f
#define ERROR_K 0.08f
#define ERROR_MIN 0.05f
#define ERROR_MAX 3.0f
#define CARRY_MIN 1.5f
#define SLIDE_DROP 0.01f
#define RIDGE 16.0f
#define NEAR 1e-5f
#define FLAT 4.0f
#define FLAT_TEXTURE 1.0f
#define CTX UH_TRACK_CTX
#define CTX_RADIUS 48
#define CTX_SPREAD 2
#define CTX_GAP 6
#define CTX_OK 0.5f
#define CTX_EQUAL 0.04f
#define FINE_RADIUS 8
#define CARRIED_MAX 45
#define REL_KEEP 0.8f
#define DISTINCT 0.1f
#define ANCHOR_OK 0.6f
#define ANCHOR_PX 2.0f
#define DIRECT_MAX 18   /* a search wider than this goes coarse (1/2 size) first, then fine */
#define FINE_AROUND 4   /* the fine search round the coarse place */

/* The texture is kept ×4 (band = 4·picture − its blur): the dark room's texture is about one grey level. */
#define BAND_K 4
#define NCC_LANES_MAX 4096  /* template size summed in 32-bit lanes (1020 · 2040 · 4096 / 4 < 2³¹) */

typedef struct {
	float across;   /* the match's error across its surest direction (working px) */
	float u[2], v[2];
	float kv;       /* how many times bigger along v (INFINITY: a plain edge, nothing known along it) */
	int valid;
} Err;

static float clampf(float v, float lo, float hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

static int clampi(int v, int lo, int hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

static Err err_default(void)
{
	Err e;
	e.across = ERROR_MAX;
	e.u[0] = 1.0f;
	e.u[1] = 0.0f;
	e.v[0] = 0.0f;
	e.v[1] = 1.0f;
	e.kv = 1.0f;
	e.valid = 0;
	return e;
}

/* ── Buffers ────────────────────────────────────────────────────────────────────────────────────────────────── */
int uh_track_init(UhTrack *t, int w, int h)
{
	size_t n = (size_t)w * (size_t)h;
	memset(t, 0, sizeof(*t));
	if (w < PATCH * 2 || h < PATCH * 2 || w > UH_TRACK_W * 2 || h > UH_TRACK_H_MAX * 2)
		return -1;
	t->w = w;
	t->h = h;
	t->hw = w / 2;
	t->hh = h / 2;
	t->qw = w / 4;
	t->qh = h / 4;
	t->band = malloc(n * sizeof(int16_t));
	t->half = malloc(n / 4 * sizeof(int16_t) + 64);
	t->quarter = malloc(n / 16 * sizeof(int16_t) + 64);
	t->prev_half = malloc(n / 4 * sizeof(int16_t) + 64);
	t->prev_quarter = malloc(n / 16 * sizeof(int16_t) + 64);
	t->blur = malloc((n / 16 + 64) * 2 * sizeof(uint16_t) + (size_t)w * sizeof(int32_t) * 2);
	t->integ = malloc((n + (size_t)w + (size_t)h + 1) * sizeof(int32_t));
	t->integ2 = malloc((n + (size_t)w + (size_t)h + 1) * sizeof(int64_t));
	t->score = malloc(n * sizeof(float));
	if (!t->band || !t->half || !t->quarter || !t->prev_half || !t->prev_quarter || !t->blur || !t->integ ||
		!t->integ2 || !t->score) {
		uh_track_free(t);
		return -1;
	}
	t->state = UH_TRACK_NONE;
	return 0;
}

void uh_track_free(UhTrack *t)
{
	free(t->band);
	free(t->half);
	free(t->quarter);
	free(t->prev_half);
	free(t->prev_quarter);
	free(t->blur);
	free(t->integ);
	free(t->integ2);
	free(t->score);
	memset(t, 0, sizeof(*t));
}

/* ── The texture (zone_tracker._bandpass): the picture minus its blur of σ ≈ 8 working px ──────────────────── */
/* One box pass of width 2r+1 over n values (clamped at the ends), src → dst, both stride 1. */
static void box_pass(const int32_t *src, int32_t *dst, int n, int r)
{
	int32_t s = 0;  /* sums of at most 5 values <= 4080 (4×4 pixel sums): 32 bits; no 64-bit division per value */
	int d = 2 * r + 1;
	for (int k = -r; k <= r; k++)
		s += src[clampi(k, 0, n - 1)];
	for (int i = 0; i < n; i++) {
		dst[i] = (int32_t)((s + d / 2) / d);
		s += src[clampi(i + r + 1, 0, n - 1)] - src[clampi(i - r, 0, n - 1)];
	}
}

/* The blur at a quarter of the size (σ = 2 there: box passes 5, 3, 3, 3 → σ² = 2 + 3·2/3 = 4), then enlarged
 * (bilinear): the blur is smooth, so this is the station's σ 8 for a sixteenth of the work. */
static void make_band(UhTrack *t, const uint8_t *gray, int stride)
{
	int w = t->w, h = t->h, qw = (w + 3) / 4, qh = (h + 3) / 4;
	int32_t *q = (int32_t *)t->integ;        /* scratch: qw × qh sums of 4×4 (×16) */
	int32_t *tmp = q + qw * qh;
	int32_t *line = (int32_t *)t->integ2;    /* scratch rows */
	static const int radii[4] = {2, 1, 1, 1};

	for (int qy = 0; qy < qh; qy++)
		for (int qx = 0; qx < qw; qx++) {
			int32_t s = 0;
			if (qy * 4 + 3 < h && qx * 4 + 3 < w) {  /* inside the frame: no clamping */
				const uint8_t *row = gray + (size_t)(qy * 4) * (size_t)stride + qx * 4;
				for (int dy = 0; dy < 4; dy++, row += stride)
					s += row[0] + row[1] + row[2] + row[3];
				q[qy * qw + qx] = s;
				continue;
			}
			for (int dy = 0; dy < 4; dy++) {
				const uint8_t *row = gray + (size_t)clampi(qy * 4 + dy, 0, h - 1) * (size_t)stride;
				for (int dx = 0; dx < 4; dx++)
					s += row[clampi(qx * 4 + dx, 0, w - 1)];
			}
			q[qy * qw + qx] = s;
		}
	/* rows, then columns */
	for (int p = 0; p < 4; p++) {
		for (int y = 0; y < qh; y++) {
			box_pass(q + y * qw, line, qw, radii[p]);
			memcpy(q + y * qw, line, (size_t)qw * sizeof(int32_t));
		}
		for (int x = 0; x < qw; x++) {
			for (int y = 0; y < qh; y++)
				tmp[y] = q[y * qw + x];
			box_pass(tmp, line, qh, radii[p]);
			for (int y = 0; y < qh; y++)
				q[y * qw + x] = line[y];
		}
	}
	/* enlarged ×4 (centres of the 4×4 blocks at 4i + 1.5) and taken from 4 × the picture */
	{
		int32_t *rowv = line;  /* one blurred row at full height position, qw values (×16 ×256) */
		int16_t xa[UH_TRACK_W * 2], xb[UH_TRACK_W * 2], wxs[UH_TRACK_W * 2];  /* per column, the same every row */
		for (int x = 0; x < w; x++) {
			float fx = ((float)x - 1.5f) / 4.0f;
			int x0 = (int)floorf(fx);
			wxs[x] = (int16_t)(int)((fx - (float)x0) * 256.0f + 0.5f);
			xa[x] = (int16_t)clampi(x0, 0, qw - 1);
			xb[x] = (int16_t)clampi(x0 + 1, 0, qw - 1);
		}
		for (int y = 0; y < h; y++) {
			float fy = ((float)y - 1.5f) / 4.0f;
			int y0 = (int)floorf(fy);
			int wy = (int)((fy - (float)y0) * 256.0f + 0.5f);
			int ya = clampi(y0, 0, qh - 1), yb = clampi(y0 + 1, 0, qh - 1);
			const uint8_t *src = gray + (size_t)y * (size_t)stride;
			int16_t *dst = t->band + (size_t)y * (size_t)w;
			for (int x = 0; x < qw; x++)
				rowv[x] = q[ya * qw + x] * (256 - wy) + q[yb * qw + x] * wy;
			for (int x = 0; x < w; x++) {
				int wx = wxs[x];
				/* blur ×16 (block sums) ×65536 (weights) → the blur ×4 = /(16·65536/4); at most 4080·65536 < 2³¹ */
				int32_t b = rowv[xa[x]] * (256 - wx) + rowv[xb[x]] * wx;
				int32_t blur4 = (b + (1 << 17)) >> 18;
				dst[x] = (int16_t)(BAND_K * (int32_t)src[x] - blur4);
			}
		}
	}
}

/* 2×2 averages: src (sw × sh) → dst (sw/2 × sh/2) */
static void halve(const int16_t *src, int sw, int sh, int16_t *dst)
{
	int dw = sw / 2, dh = sh / 2;
	for (int y = 0; y < dh; y++) {
		const int16_t *a = src + (size_t)(2 * y) * (size_t)sw, *b = a + sw;
		int16_t *d = dst + (size_t)y * (size_t)dw;
		for (int x = 0; x < dw; x++)
			d[x] = (int16_t)((a[2 * x] + a[2 * x + 1] + b[2 * x] + b[2 * x + 1]) / 4);
	}
}

void uh_track_frame(UhTrack *t, const uint8_t *gray, int stride)
{
	int16_t *s;
	/* the last frame's small pictures become the previous ones (the surroundings are matched against them) */
	s = t->prev_half;
	t->prev_half = t->half;
	t->half = s;
	s = t->prev_quarter;
	t->prev_quarter = t->quarter;
	t->quarter = s;
	t->have_prev = t->frames++ > 0;
	t->gray = gray;
	t->gstride = stride;
	make_band(t, gray, stride);
	halve(t->band, t->w, t->h, t->half);
	halve(t->half, t->hw, t->hh, t->quarter);
}

/* ── Normalised cross-correlation over a region (zone_tracker._ncc) ───────────────────────────────────────── */
static int64_t dot16(const int16_t *a, const int16_t *b, int n)
{
#ifdef UH_TRACK_NEON
	int32x4_t acc = vdupq_n_s32(0);
	int i = 0;
	for (; i + 8 <= n; i += 8) {
		int16x8_t va = vld1q_s16(a + i), vb = vld1q_s16(b + i);
		acc = vmlal_s16(acc, vget_low_s16(va), vget_low_s16(vb));
		acc = vmlal_s16(acc, vget_high_s16(va), vget_high_s16(vb));
	}
	int64x2_t s2 = vpaddlq_s32(acc);
	int64_t s = vgetq_lane_s64(s2, 0) + vgetq_lane_s64(s2, 1);
	for (; i < n; i++)
		s += (int32_t)a[i] * b[i];
	return s;
#else
	int64_t s = 0;
	for (int i = 0; i < n; i++)
		s += (int32_t)a[i] * b[i];
	return s;
#endif
}

/* The normalised score of one place from its correlation and the region's integral images. */
static float ncc_score(const int32_t *S, const int64_t *Q, int iw1, int x, int y, int tw, int th, int n, int64_t tn2,
	int64_t corr)
{
	int64_t sum = (int64_t)S[(y + th) * iw1 + x + tw] - S[y * iw1 + x + tw] - S[(y + th) * iw1 + x] + S[y * iw1 + x];
	int64_t sq = Q[(y + th) * iw1 + x + tw] - Q[y * iw1 + x + tw] - Q[(y + th) * iw1 + x] + Q[y * iw1 + x];
	double var = (double)sq - (double)sum * (double)sum / n;
	double norm = sqrt((var > 0 ? var : 0) * (double)tn2);
	return norm > 1e-6 ? (float)((double)corr / norm) : 0.0f;
}

/* Score of a zero-mean template (tw × th, its Σt² = tn2) at every place in the region [x0, x1) × [y0, y1) of img
 * (iw wide) where it fits: out is (x1 − x0 − tw + 1) × (y1 − y0 − th + 1). */
static void ncc(UhTrack *t, const int16_t *img, int iw, int x0, int y0, int x1, int y1, const int16_t *templ, int tw,
	int th, int64_t tn2, float *out)
{
	int rw = x1 - x0, rh = y1 - y0, sw = rw - tw + 1, sh = rh - th + 1, n = tw * th;
	int32_t *S = t->integ;
	int64_t *Q = t->integ2;
	int iw1 = rw + 1;

	for (int x = 0; x <= rw; x++) {
		S[x] = 0;
		Q[x] = 0;
	}
	for (int y = 0; y < rh; y++) {
		const int16_t *row = img + (size_t)(y0 + y) * (size_t)iw + x0;
		int32_t rs = 0;
		int64_t rq = 0;
		S[(y + 1) * iw1] = 0;
		Q[(y + 1) * iw1] = 0;
		for (int x = 0; x < rw; x++) {
			rs += row[x];
			rq += (int32_t)row[x] * row[x];
			S[(y + 1) * iw1 + x + 1] = S[y * iw1 + x + 1] + rs;
			Q[(y + 1) * iw1 + x + 1] = Q[y * iw1 + x + 1] + rq;
		}
	}
	for (int y = 0; y < sh; y++) {
		int x = 0;
#ifdef UH_TRACK_NEON
		/* four places at once: each template row loaded once, the picture row loaded once per 8 columns and
		 * shifted (vext) for the four places; every place sums in its own 32-bit lanes, widened once:
		 * |picture| ≤ 1020, |template| ≤ 2040, at most NCC_LANES_MAX / 4 products a lane → < 2³¹, so the sums are
		 * exactly dot16's. The vector loads read up to 16 values from a place: only where the region has them. */
		if (n <= NCC_LANES_MAX && tw >= 8)
			for (; x + 3 < sw && x0 + x + (tw & ~7) + 8 <= iw; x += 4) {
				int32x4_t a0 = vdupq_n_s32(0), a1 = a0, a2 = a0, a3 = a0;
				int64_t c[4] = {0, 0, 0, 0};
				for (int ty = 0; ty < th; ty++) {
					const int16_t *ta = templ + ty * tw, *ib = img + (size_t)(y0 + y + ty) * (size_t)iw + x0 + x;
					int i = 0;
					int16x8_t b0 = vld1q_s16(ib);
					for (; i + 8 <= tw; i += 8) {
						int16x8_t va = vld1q_s16(ta + i), b1 = vld1q_s16(ib + i + 8);
						int16x4_t tl = vget_low_s16(va), th4 = vget_high_s16(va);
						int16x8_t s1 = vextq_s16(b0, b1, 1), s2 = vextq_s16(b0, b1, 2), s3 = vextq_s16(b0, b1, 3);
						a0 = vmlal_s16(a0, tl, vget_low_s16(b0));
						a0 = vmlal_s16(a0, th4, vget_high_s16(b0));
						a1 = vmlal_s16(a1, tl, vget_low_s16(s1));
						a1 = vmlal_s16(a1, th4, vget_high_s16(s1));
						a2 = vmlal_s16(a2, tl, vget_low_s16(s2));
						a2 = vmlal_s16(a2, th4, vget_high_s16(s2));
						a3 = vmlal_s16(a3, tl, vget_low_s16(s3));
						a3 = vmlal_s16(a3, th4, vget_high_s16(s3));
						b0 = b1;
					}
					for (; i < tw; i++)
						for (int k = 0; k < 4; k++)
							c[k] += (int32_t)ta[i] * ib[i + k];
				}
				{
					int64x2_t p0 = vpaddlq_s32(a0), p1 = vpaddlq_s32(a1), p2 = vpaddlq_s32(a2), p3 = vpaddlq_s32(a3);
					c[0] += vgetq_lane_s64(p0, 0) + vgetq_lane_s64(p0, 1);
					c[1] += vgetq_lane_s64(p1, 0) + vgetq_lane_s64(p1, 1);
					c[2] += vgetq_lane_s64(p2, 0) + vgetq_lane_s64(p2, 1);
					c[3] += vgetq_lane_s64(p3, 0) + vgetq_lane_s64(p3, 1);
				}
				for (int k = 0; k < 4; k++)
					out[y * sw + x + k] = ncc_score(S, Q, iw1, x + k, y, tw, th, n, tn2, c[k]);
			}
#endif
		for (; x < sw; x++) {
			int64_t corr = 0;
			for (int ty = 0; ty < th; ty++)
				corr += dot16(templ + ty * tw, img + (size_t)(y0 + y + ty) * (size_t)iw + x0 + x, tw);
			out[y * sw + x] = ncc_score(S, Q, iw1, x, y, tw, th, n, tn2, corr);
		}
	}
	t->work += (uint64_t)sw * (uint64_t)sh * (uint64_t)n;
}

/* ── The peak of a score map (zone_tracker._peak / _slide) ─────────────────────────────────────────────────── */
static float sample(const float *s, int sw, int y0, int x0, float fy, float fx)
{
	return s[y0 * sw + x0] * (1 - fx) * (1 - fy) + s[y0 * sw + x0 + 1] * fx * (1 - fy) +
		s[(y0 + 1) * sw + x0] * (1 - fx) * fy + s[(y0 + 1) * sw + x0 + 1] * fx * fy;
}

static float slide(const float *s, int sw, int sh, int iy, int ix, const float v[2], float best)
{
	static const float steps[4] = {2.0f, 4.0f, 8.0f, 16.0f};
	float drop = 2.0f * (1.0f - best), slid = 0.0f;
	if (drop < SLIDE_DROP)
		drop = SLIDE_DROP;
	for (int k = 0; k < 4; k++)
		for (int sign = -1; sign <= 1; sign += 2) {
			float y = (float)iy + (float)sign * steps[k] * v[1], x = (float)ix + (float)sign * steps[k] * v[0];
			if (!(y >= 0 && y < (float)(sh - 1) && x >= 0 && x < (float)(sw - 1)))
				continue;
			int y0 = (int)y, x0 = (int)x;
			if (best - sample(s, sw, y0, x0, y - (float)y0, x - (float)x0) < drop)
				slid = steps[k];
		}
	return slid;
}

/* The best place (py, px) to a fraction of a pixel, its score and error; near_y/near_x ≥ 0: of places as good, the
 * nearest one. */
static float peak(const float *s, int sw, int sh, float near_y, float near_x, float *py, float *px, Err *err)
{
	int iy = 0, ix = 0;
	float pick = -1e30f;
	for (int y = 0; y < sh; y++)
		for (int x = 0; x < sw; x++) {
			float v = s[y * sw + x];
			if (near_y > -1e8f) {
				float dy = (float)y - near_y, dx = (float)x - near_x;
				v -= NEAR * (dy * dy + dx * dx);
			}
			if (v > pick) {
				pick = v;
				iy = y;
				ix = x;
			}
		}
	float best = s[iy * sw + ix];
	*err = err_default();
	*py = (float)iy;
	*px = (float)ix;
	if (!(iy > 0 && iy < sh - 1 && ix > 0 && ix < sw - 1))
		return best;
#define N(dy, dx) s[(iy + (dy)) * sw + ix + (dx)]
	float gx = (N(0, 1) - N(0, -1)) / 2, gy = (N(1, 0) - N(-1, 0)) / 2;
	float hxx = N(0, 1) - 2 * N(0, 0) + N(0, -1), hyy = N(1, 0) - 2 * N(0, 0) + N(-1, 0);
	float hxy = (N(1, 1) - N(1, -1) - N(-1, 1) + N(-1, -1)) / 4;
#undef N
	/* curv = −Hessian: positive at a peak. Its eigenvalues ascending (vals0 ≤ vals1) and vectors. */
	float a = -hxx, b = -hxy, c = -hyy;
	float m = (a + c) / 2, d = sqrtf(((a - c) / 2) * ((a - c) / 2) + b * b);
	float vals0 = m - d, vals1 = m + d;
	float u[2], v[2];
	if (fabsf(b) > 1e-12f) {
		float n1, ux = vals1 - c, uy = b;
		n1 = sqrtf(ux * ux + uy * uy);
		u[0] = ux / n1;
		u[1] = uy / n1;
	} else if (a >= c) {
		u[0] = 1;
		u[1] = 0;
	} else {
		u[0] = 0;
		u[1] = 1;
	}
	v[0] = -u[1];
	v[1] = u[0];
	if (vals1 > 1e-9f) {
		float one = 1.0f - best;
		if (one < 1e-4f)
			one = 1e-4f;
		err->across = clampf(ERROR_K * sqrtf(one / vals1), ERROR_MIN, ERROR_MAX);
		err->u[0] = u[0];
		err->u[1] = u[1];
		err->v[0] = v[0];
		err->v[1] = v[1];
		float sl = slide(s, sw, sh, iy, ix, v, best);
		err->kv = sl >= RIDGE ? INFINITY : fmaxf(1.0f, sl / 2 / err->across);
		err->valid = 1;
	}
	float dx, dy;
	if (vals0 > 1e-9f) {  /* a true peak: one Newton step to its top (curv · d = g) */
		float det = a * c - b * b;
		dx = (c * gx - b * gy) / det;
		dy = (a * gy - b * gx) / det;
	} else {  /* a ridge: only across it, one direction at a time */
		dx = hxx > -1e-9f ? 0.0f : gx / -hxx;
		dy = hyy > -1e-9f ? 0.0f : gy / -hyy;
	}
	*py = (float)iy + clampf(dy, -0.5f, 0.5f);
	*px = (float)ix + clampf(dx, -0.5f, 0.5f);
	return best;
}

/* ── The patch ─────────────────────────────────────────────────────────────────────────────────────────────── */
static int64_t norm2(const int16_t *p, int n)
{
	int64_t s = 0;
	for (int i = 0; i < n; i++)
		s += (int32_t)p[i] * p[i];
	return s;
}

/* The integer top-left of the PATCH square with its middle nearest (cx, cy), inside the frame. */
static void patch_at(const UhTrack *t, float cx, float cy, int *x0, int *y0)
{
	*x0 = clampi((int)lroundf(cx - PATCH / 2.0f), 0, t->w - PATCH);
	*y0 = clampi((int)lroundf(cy - PATCH / 2.0f), 0, t->h - PATCH);
}

/* A zero-mean int16 copy of a float template; returns Σt². */
static int64_t to_int(const float *f, int16_t *out, int n)
{
	double mean = 0;
	for (int i = 0; i < n; i++)
		mean += f[i];
	mean /= n;
	for (int i = 0; i < n; i++)
		out[i] = (int16_t)lrintf(clampf((float)(f[i] - mean), -32000.0f, 32000.0f));
	return norm2(out, n);
}

/* A half-size template (2×2 averages) of a PATCH template: PATCH/2 square, zero mean; returns Σt². */
static int64_t half_templ(const int16_t *full, int16_t *out)
{
	int hp = PATCH / 2;
	float f[(PATCH / 2) * (PATCH / 2)];
	for (int y = 0; y < hp; y++)
		for (int x = 0; x < hp; x++) {
			const int16_t *a = full + 2 * y * PATCH + 2 * x;
			f[y * hp + x] = (float)(a[0] + a[1] + a[PATCH] + a[PATCH + 1]) / 4.0f;
		}
	return to_int(f, out, hp * hp);
}

typedef struct {
	float x, y, score;
	Err err;
} Found;

/* zone_tracker._search: the best place of the template within `radius` of (cx, cy). Wider than DIRECT_MAX: found at
 * half size first, then exactly close to it. */
static Found search(UhTrack *t, float cx, float cy, float radius, const int16_t *templ, int64_t tn2)
{
	Found f;
	f.x = cx;
	f.y = cy;
	f.score = -1.0f;
	f.err = err_default();
	if (radius > DIRECT_MAX) {
		int16_t ht[(PATCH / 2) * (PATCH / 2)];
		int64_t hn2 = half_templ(templ, ht);
		int hp = PATCH / 2;
		float hr = radius / 2, hcx = cx / 2, hcy = cy / 2;
		int x0 = clampi((int)(hcx - hp / 2.0f - hr), 0, t->hw), y0 = clampi((int)(hcy - hp / 2.0f - hr), 0, t->hh);
		int x1 = clampi((int)(hcx + hp / 2.0f + hr) + 1, 0, t->hw), y1 = clampi((int)(hcy + hp / 2.0f + hr) + 1, 0, t->hh);
		float py, px;
		Err e;
		if (x1 - x0 < hp || y1 - y0 < hp || hn2 <= 0)
			return f;
		ncc(t, t->half, t->hw, x0, y0, x1, y1, ht, hp, hp, hn2, t->score);
		(void)peak(t->score, x1 - x0 - hp + 1, y1 - y0 - hp + 1, hcy - hp / 2.0f - (float)y0,
			hcx - hp / 2.0f - (float)x0, &py, &px, &e);
		cx = 2.0f * ((float)x0 + px + hp / 2.0f);
		cy = 2.0f * ((float)y0 + py + hp / 2.0f);
		radius = FINE_AROUND;
	}
	{
		int x0 = clampi((int)(cx - PATCH / 2.0f - radius), 0, t->w), y0 = clampi((int)(cy - PATCH / 2.0f - radius), 0, t->h);
		int x1 = clampi((int)(cx + PATCH / 2.0f + radius) + 1, 0, t->w);
		int y1 = clampi((int)(cy + PATCH / 2.0f + radius) + 1, 0, t->h);
		float py, px;
		if (x1 - x0 < PATCH || y1 - y0 < PATCH || tn2 <= 0)
			return f;
		ncc(t, t->band, t->w, x0, y0, x1, y1, templ, PATCH, PATCH, tn2, t->score);
		f.score = peak(t->score, x1 - x0 - PATCH + 1, y1 - y0 - PATCH + 1, cy - PATCH / 2.0f - (float)y0,
			cx - PATCH / 2.0f - (float)x0, &py, &px, &f.err);
		f.x = (float)x0 + px + PATCH / 2.0f;
		f.y = (float)y0 + py + PATCH / 2.0f;
	}
	return f;
}

/* zone_tracker._search_both: its look now; when not sure, its look at the click too. */
static Found search_both(UhTrack *t, float cx, float cy, float radius, int *by_first)
{
	Found f = search(t, cx, cy, radius, t->templ_i, t->templ_n2), g;
	*by_first = 0;
	if (f.score >= GOOD)
		return f;
	g = search(t, cx, cy, radius, t->first_i, t->first_n2);
	if (g.score > f.score) {
		*by_first = 1;
		return g;
	}
	return f;
}

static int keeps_its_look(UhTrack *t, float x, float y)
{
	Found f = search(t, x, y, ANCHOR_PX + 1, t->first_i, t->first_n2);
	return f.score >= ANCHOR_OK && fabsf(f.x - x) <= ANCHOR_PX && fabsf(f.y - y) <= ANCHOR_PX;
}

/* zone_tracker._find_again: the whole frame (at half size, then exactly), only a place clearly better than any other. */
static Found find_again(UhTrack *t)
{
	Found best;
	int hp = PATCH / 2;
	best.x = best.y = 0;
	best.score = -1.0f;
	best.err = err_default();
	for (int k = 0; k < 2; k++) {
		const int16_t *templ = k ? t->first_i : t->templ_i;
		int64_t tn2 = k ? t->first_n2 : t->templ_n2;
		int16_t ht[(PATCH / 2) * (PATCH / 2)];
		int64_t hn2 = half_templ(templ, ht);
		int sw = t->hw - hp + 1, sh = t->hh - hp + 1;
		float py, px, top, others = -1.0f;
		Err e;
		if (hn2 <= 0 || sw < 1 || sh < 1)
			continue;
		ncc(t, t->half, t->hw, 0, 0, t->hw, t->hh, ht, hp, hp, hn2, t->score);
		top = peak(t->score, sw, sh, -1e9f, -1e9f, &py, &px, &e);
		{
			int iy = (int)lroundf(py), ix = (int)lroundf(px);
			for (int y = 0; y < sh; y++)
				for (int x = 0; x < sw; x++)
					if ((abs(y - iy) > hp / 2 || abs(x - ix) > hp / 2) && t->score[y * sw + x] > others)
						others = t->score[y * sw + x];
		}
		if (top - others < DISTINCT)
			continue;
		{
			Found f = search(t, 2.0f * (px + hp / 2.0f), 2.0f * (py + hp / 2.0f), 3, templ, tn2);
			if (f.score > best.score)
				best = f;
		}
	}
	return best;
}

/* zone_tracker._surroundings: how the picture round the target moved since the last frame (working px), or 0 when it
 * cannot be told. Found at a quarter of the size, then at half (the station matched at half over the whole radius). */
static int surroundings(UhTrack *t, float cx, float cy, float vx, float vy, float *mx, float *my)
{
	int g = CTX_GAP, w = t->w, h = t->h;
	int bx0 = clampi((int)(cx - CTX / 2.0f), g, w), bx1 = clampi((int)(cx + CTX / 2.0f), 0, w - g);
	int by0 = clampi((int)(cy - CTX / 2.0f), g, h), by1 = clampi((int)(cy + CTX / 2.0f), 0, h - g);
	if (!t->have_prev || bx1 - bx0 < PATCH || by1 - by0 < PATCH)
		return 0;
	/* at a quarter: the box's quarter, searched round where the motion so far puts it */
	int qx0 = bx0 / 4, qy0 = by0 / 4, qx1 = bx1 / 4, qy1 = by1 / 4, tw = qx1 - qx0, th = qy1 - qy0;
	int16_t templ[(CTX / 4 + 1) * (CTX / 4 + 1)];
	float f[(CTX / 4 + 1) * (CTX / 4 + 1)];
	double mean = 0, var = 0;
	if (tw < 4 || th < 4 || tw > CTX / 4 + 1 || th > CTX / 4 + 1)
		return 0;
	for (int y = 0; y < th; y++)
		for (int x = 0; x < tw; x++) {
			f[y * tw + x] = t->prev_quarter[(qy0 + y) * t->qw + qx0 + x];
			mean += f[y * tw + x];
		}
	mean /= tw * th;
	for (int i = 0; i < tw * th; i++)
		var += (f[i] - mean) * (f[i] - mean);
	/* zone_tracker: the half-size box's std < FLAT_TEXTURE/2 in sums of 4 = FLAT_TEXTURE/8 grey; here ×BAND_K */
	if (sqrt(var / (tw * th)) < FLAT_TEXTURE / 8.0 * BAND_K)
		return 0;
	int64_t tn2 = to_int(f, templ, tw * th);
	float r = CTX_RADIUS / 4.0f, hx = vx / 4, hy = vy / 4;
	int sx0 = clampi((int)((float)qx0 + hx - r), 0, t->qw), sy0 = clampi((int)((float)qy0 + hy - r), 0, t->qh);
	int sx1 = clampi((int)((float)qx1 + hx + r) + 1, 0, t->qw), sy1 = clampi((int)((float)qy1 + hy + r) + 1, 0, t->qh);
	if (sx1 - sx0 < tw || sy1 - sy0 < th || tn2 <= 0)
		return 0;
	ncc(t, t->quarter, t->qw, sx0, sy0, sx1, sy1, templ, tw, th, tn2, t->score);
	int sw = sx1 - sx0 - tw + 1, sh = sy1 - sy0 - th + 1;
	float best = -2.0f;
	for (int i = 0; i < sw * sh; i++)
		if (t->score[i] > best)
			best = t->score[i];
	if (best < CTX_OK)
		return 0;
	/* of the places as good as the best, the one nearest to where they should be */
	float eq = fminf(fmaxf(SLIDE_DROP, 2.0f * (1.0f - best)), CTX_EQUAL);
	float ey = (float)qy0 + hy - (float)sy0, ex = (float)qx0 + hx - (float)sx0, nd = 1e30f;
	int iy = 0, ix = 0;
	for (int y = 0; y < sh; y++)
		for (int x = 0; x < sw; x++)
			if (t->score[y * sw + x] >= best - eq) {
				float d = ((float)y - ey) * ((float)y - ey) + ((float)x - ex) * ((float)x - ex);
				if (d < nd) {
					nd = d;
					iy = y;
					ix = x;
				}
			}
	{
		/* as good farther off (an edge): its motion that way is not known (CTX_SPREAD half px = 1 quarter px) */
		int spread = 0;
		for (int y = 0; y < sh && !spread; y++)
			for (int x = 0; x < sw; x++)
				if (t->score[y * sw + x] >= best - eq && (y - iy) * (y - iy) + (x - ix) * (x - ix) > (CTX_SPREAD / 2) * (CTX_SPREAD / 2)) {
					spread = 1;
					break;
				}
		t->ctx_slides = spread;
	}
	/* exactly at half size, ±2 round it (the box at half size from the previous frame) */
	{
		int hx0 = bx0 / 2, hy0 = by0 / 2, hx1 = bx1 / 2, hy1 = by1 / 2, htw = hx1 - hx0, hth = hy1 - hy0;
		static int16_t ht[(CTX / 2 + 2) * (CTX / 2 + 2)];
		static float hf[(CTX / 2 + 2) * (CTX / 2 + 2)];
		float cyh = 2.0f * (float)(sy0 + iy), cxh = 2.0f * (float)(sx0 + ix);  /* the box's top-left now, half px */
		int rx0, ry0, rx1, ry1, rsw, rsh;
		float py, px;
		if (htw > CTX / 2 + 2 || hth > CTX / 2 + 2)
			return 0;
		for (int y = 0; y < hth; y++)
			for (int x = 0; x < htw; x++)
				hf[y * htw + x] = t->prev_half[(hy0 + y) * t->hw + hx0 + x];
		int64_t hn2 = to_int(hf, ht, htw * hth);
		/* the quarter box started at qx0·2 half px; the found place moved it by (cxh − 2·qx0) */
		float bx = (float)hx0 + (cxh - 2.0f * (float)qx0), by = (float)hy0 + (cyh - 2.0f * (float)qy0);
		rx0 = clampi((int)bx - 2, 0, t->hw);
		ry0 = clampi((int)by - 2, 0, t->hh);
		rx1 = clampi((int)bx + htw + 3, 0, t->hw);
		ry1 = clampi((int)by + hth + 3, 0, t->hh);
		if (rx1 - rx0 < htw || ry1 - ry0 < hth || hn2 <= 0)
			return 0;
		ncc(t, t->half, t->hw, rx0, ry0, rx1, ry1, ht, htw, hth, hn2, t->score);
		rsw = rx1 - rx0 - htw + 1;
		rsh = ry1 - ry0 - hth + 1;
		{
			int jy = 0, jx = 0;
			float b = -2.0f, fy = 0, fx = 0;
			for (int y = 0; y < rsh; y++)
				for (int x = 0; x < rsw; x++)
					if (t->score[y * rsw + x] > b) {
						b = t->score[y * rsw + x];
						jy = y;
						jx = x;
					}
			if (jy > 0 && jy < rsh - 1) {
				float a = t->score[(jy - 1) * rsw + jx], c = t->score[(jy + 1) * rsw + jx];
				if (a - 2 * b + c < -1e-9f)
					fy = clampf(0.5f * (a - c) / (a - 2 * b + c), -0.5f, 0.5f);
			}
			if (jx > 0 && jx < rsw - 1) {
				float a = t->score[jy * rsw + jx - 1], c = t->score[jy * rsw + jx + 1];
				if (a - 2 * b + c < -1e-9f)
					fx = clampf(0.5f * (a - c) / (a - 2 * b + c), -0.5f, 0.5f);
			}
			py = (float)(ry0 + jy) + fy;
			px = (float)(rx0 + jx) + fx;
		}
		*mx = 2.0f * (px - (float)hx0);
		*my = 2.0f * (py - (float)hy0);
	}
	return 1;
}

/* ── The shown point (zone_tracker.SteadyPoint) ────────────────────────────────────────────────────────────── */
static void steady_start(UhTrack *t, float x, float y)
{
	t->steady.pos[0] = x;
	t->steady.pos[1] = y;
	t->steady.ridge = 0;
	t->steady.error = -1.0f;  /* the first match's own error at first */
}

static void steady_update(UhTrack *t, float x, float y, const Err *e, const float *carried)
{
	Err d = e && e->valid ? *e : err_default();
	float diff[2] = {x - t->steady.pos[0], y - t->steady.pos[1]};
	float parts[2];
	int np = 0;
	t->steady.error = t->steady.error < 0 ? d.across : t->steady.error + 0.3f * (d.across - t->steady.error);
	t->steady.ridge = 0;
	/* the surest way (k = 1) */
	parts[np++] = (diff[0] * d.u[0] + diff[1] * d.u[1]) / t->steady.error;
	if (isinf(d.kv)) {  /* along a plain edge: nothing known that way */
		float along_d = diff[0] * d.v[0] + diff[1] * d.v[1];
		diff[0] -= along_d * d.v[0];
		diff[1] -= along_d * d.v[1];
		float along = carried ? carried[0] * d.v[0] + carried[1] * d.v[1] : 0.0f;
		if (fabsf(along) >= CARRY_MIN) {
			t->steady.pos[0] += along * d.v[0];
			t->steady.pos[1] += along * d.v[1];
		}
		t->steady.ridge = 1;
	} else {
		parts[np++] = (diff[0] * d.v[0] + diff[1] * d.v[1]) / (t->steady.error * d.kv);
	}
	float r = 0;
	for (int i = 0; i < np; i++)
		r += parts[i] * parts[i];
	r = sqrtf(r);
	float tt = clampf((r - ERROR_IN) / (ERROR_OUT - ERROR_IN), 0.0f, 1.0f);
	float gain = STILL_GAIN + (1 - STILL_GAIN) * tt * tt * (3 - 2 * tt);
	t->steady.pos[0] += gain * diff[0];
	t->steady.pos[1] += gain * diff[1];
}

/* ── Capture, follow, release ──────────────────────────────────────────────────────────────────────────────── */
static void show(UhTrack *t)
{
	t->x = t->pos[0] + t->offset[0];
	t->y = t->pos[1] + t->offset[1];
}

int uh_track_lock(UhTrack *t, float x, float y)
{
	int x0, y0;
	float f[PATCH * PATCH];
	double mean = 0, var = 0, rawm = 0, rawv = 0;

	uh_track_release(t);
	x = clampf(x, 0, (float)(t->w - 1));
	y = clampf(y, 0, (float)(t->h - 1));
	patch_at(t, x, y, &x0, &y0);
	for (int yy = 0; yy < PATCH; yy++)
		for (int xx = 0; xx < PATCH; xx++) {
			f[yy * PATCH + xx] = (float)t->band[(y0 + yy) * t->w + x0 + xx];
			mean += f[yy * PATCH + xx];
		}
	mean /= PATCH * PATCH;
	for (int i = 0; i < PATCH * PATCH; i++)
		var += (f[i] - mean) * (f[i] - mean);
	/* the plain picture's spread there (sky, water: nothing even in its brightness) */
	{
		double n = PATCH * PATCH;
		for (int yy = 0; yy < PATCH; yy++)
			for (int xx = 0; xx < PATCH; xx++)
				rawm += t->gray[(size_t)(y0 + yy) * (size_t)t->gstride + x0 + xx];
		rawm /= n;
		for (int yy = 0; yy < PATCH; yy++)
			for (int xx = 0; xx < PATCH; xx++) {
				double v = t->gray[(size_t)(y0 + yy) * (size_t)t->gstride + x0 + xx] - rawm;
				rawv += v * v;
			}
		rawv = sqrt(rawv / n);
	}
	t->offset[0] = x - ((float)x0 + PATCH / 2.0f);
	t->offset[1] = y - ((float)y0 + PATCH / 2.0f);
	if (rawv < FLAT || sqrt(var / (PATCH * PATCH)) < FLAT_TEXTURE * BAND_K)
		return -1;  /* sky, water, a plain field: nothing there */
	for (int i = 0; i < PATCH * PATCH; i++)
		t->templ[i] = (float)(f[i] - mean);
	t->templ_n2 = to_int(t->templ, t->templ_i, PATCH * PATCH);
	memcpy(t->first_i, t->templ_i, sizeof(t->first_i));
	t->first_n2 = t->templ_n2;
	t->pos[0] = t->found[0] = (float)x0 + PATCH / 2.0f;
	t->pos[1] = t->found[1] = (float)y0 + PATCH / 2.0f;
	t->vel[0] = t->vel[1] = t->rel[0] = t->rel[1] = 0;
	steady_start(t, t->pos[0], t->pos[1]);
	t->tied = 1;
	t->state = UH_TRACK_HOLD;
	t->outside = 0;
	t->score_now = 1.0f;
	show(t);
	return 0;
}

void uh_track_release(UhTrack *t)
{
	t->state = UH_TRACK_NONE;
	t->outside = 0;
	t->carried = t->weak = t->since_search = 0;
	t->tied = 0;
	t->ctx_slides = 1;
	t->vel[0] = t->vel[1] = t->rel[0] = t->rel[1] = 0;
	t->offset[0] = t->offset[1] = 0;
	t->score_now = 0;
}

static void lose(UhTrack *t, int outside)
{
	t->state = outside ? UH_TRACK_OUT : UH_TRACK_SEARCH;
	t->outside = outside;
	t->since_search = 0;
}

static int carry(UhTrack *t, float x, float y)
{
	t->carried++;
	t->rel[0] *= REL_KEEP;
	t->rel[1] *= REL_KEEP;
	if (t->carried > CARRIED_MAX) {
		lose(t, 0);
		return t->state;
	}
	t->found[0] = t->pos[0] = x;
	t->found[1] = t->pos[1] = y;
	t->steady.pos[0] = x;
	t->steady.pos[1] = y;
	show(t);
	return t->state;
}

/* The patch learns its look at (lx, ly), to a fraction of a pixel (zone_tracker._patch_sub). */
static void learn(UhTrack *t, float lx, float ly)
{
	float x0 = clampf(lx - PATCH / 2.0f, 0.0f, (float)(t->w - PATCH - 1));
	float y0 = clampf(ly - PATCH / 2.0f, 0.0f, (float)(t->h - PATCH - 1));
	int ix = (int)x0, iy = (int)y0;
	float fx = x0 - (float)ix, fy = y0 - (float)iy;
	static float p[PATCH * PATCH];
	double mean = 0;
	for (int y = 0; y < PATCH; y++) {
		const int16_t *a = t->band + (iy + y) * t->w + ix, *b = a + t->w;
		for (int x = 0; x < PATCH; x++) {
			float top = (float)a[x] * (1 - fx) + (float)a[x + 1] * fx;
			float bot = (float)b[x] * (1 - fx) + (float)b[x + 1] * fx;
			p[y * PATCH + x] = top * (1 - fy) + bot * fy;
			mean += p[y * PATCH + x];
		}
	}
	mean /= PATCH * PATCH;
	for (int i = 0; i < PATCH * PATCH; i++)
		t->templ[i] = (1 - LEARN) * t->templ[i] + LEARN * (float)(p[i] - mean);
	t->templ_n2 = to_int(t->templ, t->templ_i, PATCH * PATCH);
}

static int step(UhTrack *t)
{
	int w = t->w, h = t->h;
	float margin = PATCH / 2.0f, px, py, guess_x, guess_y, moved[2];
	int have_moved, by_first = 0;
	Found f;

	if (t->state == UH_TRACK_NONE)
		return t->state;
	if (t->state == UH_TRACK_SEARCH || t->state == UH_TRACK_OUT) {
		if (++t->since_search < FIND_EVERY)
			return t->state;
		t->since_search = 0;
		f = find_again(t);
		t->score_now = f.score;
		if (f.score < FIND_AGAIN)
			return t->state;
		t->state = UH_TRACK_HOLD;
		t->outside = t->weak = t->carried = 0;
		t->tied = 1;
		t->pos[0] = t->found[0] = f.x;
		t->pos[1] = t->found[1] = f.y;
		t->vel[0] = t->vel[1] = t->rel[0] = t->rel[1] = 0;
		steady_start(t, f.x, f.y);
		show(t);
		return t->state;
	}
	px = t->found[0];
	py = t->found[1];
	t->ctx_slides = 1;
	have_moved = t->tied && surroundings(t, px, py, t->vel[0], t->vel[1], &moved[0], &moved[1]);
	if (have_moved) {
		guess_x = px + moved[0] + t->rel[0];
		guess_y = py + moved[1] + t->rel[1];
	} else {
		guess_x = px + t->vel[0];
		guess_y = py + t->vel[1];
	}
	if (guess_x < margin || guess_y < margin || guess_x > (float)w - margin || guess_y > (float)h - margin) {
		lose(t, 1);  /* the ground leaves the frame: whatever matches at the edge is not it */
		return t->state;
	}
	if (have_moved) {
		float off[2];
		f = search_both(t, guess_x, guess_y, RIDGE + 2, &by_first);
		off[0] = f.x - guess_x;
		off[1] = f.y - guess_y;
		if (f.err.valid && isinf(f.err.kv)) {  /* along a plain edge any place on it is as close */
			float a = off[0] * f.err.v[0] + off[1] * f.err.v[1];
			off[0] -= a * f.err.v[0];
			off[1] -= a * f.err.v[1];
		}
		if (hypotf(off[0], off[1]) > FINE_RADIUS && f.score < GOOD + DISTINCT)
			f.score = -1.0f;
		if (f.score < GOOD)
			f.score = fminf(f.score, WEAK - 1e-6f);
	} else {
		f = search(t, guess_x, guess_y, RADIUS, t->templ_i, t->templ_n2);
		if (f.score < WEAK) {  /* a jolt: look wider once */
			Found g = search(t, px, py, RADIUS * 2, t->templ_i, t->templ_n2);
			if (g.score > f.score)
				f = g;
		}
	}
	t->score_now = f.score;
	if (f.x < margin + 0.5f || f.y < margin + 0.5f || f.x > (float)w - margin - 0.5f || f.y > (float)h - margin - 0.5f) {
		lose(t, 1);  /* the patch touches the frame's edge: the ground is leaving it */
		return t->state;
	}
	if (f.score < WEAK) {
		if (have_moved) {
			t->vel[0] = guess_x - px;
			t->vel[1] = guess_y - py;
			return carry(t, guess_x, guess_y);
		}
		t->weak++;
		t->tied = 0;
		if (t->weak >= LOST_AFTER)
			lose(t, 0);
		return t->state;
	}
	t->weak = 0;
	t->carried = 0;
	t->tied = 1;
	{
		float carried[2] = {moved[0] + t->rel[0], moved[1] + t->rel[1]};
		int use_carried = have_moved && !t->ctx_slides;
		steady_update(t, f.x, f.y, &f.err, use_carried ? carried : NULL);
		t->pos[0] = t->steady.pos[0];
		t->pos[1] = t->steady.pos[1];
	}
	{
		int anchored = f.score >= GOOD && (by_first || keeps_its_look(t, f.x, f.y));
		if (have_moved && anchored) {
			float own[2] = {t->pos[0] - px - moved[0], t->pos[1] - py - moved[1]};
			if (f.err.valid && isinf(f.err.kv)) {
				float a = own[0] * f.err.v[0] + own[1] * f.err.v[1];
				own[0] -= a * f.err.v[0];
				own[1] -= a * f.err.v[1];
			}
			t->rel[0] = 0.5f * own[0] + 0.5f * t->rel[0];
			t->rel[1] = 0.5f * own[1] + 0.5f * t->rel[1];
		} else {
			t->rel[0] *= REL_KEEP;
			t->rel[1] *= REL_KEEP;
		}
		t->vel[0] = 0.6f * (t->pos[0] - px) + 0.4f * t->vel[0];
		t->vel[1] = 0.6f * (t->pos[1] - py) + 0.4f * t->vel[1];
		t->found[0] = t->pos[0];
		t->found[1] = t->pos[1];
		if (anchored) {
			float lx = f.x, ly = f.y;
			if (t->steady.ridge) {  /* only the way across is sure: the patch never creeps along an edge */
				float across = (f.x - t->pos[0]) * f.err.u[0] + (f.y - t->pos[1]) * f.err.u[1];
				lx = t->pos[0] + across * f.err.u[0];
				ly = t->pos[1] + across * f.err.u[1];
			}
			learn(t, lx, ly);
		}
	}
	show(t);
	return t->state;
}

int uh_track_step(UhTrack *t)
{
	int s;
	t->work = 0;
	s = step(t);
	return s;
}

/* ── History ───────────────────────────────────────────────────────────────────────────────────────────────── */
int uh_track_ring_init(UhTrackRing *r, int w, int h)
{
	memset(r, 0, sizeof(*r));
	r->px = malloc((size_t)w * (size_t)h * UH_TRACK_HISTORY);
	if (!r->px)
		return -1;
	r->w = w;
	r->h = h;
	r->n = UH_TRACK_HISTORY;
	return 0;
}

void uh_track_ring_free(UhTrackRing *r)
{
	free(r->px);
	memset(r, 0, sizeof(*r));
}

void uh_track_ring_clear(UhTrackRing *r)
{
	r->head = r->count = 0;
}

void uh_track_ring_push(UhTrackRing *r, const uint8_t *gray, int stride, uint64_t at_us)
{
	uint8_t *d = r->px + (size_t)r->head * (size_t)r->w * (size_t)r->h;
	for (int y = 0; y < r->h; y++)
		memcpy(d + (size_t)y * (size_t)r->w, gray + (size_t)y * (size_t)stride, (size_t)r->w);
	r->at_us[r->head] = at_us;
	r->head = (r->head + 1) % r->n;
	if (r->count < r->n)
		r->count++;
}

static int ring_slot(const UhTrackRing *r, int index)
{
	return (r->head - r->count + index + r->n * 2) % r->n;
}

const uint8_t *uh_track_ring_frame(const UhTrackRing *r, int index)
{
	return r->px + (size_t)ring_slot(r, index) * (size_t)r->w * (size_t)r->h;
}

uint64_t uh_track_ring_time(const UhTrackRing *r, int index)
{
	return r->at_us[ring_slot(r, index)];
}

int uh_track_ring_find(const UhTrackRing *r, uint64_t at_us)
{
	int best = -1;
	uint64_t bd = 0;
	for (int i = 0; i < r->count; i++) {
		uint64_t t = uh_track_ring_time(r, i), d = t > at_us ? t - at_us : at_us - t;
		if (best < 0 || d < bd) {
			best = i;
			bd = d;
		}
	}
	return best;
}

int uh_track_lock_past(UhTrack *t, const UhTrackRing *r, int from, float x, float y, int max_steps)
{
	int newest = r->count - 1, n, s;
	if (from < 0 || from > newest)
		return -1;
	t->frames = 0;
	uh_track_frame(t, uh_track_ring_frame(r, from), r->w);
	if (uh_track_lock(t, x, y) != 0)
		return -1;
	n = newest - from;
	if (max_steps < 1)
		max_steps = 1;
	s = t->state;
	for (int k = 1, last = from; k <= (n < max_steps ? n : max_steps); k++) {
		/* every frame, or evenly spread steps when there are more frames than steps (the newest always) */
		int idx = n <= max_steps ? from + k : from + (int)(((int64_t)k * n + max_steps - 1) / max_steps);
		if (idx <= last)
			continue;
		last = idx;
		uh_track_frame(t, uh_track_ring_frame(r, idx), r->w);
		s = uh_track_step(t);
	}
	return s;
}

/* ⌈2²⁴/n⌉: uh_track_resample divides by n ≤ 64 with a multiply */
static const uint32_t resample_recip[65] = {0, 16777216, 8388608, 5592406, 4194304, 3355444, 2796203, 2396746, 2097152, 1864136, 1677722, 1525202, 1398102, 1290556, 1198373, 1118482, 1048576, 986896, 932068, 883012, 838861, 798916, 762601, 729445, 699051, 671089, 645278, 621379, 599187, 578525, 559241, 541201, 524288, 508401, 493448, 479350, 466034, 453439, 441506, 430186, 419431, 409201, 399458, 390168, 381301, 372828, 364723, 356963, 349526, 342393, 335545, 328966, 322639, 316552, 310690, 305041, 299594, 294338, 289263, 284360, 279621, 275037, 270601, 266306, 262144};

/* ── Resampling ────────────────────────────────────────────────────────────────────────────────────────────── */
void uh_track_resample(const uint8_t *src, int sstride, int cx, int cy, int cw, int ch, uint8_t *dst, int dw, int dh)
{
	/* area average: each destination pixel the mean of its source rectangle. The column bounds once per call (no
	 * 64-bit division per pixel: on the Cortex-A7 that is a library call, it made this ×10 slower). */
	int bx[UH_TRACK_W * 2 + 1];
	if (dw > 0 && dw <= UH_TRACK_W * 2) {
		for (int x = 0; x <= dw; x++)
			bx[x] = cx + (int)((int64_t)x * cw / dw);
		for (int y = 0; y < dh; y++) {
			int sy0 = cy + (int)((int64_t)y * ch / dh), sy1 = cy + (int)((int64_t)(y + 1) * ch / dh), rows;
			const uint8_t *r0;
			uint8_t *d = dst + (size_t)y * (size_t)dw;
			if (sy1 <= sy0)
				sy1 = sy0 + 1;
			rows = sy1 - sy0;
			r0 = src + (size_t)sy0 * (size_t)sstride;
			for (int x = 0; x < dw; x++) {
				int sx0 = bx[x], sx1 = bx[x + 1] > sx0 ? bx[x + 1] : sx0 + 1;
				uint32_t s = 0, n = (uint32_t)(rows * (sx1 - sx0));
				const uint8_t *row = r0;
				for (int yy = 0; yy < rows; yy++, row += sstride)
					for (int xx = sx0; xx < sx1; xx++)
						s += row[xx];
				/* (s + n/2)/n by a reciprocal (this build has no divide instruction): exact for n ≤ 64, as the
				 * error of the 2⁻²⁴ reciprocal stays below 1/n for s ≤ 255·n (test_uh_track_core checks every s) */
				if (n <= 64)
					d[x] = (uint8_t)(((uint64_t)(s + n / 2) * resample_recip[n]) >> 24);
				else
					d[x] = (uint8_t)((s + n / 2) / n);
			}
		}
		return;
	}
	for (int y = 0; y < dh; y++) {
		int sy0 = cy + (int)((int64_t)y * ch / dh), sy1 = cy + (int)((int64_t)(y + 1) * ch / dh);
		if (sy1 <= sy0)
			sy1 = sy0 + 1;
		for (int x = 0; x < dw; x++) {
			int sx0 = cx + (int)((int64_t)x * cw / dw), sx1 = cx + (int)((int64_t)(x + 1) * cw / dw);
			uint32_t s = 0, n;
			if (sx1 <= sx0)
				sx1 = sx0 + 1;
			for (int yy = sy0; yy < sy1; yy++) {
				const uint8_t *row = src + (size_t)yy * (size_t)sstride;
				for (int xx = sx0; xx < sx1; xx++)
					s += row[xx];
			}
			n = (uint32_t)((sy1 - sy0) * (sx1 - sx0));
			dst[(size_t)y * (size_t)dw + x] = (uint8_t)((s + n / 2) / n);
		}
	}
}

void uh_track_signature(const uint8_t *gray, int w, int h, int stride, int16_t sig[UH_TRACK_SIG])
{
	for (int by = 0; by < 8; by++)
		for (int bx = 0; bx < 8; bx++) {
			int x0 = bx * w / 8, x1 = (bx + 1) * w / 8, y0 = by * h / 8, y1 = (by + 1) * h / 8;
			uint32_t s = 0, n = 0;
			/* every 4th pixel each way is plenty for a block mean */
			for (int y = y0; y < y1; y += 4)
				for (int x = x0; x < x1; x += 4) {
					s += gray[(size_t)y * (size_t)stride + x];
					n++;
				}
			sig[by * 8 + bx] = (int16_t)(n ? s / n : 0);
		}
}

float uh_track_signature_alike(const int16_t a[UH_TRACK_SIG], const int16_t b[UH_TRACK_SIG])
{
	double ma = 0, mb = 0, sab = 0, saa = 0, sbb = 0;
	for (int i = 0; i < UH_TRACK_SIG; i++) {
		ma += a[i];
		mb += b[i];
	}
	ma /= UH_TRACK_SIG;
	mb /= UH_TRACK_SIG;
	for (int i = 0; i < UH_TRACK_SIG; i++) {
		double da = a[i] - ma, db = b[i] - mb;
		sab += da * db;
		saa += da * da;
		sbb += db * db;
	}
	if (saa < 1e-6 || sbb < 1e-6)
		return 0.0f;
	return (float)(sab / sqrt(saa * sbb));
}
