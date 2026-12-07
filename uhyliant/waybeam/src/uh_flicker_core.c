/* FPV Uhyliant anti-flicker: settings and the SDK's values (see include/uh_flicker_core.h). */
#include "uh_flicker_core.h"

#include <stdio.h>
#include <string.h>

int uh_flicker_parse(const char *text)
{
	if (!text)
		return -1;
	if (!strcmp(text, "off") || !strcmp(text, "0"))
		return UH_FLICKER_OFF;
	if (!strcmp(text, "50"))
		return UH_FLICKER_50;
	if (!strcmp(text, "60"))
		return UH_FLICKER_60;
	return -1;
}

const char *uh_flicker_name(int mode)
{
	return mode == UH_FLICKER_50 ? "50" : mode == UH_FLICKER_60 ? "60" : "off";
}

unsigned int uh_flicker_to_sdk(int mode)
{
	return mode == UH_FLICKER_50 ? UH_FLICKER_SDK_50HZ : mode == UH_FLICKER_60 ? UH_FLICKER_SDK_60HZ : UH_FLICKER_SDK_OFF;
}

const char *uh_flicker_sdk_name(unsigned int sdk)
{
	switch (sdk) {
	case UH_FLICKER_SDK_OFF: return "off";
	case UH_FLICKER_SDK_60HZ: return "60";
	case UH_FLICKER_SDK_50HZ: return "50";
	case UH_FLICKER_SDK_AUTO: return "auto";
	default: return "?";
	}
}

int uh_flicker_apply_query(const char *query, int *mode, char *err, size_t errlen)
{
	char buf[128];
	char *save = NULL, *item;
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
		int v;
		if (!eq)
			continue;
		*eq = '\0';
		if (strcmp(item, "hz"))
			continue;
		v = uh_flicker_parse(eq + 1);
		if (v < 0) {
			snprintf(err, errlen, "hz must be off, 50 or 60");
			return -1;
		}
		changed = v != *mode;
		*mode = v;
	}
	return changed;
}

int uh_flicker_load(const char *path, int *mode)
{
	char line[64], err[48];
	FILE *f = fopen(path, "r");
	int v = *mode;

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (uh_flicker_apply_query(line, &v, err, sizeof(err)) < 0)
			v = *mode;
	}
	fclose(f);
	*mode = v;
	return 0;
}

int uh_flicker_save(const char *path, int mode)
{
	char tmp[256];
	FILE *f;

	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	f = fopen(tmp, "w");
	if (!f)
		return -1;
	fprintf(f, "hz=%s\n", uh_flicker_name(mode));
	if (fclose(f) != 0)
		return -1;
	return rename(tmp, path);
}
