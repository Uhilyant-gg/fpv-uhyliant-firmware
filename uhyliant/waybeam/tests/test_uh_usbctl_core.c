/* Host test of camera 2's picture settings (gcc, no device). */
#include "uh_usbctl_core.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* The E3822A's capture card as read on the drone (2026-12-17). */
static void grabber(UhUcLive *l)
{
	memset(l, 0, sizeof(*l));
	snprintf(l->id, sizeof(l->id), "534d:0021");
	l->c[UH_UC_BR] = (UhUcCtl){1, 0, -128, 127, 1, 0};
	l->c[UH_UC_CO] = (UhUcCtl){1, 128, 0, 255, 1, 128};
	l->c[UH_UC_SA] = (UhUcCtl){1, 128, 0, 255, 1, 128};
	l->c[UH_UC_HU] = (UhUcCtl){1, 0, -128, 127, 1, 0};
	l->c[UH_UC_BL] = (UhUcCtl){1, 0, 0, 255, 1, 0};
}

int main(void)
{
	UhUcLive l;
	UhUcStore st, back;
	int32_t want[UH_UC_COUNT], v;
	char err[64], json[1000];
	const char *path = "/tmp/test_uhusbctl.conf";

	assert(uh_uc_find("br") == UH_UC_BR && uh_uc_find("zo") == UH_UC_ZO && uh_uc_find("plf") < 0 && uh_uc_find(NULL) < 0);
	assert(uh_uc_find_cid(UH_CID_EXPOSURE_AUTO) == UH_UC_EA && uh_uc_find_cid(UH_CID_POWER_LINE_FREQUENCY) < 0);
	/* each auto switch comes before the value it frees */
	assert(UH_UC_WBA < UH_UC_WBT && UH_UC_EA < UH_UC_EX && UH_UC_FA < UH_UC_FO);

	grabber(&l);
	assert(uh_uc_parse_value(&l.c[UH_UC_BR], 0, "-128", &v) == 0 && v == -128);
	assert(uh_uc_parse_value(&l.c[UH_UC_BR], 0, "128", &v) < 0);
	assert(uh_uc_parse_value(&l.c[UH_UC_BR], 0, "auto", &v) == 0 && v == UH_UC_AUTO);
	assert(uh_uc_parse_value(&l.c[UH_UC_BR], 0, "1x", &v) < 0 && uh_uc_parse_value(&l.c[UH_UC_BR], 0, "", &v) < 0);
	assert(uh_uc_parse_value(NULL, 1, "1", &v) == 0 && v == 1 && uh_uc_parse_value(NULL, 1, "2", &v) < 0);

	assert(uh_uc_parse_query("br=10&co=auto&mirror=1", &l, want, err, sizeof(err)) == ((1 << UH_UC_BR) | (1 << UH_UC_CO)));
	assert(want[UH_UC_BR] == 10 && want[UH_UC_CO] == UH_UC_AUTO && want[UH_UC_SA] == UH_UC_UNSET);
	assert(uh_uc_parse_query("", &l, want, err, sizeof(err)) == 0);
	assert(uh_uc_parse_query("ex=100", &l, want, err, sizeof(err)) < 0 && strstr(err, "ex"));  /* the card has none */
	assert(uh_uc_parse_query("br=999", &l, want, err, sizeof(err)) < 0 && strstr(err, "-128..127"));
	assert(uh_uc_parse_query("br=1", NULL, want, err, sizeof(err)) < 0);  /* no device */

	/* kept per device; «auto» forgets the choice, an empty device is dropped */
	memset(&st, 0, sizeof(st));
	uh_uc_keep(&st, "534d:0021", UH_UC_BR, 10);
	uh_uc_keep(&st, "534d:0021", UH_UC_SA, 200);
	uh_uc_keep(&st, "046d:0825", UH_UC_EA, 0);
	uh_uc_keep(&st, "046d:0825", UH_UC_EX, 300);
	uh_uc_keep(&st, "", UH_UC_BR, 1);
	assert(st.n == 2);
	assert(uh_uc_save(path, &st) == 0);
	assert(uh_uc_load(path, &back) == 0 && back.n == 2);
	assert(uh_uc_saved(&back, "534d:0021", 0)->want[UH_UC_BR] == 10);
	assert(uh_uc_saved(&back, "534d:0021", 0)->want[UH_UC_CO] == UH_UC_UNSET);
	assert(uh_uc_saved(&back, "046d:0825", 0)->want[UH_UC_EA] == 0);
	assert(uh_uc_saved(&back, "046d:0825", 0)->want[UH_UC_EX] == 300);
	uh_uc_keep(&back, "534d:0021", UH_UC_BR, UH_UC_AUTO);
	uh_uc_keep(&back, "534d:0021", UH_UC_SA, UH_UC_AUTO);
	assert(back.n == 1 && !uh_uc_saved(&back, "534d:0021", 0));
	uh_uc_keep(&back, "1234:5678", UH_UC_BR, UH_UC_AUTO);  /* nothing to forget */
	assert(back.n == 1);
	for (int i = 0; i < UH_UC_DEVS + 2; i++) {  /* full: the oldest goes */
		char id[10];
		snprintf(id, sizeof(id), "aaaa:%04x", i);
		uh_uc_keep(&back, id, UH_UC_BR, i);
	}
	assert(back.n == UH_UC_DEVS && !uh_uc_saved(&back, "046d:0825", 0) && uh_uc_saved(&back, "aaaa:0009", 0));

	/* a broken file: wrong lines and values left out */
	{
		FILE *f = fopen(path, "w");
		fputs("junk\n534d:0021 br=5 xx=1 co=abc sa=\nZZZZ:0021 br=1\n046d:0825\n", f);
		fclose(f);
	}
	assert(uh_uc_load(path, &back) == 0 && back.n == 1 && back.dev[0].want[UH_UC_BR] == 5);
	assert(back.dev[0].want[UH_UC_CO] == UH_UC_UNSET && back.dev[0].want[UH_UC_SA] == UH_UC_UNSET);
	remove(path);
	assert(uh_uc_load(path, &back) < 0 && back.n == 0);

	/* the answer */
	assert(uh_uc_json(&l, json, sizeof(json)) == 0);
	assert(!strcmp(json, "{\"ok\":true,\"id\":\"534d:0021\",\"c\":{\"br\":[0,-128,127,1,0],\"co\":[128,0,255,1,128],"
		"\"sa\":[128,0,255,1,128],\"hu\":[0,-128,127,1,0],\"bl\":[0,0,255,1,0]}}"));
	assert(uh_uc_json(NULL, json, sizeof(json)) == 0 && !strcmp(json, "{\"ok\":true,\"id\":\"\",\"c\":{}}"));
	/* every control with the biggest numbers still fits the agent's 1000 bytes; a small buffer says so */
	for (int i = 0; i < UH_UC_COUNT; i++)
		l.c[i] = (UhUcCtl){1, -2000000000, -2000000000, 2000000000, 1000000, -2000000000};
	assert(uh_uc_json(&l, json, sizeof(json)) == 0 && strlen(json) < 1000);
	assert(uh_uc_json(&l, json, 200) < 0 && !strcmp(json, "{\"ok\":false,\"error\":\"too long\"}"));
	for (int i = 0; i < UH_UC_COUNT; i++)
		l.c[i] = (UhUcCtl){1, 5000, 0, 10000, 1, 6500};
	assert(uh_uc_json(&l, json, sizeof(json)) == 0 && strlen(json) < 600);
	puts("uh_usbctl_core: ok");
	return 0;
}
