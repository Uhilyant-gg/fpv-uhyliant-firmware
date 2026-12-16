/*
 * FPV Uhyliant picture-in-picture: geometry, settings, status and pixel conversion (no hardware here).
 */
#include "uh_pip_core.h"
#include "uh_usbdev.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void uh_pip_defaults(UhPipSettings *s)
{
	s->enabled = 1;
	s->swap = 0;
	s->size = UH_PIP_SIZE_DEFAULT;
	s->corner = UH_PIP_CORNER_DEFAULT;
	s->stream = 0;
	s->preset = UH_USB_PRESET_AUTO;
	s->dev[0] = '\0';
	s->level = UH_USB_LEVEL_TOP;
	s->pdelta = 1;
	s->hold = 0;
}

void uh_pip_sanitize(UhPipSettings *s)
{
	s->enabled = s->enabled ? 1 : 0;
	s->swap = s->swap ? 1 : 0;
	if (s->size < UH_PIP_SIZE_MIN)
		s->size = UH_PIP_SIZE_MIN;
	if (s->size > UH_PIP_SIZE_MAX)
		s->size = UH_PIP_SIZE_MAX;
	if (s->corner < UH_PIP_TL || s->corner > UH_PIP_BR)
		s->corner = UH_PIP_CORNER_DEFAULT;
	if (s->preset < UH_USB_PRESET_AUTO || s->preset > UH_USB_PRESET_LAST)
		s->preset = UH_USB_PRESET_AUTO;
}

/* "vvvv:pppp" (hex) or "" */
static int dev_id_ok(const char *v)
{
	if (!*v)
		return 1;
	if (strlen(v) != 9 || v[4] != ':')
		return 0;
	for (int i = 0; i < 9; i++)
		if (i != 4 && !((v[i] >= '0' && v[i] <= '9') || (v[i] >= 'a' && v[i] <= 'f')))
			return 0;
	return 1;
}

static const char *const corner_names[] = {"tl", "tr", "bl", "br"};

int uh_pip_corner_parse(const char *v)
{
	for (int i = 0; i < 4; i++)
		if (v && !strcmp(v, corner_names[i]))
			return i;
	return -1;
}

const char *uh_pip_corner_name(int corner)
{
	return corner >= UH_PIP_TL && corner <= UH_PIP_BR ? corner_names[corner] : corner_names[UH_PIP_CORNER_DEFAULT];
}

static uint32_t align_down(uint32_t v, uint32_t a)
{
	return v - v % a;
}

UhRect uh_pip_small_rect(uint32_t frame_w, uint32_t frame_h, uint32_t size_pct, uint32_t src_w, uint32_t src_h,
	int corner)
{
	UhRect r = {0, 0, 0, 0};

	if (!frame_w || !frame_h)
		return r;
	if (!src_w || !src_h) {
		src_w = 4;
		src_h = 3;
	}
	if (size_pct < UH_PIP_SIZE_MIN)
		size_pct = UH_PIP_SIZE_MIN;
	if (size_pct > UH_PIP_SIZE_MAX)
		size_pct = UH_PIP_SIZE_MAX;
	r.w = align_down(frame_w * size_pct / 100, UH_PIP_ALIGN_X);
	if (r.w < 64)
		r.w = frame_w < 64 ? align_down(frame_w, UH_PIP_ALIGN_X) : 64;
	r.h = align_down((uint32_t)((uint64_t)r.w * src_h / src_w), UH_PIP_ALIGN_Y);
	if (r.h > frame_h / 2) {
		r.h = align_down(frame_h / 2, UH_PIP_ALIGN_Y);
		r.w = align_down((uint32_t)((uint64_t)r.h * src_w / src_h), UH_PIP_ALIGN_X);
	}
	/* flush in its corner, no gap to the frame's edges (owner 2026-12-16: «відстань від верху і правого краю») */
	r.x = (corner == UH_PIP_TL || corner == UH_PIP_BL) ? 0 : align_down(frame_w - r.w, UH_PIP_ALIGN_X);
	r.y = (corner == UH_PIP_BL || corner == UH_PIP_BR) ? align_down(frame_h - r.h, UH_PIP_ALIGN_Y) : 0;
	return r;
}

UhRect uh_pip_fit_rect(uint32_t frame_w, uint32_t frame_h, uint32_t src_w, uint32_t src_h)
{
	UhRect r = {0, 0, frame_w, frame_h};

	if (!src_w || !src_h || !frame_w || !frame_h)
		return r;
	if ((uint64_t)frame_w * src_h > (uint64_t)frame_h * src_w) {
		/* the frame is wider: bars left and right */
		r.w = align_down((uint32_t)((uint64_t)frame_h * src_w / src_h), UH_PIP_ALIGN_X);
		r.x = align_down((frame_w - r.w) / 2, UH_PIP_ALIGN_X);
	} else {
		r.h = align_down((uint32_t)((uint64_t)frame_w * src_h / src_w), UH_PIP_ALIGN_Y);
		r.y = align_down((frame_h - r.h) / 2, UH_PIP_ALIGN_Y);
	}
	return r;
}

UhRect uh_pip_full_rect(uint32_t frame_w, uint32_t frame_h, uint32_t src_w, uint32_t src_h)
{
	UhRect r = uh_pip_fit_rect(frame_w * UH_PIP_FULL_PCT / 100, frame_h * UH_PIP_FULL_PCT / 100, src_w, src_h);

	r.w = align_down(r.w, UH_PIP_ALIGN_X);
	r.h = align_down(r.h, UH_PIP_ALIGN_Y);
	r.x = frame_w > r.w ? align_down((frame_w - r.w) / 2, UH_PIP_ALIGN_X) : 0;
	r.y = frame_h > r.h ? align_down((frame_h - r.h) / 2, UH_PIP_ALIGN_Y) : 0;
	return r;
}

static int parse_flag(const char *v, int *out)
{
	if (!strcmp(v, "1") || !strcmp(v, "true") || !strcmp(v, "on")) {
		*out = 1;
		return 0;
	}
	if (!strcmp(v, "0") || !strcmp(v, "false") || !strcmp(v, "off")) {
		*out = 0;
		return 0;
	}
	return -1;
}

int uh_pip_apply_query(const char *query, UhPipSettings *s, char *err, size_t errlen)
{
	UhPipSettings next = *s;
	char buf[256];
	char *save = NULL, *item;

	if (err && errlen)
		err[0] = '\0';
	if (!query || !*query)
		return 0;
	if (strlen(query) >= sizeof(buf)) {
		snprintf(err, errlen, "query too long");
		return -1;
	}
	strcpy(buf, query);
	for (item = strtok_r(buf, "&", &save); item; item = strtok_r(NULL, "&", &save)) {
		char *eq = strchr(item, '=');
		const char *key = item, *val;
		if (!eq) {
			snprintf(err, errlen, "no value for %.20s", key);
			return -1;
		}
		*eq = '\0';
		val = eq + 1;
		if (!strcmp(key, "enabled")) {
			if (parse_flag(val, &next.enabled)) {
				snprintf(err, errlen, "enabled must be 0 or 1");
				return -1;
			}
		} else if (!strcmp(key, "swap")) {
			if (!strcmp(val, "toggle"))
				next.swap = !next.swap;
			else if (parse_flag(val, &next.swap)) {
				snprintf(err, errlen, "swap must be 0, 1 or toggle");
				return -1;
			}
		} else if (!strcmp(key, "size")) {
			char *end = NULL;
			long v = strtol(val, &end, 10);
			if (!*val || *end || v < UH_PIP_SIZE_MIN || v > UH_PIP_SIZE_MAX) {
				snprintf(err, errlen, "size must be %d..%d", UH_PIP_SIZE_MIN, UH_PIP_SIZE_MAX);
				return -1;
			}
			next.size = (int)v;
		} else if (!strcmp(key, "corner")) {
			int c = uh_pip_corner_parse(val);
			if (c < 0) {
				snprintf(err, errlen, "corner must be tl, tr, bl or br");
				return -1;
			}
			next.corner = c;
		} else if (!strcmp(key, "stream")) {
			if (parse_flag(val, &next.stream)) {
				snprintf(err, errlen, "stream must be 0 or 1");
				return -1;
			}
		} else if (!strcmp(key, "hold")) {
			if (parse_flag(val, &next.hold)) {
				snprintf(err, errlen, "hold must be 0 or 1");
				return -1;
			}
		} else if (!strcmp(key, "preset")) {
			int p = uh_usb_preset_parse(val);
			if (p < 0) {
				snprintf(err, errlen, "preset must be auto, min, bal, max or a ladder step k100…k6144");
				return -1;
			}
			next.preset = p;
		} else if (!strcmp(key, "dev")) {
			if (!dev_id_ok(val)) {
				snprintf(err, errlen, "dev must be vvvv:pppp");
				return -1;
			}
			snprintf(next.dev, sizeof(next.dev), "%s", val);
		} else if (!strcmp(key, "level")) {
			if (strlen(val) != 1 || val[0] < '0' || val[0] > '0' + UH_USB_LEVEL_TOP) {
				snprintf(err, errlen, "level must be 0..%d", UH_USB_LEVEL_TOP);
				return -1;
			}
			next.level = val[0] - '0';
		} else if (!strcmp(key, "pdelta")) {
			char *end = NULL;
			long v = strtol(val, &end, 10);
			if (!*val || *end || v < -1000 || v > 1000 || v == 0) {
				snprintf(err, errlen, "pdelta must be -1000..1000, not 0");
				return -1;
			}
			next.pdelta = (int)v;
		} else {
			snprintf(err, errlen, "unknown key %.20s", key);
			return -1;
		}
	}
	if (next.enabled == s->enabled && next.swap == s->swap && next.size == s->size && next.corner == s->corner &&
	    next.preset == s->preset && !strcmp(next.dev, s->dev)) {
		/* only what is never kept changed (2: the own-stream wish, the link level, the port, the hold): nothing to
		 * save */
		int only = next.stream != s->stream || next.level != s->level || next.pdelta != s->pdelta ||
			   next.hold != s->hold;
		*s = next;
		return only ? 2 : 0;
	}
	*s = next;
	return 1;
}

int uh_pip_settings_load(const char *path, UhPipSettings *s)
{
	FILE *f = fopen(path, "r");
	char line[64];

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		char *nl = strchr(line, '\n');
		char err[8];
		if (nl)
			*nl = '\0';
		if (line[0] && line[0] != '#')
			(void)uh_pip_apply_query(line, s, err, sizeof(err));
	}
	fclose(f);
	uh_pip_sanitize(s);
	return 0;
}

int uh_pip_settings_save(const char *path, const UhPipSettings *s)
{
	char tmp[256];
	FILE *f;

	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	f = fopen(tmp, "w");
	if (!f)
		return -1;
	fprintf(f, "enabled=%d\nswap=%d\nsize=%d\ncorner=%s\npreset=%s\ndev=%s\n", s->enabled, s->swap, s->size,
		uh_pip_corner_name(s->corner), uh_usb_preset_name(s->preset), s->dev);
	if (fclose(f) != 0)
		return -1;
	return rename(tmp, path);
}

/* A device name into JSON: printable ASCII only, no quotes or backslashes (names come from USB descriptors). */
static void json_safe(char *out, size_t n, const char *in)
{
	size_t j = 0;
	for (size_t i = 0; in[i] && j + 1 < n; i++) {
		unsigned char c = (unsigned char)in[i];
		out[j++] = (c >= 0x20 && c < 0x7f && c != '"' && c != '\\') ? (char)c : ' ';
	}
	out[j] = '\0';
}

int uh_pip_status_json(char *buf, size_t n, const UhPipStatus *st)
{
	char name[sizeof(st->usb.name)], fmt[sizeof(st->usb.format)], error[sizeof(st->error)];
	char serr[sizeof(st->stream_error)];
	int len;

	json_safe(name, sizeof(name), st->usb.name);
	json_safe(fmt, sizeof(fmt), st->usb.format);
	json_safe(error, sizeof(error), st->error);
	json_safe(serr, sizeof(serr), st->stream_error);
	len = snprintf(buf, n,
		"{\"ok\":true,\"enabled\":%s,\"swap\":%s,\"size\":%d,\"corner\":\"%s\","
		"\"usb\":{\"present\":%s,\"supported\":%s,\"name\":\"%s\",\"format\":\"%s\","
		"\"width\":%u,\"height\":%u,\"fps\":%u,\"kind\":\"%s\",\"id\":\"%s\"},"
		"\"active\":%s,\"fps\":%.1f,\"srcFps\":%.1f,\"ms\":%.1f,"
		"\"crop\":[%u,%u,%u,%u],\"error\":\"%s\","
		"\"stream\":{\"wanted\":%s,\"on\":%s,\"pt\":99,\"kbps\":%u,\"fps\":%.1f,\"kbpsReal\":%.0f,\"ms\":%.2f,"
		"\"errors\":%u,\"error\":\"%s\",\"w\":%u,\"h\":%u,\"fpsSet\":%u,\"paused\":%s,\"pdelta\":%d},"
		"\"preset\":\"%s\",\"ladder\":true,\"dev\":\"%s\",\"level\":%d,\"hold\":%s,\"devices\":[",
		st->set.enabled ? "true" : "false", st->set.swap ? "true" : "false", st->set.size,
		uh_pip_corner_name(st->set.corner),
		st->usb.present ? "true" : "false", st->usb.supported ? "true" : "false", name, fmt,
		st->usb.width, st->usb.height, st->usb.fps, uh_usb_kind_name(st->usb.kind), st->usb.id,
		st->active ? "true" : "false", st->fps, st->src_fps, st->ms, st->crop.x, st->crop.y,
		st->crop.w, st->crop.h, error, st->set.stream ? "true" : "false", st->stream_on ? "true" : "false",
		st->stream_kbps, st->stream_fps, st->stream_kbps_real, st->stream_ms, st->stream_errors, serr,
		st->stream_w, st->stream_h, st->stream_fps_set, st->stream_paused ? "true" : "false", st->set.pdelta,
		uh_usb_preset_name(st->set.preset), st->set.dev, st->set.level, st->set.hold ? "true" : "false");
	if (len < 0 || (size_t)len >= n)
		return -1;
	for (int i = 0; i < st->ndevs && i < UH_PIP_DEVS; i++) {
		const UhPipDev *d = &st->devs[i];
		char dn[sizeof(d->name)], dr[sizeof(d->reason)], df[sizeof(d->format)];
		int add;
		json_safe(dn, sizeof(dn), d->name);
		json_safe(dr, sizeof(dr), d->reason);
		json_safe(df, sizeof(df), d->format);
		add = snprintf(buf + len, n - (size_t)len,
			"%s{\"id\":\"%s\",\"name\":\"%s\",\"kind\":\"%s\",\"ok\":%s,\"why\":\"%s\",\"fmt\":\"%s\","
			"\"w\":%u,\"h\":%u,\"fps\":%u}",
			i ? "," : "", d->id, dn, uh_usb_kind_name(d->kind), d->supported ? "true" : "false", dr, df,
			d->width, d->height, d->fps);
		if (add < 0 || (size_t)(len + add) >= n)
			return -1;
		len += add;
	}
	if ((size_t)len + 3 >= n)
		return -1;
	buf[len++] = ']';
	buf[len++] = '}';
	buf[len] = '\0';
	return len;
}

static int clamp255(int v)
{
	return v < 0 ? 0 : (v > 255 ? 255 : v);
}

/* BT.601 limited range, integer. */
uint16_t uh_pip_yuv_to_argb1555(int y, int u, int v)
{
	int c = y - 16, d = u - 128, e = v - 128;
	int r, g, b;

	if (c < 0)
		c = 0;
	r = clamp255((298 * c + 409 * e + 128) >> 8);
	g = clamp255((298 * c - 100 * d - 208 * e + 128) >> 8);
	b = clamp255((298 * c + 516 * d + 128) >> 8);
	return (uint16_t)(0x8000u | ((unsigned)(r >> 3) << 10) | ((unsigned)(g >> 3) << 5) | (unsigned)(b >> 3));
}

/* Nearest-neighbour source coordinates for each destination column / row (fixed 16.16 step). */
static void make_map(uint32_t *map, uint32_t dn, uint32_t sn)
{
	uint32_t step = (uint32_t)(((uint64_t)sn << 16) / (dn ? dn : 1));
	uint32_t pos = step / 2;
	for (uint32_t i = 0; i < dn; i++, pos += step) {
		uint32_t s = pos >> 16;
		map[i] = s < sn ? s : sn - 1;
	}
}

#define UH_PIP_MAX_DIM 4096

/*
 * The fast conversion (E3822A, 2026-12-16: the thermal picture at 25 fps on a camera already near 100 % CPU): the same
 * BT.601 integer sums as uh_pip_yuv_to_argb1555, bit for bit, from tables — no multiply, no branch per pixel. Each
 * colour's sum >> 8 lies in [-260, 540]; one table turns it into the clamped 5-bit value already in its place.
 */
#define LUT_LO 264
#define LUT_N 820
static int32_t g_ty[256], g_trv[256], g_tgu[256], g_tgv[256], g_tbu[256];
static uint16_t g_r5[LUT_N], g_g5[LUT_N], g_b5[LUT_N];
static int g_lut_ready;

static void lut_init(void)
{
	if (g_lut_ready)
		return;
	for (int i = 0; i < 256; i++) {
		int c = i - 16, d = i - 128;
		if (c < 0)
			c = 0;
		g_ty[i] = 298 * c + 128;
		g_trv[i] = 409 * d;
		g_tgu[i] = -100 * d;
		g_tgv[i] = -208 * d;
		g_tbu[i] = 516 * d;
	}
	for (int i = 0; i < LUT_N; i++) {
		int v = clamp255(i - LUT_LO) >> 3;
		g_r5[i] = (uint16_t)(0x8000u | ((unsigned)v << 10));
		g_g5[i] = (uint16_t)((unsigned)v << 5);
		g_b5[i] = (uint16_t)v;
	}
	g_lut_ready = 1;
}

static inline uint16_t lut_px(int y, int32_t rv, int32_t gc, int32_t bu)
{
	int32_t ty = g_ty[y];
	return (uint16_t)(g_r5[((ty + rv) >> 8) + LUT_LO] | g_g5[((ty + gc) >> 8) + LUT_LO] |
		g_b5[((ty + bu) >> 8) + LUT_LO]);
}

/* The maps are kept between frames: the same geometry every frame (made again only when it changes). */
typedef struct {
	uint32_t xmap[UH_PIP_MAX_DIM], ymap[UH_PIP_MAX_DIM];
	uint32_t dw, dh, sw, sh;
} PipMaps;

/* One source row and one picture row in cached memory (one converter runs at a time: the PiP worker). */
static uint8_t g_srow[UH_PIP_MAX_DIM * 2] __attribute__((aligned(32)));
static uint16_t g_drow[UH_PIP_MAX_DIM] __attribute__((aligned(32)));

static void maps_for(PipMaps *m, uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh)
{
	if (m->dw == dw && m->dh == dh && m->sw == sw && m->sh == sh)
		return;
	make_map(m->xmap, dw, sw);
	make_map(m->ymap, dh, sh);
	m->dw = dw;
	m->dh = dh;
	m->sw = sw;
	m->sh = sh;
}

void uh_pip_yuyv_to_argb1555(const uint8_t *src, uint32_t sw, uint32_t sh, uint32_t sstride, int uyvy,
	uint8_t *dst, uint32_t dstride, uint32_t dw, uint32_t dh)
{
	static PipMaps m;
	int yo = uyvy ? 1 : 0, uo = uyvy ? 0 : 1, vo = uyvy ? 2 : 3;

	if (!src || !dst || !sw || !sh || !dw || !dh || dw > UH_PIP_MAX_DIM || dh > UH_PIP_MAX_DIM)
		return;
	lut_init();
	maps_for(&m, sw, sh, dw, dh);
	if (sw > UH_PIP_MAX_DIM)
		return;
	for (uint32_t j = 0; j < dh; j++) {
		/* the source row and the picture row in cached memory: the V4L2 buffer and the overlay canvas may be
		 * uncached, where one load or store per pixel costs a bus trip; whole rows move in bursts */
		const uint8_t *row = g_srow;
		uint16_t *out = g_drow;
		uint32_t last = UINT32_MAX;
		if (j && m.ymap[j] == m.ymap[j - 1]) {
			/* enlarged (the whole frame): the same source row again — the picture row is already made */
			memcpy(dst + (size_t)j * dstride, g_drow, (size_t)dw * 2);
			continue;
		}
		memcpy(g_srow, src + (size_t)m.ymap[j] * sstride, (size_t)sw * 2);
		int32_t rv = 0, gc = 0, bu = 0;
		for (uint32_t i = 0; i < dw; i++) {
			uint32_t sx = m.xmap[i];
			const uint8_t *pair = row + (sx & ~1u) * 2;
			if ((sx >> 1) != last) {
				/* the chroma of this pair (shared by its two pixels) */
				last = sx >> 1;
				rv = g_trv[pair[vo]];
				gc = g_tgu[pair[uo]] + g_tgv[pair[vo]];
				bu = g_tbu[pair[uo]];
			}
			out[i] = lut_px(pair[(sx & 1u) ? yo + 2 : yo], rv, gc, bu);
		}
		memcpy(dst + (size_t)j * dstride, g_drow, (size_t)dw * 2);
	}
}

void uh_pip_nv12_to_argb1555(const uint8_t *y, const uint8_t *uv, uint32_t sw, uint32_t sh, uint32_t ystride,
	uint32_t uvstride, uint8_t *dst, uint32_t dstride, uint32_t dw, uint32_t dh)
{
	static PipMaps m;

	if (!y || !uv || !dst || !sw || !sh || !dw || !dh || dw > UH_PIP_MAX_DIM || dh > UH_PIP_MAX_DIM)
		return;
	lut_init();
	maps_for(&m, sw, sh, dw, dh);
	if (sw > UH_PIP_MAX_DIM)
		return;
	for (uint32_t j = 0; j < dh; j++) {
		const uint8_t *yrow = g_srow, *uvrow = g_srow + UH_PIP_MAX_DIM;
		uint16_t *out = g_drow;
		if (j && m.ymap[j] == m.ymap[j - 1]) {
			memcpy(dst + (size_t)j * dstride, g_drow, (size_t)dw * 2);
			continue;
		}
		memcpy(g_srow, y + (size_t)m.ymap[j] * ystride, sw);
		memcpy(g_srow + UH_PIP_MAX_DIM, uv + (size_t)(m.ymap[j] / 2) * uvstride, sw);
		for (uint32_t i = 0; i < dw; i++) {
			uint32_t sx = m.xmap[i];
			const uint8_t *c = uvrow + (sx & ~1u);
			out[i] = lut_px(yrow[sx], g_trv[c[1]], g_tgu[c[0]] + g_tgv[c[1]], g_tbu[c[0]]);
		}
		memcpy(dst + (size_t)j * dstride, g_drow, (size_t)dw * 2);
	}
}

/* Luma sample at (x, y); px = bytes between pixels, yo = the luma's offset. */
static inline uint8_t luma_at(const uint8_t *src, uint32_t stride, uint32_t px, uint32_t yo, uint32_t x, uint32_t y)
{
	return src[(size_t)y * stride + (size_t)x * px + yo];
}

/* A row (or column) is a band when at most 1 sample in 32 is brighter than UH_PIP_BAND_Y (noise, a sync spike). */
static int row_black(const uint8_t *src, uint32_t stride, uint32_t px, uint32_t yo, uint32_t w, uint32_t y)
{
	uint32_t n = 0, bright = 0;
	for (uint32_t x = 0; x < w; x += 4, n++)
		bright += luma_at(src, stride, px, yo, x, y) > UH_PIP_BAND_Y;
	return bright * 32 <= n;
}

static int col_black(const uint8_t *src, uint32_t stride, uint32_t px, uint32_t yo, uint32_t h, uint32_t x)
{
	uint32_t n = 0, bright = 0;
	for (uint32_t y = 0; y < h; y += 4, n++)
		bright += luma_at(src, stride, px, yo, x, y) > UH_PIP_BAND_Y;
	return bright * 32 <= n;
}

static UhRect active(const uint8_t *src, uint32_t w, uint32_t h, uint32_t stride, uint32_t px, uint32_t yo)
{
	UhRect all = {0, 0, w, h};
	uint32_t top = 0, bottom = 0, left = 0, right = 0, mx = w / 8, my = h / 8;

	if (!src || w < 16 || h < 16)
		return all;
	while (top < my && row_black(src, stride, px, yo, w, top))
		top++;
	if (top == my && row_black(src, stride, px, yo, w, h / 2))
		return (UhRect){0, 0, 0, 0}; /* black all over (starting, no signal): nothing known */
	while (bottom < my && row_black(src, stride, px, yo, w, h - 1 - bottom))
		bottom++;
	while (left < mx && col_black(src, stride, px, yo, h, left))
		left++;
	while (right < mx && col_black(src, stride, px, yo, h, w - 1 - right))
		right++;
	left = (left + 1) & ~1u;
	right = (right + 1) & ~1u;
	all.x = left;
	all.y = top;
	all.w = w - left - right;
	all.h = h - top - bottom;
	return all;
}

UhRect uh_pip_yuyv_active(const uint8_t *src, uint32_t w, uint32_t h, uint32_t stride, int uyvy)
{
	return active(src, w, h, stride, 2, uyvy ? 1 : 0);
}

UhRect uh_pip_nv12_active(const uint8_t *y, uint32_t w, uint32_t h, uint32_t stride)
{
	return active(y, w, h, stride, 1, 0);
}

UhRect uh_pip_crop_merge(UhRect kept, UhRect seen)
{
	uint32_t l, t, r, b;

	if (!kept.w || !kept.h)
		return seen;
	if (!seen.w || !seen.h)
		return kept;
	l = kept.x < seen.x ? kept.x : seen.x;
	t = kept.y < seen.y ? kept.y : seen.y;
	r = kept.x + kept.w > seen.x + seen.w ? kept.x + kept.w : seen.x + seen.w;
	b = kept.y + kept.h > seen.y + seen.h ? kept.y + kept.h : seen.y + seen.h;
	return (UhRect){l, t, r - l, b - t};
}

void uh_pip_display_aspect(uint32_t src_w, uint32_t src_h, UhRect crop, uint32_t *aw, uint32_t *ah)
{
	uint32_t w = crop.w ? crop.w : src_w, h = crop.h ? crop.h : src_h;

	*aw = w;
	*ah = h;
	if (src_w == 720 && src_h == 576) {
		*aw = w * 16;
		*ah = h * 15;
	} else if (src_w == 720 && src_h == 480) {
		*aw = w * 8;
		*ah = h * 9;
	}
}

void uh_pip_fill_argb1555(uint8_t *dst, uint32_t dstride, UhRect r, uint16_t colour)
{
	for (uint32_t j = r.y; j < r.y + r.h; j++) {
		uint16_t *out = (uint16_t *)(void *)(dst + (size_t)j * dstride);
		for (uint32_t i = r.x; i < r.x + r.w; i++)
			out[i] = colour;
	}
}

void uh_pip_frame_argb1555(uint8_t *dst, uint32_t dstride, UhRect r, uint32_t px, uint16_t colour)
{
	UhRect e;

	if (r.w < 2 * px || r.h < 2 * px)
		return;
	e = (UhRect){r.x, r.y, r.w, px};
	uh_pip_fill_argb1555(dst, dstride, e, colour);
	e = (UhRect){r.x, r.y + r.h - px, r.w, px};
	uh_pip_fill_argb1555(dst, dstride, e, colour);
	e = (UhRect){r.x, r.y, px, r.h};
	uh_pip_fill_argb1555(dst, dstride, e, colour);
	e = (UhRect){r.x + r.w - px, r.y, px, r.h};
	uh_pip_fill_argb1555(dst, dstride, e, colour);
}
