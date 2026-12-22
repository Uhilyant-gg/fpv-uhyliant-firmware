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
	s->wx = clampi(s->wx, 0, 1000);
	s->wy = clampi(s->wy, 0, 1000);
	if (s->place == UH_ZONE_PLACE_FREE)
		s->place = uh_zone_nearest_corner(s->wx, s->wy, s->size);
	if (s->place < UH_ZONE_PLACE_TR || s->place >= UH_ZONE_PLACE_FREE)
		s->place = UH_ZONE_PLACE_BR;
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
			bad = parse_int(val, 0, 1000, &next.size);  /* clamped below */
		else if (!strcmp(key, "zoom"))
			bad = parse_int(val, 0, 1000, &next.zoom);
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
	next.size = clampi(next.size, UH_ZONE_SIZE_MIN, UH_ZONE_SIZE_MAX);
	next.zoom = clampi(next.zoom, UH_ZONE_ZOOM_MIN, UH_ZONE_ZOOM_MAX);
	if (next.place == UH_ZONE_PLACE_FREE)
		next.place = uh_zone_nearest_corner(next.wx, next.wy, next.size);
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
	int free_place = 0;  /* an older conf's dragged place: its corner is chosen once wx, wy are read too */

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		char *nl = strchr(line, '\n');
		char err[8];
		UhZoneTarget none;
		memset(&none, 0, sizeof(none));
		if (nl)
			*nl = '\0';
		if (!strcmp(line, "place=free"))
			free_place = 1;
		else if (line[0] && line[0] != '#' && !strchr(line, '&')) {
			if (!strncmp(line, "place=", 6))
				free_place = 0;
			(void)uh_zone_apply_query(line, s, &none, 0, err, sizeof(err));
		}
	}
	fclose(f);
	if (free_place)
		s->place = UH_ZONE_PLACE_FREE;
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
	char error[sizeof(st->error)], fmt[sizeof(st->fmt)], tmode[sizeof(st->trk_mode)], terr[sizeof(st->trk_err)];
	char pt[16];
	int len;

	json_safe(error, sizeof(error), st->error);
	json_safe(fmt, sizeof(fmt), st->fmt);
	json_safe(tmode, sizeof(tmode), st->trk_mode);
	json_safe(terr, sizeof(terr), st->trk_err);
	if (st->pt)
		snprintf(pt, sizeof(pt), "[%d,%d]", clampi(st->pt_x, 0, UH_ZONE_UNIT), clampi(st->pt_y, 0, UH_ZONE_UNIT));
	else
		snprintf(pt, sizeof(pt), "null");
	len = snprintf(buf, n,
		"{\"ok\":true,\"enabled\":%s,\"swap\":%s,\"size\":%d,\"zoom\":%d,\"place\":\"%s\",\"wx\":%d,\"wy\":%d,"
		"\"roi\":%d,\"active\":%s,\"target\":%s,\"fps\":%.1f,\"cpu\":%.1f,"
		"\"win\":[%u,%u,%u,%u],\"frame\":[%u,%u],\"in\":[%u,%u],\"native\":%d,\"zoomNow\":%d,"
		"\"crop\":[%u,%u,%u,%u],\"pics\":%u,\"picErr\":%u,\"fmt\":\"%s\",\"roiOn\":%s,\"pt\":%s,\"error\":\"%s\","
		"\"trk\":{\"s\":%d,\"x\":%d,\"y\":%d,\"q\":%d,\"cpu\":%.1f,\"fps\":%.1f,\"m\":\"%s\",\"e\":\"%s\"}}",
		st->set.enabled ? "true" : "false", st->set.swap ? "true" : "false", st->set.size, st->set.zoom,
		uh_zone_place_name(st->set.place), st->set.wx, st->set.wy, st->set.roi, st->active ? "true" : "false",
		st->target ? "true" : "false", st->fps, st->cpu, st->win.x, st->win.y,
		st->win.w, st->win.h, st->frame_w, st->frame_h, st->in_w, st->in_h, st->native, st->zoom_now, st->crop.x,
		st->crop.y, st->crop.w, st->crop.h, st->pics, st->pic_err, fmt,
		st->roi_on ? "true" : "false", pt, error, st->trk, st->trk_x, st->trk_y, st->trk_q, st->trk_cpu, st->trk_fps,
		tmode, terr);
	if (len < 0 || (size_t)len >= n)
		return -1;
	return len;
}

int uh_zone_track_split(const char *query, UhZoneTrackCmd *cmd, char *rest, size_t restlen, char *err, size_t errlen)
{
	char buf[256];
	char *save = NULL, *item;
	size_t used = 0;
	int any = 0, lock = 0, arm = 0, age = 0, x = -1, y = -1, off = 0, pt = -2;

	memset(cmd, 0, sizeof(*cmd));
	if (err && errlen)
		err[0] = '\0';
	if (rest && restlen)
		rest[0] = '\0';
	if (!query || !*query)
		return 0;
	if (strlen(query) >= sizeof(buf) || !rest || restlen < strlen(query) + 1) {
		snprintf(err, errlen, "query too long");
		return -1;
	}
	strcpy(buf, query);
	for (item = strtok_r(buf, "&", &save); item; item = strtok_r(NULL, "&", &save)) {
		char *eq = strchr(item, '=');
		int bad = 0, keep = 1;
		if (eq) {
			*eq = '\0';
			if (!strcmp(item, "lock")) {
				bad = parse_flag(eq + 1, &lock);
				keep = 0;
				any = 1;
			} else if (!strcmp(item, "arm")) {
				bad = parse_flag(eq + 1, &arm);
				keep = 0;
				any = 1;
			} else if (!strcmp(item, "age")) {
				bad = parse_int(eq + 1, 0, 1000000, &age);
				keep = 0;
				any = 1;
			} else if (!strcmp(item, "pt")) {
				bad = parse_flag(eq + 1, &pt);
				keep = 0;
				any = 1;
			} else if (!strcmp(item, "x")) {
				if (parse_int(eq + 1, 0, UH_ZONE_UNIT, &x))
					x = -1;
			} else if (!strcmp(item, "y")) {
				if (parse_int(eq + 1, 0, UH_ZONE_UNIT, &y))
					y = -1;
			} else if (!strcmp(item, "off")) {
				if (parse_flag(eq + 1, &off))
					off = 0;
			}
			if (bad) {
				snprintf(err, errlen, "bad value for %.20s", item);
				return -1;
			}
			*eq = '=';
		}
		if (keep) {
			int k = snprintf(rest + used, restlen - used, "%s%s", used ? "&" : "", item);
			if (k < 0 || (size_t)k >= restlen - used) {
				snprintf(err, errlen, "query too long");
				return -1;
			}
			used += (size_t)k;
		}
	}
	if (lock && (x < 0 || y < 0)) {
		snprintf(err, errlen, "lock without x, y");
		return -1;
	}
	if (pt == 1 && (x < 0 || y < 0)) {
		snprintf(err, errlen, "pt without x, y");
		return -1;
	}
	if (pt != -2 && !lock && used) {
		/* the ROI place's x, y are not the window's target: off `rest` (else they would move the window) */
		char tmp[256];
		char *s2 = NULL, *it;
		size_t u2 = 0;
		snprintf(tmp, sizeof(tmp), "%s", rest);
		rest[0] = '\0';
		for (it = strtok_r(tmp, "&", &s2); it; it = strtok_r(NULL, "&", &s2)) {
			if (!strncmp(it, "x=", 2) || !strncmp(it, "y=", 2))
				continue;
			u2 += (size_t)snprintf(rest + u2, restlen - u2, "%s%s", u2 ? "&" : "", it);
		}
	}
	cmd->lock = lock;
	cmd->arm = arm || lock;
	cmd->release = off;
	cmd->point = pt == 1 ? 1 : (pt == 0 || off) ? -1 : 0;
	if (off && pt != -2)
		cmd->point = -1;  /* off=1 wins */
	cmd->x = x;
	cmd->y = y;
	cmd->age_ms = age > UH_ZONE_AGE_MAX ? UH_ZONE_AGE_MAX : age;
	return any || off;
}

int uh_zone_track_report(char *buf, size_t n, int state, int x, int y, int q, unsigned seq)
{
	int len = snprintf(buf, n, "trk s=%d x=%d y=%d q=%d n=%u", state, clampi(x, 0, UH_ZONE_UNIT),
		clampi(y, 0, UH_ZONE_UNIT), clampi(q, -100, 100), seq);
	return len < 0 || (size_t)len >= n ? -1 : len;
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

int uh_zone_nearest_corner(int wx, int wy, int size_pct)
{
	/* the window's middle, ‰ of the frame (its height is the same share of the frame's height as its width) */
	int half = clampi(size_pct, UH_ZONE_SIZE_MIN, UH_ZONE_SIZE_MAX) * 5;
	int left = clampi(wx, 0, 1000) + half < 500, top = clampi(wy, 0, 1000) + half < 500;

	return top ? (left ? UH_ZONE_PLACE_TL : UH_ZONE_PLACE_TR) : (left ? UH_ZONE_PLACE_BL : UH_ZONE_PLACE_BR);
}

UhZRect uh_zone_window_at(uint32_t frame_w, uint32_t frame_h, UhZRect size, int place, int wx, int wy)
{
	UhZRect r = size;
	/* the far edge: right/bottom flush when the frame's size allows an aligned position there (1280, 1920, 2560,
	 * 960, 640 wide all do); else the nearest aligned position inside */
	uint32_t xmax = frame_w > r.w ? frame_w - r.w : 0, ymax = frame_h > r.h ? frame_h - r.h : 0;
	uint32_t right = xmax - xmax % UH_ZONE_ALIGN_X, bottom = ymax - ymax % UH_ZONE_ALIGN_Y;

	if (place == UH_ZONE_PLACE_FREE)
		place = uh_zone_nearest_corner(wx, wy, frame_w ? (int)(r.w * 100 / frame_w) : UH_ZONE_SIZE_DEFAULT);
	switch (place) {
	case UH_ZONE_PLACE_TR: r.x = right; r.y = 0; break;
	case UH_ZONE_PLACE_TL: r.x = 0; r.y = 0; break;
	case UH_ZONE_PLACE_BL: r.x = 0; r.y = bottom; break;
	default: r.x = right; r.y = bottom; break;  /* BR */
	}
	return r;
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
	uint32_t fw = align_down(frame_w, UH_ZONE_ROI_ALIGN), fh = align_down(frame_h, UH_ZONE_ROI_ALIGN);

	r.x = align_down(win.x, UH_ZONE_ROI_ALIGN);
	r.y = align_down(win.y, UH_ZONE_ROI_ALIGN);
	if (x1 > fw) x1 = fw;
	if (y1 > fh) y1 = fh;
	r.w = x1 > r.x ? x1 - r.x : 0;
	r.h = y1 > r.y ? y1 - r.y : 0;
	return r;
}

UhZRect uh_zone_cap_roi_rect(uint32_t frame_w, uint32_t frame_h, int x, int y)
{
	UhZRect r = {0, 0, 0, 0};
	uint32_t fw = align_down(frame_w, UH_ZONE_ROI_ALIGN), fh = align_down(frame_h, UH_ZONE_ROI_ALIGN);
	uint32_t side = align_up(frame_w * UH_ZONE_CAP_ROI_PCT / 100, UH_ZONE_ROI_ALIGN);
	int64_t cx, cy, left, top;

	if (!fw || !fh)
		return r;
	if (side > fw) side = fw;
	if (side > fh) side = fh;
	cx = (int64_t)clampi(x, 0, UH_ZONE_UNIT) * frame_w / UH_ZONE_UNIT;
	cy = (int64_t)clampi(y, 0, UH_ZONE_UNIT) * frame_h / UH_ZONE_UNIT;
	left = cx - (int64_t)side / 2;
	top = cy - (int64_t)side / 2;
	if (left < 0) left = 0;
	if (top < 0) top = 0;
	if (left > (int64_t)(fw - side)) left = fw - side;
	if (top > (int64_t)(fh - side)) top = fh - side;
	r.x = align_down((uint32_t)left, UH_ZONE_ROI_ALIGN);
	r.y = align_down((uint32_t)top, UH_ZONE_ROI_ALIGN);
	r.w = side;
	r.h = side;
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

/* Ordered (4×4 Bayer) dithering into 5/6-bit colour (owner 2026-12-10: «чітке, не замазане»): RGB565 alone turns
 * the sky and soft ground into flat bands; a fixed pattern spreads the lost bits as fine grain instead, steady from
 * frame to frame (no flicker the encoder would spend bits on). Pure black and white stay pure. */
static const uint8_t BAYER4[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };

static inline uint16_t pack_dither(int r, int g, int b, int fmt, unsigned d)
{
	int d5 = (int)(d >> 1), d6 = (int)(d >> 2);  /* 0..7 under a 5-bit step, 0..3 under a 6-bit one */
	r = r + d5 > 255 ? 255 : r + d5;
	b = b + d5 > 255 ? 255 : b + d5;
	g = g + (fmt == UH_ZONE_FMT_ARGB1555 ? d5 : d6);
	if (g > 255)
		g = 255;
	return pack(r, g, b, fmt);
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

/* ── One row of YUV into 16-bit pixels ────────────────────────────────────────────────────────────────────────
 * The camera's CPU is one Cortex-A7 (owner's drone 2026-12-10, image 0.2.16: ≈70 % busy with the zone, >90 % while
 * resizing). The window's pixels were made one at a time (tables, clamps, dithering): ≈50 instructions a pixel. Now a
 * row goes through NEON 16 pixels at a time (RGB565 and ARGB1555), with exactly the same arithmetic (the scalar code below is the
 * reference, tests/test_uh_zone_core.c compares the two bit for bit under qemu in CI), so the picture is the same. */

static inline uint16_t px_scalar(int l, int u, int v, int fmt, unsigned d)
{
	int ly = g_ty[l & 255];
	return pack_dither(c255(ly + g_rv[v & 255]), c255(ly + g_gu[u & 255] + g_gv[v & 255]), c255(ly + g_bu[u & 255]),
		fmt, d);
}

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define UH_ZONE_HAVE_NEON 1

/* 8 pixels: c = luma − 16 (already clamped at 0), u, v as they are; d5 the row's dither for red/blue, dg for green
 * (RGB565: a 6-bit step, ARGB1555: 5-bit). argb = ARGB1555 (the format the owner's camera took, 2026-12-10). */
static inline uint16x8_t px8_neon(uint8x8_t c, uint8x8_t u, uint8x8_t v, uint8x8_t d5, uint8x8_t dg, int argb)
{
	const uint8x8_t k128 = vdup_n_u8(128);
	int16x8_t cc = vreinterpretq_s16_u16(vmovl_u8(c));
	int16x8_t du = vreinterpretq_s16_u16(vsubl_u8(u, k128));  /* u − 128 as a signed 16-bit value */
	int16x8_t dv = vreinterpretq_s16_u16(vsubl_u8(v, k128));
	int32x4_t base = vdupq_n_s32(128);
	int32x4_t yl = vmlal_n_s16(base, vget_low_s16(cc), 298), yh = vmlal_n_s16(base, vget_high_s16(cc), 298);
	int32x4_t rl = vmlal_n_s16(yl, vget_low_s16(dv), 409), rh = vmlal_n_s16(yh, vget_high_s16(dv), 409);
	int32x4_t gl = vmlal_n_s16(vmlal_n_s16(yl, vget_low_s16(du), -100), vget_low_s16(dv), -208);
	int32x4_t gh = vmlal_n_s16(vmlal_n_s16(yh, vget_high_s16(du), -100), vget_high_s16(dv), -208);
	int32x4_t bl = vmlal_n_s16(yl, vget_low_s16(du), 516), bh = vmlal_n_s16(yh, vget_high_s16(du), 516);
	/* >> 8 and 0..255, as c255() */
	uint8x8_t r = vqmovn_u16(vcombine_u16(vqshrun_n_s32(rl, 8), vqshrun_n_s32(rh, 8)));
	uint8x8_t g = vqmovn_u16(vcombine_u16(vqshrun_n_s32(gl, 8), vqshrun_n_s32(gh, 8)));
	uint8x8_t b = vqmovn_u16(vcombine_u16(vqshrun_n_s32(bl, 8), vqshrun_n_s32(bh, 8)));
	uint16x8_t o;
	r = vqadd_u8(r, d5);  /* pack_dither: + the pattern, at most 255 */
	g = vqadd_u8(g, dg);
	b = vqadd_u8(b, d5);
	if (argb) {  /* 1 rrrrr ggggg bbbbb */
		o = vorrq_u16(vshrq_n_u16(vshll_n_u8(r, 8), 1), vdupq_n_u16(0x8000));
		o = vsriq_n_u16(o, vshll_n_u8(g, 8), 6);
	} else {     /* rrrrr gggggg bbbbb */
		o = vshll_n_u8(r, 8);
		o = vsriq_n_u16(o, vshll_n_u8(g, 8), 5);
	}
	o = vsriq_n_u16(o, vshll_n_u8(b, 8), 11);
	return o;
}

static inline void dither_row(unsigned j, int argb, uint8x8_t *d5, uint8x8_t *dg)
{
	const uint8_t *b = BAYER4[j & 3];
	uint8_t a5[8], ag[8];
	for (int i = 0; i < 8; i++) {
		a5[i] = (uint8_t)(b[i & 3] >> 1);
		ag[i] = (uint8_t)(b[i & 3] >> (argb ? 1 : 2));
	}
	*d5 = vld1_u8(a5);
	*dg = vld1_u8(ag);
}
#endif

/* Pixels [0, n) of a row with per-pixel luma l[], colour u[], v[] (the scaled path). */
static void row_yuv(const uint8_t *l, const uint8_t *u, const uint8_t *v, uint16_t *out, uint32_t n, unsigned j,
	int fmt)
{
	const uint8_t *bayer = BAYER4[j & 3];
	uint32_t i = 0;
#ifdef UH_ZONE_HAVE_NEON
	{
		const int argb = fmt == UH_ZONE_FMT_ARGB1555;
		const uint8x16_t k16 = vdupq_n_u8(16);
		uint8x8_t d5, dg;
		dither_row(j, argb, &d5, &dg);
		for (; i + 16 <= n; i += 16) {
			uint8x16_t c = vqsubq_u8(vld1q_u8(l + i), k16), uu = vld1q_u8(u + i), vv = vld1q_u8(v + i);
			vst1q_u16(out + i, px8_neon(vget_low_u8(c), vget_low_u8(uu), vget_low_u8(vv), d5, dg, argb));
			vst1q_u16(out + i + 8, px8_neon(vget_high_u8(c), vget_high_u8(uu), vget_high_u8(vv), d5, dg, argb));
		}
	}
#endif
	for (; i < n; i++)
		out[i] = px_scalar(l[i], u[i], v[i], fmt, bayer[i & 3]);
}

/* Pixels [0, n) of a row read 1:1 from NV12: luma y[i], colour pair uv[2 (i / 2)] (the common path: the scaler made
 * the window's own size, nothing to enlarge). */
static void row_nv12(const uint8_t *y, const uint8_t *uv, uint16_t *out, uint32_t n, unsigned j, int fmt)
{
	const uint8_t *bayer = BAYER4[j & 3];
	uint32_t i = 0;
#ifdef UH_ZONE_HAVE_NEON
	{
		const int argb = fmt == UH_ZONE_FMT_ARGB1555;
		const uint8x16_t k16 = vdupq_n_u8(16);
		uint8x8_t d5, dg;
		dither_row(j, argb, &d5, &dg);
		for (; i + 16 <= n; i += 16) {
			uint8x16_t c = vqsubq_u8(vld1q_u8(y + i), k16);
			uint8x8x2_t p = vld2_u8(uv + i);  /* 8 pairs: u in val[0], v in val[1] */
			uint8x8x2_t uu = vzip_u8(p.val[0], p.val[0]), vv = vzip_u8(p.val[1], p.val[1]);
			vst1q_u16(out + i, px8_neon(vget_low_u8(c), uu.val[0], vv.val[0], d5, dg, argb));
			vst1q_u16(out + i + 8, px8_neon(vget_high_u8(c), uu.val[1], vv.val[1], d5, dg, argb));
		}
	}
#endif
	for (; i < n; i++) {
		const uint8_t *c = uv + (i & ~1u);
		out[i] = px_scalar(y[i], c[0], c[1], fmt, bayer[i & 3]);
	}
}

/* One source row interpolated across: r[x] + (r[x+1] − r[x]) · fx / 256 for each window column. */
static void hrow_fill(uint8_t *out, const uint8_t *r, const uint32_t *xi, const uint8_t *xf, const uint32_t *xn,
	uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		int a = r[xi[i]];
		out[i] = (uint8_t)(a + (((r[xn[i]] - a) * (int)xf[i]) >> 8));
	}
}

/* out = top + (bot − top) · fy / 256 (C's >> on a negative value: arithmetic, as gcc and NEON's vshr do). */
static void vblend(uint8_t *out, const uint8_t *top, const uint8_t *bot, uint32_t fy, uint32_t n)
{
	uint32_t i = 0;
#ifdef UH_ZONE_HAVE_NEON
	const int16x4_t f = vdup_n_s16((int16_t)fy);
	for (; i + 8 <= n; i += 8) {
		uint8x8_t t = vld1_u8(top + i);
		int16x8_t d = vreinterpretq_s16_u16(vsubl_u8(vld1_u8(bot + i), t));
		int32x4_t lo = vshrq_n_s32(vmull_s16(vget_low_s16(d), f), 8);
		int32x4_t hi = vshrq_n_s32(vmull_s16(vget_high_s16(d), f), 8);
		int16x8_t q = vcombine_s16(vmovn_s32(lo), vmovn_s32(hi));
		vst1_u8(out + i, vmovn_u16(vreinterpretq_u16_s16(vaddq_s16(q, vreinterpretq_s16_u16(vmovl_u8(t))))));
	}
#endif
	for (; i < n; i++)
		out[i] = (uint8_t)(top[i] + (((bot[i] - top[i]) * (int)fy) >> 8));
}

void uh_zone_nv12_to_rgb16(const uint8_t *y, const uint8_t *uv, uint32_t sw, uint32_t sh, uint32_t ystride,
	uint32_t uvstride, uint32_t sub_x, uint32_t sub_y, uint32_t sub_w, uint32_t sub_h, uint8_t *dst,
	uint32_t dstride, uint32_t dw, uint32_t dh, int fmt)
{
	static uint32_t xi[UH_ZONE_MAX_DIM], yi[UH_ZONE_MAX_DIM], cxi[UH_ZONE_MAX_DIM], xn[UH_ZONE_MAX_DIM];
	static uint8_t xf[UH_ZONE_MAX_DIM], yf[UH_ZONE_MAX_DIM];
	static uint8_t lrow[UH_ZONE_MAX_DIM], urow[UH_ZONE_MAX_DIM], vrow[UH_ZONE_MAX_DIM];
	static uint8_t hrow[2][UH_ZONE_MAX_DIM];

	if (!y || !uv || !dst || sw < 2 || sh < 2 || !dw || !dh || dw > UH_ZONE_MAX_DIM || dh > UH_ZONE_MAX_DIM ||
	    !sub_w || !sub_h)
		return;
	tables();

	/* 1:1 (the scaler gave exactly the window: every zoom up to the native one, and swap): no resampling at all.
	 * Same pixels as the general path below gives for it (each weight 0, colour pair i / 2, row j / 2). */
	if (sub_x == 0 && sub_y == 0 && sub_w == dw << 16 && sub_h == dh << 16 && dw <= (sw & ~1u) &&
	    dh <= (sh & ~1u)) {
		for (uint32_t j = 0; j < dh; j++)
			row_nv12(y + (size_t)j * ystride, uv + (size_t)(j / 2) * uvstride,
				(uint16_t *)(void *)(dst + (size_t)j * dstride), dw, j, fmt);
		return;
	}

	/* Enlarged (zoom above the native one): luma bilinear, colour nearest. A source row is interpolated across once
	 * and kept (an enlarged picture uses each source row for several window rows); the window row is then the
	 * vertical blend of two such rows, and the colour row is kept while its source row stays the same. */
	make_map(xi, xf, dw, sub_x, sub_w, sw);
	make_map(yi, yf, dh, sub_y, sub_h, sh);
	for (uint32_t i = 0; i < dw; i++) {
		uint32_t cx = (xi[i] + (xf[i] >= 128 ? 1 : 0)) & ~1u;
		cxi[i] = cx > sw - 2 ? sw - 2 : cx;
		xn[i] = xi[i] + 1 < sw ? xi[i] + 1 : xi[i];
	}
	{
		int32_t have[2] = { -1, -1 };  /* the source rows in hrow[0], hrow[1] */
		int32_t have_c = -1;           /* the colour row in urow/vrow */
		for (uint32_t j = 0; j < dh; j++) {
			uint32_t fy = yf[j], cy = (yi[j] + (fy >= 128 ? 1 : 0)) / 2;
			int32_t want[2] = { (int32_t)yi[j], (int32_t)(yi[j] + 1 < sh ? yi[j] + 1 : yi[j]) };
			const uint8_t *top, *bot = NULL;
			int s0 = have[0] == want[0] ? 0 : (have[1] == want[0] ? 1 : -1);
			if (s0 < 0) {
				s0 = fy && have[0] == want[1] ? 1 : 0;  /* never over the bottom row still wanted */
				hrow_fill(hrow[s0], y + (size_t)want[0] * ystride, xi, xf, xn, dw);
				have[s0] = want[0];
			}
			top = hrow[s0];
			if (fy) {
				int s1 = have[0] == want[1] ? 0 : (have[1] == want[1] ? 1 : -1);
				if (s1 < 0) {
					s1 = 1 - s0;
					hrow_fill(hrow[s1], y + (size_t)want[1] * ystride, xi, xf, xn, dw);
					have[s1] = want[1];
				}
				bot = hrow[s1];
			}
			if (cy > sh / 2 - 1)
				cy = sh / 2 - 1;
			if ((int32_t)cy != have_c) {
				const uint8_t *crow = uv + (size_t)cy * uvstride;
				for (uint32_t i = 0; i < dw; i++) {
					urow[i] = crow[cxi[i]];
					vrow[i] = crow[cxi[i] + 1];
				}
				have_c = (int32_t)cy;
			}
			if (fy) {
				vblend(lrow, top, bot, fy, dw);
				top = lrow;
			}
			row_yuv(top, urow, vrow, (uint16_t *)(void *)(dst + (size_t)j * dstride), dw, j, fmt);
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

/* ── Port1 on and off ────────────────────────────────────────────────────────────────────────────────────── */
int uh_zone_port_on(const UhZonePortOps *o)
{
	if (o->enable(o->ctx, 1) != 0)
		return -1;
	(void)o->depth(o->ctx, UH_ZONE_PORT_USER, UH_ZONE_PORT_BUFS);
	return 0;
}

/* The user's depth first (the driver stops making pictures nobody takes), then the port. */
void uh_zone_port_off(const UhZonePortOps *o)
{
	(void)o->depth(o->ctx, 0, UH_ZONE_PORT_BUFS); /* never 0 buffers: the kernel's BUG */
	(void)o->enable(o->ctx, 0);
}
