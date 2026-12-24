/*
 * FPV Uhyliant USB video (its own second stream, uh_thermal.h): settings, status and the grabber's black bands (no
 * hardware here).
 */
#include "uh_pip_core.h"
#include "uh_usbdev.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void uh_pip_defaults(UhPipSettings *s)
{
	s->stream = 0;
	s->preset = UH_USB_PRESET_AUTO;
	s->amin = s->amax = 0;
	s->cap = 0;
	s->kbps = UH_USB_STEP_KBPS_DEFAULT;
	s->dev[0] = '\0';
	s->level = UH_USB_LEVEL_TOP;
	s->pdelta = 1;
	s->hold = 0;
}

void uh_pip_sanitize(UhPipSettings *s)
{
	s->stream = s->stream ? 1 : 0;
	s->hold = s->hold ? 1 : 0;
	if (s->preset < UH_USB_PRESET_AUTO || s->preset > UH_USB_PRESET_LAST)
		s->preset = UH_USB_PRESET_AUTO;
	if (s->amax > UH_USB_AUTO_KBPS_MAX)
		s->amax = UH_USB_AUTO_KBPS_MAX;
	if (s->amin > s->amax)
		s->amin = s->amax;
	if (s->kbps < UH_USB_AUTO_KBPS_MIN || s->kbps > UH_USB_AUTO_KBPS_MAX)
		s->kbps = UH_USB_STEP_KBPS_DEFAULT;
}

/* «Авто»'s limit: 0 (the firmware's own) or UH_USB_AUTO_KBPS_MIN…MAX kbit/s */
static int parse_kbps(const char *v, uint32_t *out)
{
	char *end = NULL;
	unsigned long k = strtoul(v, &end, 10);
	if (!*v || *end || (k && (k < UH_USB_AUTO_KBPS_MIN || k > UH_USB_AUTO_KBPS_MAX)))
		return -1;
	*out = (uint32_t)k;
	return 0;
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

/* The removed picture-in-picture's keys: older stations still send them; taken and ignored. */
static int old_pip_key(const char *key)
{
	return !strcmp(key, "enabled") || !strcmp(key, "swap") || !strcmp(key, "size") || !strcmp(key, "corner");
}

int uh_pip_apply_query(const char *query, UhPipSettings *s, char *err, size_t errlen)
{
	UhPipSettings next = *s;
	char buf[256];
	char *save = NULL, *item;
	int level_said = 0, cap_said = 0;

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
		if (old_pip_key(key)) {
			continue;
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
			int p = uh_usb_preset_parse(val, &next.kbps);
			if (p < 0) {
				snprintf(err, errlen, "preset must be auto, min, bal, max or a step k%d…k%d", UH_USB_AUTO_KBPS_MIN,
					 UH_USB_AUTO_KBPS_MAX);
				return -1;
			}
			next.preset = p;
		} else if (!strcmp(key, "amin") || !strcmp(key, "amax")) {
			if (parse_kbps(val, key[1] == 'm' && key[2] == 'i' ? &next.amin : &next.amax)) {
				snprintf(err, errlen, "%s must be 0 or %d..%d kbit/s", key, UH_USB_AUTO_KBPS_MIN, UH_USB_AUTO_KBPS_MAX);
				return -1;
			}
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
			level_said = 1;
		} else if (!strcmp(key, "cap")) {
			if (parse_kbps(val, &next.cap)) {
				snprintf(err, errlen, "cap must be 0 or %d..%d kbit/s", UH_USB_AUTO_KBPS_MIN, UH_USB_AUTO_KBPS_MAX);
				return -1;
			}
			cap_said = 1;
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
	if (level_said && !cap_said)
		next.cap = 0; /* an agent that knows no share: none is left behind by the one before it */
	if (next.amin > next.amax)
		next.amin = next.amax; /* both in one query: the lowest never over the highest */
	if (next.preset == s->preset && next.amin == s->amin && next.amax == s->amax &&
	    (next.preset != UH_USB_PRESET_STEP || next.kbps == s->kbps) && !strcmp(next.dev, s->dev)) {
		/* only what is never kept changed (2: the own-stream wish, the link level, the port, the hold): nothing to
		 * save */
		int only = next.stream != s->stream || next.level != s->level || next.pdelta != s->pdelta ||
			   next.hold != s->hold || next.cap != s->cap;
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
		/* one key per line: a line that does not parse (an unknown key) is skipped, the rest still load */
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
	char name[16];
	fprintf(f, "preset=%s\namax=%u\namin=%u\ndev=%s\n", uh_usb_preset_name(s->preset, s->kbps, name, sizeof(name)),
		(unsigned)s->amax,
		(unsigned)s->amin, s->dev);
	if (fclose(f) != 0)
		return -1;
	return rename(tmp, path);
}

int uh_pip_run_save(const char *path, const UhPipSettings *s, uint32_t taken_s)
{
	char tmp[256];
	FILE *f;

	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	f = fopen(tmp, "w");
	if (!f)
		return -1;
	fprintf(f, "taken=%u\nstream=%d\nhold=%d\npdelta=%d\nlevel=%d\ncap=%u\n", (unsigned)taken_s, s->stream, s->hold,
		s->pdelta, s->level, (unsigned)s->cap); /* cap after level: a level alone drops it */
	if (fclose(f) != 0)
		return -1;
	return rename(tmp, path);
}

int uh_pip_run_load(const char *path, UhPipSettings *s, uint32_t now_s)
{
	UhPipSettings next = *s;
	unsigned taken = 0;
	char line[64], err[64];
	FILE *f = fopen(path, "r");

	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		char *nl = strchr(line, '\n');
		if (nl)
			*nl = '\0';
		if (sscanf(line, "taken=%u", &taken) == 1)
			continue;
		if (!strncmp(line, "stream=", 7) || !strncmp(line, "hold=", 5) || !strncmp(line, "pdelta=", 7) ||
		    !strncmp(line, "level=", 6) || !strncmp(line, "cap=", 4))
			(void)uh_pip_apply_query(line, &next, err, sizeof(err));
	}
	fclose(f);
	if (!next.stream || (taken && now_s >= taken && now_s - taken < UH_PIP_RUN_S))
		return 0;
	*s = next;
	return 1;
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

/* One more part of the answer (add = its length as snprintf told it) when it fits with the closing «}}» after it.
 * Returns the answer's length then. */
static int append(char *buf, size_t n, int len, const char *part, int add, size_t partsize)
{
	if (add <= 0 || (size_t)add >= partsize || len + add + 2 >= UH_PIP_JSON_MAX || (size_t)(len + add) + 3 > n)
		return len;
	memcpy(buf + len, part, (size_t)add);
	return len + add;
}

int uh_pip_status_json(char *buf, size_t n, const UhPipStatus *st)
{
	char name[sizeof(st->usb.name)], fmt[sizeof(st->usb.format)], error[sizeof(st->error)];
	char serr[sizeof(st->stream_error)], pname[16];
	int len;

	json_safe(name, sizeof(name), st->usb.name);
	json_safe(fmt, sizeof(fmt), st->usb.format);
	json_safe(error, sizeof(error), st->error);
	json_safe(serr, sizeof(serr), st->stream_error);
	len = snprintf(buf, n,
		"{\"ok\":true,"
		"\"usb\":{\"present\":%s,\"supported\":%s,\"name\":\"%s\",\"format\":\"%s\","
		"\"width\":%u,\"height\":%u,\"fps\":%u,\"kind\":\"%s\",\"id\":\"%s\"},"
		"\"srcFps\":%.1f,\"ms\":%.1f,"
		"\"crop\":[%u,%u,%u,%u],\"error\":\"%s\","
		"\"stream\":{\"wanted\":%s,\"on\":%s,\"pt\":99,\"kbps\":%u,\"fps\":%.1f,\"kbpsReal\":%.0f,\"ms\":%.2f,"
		"\"errors\":%u,\"error\":\"%s\",\"w\":%u,\"h\":%u,\"fpsSet\":%u,\"paused\":%s,\"pdelta\":%d},"
		"\"preset\":\"%s\",\"ladder\":true,\"anyKbps\":true,\"amin\":%u,\"amax\":%u,"
		"\"dev\":\"%s\",\"level\":%d,\"cap\":%u,\"full\":%u,\"hold\":%s,\"devices\":[",
		st->usb.present ? "true" : "false", st->usb.supported ? "true" : "false", name, fmt,
		st->usb.width, st->usb.height, st->usb.fps, uh_usb_kind_name(st->usb.kind), st->usb.id,
		st->src_fps, st->ms, st->crop.x, st->crop.y,
		st->crop.w, st->crop.h, error, st->set.stream ? "true" : "false", st->stream_on ? "true" : "false",
		st->stream_kbps, st->stream_fps, st->stream_kbps_real, st->stream_ms, st->stream_errors, serr,
		st->stream_w, st->stream_h, st->stream_fps_set, st->stream_paused ? "true" : "false", st->set.pdelta,
		uh_usb_preset_name(st->set.preset, st->set.kbps, pname, sizeof(pname)), (unsigned)st->set.amin, (unsigned)st->set.amax, st->set.dev, st->set.level,
		(unsigned)st->set.cap, (unsigned)st->full, st->set.hold ? "true" : "false");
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
	buf[len] = '\0';
	if (st->mjpg.on) {
		char m[96];
		int add = snprintf(m, sizeof(m), ",\"mjpg\":{\"half\":%s,\"fps\":%u,\"ms\":%.1f,\"bad\":%u,\"why\":\"%.4s\"}",
			st->mjpg.half ? "true" : "false", st->mjpg.fps, st->mjpg.ms, st->mjpg.bad,
			st->mjpg.why ? st->mjpg.why : "");
		len = append(buf, n, len, m, add, sizeof(m));
	}
	{ /* there at all = this firmware never pauses camera 2 for the link or the processor */
		char m[24];
		int add = snprintf(m, sizeof(m), ",\"slow\":\"%.4s\"", st->slow ? st->slow : "");
		len = append(buf, n, len, m, add, sizeof(m));
	}
	/* what the devices offer that give no raw picture: as many as there is room for */
	{
		int any = 0;
		for (int i = 0; i < st->ndevs && i < UH_PIP_DEVS; i++) {
			char o[sizeof(st->devs[i].offers)], item[sizeof(o) + 32];
			int add, was = len;
			if (!st->devs[i].offers[0])
				continue;
			json_safe(o, sizeof(o), st->devs[i].offers);
			add = snprintf(item, sizeof(item), "%s\"%s\":\"%s\"", any ? "," : ",\"offers\":{", st->devs[i].id, o);
			len = append(buf, n, len, item, add, sizeof(item));
			any |= len > was;
		}
		if (any)
			buf[len++] = '}';
	}
	buf[len++] = '}';
	buf[len] = '\0';
	return len;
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

UhRect uh_pip_crop_step(UhRect kept, UhRect seen, int relearn)
{
	if (relearn && seen.w && seen.h)
		return seen;
	return uh_pip_crop_merge(kept, seen);
}
