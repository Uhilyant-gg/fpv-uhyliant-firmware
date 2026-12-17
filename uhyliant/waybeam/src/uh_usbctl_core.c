/*
 * FPV Uhyliant: camera 2's picture settings, the part with no device in it — see include/uh_usbctl_core.h.
 */
#include "uh_usbctl_core.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const UhUcDesc uh_uc_desc[UH_UC_COUNT] = {
	{"br", UH_CID_BRIGHTNESS, 0},
	{"co", UH_CID_CONTRAST, 0},
	{"sa", UH_CID_SATURATION, 0},
	{"hu", UH_CID_HUE, 0},
	{"sh", UH_CID_SHARPNESS, 0},
	{"ga", UH_CID_GAMMA, 0},
	{"gn", UH_CID_GAIN, 0},
	{"bl", UH_CID_BACKLIGHT_COMPENSATION, 0},
	{"wba", UH_CID_AUTO_WHITE_BALANCE, 1},
	{"wbt", UH_CID_WHITE_BALANCE_TEMPERATURE, 0},
	{"ea", UH_CID_EXPOSURE_AUTO, 1},
	{"ex", UH_CID_EXPOSURE_ABSOLUTE, 0},
	{"fa", UH_CID_FOCUS_AUTO, 1},
	{"fo", UH_CID_FOCUS_ABSOLUTE, 0},
	{"zo", UH_CID_ZOOM_ABSOLUTE, 0},
};

int uh_uc_find(const char *key)
{
	for (int i = 0; key && i < UH_UC_COUNT; i++)
		if (!strcmp(key, uh_uc_desc[i].key))
			return i;
	return -1;
}

int uh_uc_find_cid(uint32_t cid)
{
	for (int i = 0; i < UH_UC_COUNT; i++)
		if (uh_uc_desc[i].cid == cid)
			return i;
	return -1;
}

int uh_uc_parse_value(const UhUcCtl *c, int is_bool, const char *text, int32_t *out)
{
	char *end = NULL;
	long v;
	if (!text || !*text)
		return -1;
	if (!strcmp(text, "auto")) {
		*out = UH_UC_AUTO;
		return 0;
	}
	errno = 0;
	v = strtol(text, &end, 10);
	if (errno || !end || *end)
		return -1;
	if (is_bool) {
		if (v != 0 && v != 1)
			return -1;
	} else if (!c || v < c->min || v > c->max) {
		return -1;
	}
	*out = (int32_t)v;
	return 0;
}

int uh_uc_parse_query(const char *query, const UhUcLive *live, int32_t want[UH_UC_COUNT], char *err, size_t errlen)
{
	char buf[200];
	char *save = NULL, *item;
	int changed = 0;

	for (int i = 0; i < UH_UC_COUNT; i++)
		want[i] = UH_UC_UNSET;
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
		int idx;
		int32_t v;
		if (!eq)
			continue;
		*eq = '\0';
		idx = uh_uc_find(item);
		if (idx < 0)
			continue;
		if (!live || !live->c[idx].have) {
			snprintf(err, errlen, "%s: no such control", item);
			return -1;
		}
		if (uh_uc_parse_value(&live->c[idx], uh_uc_desc[idx].is_bool, eq + 1, &v) != 0) {
			snprintf(err, errlen, "%s: auto or %d..%d", item, (int)live->c[idx].min, (int)live->c[idx].max);
			return -1;
		}
		want[idx] = v;
		changed |= 1 << idx;
	}
	return changed;
}

UhUcSaved *uh_uc_saved(UhUcStore *st, const char *id, int create)
{
	if (!id || !id[0])
		return NULL;
	for (int i = 0; i < st->n; i++)
		if (!strcmp(st->dev[i].id, id))
			return &st->dev[i];
	if (!create)
		return NULL;
	if (st->n == UH_UC_DEVS) { /* the oldest goes */
		memmove(&st->dev[0], &st->dev[1], sizeof(st->dev[0]) * (UH_UC_DEVS - 1));
		st->n--;
	}
	UhUcSaved *d = &st->dev[st->n++];
	memset(d, 0, sizeof(*d));
	snprintf(d->id, sizeof(d->id), "%s", id);
	for (int i = 0; i < UH_UC_COUNT; i++)
		d->want[i] = UH_UC_UNSET;
	return d;
}

static int saved_empty(const UhUcSaved *d)
{
	for (int i = 0; i < UH_UC_COUNT; i++)
		if (d->want[i] != UH_UC_UNSET)
			return 0;
	return 1;
}

static void drop(UhUcStore *st, UhUcSaved *d)
{
	int at = (int)(d - st->dev);
	memmove(&st->dev[at], &st->dev[at + 1], sizeof(st->dev[0]) * (size_t)(st->n - at - 1));
	st->n--;
}

void uh_uc_keep(UhUcStore *st, const char *id, int idx, int32_t value)
{
	UhUcSaved *d;
	if (idx < 0 || idx >= UH_UC_COUNT)
		return;
	d = uh_uc_saved(st, id, value != UH_UC_AUTO);
	if (!d)
		return;
	d->want[idx] = value == UH_UC_AUTO ? UH_UC_UNSET : value;
	if (saved_empty(d))
		drop(st, d); /* nothing left to keep for it */
}

static int id_ok(const char *id)
{
	if (strlen(id) != 9 || id[4] != ':')
		return 0;
	for (int i = 0; i < 9; i++)
		if (i != 4 && !((id[i] >= '0' && id[i] <= '9') || (id[i] >= 'a' && id[i] <= 'f')))
			return 0;
	return 1;
}

int uh_uc_load(const char *path, UhUcStore *st)
{
	char line[256];
	FILE *f = fopen(path, "r");
	memset(st, 0, sizeof(*st));
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		char *save = NULL, *tok = strtok_r(line, " \t\r\n", &save);
		UhUcSaved *d;
		if (!tok || !id_ok(tok))
			continue; /* a wrong line changes nothing */
		d = uh_uc_saved(st, tok, 1);
		while ((tok = strtok_r(NULL, " \t\r\n", &save))) {
			char *eq = strchr(tok, '='), *end = NULL;
			int idx;
			long v;
			if (!eq)
				continue;
			*eq = '\0';
			idx = uh_uc_find(tok);
			errno = 0;
			v = strtol(eq + 1, &end, 10);
			if (idx < 0 || errno || !end || *end || end == eq + 1 || v <= (long)UH_UC_AUTO || v > INT32_MAX)
				continue;
			d->want[idx] = (int32_t)v;
		}
		if (saved_empty(d))
			drop(st, d);
	}
	fclose(f);
	return 0;
}

int uh_uc_save(const char *path, const UhUcStore *st)
{
	char tmp[256];
	FILE *f;
	int bad = 0;
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	f = fopen(tmp, "w");
	if (!f)
		return -1;
	for (int i = 0; i < st->n; i++) {
		const UhUcSaved *d = &st->dev[i];
		if (saved_empty(d))
			continue;
		fputs(d->id, f);
		for (int k = 0; k < UH_UC_COUNT; k++)
			if (d->want[k] != UH_UC_UNSET)
				fprintf(f, " %s=%d", uh_uc_desc[k].key, (int)d->want[k]);
		fputc('\n', f);
	}
	if (fflush(f) != 0)
		bad = 1;
	if (fclose(f) != 0)
		bad = 1;
	if (bad || rename(tmp, path) != 0) {
		remove(tmp);
		return -1;
	}
	return 0;
}

int uh_uc_json(const UhUcLive *live, char *out, size_t len)
{
	size_t pos = 0;
	int n, first = 1;
	if (!out || len < 40)
		return -1;
	n = snprintf(out, len, "{\"ok\":true,\"id\":\"%s\",\"c\":{", live ? live->id : "");
	if (n < 0 || (size_t)n >= len)
		goto full;
	pos = (size_t)n;
	for (int i = 0; live && i < UH_UC_COUNT; i++) {
		const UhUcCtl *c = &live->c[i];
		if (!c->have)
			continue;
		n = snprintf(out + pos, len - pos, "%s\"%s\":[%d,%d,%d,%d,%d]", first ? "" : ",", uh_uc_desc[i].key, (int)c->v,
			(int)c->min, (int)c->max, (int)c->step, (int)c->def);
		if (n < 0 || (size_t)n >= len - pos)
			goto full;
		pos += (size_t)n;
		first = 0;
	}
	n = snprintf(out + pos, len - pos, "}}");
	if (n < 0 || (size_t)n >= len - pos)
		goto full;
	return 0;
full:
	snprintf(out, len, "{\"ok\":false,\"error\":\"too long\"}");
	return -1;
}
