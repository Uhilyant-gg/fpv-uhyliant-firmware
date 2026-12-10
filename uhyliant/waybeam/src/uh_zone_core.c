/*
 * FPV Uhyliant «Зона» on the camera: settings, geometry, the target's motion and pixel conversion (no hardware).
 */
#include "uh_zone_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void uh_zone_defaults(UhZoneSettings *s)
{
	s->enabled = 0;
	s->swap = 0;
	s->size = UH_ZONE_SIZE_DEFAULT;
	s->zoom = UH_ZONE_ZOOM_DEFAULT;
	s->place = UH_ZONE_PLACE_BR;
	s->wx = 0;
	s->wy = 0;
	s->roi = UH_ZONE_ROI_DEFAULT;
}

static int clampi(int v, int lo, int hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

void uh_zone_sanitize(UhZoneSettings *s)
{
	s->enabled = s->enabled ? 1 : 0;
	s->swap = s->swap ? 1 : 0;
	s->size = clampi(s->size, UH_ZONE_SIZE_MIN, UH_ZONE_SIZE_MAX);
	s->zoom = clampi(s->zoom, UH_ZONE_ZOOM_MIN, UH_ZONE_ZOOM_MAX);
	if (s->place < UH_ZONE_PLACE_TR || s->place > UH_ZONE_PLACE_FREE)
		s->place = UH_ZONE_PLACE_BR;
	s->wx = clampi(s->wx, 0, 1000);
	s->wy = clampi(s->wy, 0, 1000);
	s->roi = clampi(s->roi, UH_ZONE_ROI_MIN, UH_ZONE_ROI_MAX);
}

static const char *const PLACES[] = {"tr", "tl", "br", "bl", "free"};

const char *uh_zone_place_name(int place)
{
	return place >= 0 && place <= UH_ZONE_PLACE_FREE ? PLACES[place] : "br";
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

static int parse_int(const char *v, long lo, long hi, int *out)
{
	char *end = NULL;
	long n = strtol(v, &end, 10);
	if (!*v || *end || n < lo || n > hi)
		return -1;
	*out = (int)n;
	return 0;
}

int uh_zone_apply_query(const char *query, UhZoneSettings *s, UhZoneTarget *t, uint64_t now_us, char *err,
	size_t errlen)
{
	UhZoneSettings next = *s;
	UhZoneTarget tn = *t;
	int target_given = 0, forget = 0, mask = 0;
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
		int bad = 0;
		if (!eq) {
			snprintf(err, errlen, "no value for %.20s", key);
			return -1;
		}
		*eq = '\0';
		val = eq + 1;
		if (!strcmp(key, "enabled"))
			bad = parse_flag(val, &next.enabled);
		else if (!strcmp(key, "swap")) {
			if (!strcmp(val, "toggle"))
				next.swap = !next.swap;
			else
				bad = parse_flag(val, &next.swap);
		} else if (!strcmp(key, "size"))
			bad = parse_int(val, UH_ZONE_SIZE_MIN, UH_ZONE_SIZE_MAX, &next.size);
		else if (!strcmp(key, "zoom"))
			bad = parse_int(val, UH_ZONE_ZOOM_MIN, UH_ZONE_ZOOM_MAX, &next.zoom);
		else if (!strcmp(key, "place")) {
			bad = -1;
			for (int i = 0; i <= UH_ZONE_PLACE_FREE; i++)
				if (!strcmp(val, PLACES[i])) {
					next.place = i;
					bad = 0;
				}
		} else if (!strcmp(key, "wx"))
			bad = parse_int(val, 0, 1000, &next.wx);
		else if (!strcmp(key, "wy"))
			bad = parse_int(val, 0, 1000, &next.wy);
		else if (!strcmp(key, "roi"))
			bad = parse_int(val, UH_ZONE_ROI_MIN, UH_ZONE_ROI_MAX, &next.roi);
		else if (!strcmp(key, "x")) {
			bad = parse_int(val, 0, UH_ZONE_UNIT, &tn.x);
			target_given = 1;
		} else if (!strcmp(key, "y")) {
			bad = parse_int(val, 0, UH_ZONE_UNIT, &tn.y);
			target_given = 1;
		} else if (!strcmp(key, "vx")) {
			bad = parse_int(val, -UH_ZONE_VEL_MAX, UH_ZONE_VEL_MAX, &tn.vx);
			target_given = 1;
		} else if (!strcmp(key, "vy")) {
			bad = parse_int(val, -UH_ZONE_VEL_MAX, UH_ZONE_VEL_MAX, &tn.vy);
			target_given = 1;
		} else if (!strcmp(key, "off")) {
			int off = 0;
			bad = parse_flag(val, &off);
			forget = off;
		} else {
			snprintf(err, errlen, "unknown key %.20s", key);
			return -1;
		}
		if (bad) {
			snprintf(err, errlen, "bad value for %.20s", key);
			return -1;
		}
	}
	if (memcmp(&next, s, sizeof(next))) {
		*s = next;
		mask |= UH_ZONE_Q_SETTINGS;
	}
	if (forget) {
		if (t->known)
			mask |= UH_ZONE_Q_TARGET;
		memset(t, 0, sizeof(*t));
	} else if (target_given) {
		tn.known = 1;
		tn.at_us = now_us;
		*t = tn;
		mask |= UH_ZONE_Q_TARGET;
	}
	return mask;
}

int uh_zone_settings_load(const char *path, UhZoneSettings *s)
{
	FILE *f = fopen(path, "r");
	char line[64];

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		char *nl = strchr(line, '\n');
		char err[8];
		UhZoneTarget none;
		memset(&none, 0, sizeof(none));
		if (nl)
			*nl = '\0';
		if (line[0] && line[0] != '#' && !strchr(line, '&'))
			(void)uh_zone_apply_query(line, s, &none, 0, err, sizeof(err));
	}
	fclose(f);
	uh_zone_sanitize(s);
	return 0;
}

int uh_zone_settings_save(const char *path, const UhZoneSettings *s)
{
	char tmp[256];
	FILE *f;

	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	f = fopen(tmp, "w");
	if (!f)
		return -1;
	fprintf(f, "enabled=%d\nswap=%d\nsize=%d\nzoom=%d\nplace=%s\nwx=%d\nwy=%d\nroi=%d\n", s->enabled, s->swap,
		s->size, s->zoom, uh_zone_place_name(s->place), s->wx, s->wy, s->roi);
	if (fclose(f) != 0)
		return -1;
	return rename(tmp, path);
}

static void json_safe(char *out, size_t n, const char *in)
{
	size_t j = 0;
	for (size_t i = 0; in[i] && j + 1 < n; i++) {
		unsigned char c = (unsigned char)in[i];
		out[j++] = (c >= 0x20 && c < 0x7f && c != '"' && c != '\\') ? (char)c : ' ';
	}
	out[j] = '\0';
}

int uh_zone_status_json(char *buf, size_t n, const UhZoneStatus *st)
{
	char error[sizeof(st->error)], fmt[sizeof(st->fmt)];
	int len;

	json_safe(error, sizeof(error), st->error);
	json_safe(fmt, sizeof(fmt), st->fmt);
	len = snprintf(buf, n,
		"{\"ok\":true,\"enabled\":%s,\"swap\":%s,\"size\":%d,\"zoom\":%d,\"place\":\"%s\",\"wx\":%d,\"wy\":%d,"
		"\"roi\":%d,\"active\":%s,\"target\":%s,\"usb\":%s,\"fps\":%.1f,\"cpu\":%.1f,"
		"\"win\":[%u,%u,%u,%u],\"frame\":[%u,%u],\"in\":[%u,%u],\"native\":%d,\"zoomNow\":%d,"
		"\"crop\":[%u,%u,%u,%u],\"pics\":%u,\"picErr\":%u,\"fmt\":\"%s\",\"error\":\"%s\"}",
		st->set.enabled ? "true" : "false", st->set.swap ? "true" : "false", st->set.size, st->set.zoom,
		uh_zone_place_name(st->set.place), st->set.wx, st->set.wy, st->set.roi, st->active ? "true" : "false",
		st->target ? "true" : "false", st->usb_shown ? "true" : "false", st->fps, st->cpu, st->win.x, st->win.y,
		st->win.w, st->win.h, st->frame_w, st->frame_h, st->in_w, st->in_h, st->native, st->zoom_now, st->crop.x,
		st->crop.y, st->crop.w, st->crop.h, st->pics, st->pic_err, fmt, error);
	if (len < 0 || (size_t)len >= n)
		return -1;
	return len;
}

/* ── Geometry ────────────────────────────────────────────────────────────────────────────────────────────── */
static uint32_t align_down(uint32_t v, uint32_t a)
{
	return v - v % a;
}

static uint32_t align_up(uint32_t v, uint32_t a)
{
	return v % a ? v + a - v % a : v;
}

UhZRect uh_zone_window_size(uint32_t frame_w, uint32_t frame_h, int size_pct)
{
	UhZRect r = {0, 0, 0, 0};

	if (!frame_w || !frame_h)
		return r;
	size_pct = clampi(size_pct, UH_ZONE_SIZE_MIN, UH_ZONE_SIZE_MAX);
	r.w = align_down(frame_w * (uint32_t)size_pct / 100, UH_ZONE_ALIGN_X);
	if (r.w < 64)
		r.w = frame_w < 64 ? align_down(frame_w, UH_ZONE_ALIGN_X) : 64;
	r.h = align_down((uint32_t)((uint64_t)r.w * frame_h / frame_w), UH_ZONE_ALIGN_Y);
	if (r.h > frame_h / 2) {
		r.h = align_down(frame_h / 2, UH_ZONE_ALIGN_Y);
		r.w = align_down((uint32_t)((uint64_t)r.h * frame_w / frame_h), UH_ZONE_ALIGN_X);
	}
	return r;
}

UhZRect uh_zone_window_at(uint32_t frame_w, uint32_t frame_h, UhZRect size, int place, int wx, int wy)
{
	UhZRect r = size;
	uint32_t mx = align_down(frame_w * 2 / 100, UH_ZONE_ALIGN_X), my = align_down(frame_h * 3 / 100, UH_ZONE_ALIGN_Y);
	uint32_t right, bottom;

	if (mx < UH_ZONE_ALIGN_X)
		mx = UH_ZONE_ALIGN_X;
	right = frame_w > r.w + mx ? align_down(frame_w - r.w - mx, UH_ZONE_ALIGN_X) : 0;
	bottom = frame_h > r.h + my ? align_down(frame_h - r.h - my, UH_ZONE_ALIGN_Y) : 0;
	switch (place) {
	case UH_ZONE_PLACE_TR: r.x = right; r.y = my; break;
	case UH_ZONE_PLACE_TL: r.x = mx; r.y = my; break;
	case UH_ZONE_PLACE_BL: r.x = mx; r.y = bottom; break;
	case UH_ZONE_PLACE_FREE: {
		uint32_t x = align_down((uint32_t)clampi(wx, 0, 1000) * frame_w / 1000, UH_ZONE_ALIGN_X);
		uint32_t y = align_down((uint32_t)clampi(wy, 0, 1000) * frame_h / 1000, UH_ZONE_ALIGN_Y);
		uint32_t xmax = frame_w > r.w ? align_down(frame_w - r.w, UH_ZONE_ALIGN_X) : 0;
		uint32_t ymax = frame_h > r.h ? align_down(frame_h - r.h, UH_ZONE_ALIGN_Y) : 0;
		r.x = x > xmax ? xmax : x;
		r.y = y > ymax ? ymax : y;
		break;
	}
	default: r.x = right; r.y = bottom; break;  /* BR */
	}
	return r;
}

int uh_zone_covers(UhZRect win, uint32_t tx, uint32_t ty, uint32_t margin)
{
	int64_t x0 = (int64_t)win.x - margin, y0 = (int64_t)win.y - margin;
	int64_t x1 = (int64_t)win.x + win.w + margin, y1 = (int64_t)win.y + win.h + margin;
	return (int64_t)tx >= x0 && (int64_t)tx < x1 && (int64_t)ty >= y0 && (int64_t)ty < y1;
}

int uh_zone_overlaps(UhZRect a, UhZRect b)
{
	if (!a.w || !a.h || !b.w || !b.h)
		return 0;
	return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

static uint64_t dist2(UhZRect r, uint32_t tx, uint32_t ty)
{
	int64_t dx = (int64_t)r.x + r.w / 2 - tx, dy = (int64_t)r.y + r.h / 2 - ty;
	return (uint64_t)(dx * dx + dy * dy);
}

UhZRect uh_zone_choose_place(uint32_t frame_w, uint32_t frame_h, UhZRect size, int place, int wx, int wy,
	int have_target, uint32_t tx, uint32_t ty, UhZRect usb, int cur_place, int pilot_clear_ms, int *out_place)
{
	uint32_t margin = frame_w * 4 / 100;
	UhZRect pilot = uh_zone_window_at(frame_w, frame_h, size, place, wx, wy);
	UhZRect best = pilot;
	int best_place = place, best_ok = 0;
	uint64_t best_d = 0;
#define UH_ZONE_CLEAR(r) (!(have_target && uh_zone_covers((r), tx, ty, margin)) && !uh_zone_overlaps((r), usb))

	if (UH_ZONE_CLEAR(pilot) && (cur_place == place || pilot_clear_ms >= UH_ZONE_BACK_MS)) {
		*out_place = place;
		return pilot;
	}
	if (cur_place != place && cur_place >= UH_ZONE_PLACE_TR && cur_place < UH_ZONE_PLACE_FREE) {
		UhZRect cur = uh_zone_window_at(frame_w, frame_h, size, cur_place, wx, wy);
		if (UH_ZONE_CLEAR(cur)) {
			*out_place = cur_place;
			return cur;
		}
	}
	if (UH_ZONE_CLEAR(pilot)) {
		*out_place = place;
		return pilot;
	}
	/* the clear corner farthest from the target; none clear: the farthest one */
	for (int p = UH_ZONE_PLACE_TR; p < UH_ZONE_PLACE_FREE; p++) {
		UhZRect r = uh_zone_window_at(frame_w, frame_h, size, p, wx, wy);
		int ok = UH_ZONE_CLEAR(r);
		uint64_t d = have_target ? dist2(r, tx, ty) : 0;
		if (p == UH_ZONE_PLACE_TR || (ok && !best_ok) || (ok == best_ok && d > best_d)) {
			best = r;
			best_place = p;
			best_ok = ok;
			best_d = d;
		}
	}
#undef UH_ZONE_CLEAR
	*out_place = best_place;
	return best;
}

int uh_zone_native_zoom(uint32_t in_w, uint32_t ww)
{
	return ww ? (int)((uint64_t)in_w * 10 / ww) : 0;
}

UhZoneCrop uh_zone_crop(uint32_t in_w, uint32_t in_h, uint32_t cx, uint32_t cy, int zoom10, uint32_t ww,
	uint32_t wh, int scale_up)
{
	UhZoneCrop c;
	uint32_t cw, ch;

	memset(&c, 0, sizeof(c));
	if (!in_w || !in_h || !ww || !wh)
		return c;
	zoom10 = clampi(zoom10, 10, 10 * UH_ZONE_ZOOM_MAX);
	/* what the window should show: 1/zoom of the whole field's width, the window's shape */
	cw = (uint32_t)((uint64_t)in_w * 10 / (uint32_t)zoom10);
	ch = (uint32_t)((uint64_t)cw * wh / ww);
	if (ch > in_h) {
		ch = in_h;
		cw = (uint32_t)((uint64_t)ch * ww / wh);
	}
	cw &= ~1u;
	ch &= ~1u;
	if (cw < 2) cw = 2;
	if (ch < 2) ch = 2;
	if (cx > in_w) cx = in_w;
	if (cy > in_h) cy = in_h;
	c.want.w = cw;
	c.want.h = ch;
	c.want.x = cx > cw / 2 ? cx - cw / 2 : 0;
	c.want.y = cy > ch / 2 ? cy - ch / 2 : 0;
	if (c.want.x + cw > in_w) c.want.x = in_w - cw;
	if (c.want.y + ch > in_h) c.want.y = in_h - ch;
	c.want.x &= ~1u;
	c.want.y &= ~1u;

	/* what the scaler is asked for: never less than the window (it is never asked to enlarge) */
	c.hw = c.want;
	if (!scale_up && (cw < ww || ch < wh)) {
		uint32_t hw_w = ww, hw_h = wh, mx, my;
		if (hw_w > in_w) hw_w = in_w;
		if (hw_h > in_h) hw_h = in_h;
		hw_w &= ~1u;
		hw_h &= ~1u;
		mx = c.want.x + cw / 2;
		my = c.want.y + ch / 2;
		c.hw.w = hw_w;
		c.hw.h = hw_h;
		c.hw.x = mx > hw_w / 2 ? mx - hw_w / 2 : 0;
		c.hw.y = my > hw_h / 2 ? my - hw_h / 2 : 0;
		if (c.hw.x + hw_w > in_w) c.hw.x = in_w - hw_w;
		if (c.hw.y + hw_h > in_h) c.hw.y = in_h - hw_h;
		c.hw.x &= ~1u;
		c.hw.y &= ~1u;
		if (c.want.x < c.hw.x) c.want.x = c.hw.x;
		if (c.want.y < c.hw.y) c.want.y = c.hw.y;
		if (c.want.x + cw > c.hw.x + c.hw.w) c.want.x = c.hw.x + c.hw.w - cw;
		if (c.want.y + ch > c.hw.y + c.hw.h) c.want.y = c.hw.y + c.hw.h - ch;
	}
	c.sub_x = (uint32_t)(((uint64_t)(c.want.x - c.hw.x) * ww << 16) / c.hw.w);
	c.sub_y = (uint32_t)(((uint64_t)(c.want.y - c.hw.y) * wh << 16) / c.hw.h);
	c.sub_w = (uint32_t)(((uint64_t)cw * ww << 16) / c.hw.w);
	c.sub_h = (uint32_t)(((uint64_t)ch * wh << 16) / c.hw.h);
	return c;
}

UhZRect uh_zone_roi_rect(UhZRect win, uint32_t frame_w, uint32_t frame_h)
{
	UhZRect r;
	uint32_t x1 = align_up(win.x + win.w, UH_ZONE_ROI_ALIGN), y1 = align_up(win.y + win.h, UH_ZONE_ROI_ALIGN);

	r.x = align_down(win.x, UH_ZONE_ROI_ALIGN);
	r.y = align_down(win.y, UH_ZONE_ROI_ALIGN);
	if (x1 > frame_w) x1 = frame_w;
	if (y1 > frame_h) y1 = frame_h;
	r.w = x1 > r.x ? x1 - r.x : 0;
	r.h = y1 > r.y ? y1 - r.y : 0;
	return r;
}

void uh_zone_target_now(const UhZoneTarget *t, uint64_t now_us, int *x, int *y)
{
	uint64_t dt = now_us > t->at_us ? now_us - t->at_us : 0;
	int64_t nx, ny;

	if (dt > (uint64_t)UH_ZONE_EXTRAPOLATE_MS * 1000u)
		dt = (uint64_t)UH_ZONE_EXTRAPOLATE_MS * 1000u;
	nx = t->x + (int64_t)t->vx * (int64_t)dt / 1000000;
	ny = t->y + (int64_t)t->vy * (int64_t)dt / 1000000;
	*x = (int)(nx < 0 ? 0 : (nx > UH_ZONE_UNIT ? UH_ZONE_UNIT : nx));
	*y = (int)(ny < 0 ? 0 : (ny > UH_ZONE_UNIT ? UH_ZONE_UNIT : ny));
}

#define UH_ZONE_SNAP 1500  /* a jump this far (units) is a new target: no easing */

void uh_zone_ease(int *cur16_x, int *cur16_y, int tx, int ty, uint32_t dt_us)
{
	int64_t dx = (int64_t)tx * 16 - *cur16_x, dy = (int64_t)ty * 16 - *cur16_y;
	uint64_t tau = (uint64_t)UH_ZONE_SMOOTH_MS * 1000u, a;

	if (dx > UH_ZONE_SNAP * 16 || dx < -UH_ZONE_SNAP * 16 || dy > UH_ZONE_SNAP * 16 || dy < -UH_ZONE_SNAP * 16) {
		*cur16_x = tx * 16;
		*cur16_y = ty * 16;
		return;
	}
	a = ((uint64_t)dt_us << 16) / ((uint64_t)dt_us + tau);  /* 1 - e^(-dt/τ), first order */
	*cur16_x += (int)((dx * (int64_t)a) >> 16);
	*cur16_y += (int)((dy * (int64_t)a) >> 16);
}

/* ── Pixels ──────────────────────────────────────────────────────────────────────────────────────────────── */
static int g_tab_ready;
static int g_ty[256], g_rv[256], g_gu[256], g_gv[256], g_bu[256];

static void tables(void)
{
	if (g_tab_ready)
		return;
	for (int i = 0; i < 256; i++) {
		int c = i - 16 < 0 ? 0 : i - 16, d = i - 128;
		g_ty[i] = 298 * c + 128;
		g_rv[i] = 409 * d;
		g_gu[i] = -100 * d;
		g_gv[i] = -208 * d;
		g_bu[i] = 516 * d;
	}
	g_tab_ready = 1;
}

static inline int c255(int v)
{
	v >>= 8;
	return v < 0 ? 0 : (v > 255 ? 255 : v);
}

static inline uint16_t pack(int r, int g, int b, int fmt)
{
	if (fmt == UH_ZONE_FMT_ARGB1555)
		return (uint16_t)(0x8000u | ((unsigned)(r >> 3) << 10) | ((unsigned)(g >> 3) << 5) | (unsigned)(b >> 3));
	return (uint16_t)(((unsigned)(r >> 3) << 11) | ((unsigned)(g >> 2) << 5) | (unsigned)(b >> 3));
}

uint16_t uh_zone_rgb16(int y, int u, int v, int fmt)
{
	tables();
	y &= 255;
	u &= 255;
	v &= 255;
	return pack(c255(g_ty[y] + g_rv[v]), c255(g_ty[y] + g_gu[u] + g_gv[v]), c255(g_ty[y] + g_bu[u]), fmt);
}

#define UH_ZONE_MAX_DIM 2048

/* For each destination column/row: the source pixel left/above (clamped inside [lo, hi]) and the weight of the next
 * one (0..255), sampling pixel centres. */
static void make_map(uint32_t *idx, uint8_t *frac, uint32_t dn, uint32_t start16, uint32_t len16, uint32_t sn)
{
	uint64_t step = ((uint64_t)len16 << 16) / (dn ? dn : 1);  /* 16.16 source px per destination px, ×65536 */
	for (uint32_t i = 0; i < dn; i++) {
		/* centre of destination pixel i in source px (16.16), minus half a pixel */
		int64_t s = (int64_t)start16 + (int64_t)((step * (2 * (uint64_t)i + 1)) >> 17) - 32768;
		uint32_t si, f;
		if (s < 0)
			s = 0;
		si = (uint32_t)(s >> 16);
		f = (uint32_t)(s & 0xffff) >> 8;
		if (si >= sn - 1) {
			si = sn - 1;
			f = 0;
		}
		idx[i] = si;
		frac[i] = (uint8_t)f;
	}
}

void uh_zone_nv12_to_rgb16(const uint8_t *y, const uint8_t *uv, uint32_t sw, uint32_t sh, uint32_t ystride,
	uint32_t uvstride, uint32_t sub_x, uint32_t sub_y, uint32_t sub_w, uint32_t sub_h, uint8_t *dst,
	uint32_t dstride, uint32_t dw, uint32_t dh, int fmt)
{
	static uint32_t xi[UH_ZONE_MAX_DIM], yi[UH_ZONE_MAX_DIM];
	static uint8_t xf[UH_ZONE_MAX_DIM], yf[UH_ZONE_MAX_DIM];

	if (!y || !uv || !dst || sw < 2 || sh < 2 || !dw || !dh || dw > UH_ZONE_MAX_DIM || dh > UH_ZONE_MAX_DIM ||
	    !sub_w || !sub_h)
		return;
	tables();
	make_map(xi, xf, dw, sub_x, sub_w, sw);
	make_map(yi, yf, dh, sub_y, sub_h, sh);
	for (uint32_t j = 0; j < dh; j++) {
		const uint8_t *r0 = y + (size_t)yi[j] * ystride;
		const uint8_t *r1 = yi[j] + 1 < sh ? r0 + ystride : r0;
		uint32_t fy = yf[j], cy = (yi[j] + (fy >= 128 ? 1 : 0)) / 2;
		const uint8_t *crow;
		uint16_t *out = (uint16_t *)(void *)(dst + (size_t)j * dstride);
		if (cy > sh / 2 - 1)
			cy = sh / 2 - 1;
		crow = uv + (size_t)cy * uvstride;
		for (uint32_t i = 0; i < dw; i++) {
			uint32_t x = xi[i], fx = xf[i], x1 = x + 1 < sw ? x + 1 : x, cx;
			int top = r0[x] + (((r0[x1] - r0[x]) * (int)fx) >> 8);
			int bot = r1[x] + (((r1[x1] - r1[x]) * (int)fx) >> 8);
			int l = top + (((bot - top) * (int)fy) >> 8);
			const uint8_t *c;
			int ly;
			cx = (x + (fx >= 128 ? 1 : 0)) & ~1u;
			if (cx > sw - 2)
				cx = sw - 2;
			c = crow + cx;
			ly = g_ty[l & 255];
			out[i] = pack(c255(ly + g_rv[c[1]]), c255(ly + g_gu[c[0]] + g_gv[c[1]]), c255(ly + g_bu[c[0]]), fmt);
		}
	}
}

void uh_zone_fill16(uint8_t *dst, uint32_t dstride, UhZRect r, uint16_t colour)
{
	for (uint32_t j = r.y; j < r.y + r.h; j++) {
		uint16_t *out = (uint16_t *)(void *)(dst + (size_t)j * dstride);
		for (uint32_t i = r.x; i < r.x + r.w; i++)
			out[i] = colour;
	}
}

void uh_zone_frame16(uint8_t *dst, uint32_t dstride, UhZRect r, uint32_t px, int fmt)
{
	uint16_t colour = pack(235, 235, 235, fmt);
	UhZRect e;

	if (r.w < 2 * px || r.h < 2 * px)
		return;
	e = (UhZRect){r.x, r.y, r.w, px};
	uh_zone_fill16(dst, dstride, e, colour);
	e = (UhZRect){r.x, r.y + r.h - px, r.w, px};
	uh_zone_fill16(dst, dstride, e, colour);
	e = (UhZRect){r.x, r.y, px, r.h};
	uh_zone_fill16(dst, dstride, e, colour);
	e = (UhZRect){r.x + r.w - px, r.y, px, r.h};
	uh_zone_fill16(dst, dstride, e, colour);
}

int uh_zone_planes(const void *va_y, const void *va_uv, uint64_t pa_y, uint64_t pa_uv, uint32_t buf_size,
	uint32_t ystride, uint32_t uvstride, uint32_t h, UhZonePlanes *out)
{
	uint64_t ylen = (uint64_t)ystride * h, uvlen = (uint64_t)uvstride * (h / 2u), base, end;

	memset(out, 0, sizeof(*out));
	if (!ylen || !uvlen || ylen > UH_ZONE_MAP_MAX || uvlen > UH_ZONE_MAP_MAX)
		return -1;
	out->ylen = (uint32_t)ylen;
	out->uvlen = (uint32_t)uvlen;
	if (va_y) {
		if (va_uv) {
			out->y = (const uint8_t *)va_y;
			out->uv = (const uint8_t *)va_uv;
			return 0;
		}
		/* the chroma plane in the same mapping, as far into it as into the buffer (only inside a known size) */
		if (buf_size && pa_y && pa_uv >= pa_y + ylen && pa_uv - pa_y + uvlen <= buf_size) {
			out->y = (const uint8_t *)va_y;
			out->uv = (const uint8_t *)va_y + (size_t)(pa_uv - pa_y);
			return 0;
		}
	}
	if (!pa_y || !pa_uv || pa_uv < pa_y + ylen)
		return -1;
	base = pa_y & ~(uint64_t)(UH_ZONE_PAGE - 1u);
	end = pa_uv + uvlen;
	if (end - base > UH_ZONE_MAP_MAX)
		return -1;
	out->map_phys = base;
	out->map_len = (uint32_t)(((end - base) + UH_ZONE_PAGE - 1u) & ~(uint64_t)(UH_ZONE_PAGE - 1u));
	out->y_off = (uint32_t)(pa_y - base);
	out->uv_off = (uint32_t)(pa_uv - base);
	return 1;
}
