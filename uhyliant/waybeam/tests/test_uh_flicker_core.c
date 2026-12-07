/* Host test of the anti-flicker settings (gcc, no camera). */
#include "uh_flicker_core.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
	char err[64];
	int mode = UH_FLICKER_DEFAULT;
	const char *path = "/tmp/test_uhflicker.conf";
	FILE *f;

	assert(UH_FLICKER_DEFAULT == UH_FLICKER_50);
	/* The SDK's numbers (mi_isp_3a_datatype.h): 0 off, 1 = 60 Hz, 2 = 50 Hz, 3 auto. */
	assert(uh_flicker_to_sdk(UH_FLICKER_50) == 2 && uh_flicker_to_sdk(UH_FLICKER_60) == 1);
	assert(uh_flicker_to_sdk(UH_FLICKER_OFF) == 0);
	assert(!strcmp(uh_flicker_sdk_name(2), "50") && !strcmp(uh_flicker_sdk_name(3), "auto"));
	assert(uh_flicker_parse("off") == 0 && uh_flicker_parse("0") == 0 && uh_flicker_parse("60") == 60);
	assert(uh_flicker_parse("55") < 0 && uh_flicker_parse("") < 0 && uh_flicker_parse(NULL) < 0);

	assert(uh_flicker_apply_query("", &mode, err, sizeof(err)) == 0 && mode == 50);
	assert(uh_flicker_apply_query("x=1", &mode, err, sizeof(err)) == 0 && mode == 50);
	assert(uh_flicker_apply_query("hz=50", &mode, err, sizeof(err)) == 0);
	assert(uh_flicker_apply_query("hz=60", &mode, err, sizeof(err)) == 1 && mode == 60);
	assert(uh_flicker_apply_query("hz=7", &mode, err, sizeof(err)) == -1 && mode == 60 && *err);
	assert(uh_flicker_apply_query("hz=off", &mode, err, sizeof(err)) == 1 && mode == 0);

	assert(uh_flicker_save(path, UH_FLICKER_60) == 0);
	mode = UH_FLICKER_DEFAULT;
	assert(uh_flicker_load(path, &mode) == 0 && mode == 60);
	f = fopen(path, "w");
	fputs("hz=banana\n", f);
	fclose(f);
	mode = UH_FLICKER_DEFAULT;
	assert(uh_flicker_load(path, &mode) == 0 && mode == 50); /* a wrong file keeps the default */
	remove(path);
	mode = UH_FLICKER_DEFAULT;
	assert(uh_flicker_load(path, &mode) == -1 && mode == 50); /* no file: the default */
	puts("uh_flicker_core: ok");
	return 0;
}
