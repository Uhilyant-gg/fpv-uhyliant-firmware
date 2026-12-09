/* Host test of the picture settings (gcc, no camera). */
#include "uh_picture_core.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned int u32_at(const unsigned char *buf, unsigned int off)
{
	unsigned int v;
	memcpy(&v, buf + off, sizeof(v));
	return v;
}

int main(void)
{
	static unsigned char buf[2048];
	char err[64];
	UhPicSettings s, t;
	const char *path = "/tmp/test_uhpicture.conf";
	FILE *f;
	int b = UH_PIC_BRIGHTNESS, sat = UH_PIC_SATURATION, nr = UH_PIC_NR3D;

	uh_pic_defaults(&s);
	for (int i = 0; i < UH_PIC_COUNT; i++)
		assert(s.v[i] == UH_PIC_AUTO);
	assert(uh_pic_find("contrast") == UH_PIC_CONTRAST && uh_pic_find("wdr") == UH_PIC_WDR);
	assert(uh_pic_find("mirror") < 0 && uh_pic_find(NULL) < 0);

	assert(uh_pic_parse_value(b, "auto") == UH_PIC_AUTO && uh_pic_parse_value(b, "0") == 0);
	assert(uh_pic_parse_value(b, "100") == 100 && uh_pic_parse_value(b, "101") == UH_PIC_BAD);
	assert(uh_pic_parse_value(b, "-1") == UH_PIC_BAD && uh_pic_parse_value(b, "5x") == UH_PIC_BAD);
	assert(uh_pic_parse_value(b, "") == UH_PIC_BAD && uh_pic_parse_value(b, "on") == UH_PIC_BAD);
	assert(uh_pic_parse_value(sat, "127") == 127 && uh_pic_parse_value(sat, "128") == UH_PIC_BAD);
	assert(uh_pic_parse_value(nr, "on") == 1 && uh_pic_parse_value(nr, "off") == 0);
	assert(uh_pic_parse_value(nr, "1") == 1 && uh_pic_parse_value(nr, "2") == UH_PIC_BAD);

	assert(uh_pic_apply_query("", &s, err, sizeof(err)) == 0);
	assert(uh_pic_apply_query("mirror=1&x", &s, err, sizeof(err)) == 0); /* never mirror/flip */
	assert(uh_pic_apply_query("brightness=60&nr3d=off", &s, err, sizeof(err)) == ((1 << b) | (1 << nr)));
	assert(s.v[b] == 60 && s.v[nr] == 0);
	assert(uh_pic_apply_query("brightness=60", &s, err, sizeof(err)) == 0);
	t = s;
	assert(uh_pic_apply_query("contrast=40&saturation=500", &s, err, sizeof(err)) == -1 && *err);
	assert(!memcmp(&s, &t, sizeof(s))); /* a bad value changes nothing, not even the good one before it */
	assert(uh_pic_apply_query("brightness=auto", &s, err, sizeof(err)) == (1 << b) && s.v[b] == UH_PIC_AUTO);

	/* The settings file: only what is not auto, survives a restart. */
	s.v[sat] = 40;
	assert(uh_pic_save(path, &s) == 0);
	uh_pic_defaults(&t);
	assert(uh_pic_load(path, &t) == 0 && t.v[sat] == 40 && t.v[nr] == 0 && t.v[b] == UH_PIC_AUTO);
	f = fopen(path, "w");
	fputs("brightness=banana\ncontrast=70\n", f);
	fclose(f);
	uh_pic_defaults(&t);
	assert(uh_pic_load(path, &t) == 0 && t.v[b] == UH_PIC_AUTO && t.v[UH_PIC_CONTRAST] == 70);
	remove(path);
	uh_pic_defaults(&t);
	assert(uh_pic_load(path, &t) == -1 && t.v[UH_PIC_CONTRAST] == UH_PIC_AUTO);

	/* The SDK struct: a value = bEnable 1, enOpType manual, the value at its offset. */
	memset(buf, 0, sizeof(buf));
	assert(uh_pic_is_auto(b, buf) && uh_pic_matches(b, buf, UH_PIC_AUTO) && !uh_pic_matches(b, buf, 60));
	uh_pic_write(b, buf, 60, 0);
	assert(u32_at(buf, 0) == 1 && u32_at(buf, 4) == 1 && u32_at(buf, 72) == 60);
	assert(!uh_pic_is_auto(b, buf) && uh_pic_value(b, buf) == 60 && uh_pic_matches(b, buf, 60));
	assert(!uh_pic_matches(b, buf, 61));
	uh_pic_write(b, buf, UH_PIC_AUTO, 0); /* back to the bin's own: auto, its bEnable */
	assert(u32_at(buf, 0) == 0 && u32_at(buf, 4) == 0 && uh_pic_is_auto(b, buf));
	memset(buf, 0, sizeof(buf));
	uh_pic_write(sat, buf, 40, 1);
	assert(buf[392] == 40 && buf[393] == 0 && uh_pic_value(sat, buf) == 40);
	/* On/off: bEnable only, enOpType untouched. */
	memset(buf, 0, sizeof(buf));
	buf[4] = 7;
	uh_pic_write(nr, buf, 1, 0);
	assert(u32_at(buf, 0) == 1 && buf[4] == 7 && uh_pic_matches(nr, buf, 1) && !uh_pic_matches(nr, buf, 0));
	uh_pic_write(nr, buf, UH_PIC_AUTO, 0);
	assert(u32_at(buf, 0) == 0 && buf[4] == 7 && !uh_pic_is_auto(nr, buf));
	/* Night mode's black and white: on/off of the colour-to-grey struct (bEnable alone), kept in the file. */
	assert(uh_pic_find("mono") == UH_PIC_MONO && !uh_pic_desc[UH_PIC_MONO].level);
	assert(!strcmp(uh_pic_desc[UH_PIC_MONO].set_sym, "MI_ISP_IQ_SetColorToGray"));
	uh_pic_defaults(&s);
	assert(uh_pic_apply_query("mono=on", &s, err, sizeof(err)) == (1 << UH_PIC_MONO) && s.v[UH_PIC_MONO] == 1);
	assert(uh_pic_apply_query("mono=2", &s, err, sizeof(err)) == -1 && s.v[UH_PIC_MONO] == 1);
	assert(uh_pic_save(path, &s) == 0);
	uh_pic_defaults(&t);
	assert(uh_pic_load(path, &t) == 0 && t.v[UH_PIC_MONO] == 1 && t.v[b] == UH_PIC_AUTO);
	remove(path);
	memset(buf, 0, sizeof(buf));
	assert(!uh_pic_matches(UH_PIC_MONO, buf, 1));
	uh_pic_write(UH_PIC_MONO, buf, 1, 0);
	assert(u32_at(buf, 0) == 1 && u32_at(buf, 4) == 0 && uh_pic_matches(UH_PIC_MONO, buf, 1));
	assert(uh_pic_apply_query("mono=off", &s, err, sizeof(err)) == (1 << UH_PIC_MONO) && s.v[UH_PIC_MONO] == 0);
	uh_pic_write(UH_PIC_MONO, buf, 0, 0);
	assert(u32_at(buf, 0) == 0 && uh_pic_matches(UH_PIC_MONO, buf, 0));
	puts("uh_picture_core: ok");
	return 0;
}
