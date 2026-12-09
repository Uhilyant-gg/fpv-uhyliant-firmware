/* FPV Uhyliant picture settings: names, values, the settings file, the SDK structs (see include/uh_picture_core.h). */
#include "uh_picture_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OFF_ENABLE 0
#define OFF_OPTYPE 4

/* Offsets and ranges as Waybeam's star6e_iq.c reads them from the SDK headers (Infinity6E):
 * LEVEL_BASE_PARAM_t u32Lev 0..100 (50 = neutral) manual @72; SATURATION u8SatAllStr 0..127 (32 = 1x) manual @392;
 * COLORTOGRAY is bEnable alone. */
const UhPicDesc uh_pic_desc[UH_PIC_COUNT] = {
	{ "brightness", "MI_ISP_IQ_GetBrightness", "MI_ISP_IQ_SetBrightness", 1, 72, 4, 100 },
	{ "contrast", "MI_ISP_IQ_GetContrast", "MI_ISP_IQ_SetContrast", 1, 72, 4, 100 },
	{ "saturation", "MI_ISP_IQ_GetSaturation", "MI_ISP_IQ_SetSaturation", 1, 392, 1, 127 },
	{ "nr3d", "MI_ISP_IQ_GetNR3D", "MI_ISP_IQ_SetNR3D", 0, 0, 0, 1 },
	{ "wdr", "MI_ISP_IQ_GetWDR", "MI_ISP_IQ_SetWDR", 0, 0, 0, 1 },
	/* Night mode's black and white: MI_ISP_IQ_COLORTOGRAY_TYPE_t { MI_ISP_BOOL_e bEnable; }. */
	{ "mono", "MI_ISP_IQ_GetColorToGray", "MI_ISP_IQ_SetColorToGray", 0, 0, 0, 1 },
};

static unsigned int get_u32(const unsigned char *buf, unsigned int off)
{
	unsigned int v;
	memcpy(&v, buf + off, sizeof(v));
	return v;
}

static void put_u32(unsigned char *buf, unsigned int off, unsigned int v)
{
	memcpy(buf + off, &v, sizeof(v));
}

void uh_pic_defaults(UhPicSettings *s)
{
	for (int i = 0; i < UH_PIC_COUNT; i++)
		s->v[i] = UH_PIC_AUTO;
}

int uh_pic_find(const char *name)
{
	for (int i = 0; name && i < UH_PIC_COUNT; i++)
		if (!strcmp(uh_pic_desc[i].name, name))
			return i;
	return -1;
}

int uh_pic_parse_value(int idx, const char *text)
{
	char *end = NULL;
	long v;

	if (idx < 0 || idx >= UH_PIC_COUNT || !text || !*text)
		return UH_PIC_BAD;
	if (!strcmp(text, "auto"))
		return UH_PIC_AUTO;
	if (!uh_pic_desc[idx].level) {
		if (!strcmp(text, "on"))
			return 1;
		if (!strcmp(text, "off"))
			return 0;
	}
	if (*text < '0' || *text > '9')
		return UH_PIC_BAD;
	v = strtol(text, &end, 10);
	if (*end || v < 0 || v > uh_pic_desc[idx].max)
		return UH_PIC_BAD;
	return (int)v;
}

int uh_pic_apply_query(const char *query, UhPicSettings *s, char *err, size_t errlen)
{
	char buf[160];
	char *save = NULL, *item;
	UhPicSettings next = *s;
	int changed = 0;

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
		int idx, v;
		if (!eq)
			continue;
		*eq = '\0';
		idx = uh_pic_find(item);
		if (idx < 0)
			continue;
		v = uh_pic_parse_value(idx, eq + 1);
		if (v == UH_PIC_BAD) {
			snprintf(err, errlen, "%s: auto or 0..%d", item, uh_pic_desc[idx].max);
			return -1;
		}
		if (next.v[idx] != v)
			changed |= 1 << idx;
		next.v[idx] = v;
	}
	*s = next;
	return changed;
}

int uh_pic_load(const char *path, UhPicSettings *s)
{
	char line[64], err[48];
	FILE *f = fopen(path, "r");

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		(void)uh_pic_apply_query(line, s, err, sizeof(err)); /* a wrong line changes nothing */
	}
	fclose(f);
	return 0;
}

int uh_pic_save(const char *path, const UhPicSettings *s)
{
	char tmp[256];
	FILE *f;

	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	f = fopen(tmp, "w");
	if (!f)
		return -1;
	for (int i = 0; i < UH_PIC_COUNT; i++)
		if (s->v[i] != UH_PIC_AUTO)
			fprintf(f, "%s=%d\n", uh_pic_desc[i].name, s->v[i]);
	if (fclose(f) != 0)
		return -1;
	return rename(tmp, path);
}

unsigned int uh_pic_enabled(const unsigned char *buf)
{
	return get_u32(buf, OFF_ENABLE) ? 1u : 0u;
}

int uh_pic_is_auto(int idx, const unsigned char *buf)
{
	if (!uh_pic_desc[idx].level)
		return 0;
	return !uh_pic_enabled(buf) || get_u32(buf, OFF_OPTYPE) != 1;
}

int uh_pic_value(int idx, const unsigned char *buf)
{
	const UhPicDesc *d = &uh_pic_desc[idx];
	if (!d->level)
		return (int)uh_pic_enabled(buf);
	return d->bytes == 1 ? buf[d->offset] : (int)get_u32(buf, d->offset);
}

int uh_pic_matches(int idx, const unsigned char *buf, int want)
{
	if (want < 0)
		return 1;
	if (!uh_pic_desc[idx].level)
		return (int)uh_pic_enabled(buf) == (want ? 1 : 0);
	return !uh_pic_is_auto(idx, buf) && uh_pic_value(idx, buf) == want;
}

void uh_pic_write(int idx, unsigned char *buf, int want, unsigned int orig_enable)
{
	const UhPicDesc *d = &uh_pic_desc[idx];

	if (want < 0) {
		put_u32(buf, OFF_ENABLE, orig_enable ? 1u : 0u);
		if (d->level)
			put_u32(buf, OFF_OPTYPE, 0);
		return;
	}
	if (!d->level) {
		put_u32(buf, OFF_ENABLE, want ? 1u : 0u);
		return;
	}
	put_u32(buf, OFF_ENABLE, 1);
	put_u32(buf, OFF_OPTYPE, 1);
	if (d->bytes == 1)
		buf[d->offset] = (unsigned char)want;
	else
		put_u32(buf, d->offset, (unsigned int)want);
}
