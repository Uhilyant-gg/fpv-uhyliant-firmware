/* Host tests for the USB video (own stream) core (run by CI's lint job: gcc, no camera). */
#include "uh_pip_core.h"
#include "uh_usbdev.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static void test_query(void)
{
	UhPipSettings s;
	char err[64];
	uh_pip_defaults(&s);
	CHECK(uh_pip_apply_query("", &s, err, sizeof(err)) == 0);
	CHECK(uh_pip_apply_query("bogus=1", &s, err, sizeof(err)) == -1 && strstr(err, "bogus"));
	CHECK(uh_pip_apply_query("stream", &s, err, sizeof(err)) == -1);
	/* the removed picture-in-picture's keys: an older station still sends them; taken, ignored, nothing changes */
	CHECK(uh_pip_apply_query("enabled=0&swap=toggle&size=99&corner=middle", &s, err, sizeof(err)) == 0);
	CHECK(uh_pip_apply_query("enabled=1&size=30&corner=tr&preset=min", &s, err, sizeof(err)) == 1 &&
	      s.preset == UH_USB_PRESET_MIN);
	CHECK(uh_pip_apply_query("preset=auto", &s, err, sizeof(err)) == 1);
	/* the own stream: asked by the station, never saved (2 = changed, nothing to write) */
	CHECK(s.stream == 0);
	CHECK(uh_pip_apply_query("stream=1", &s, err, sizeof(err)) == 2 && s.stream == 1);
	CHECK(uh_pip_apply_query("stream=1", &s, err, sizeof(err)) == 0);
	CHECK(uh_pip_apply_query("stream=0&preset=bal", &s, err, sizeof(err)) == 1 && s.stream == 0 &&
	      s.preset == UH_USB_PRESET_BAL);
	CHECK(uh_pip_apply_query("stream=2", &s, err, sizeof(err)) == -1 && strstr(err, "stream"));
	CHECK(uh_pip_apply_query("stream=1&bogus=1", &s, err, sizeof(err)) == -1 && s.stream == 0);
	CHECK(uh_pip_apply_query("preset=auto", &s, err, sizeof(err)) == 1);
	/* the hold (the station is not flying): never saved, 0 at start */
	CHECK(s.hold == 0);
	CHECK(uh_pip_apply_query("hold=1", &s, err, sizeof(err)) == 2 && s.hold == 1);
	CHECK(uh_pip_apply_query("hold=1", &s, err, sizeof(err)) == 0);
	CHECK(uh_pip_apply_query("hold=0", &s, err, sizeof(err)) == 2 && s.hold == 0);
	CHECK(uh_pip_apply_query("hold=x", &s, err, sizeof(err)) == -1 && strstr(err, "hold"));
	/* the own stream's preset and device are kept; the agent's link level and the port are not */
	CHECK(s.preset == UH_USB_PRESET_AUTO && s.level == UH_USB_LEVEL_TOP && s.pdelta == 1 && !s.dev[0]);
	CHECK(uh_pip_apply_query("preset=max", &s, err, sizeof(err)) == 1 && s.preset == UH_USB_PRESET_MAX);
	CHECK(uh_pip_apply_query("preset=x", &s, err, sizeof(err)) == -1 && strstr(err, "preset"));
	/* a step (owner 2026-12-17: editable at the station): its bitrate exactly, kept */
	CHECK(uh_pip_apply_query("preset=k600", &s, err, sizeof(err)) == 1 && s.preset == UH_USB_PRESET_STEP && s.kbps == 600);
	CHECK(uh_pip_apply_query("preset=k600", &s, err, sizeof(err)) == 0);
	CHECK(uh_pip_apply_query("preset=k2560", &s, err, sizeof(err)) == 1 && s.kbps == 2560);
	CHECK(uh_pip_apply_query("preset=k30", &s, err, sizeof(err)) == -1 && s.kbps == 2560);
	/* «Авто»'s limits (owner 2026-12-17: «Авто 1» / «Авто 2»): kept; the lowest never over the highest */
	CHECK(s.amin == 0 && s.amax == 0);
	CHECK(uh_pip_apply_query("preset=auto&amin=100&amax=1229", &s, err, sizeof(err)) == 1 && s.amin == 100 &&
	      s.amax == 1229 && s.preset == UH_USB_PRESET_AUTO);
	CHECK(uh_pip_apply_query("amin=100&amax=1229", &s, err, sizeof(err)) == 0);
	CHECK(uh_pip_apply_query("amin=2000", &s, err, sizeof(err)) == 1 && s.amin == 1229);
	CHECK(uh_pip_apply_query("amax=50", &s, err, sizeof(err)) == -1 && strstr(err, "amax") && s.amax == 1229);
	CHECK(uh_pip_apply_query("amin=x", &s, err, sizeof(err)) == -1 && strstr(err, "amin"));
	CHECK(uh_pip_apply_query("amax=0&amin=0", &s, err, sizeof(err)) == 1 && !s.amax && !s.amin);
	CHECK(uh_pip_apply_query("dev=534d:2109", &s, err, sizeof(err)) == 1 && !strcmp(s.dev, "534d:2109"));
	CHECK(uh_pip_apply_query("dev=534d2109", &s, err, sizeof(err)) == -1 && strstr(err, "dev"));
	CHECK(uh_pip_apply_query("dev=", &s, err, sizeof(err)) == 1 && !s.dev[0]);
	CHECK(uh_pip_apply_query("level=1", &s, err, sizeof(err)) == 2 && s.level == 1);
	CHECK(uh_pip_apply_query("level=4", &s, err, sizeof(err)) == -1);
	CHECK(uh_pip_apply_query("pdelta=3", &s, err, sizeof(err)) == 2 && s.pdelta == 3);
	CHECK(uh_pip_apply_query("pdelta=0", &s, err, sizeof(err)) == -1);
}

static void test_settings_file(void)
{
	const char *path = "/tmp/uhpip-test.conf";
	UhPipSettings a = {1, UH_USB_PRESET_STEP, "0bda:5830", 1, 5, 1, 300, 1229, 1946, 0}, b;
	char line[64];
	CHECK(uh_pip_settings_save(path, &a) == 0);
	/* only preset, «Авто»'s limits and dev are written */
	{
		FILE *f = fopen(path, "r");
		CHECK(f && fgets(line, sizeof(line), f) && !strcmp(line, "preset=k1946\n"));
		CHECK(f && fgets(line, sizeof(line), f) && !strcmp(line, "amax=1229\n"));
		CHECK(f && fgets(line, sizeof(line), f) && !strcmp(line, "amin=300\n"));
		CHECK(f && fgets(line, sizeof(line), f) && !strcmp(line, "dev=0bda:5830\n"));
		CHECK(f && !fgets(line, sizeof(line), f));
		if (f)
			fclose(f);
	}
	uh_pip_defaults(&b);
	CHECK(uh_pip_settings_load(path, &b) == 0);
	CHECK(b.stream == 0 && b.preset == UH_USB_PRESET_STEP && b.kbps == 1946 && !strcmp(b.dev, "0bda:5830") && b.amin == 300 &&
	      b.amax == 1229 &&
	      b.level == UH_USB_LEVEL_TOP && b.pdelta == 1 && b.hold == 0);
	/* an older file with the removed picture-in-picture's keys (and an unknown one) still loads: they are ignored */
	{
		FILE *f = fopen(path, "w");
		fputs("enabled=0\nswap=1\nsize=45\ncorner=bl\nfuture=7\npreset=max\ndev=534d:2109\n", f);
		fclose(f);
		uh_pip_defaults(&b);
		CHECK(uh_pip_settings_load(path, &b) == 0 && b.preset == UH_USB_PRESET_MAX && !strcmp(b.dev, "534d:2109"));
		CHECK(b.stream == 0 && b.hold == 0);
	}
	remove(path);
	/* the station's unsaved wishes over the video service's own restart */
	uh_pip_defaults(&b);
	CHECK(uh_pip_run_load(path, &b, 500) == 0 && b.stream == 0);
	{
		UhPipSettings w;
		uh_pip_defaults(&w);
		w.stream = 1;
		w.pdelta = -3;
		w.level = 0;
		CHECK(uh_pip_run_save(path, &w, 0) == 0);
		b.preset = UH_USB_PRESET_MAX; /* the saved settings are not touched */
		CHECK(uh_pip_run_load(path, &b, 20) == 1 && b.stream == 1 && b.pdelta == -3 && b.level == 0 && b.hold == 0 &&
		      b.preset == UH_USB_PRESET_MAX);
		CHECK(uh_pip_run_save(path, &w, 500) == 0); /* taken at 500 s: a service that dies again waits for the station */
		uh_pip_defaults(&b);
		CHECK(uh_pip_run_load(path, &b, 530) == 0 && b.stream == 0 && b.pdelta == 1);
		CHECK(uh_pip_run_load(path, &b, 500 + UH_PIP_RUN_S) == 1 && b.stream == 1);
		w.level = 3;
		w.cap = 500; /* the agent's share comes back with the rest */
		CHECK(uh_pip_run_save(path, &w, 0) == 0 && uh_pip_run_load(path, &b, 900) == 1 && b.cap == 500 && b.level == 3);
		w.stream = 0;
		CHECK(uh_pip_run_save(path, &w, 0) == 0 && uh_pip_run_load(path, &b, 900) == 0);
	}
	{ /* a torn or strange file: nothing but what is known, never a crash */
		FILE *f = fopen(path, "w");
		fputs("taken=x\nstream=1\npdelta=0\nlevel=9\npreset=max\nho", f);
		fclose(f);
		uh_pip_defaults(&b);
		CHECK(uh_pip_run_load(path, &b, 500) == 1 && b.stream == 1 && b.pdelta == 1 && b.level == UH_USB_LEVEL_TOP &&
		      b.preset == UH_USB_PRESET_AUTO);
	}
	remove(path);
	/* the agent's share: never in the saved settings, dropped by an agent that knows none */
	{
		char err[64];
		uh_pip_defaults(&b);
		CHECK(uh_pip_apply_query("preset=auto&amin=100&amax=6144", &b, err, sizeof(err)) == 1);
		CHECK(uh_pip_apply_query("level=3&cap=500", &b, err, sizeof(err)) == 2 && b.cap == 500 && b.amax == 6144);
		CHECK(uh_pip_apply_query("stream=1", &b, err, sizeof(err)) == 2 && b.cap == 500);
		CHECK(uh_pip_apply_query("amax=1229", &b, err, sizeof(err)) == 1 && b.cap == 500 && b.amax == 1229);
		CHECK(uh_pip_apply_query("level=3&cap=20", &b, err, sizeof(err)) == -1 && b.cap == 500);
		CHECK(uh_pip_apply_query("level=3", &b, err, sizeof(err)) == 2 && b.cap == 0);
		b.cap = 700;
		CHECK(uh_pip_settings_save(path, &b) == 0);
		uh_pip_defaults(&b);
		CHECK(uh_pip_settings_load(path, &b) == 0 && b.cap == 0 && b.amax == 1229);
		remove(path);
	}
	uh_pip_defaults(&b);
	CHECK(uh_pip_settings_load(path, &b) == -1 && b.preset == UH_USB_PRESET_AUTO);
}

static void test_status_json(void)
{
	UhPipStatus st;
	char buf[1600];
	memset(&st, 0, sizeof(st));
	uh_pip_defaults(&st.set);
	st.usb.present = st.usb.supported = 1;
	strcpy(st.usb.format, "YUYV");
	st.usb.width = 640; st.usb.height = 480; st.usb.fps = 30;
	/* the longest possible answer still fits the agent's bridge */
	memset(st.usb.name, 'N', sizeof(st.usb.name) - 1);
	memset(st.error, 'E', sizeof(st.error) - 1);
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) > 0);
	CHECK(strlen(buf) < 1400);
	strcpy(st.usb.name, "USB \"Cam\"\\x");
	st.error[0] = '\0';
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) > 0);
	CHECK(strstr(buf, "\"name\":\"USB  Cam  x\"") != NULL);
	/* nothing of the removed picture-in-picture is answered */
	CHECK(!strstr(buf, "\"enabled\"") && !strstr(buf, "\"swap\"") && !strstr(buf, "\"size\"") &&
	      !strstr(buf, "\"corner\"") && !strstr(buf, "\"active\""));
	CHECK(!strncmp(buf, "{\"ok\":true,\"usb\":{", 18));
	st.src_fps = 25.04; st.ms = 7.26;
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) > 0);
	CHECK(strstr(buf, "\"srcFps\":25.0,\"ms\":7.3,") != NULL);
	memset(st.usb.name, 'N', sizeof(st.usb.name) - 1);
	memset(st.error, 'E', sizeof(st.error) - 1);
	st.src_fps = 999.9; st.ms = 9999.9;
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) > 0 && strlen(buf) < 1400);
	CHECK(strstr(buf, "\"present\":true") != NULL);
	/* the own stream's figures; the longest answer still fits the agent's bridge (ENC_BODY_MAX 1000) */
	st.set.stream = 1; st.stream_on = 1; st.stream_kbps = 500; st.stream_fps = 25.0; st.stream_kbps_real = 9999;
	st.stream_ms = 99.99; st.stream_errors = 4000000000u;
	memset(st.stream_error, 'S', sizeof(st.stream_error) - 1);
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) > 0 && strlen(buf) < 1400);
	/* the encoder could not start: the reason is answered (the station shows «не надсилає» with it) */
	st.stream_on = 0;
	strcpy(st.error, "encoder");
	strcpy(st.stream_error, "venc-start");
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) > 0 && strstr(buf, "\"error\":\"encoder\"") &&
	      strstr(buf, "\"on\":false") && strstr(buf, "\"error\":\"venc-start\""));
	st.stream_on = 1;
	memset(st.error, 'E', sizeof(st.error) - 1);
	memset(st.stream_error, 'S', sizeof(st.stream_error) - 1);
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) > 0 && strlen(buf) < 1400);
	CHECK(strstr(buf, "\"stream\":{\"wanted\":true,\"on\":true,\"pt\":99,\"kbps\":500,") != NULL);
	st.crop = (UhRect){4096, 4096, 4096, 4096};
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) > 0 && strlen(buf) < 1400);
	CHECK(strstr(buf, "\"crop\":[4096,4096,4096,4096]") != NULL);
	/* four devices, every field at its longest: still under the agent's bridge (ENC_BODY_MAX 1400) */
	st.ndevs = UH_PIP_DEVS;
	for (int i = 0; i < UH_PIP_DEVS; i++) {
		UhPipDev *d = &st.devs[i];
		strcpy(d->id, "ffff:ffff");
		memset(d->name, 'D', sizeof(d->name) - 1);
		strcpy(d->reason, "format");
		strcpy(d->format, "MJPG");
		d->width = d->height = 65535; d->fps = 120; d->kind = UH_USB_THERMAL;
	}
	strcpy(st.usb.id, "ffff:ffff"); st.usb.kind = UH_USB_GRABBER;
	strcpy(st.set.dev, "ffff:ffff"); st.stream_w = st.stream_h = 65535; st.stream_fps_set = 30;
	st.set.pdelta = -1000;
	st.set.cap = st.full = 20000;
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) > 0 && strlen(buf) < 1400);
	CHECK(strstr(buf, "\"devices\":[{\"id\":\"ffff:ffff\"") != NULL && strstr(buf, "\"kind\":\"thermal\"") != NULL);
	CHECK(strstr(buf, "\"kind\":\"grabber\",\"id\":\"ffff:ffff\"") != NULL);
	CHECK(strstr(buf, "\"preset\":\"auto\",\"ladder\":true,\"anyKbps\":true,"
		"\"amin\":0,\"amax\":0,\"dev\":\"ffff:ffff\",\"level\":3,\"cap\":20000,\"full\":20000,\"hold\":false") != NULL);
	st.set.hold = 1;
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) > 0 && strlen(buf) < 1400 && strstr(buf, "\"hold\":true"));
	CHECK(strlen(buf) > 14 && !strcmp(buf + strlen(buf) - 12, "],\"slow\":\"\"}"));
	/* MJPG: what the CPU gives it and what the devices offer come after, never past the bridge's limit */
	st.mjpg = (UhPipMjpg){.on = 1, .half = 1, .fps = 25, .ms = 999.9, .bad = 4000000000u, .why = "heat"};
	for (int i = 0; i < UH_PIP_DEVS; i++)
		memset(st.devs[i].offers, 'O', sizeof(st.devs[i].offers) - 1);
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) > 0 && strlen(buf) < 1400);
	CHECK(buf[strlen(buf) - 1] == '}');
	st.ndevs = 1;
	st.mjpg = (UhPipMjpg){.on = 1, .fps = 12, .ms = 9.04, .bad = 3, .why = "cpu"};
	st.slow = "cpu";
	strcpy(st.devs[0].id, "32c9:2004");
	strcpy(st.devs[0].offers, "MJPG 640x512@50");
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) == (int)strlen(buf));
	CHECK(strstr(buf, "],\"mjpg\":{\"half\":false,\"fps\":12,\"ms\":9.0,\"bad\":3,\"why\":\"cpu\"},"
		"\"slow\":\"cpu\",\"offers\":{\"32c9:2004\":\"MJPG 640x512@50\"}}") != NULL);
	/* two of them, one with nothing to say */
	st.ndevs = 3;
	st.devs[1].offers[0] = '\0';
	strcpy(st.devs[2].id, "046d:0825");
	strcpy(st.devs[2].offers, "H264 \"1\"");
	st.mjpg.on = 0;
	st.mjpg.why = NULL;
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) > 0 && !strstr(buf, "\"mjpg\""));
	CHECK(strstr(buf, "\"offers\":{\"32c9:2004\":\"MJPG 640x512@50\",\"046d:0825\":\"H264  1 \"}}") != NULL);
	/* a buffer that ends just behind the devices: the answer without the rest, still whole */
	for (size_t n = strlen(buf) + 1; n > strlen(buf) - 80; n--) {
		char *exact = malloc(n);
		int r = uh_pip_status_json(exact, n, &st);
		CHECK(r == -1 || (r == (int)strlen(exact) && (size_t)r < n && exact[r - 1] == '}'));
		free(exact);
	}
	st.ndevs = UH_PIP_DEVS;
	CHECK(uh_pip_status_json(buf, 900, &st) == -1);
	CHECK(uh_pip_status_json(buf, 20, &st) == -1);
}

/* A 720x576 YUYV grabber frame: grey picture (luma 120, with a dark area inside) and black bands (luma 16 with
 * noise) left 14, right 8, top 10, bottom 18 px. */
static uint8_t *banded_frame(void)
{
	uint8_t *f = malloc(720 * 576 * 2);
	for (uint32_t y = 0; y < 576; y++)
		for (uint32_t x = 0; x < 720; x++) {
			int band = x < 14 || x >= 720 - 8 || y < 10 || y >= 576 - 18;
			uint8_t l = band ? (uint8_t)(16 + (x * 7 + y * 3) % 9) : (x < 200 && y < 100 ? 29 : 120);
			if (band && x == 300 && y == 2)
				l = 200; /* one noisy sample in a band row */
			f[(y * 720 + x) * 2] = l;
			f[(y * 720 + x) * 2 + 1] = 128;
		}
	return f;
}

static void test_black_bands(void)
{
	uint8_t *f = banded_frame();
	UhRect r = uh_pip_yuyv_active(f, 720, 576, 720 * 2, 0);
	CHECK(r.x == 14 && r.y == 10 && r.w == 720 - 14 - 8 && r.h == 576 - 10 - 18);
	/* a black frame (a grabber starting, no signal): nothing known, and the crop kept is not touched by it */
	memset(f, 16, 720 * 576 * 2);
	r = uh_pip_yuyv_active(f, 720, 576, 720 * 2, 0);
	CHECK(r.w == 0 && r.h == 0);
	r = uh_pip_crop_merge((UhRect){0, 0, 0, 0}, r);
	CHECK(r.w == 0);
	r = uh_pip_crop_merge(r, (UhRect){14, 10, 698, 548});
	CHECK(r.x == 14 && r.w == 698);
	/* the dark of a scene (luma 30) is not a band */
	for (uint32_t y = 0; y < 576; y++)
		for (uint32_t x = 0; x < 720; x++)
			f[(y * 720 + x) * 2] = y < 40 ? 30 : 120;
	r = uh_pip_yuyv_active(f, 720, 576, 720 * 2, 0);
	CHECK(r.y == 0 && r.h == 576);
	/* a dark scene edge: never more than 1/8 per side; odd band widths round to whole pairs */
	for (uint32_t y = 0; y < 576; y++)
		for (uint32_t x = 0; x < 720; x++)
			f[(y * 720 + x) * 2] = x < 300 || x == 301 ? 16 : 120;
	r = uh_pip_yuyv_active(f, 720, 576, 720 * 2, 0);
	CHECK(r.x == 90 && r.w == 630 && r.y == 0 && r.h == 576);
	for (uint32_t y = 0; y < 576; y++)
		for (uint32_t x = 0; x < 720; x++)
			f[(y * 720 + x) * 2] = x < 5 ? 16 : 120;
	r = uh_pip_yuyv_active(f, 720, 576, 720 * 2, 0);
	CHECK(r.x == 6 && r.w == 714);
	free(f);
	/* NV12: the luma plane */
	{
		uint8_t *y = malloc(640 * 480);
		for (uint32_t j = 0; j < 480; j++)
			for (uint32_t i = 0; i < 640; i++)
				y[j * 640 + i] = j < 6 || i >= 630 ? 20 : 90;
		r = uh_pip_nv12_active(y, 640, 480, 640);
		CHECK(r.x == 0 && r.y == 6 && r.w == 630 && r.h == 474);
		free(y);
	}
	/* the smallest crop seen is kept */
	{
		UhRect k = {0, 0, 0, 0};
		k = uh_pip_crop_merge(k, (UhRect){20, 30, 680, 500});
		CHECK(k.x == 20 && k.y == 30 && k.w == 680 && k.h == 500);
		k = uh_pip_crop_merge(k, (UhRect){14, 40, 690, 480});
		CHECK(k.x == 14 && k.y == 30 && k.w == 690 && k.h == 500);
	}
	/* Bench 2.1.44 bug 6 (owner's drone, 2026-12-22): camera 2's brightness at max greys the grabber's bands, the whole
	 * picture is seen and kept; brightness back to «Авто» darkened them again, but the merge only grows, so black
	 * edges stayed until a reboot. After a picture setting changed the bands are learnt anew. */
	{
		UhRect k = {14, 10, 698, 548};
		k = uh_pip_crop_step(k, (UhRect){0, 0, 720, 576}, 1); /* brightness max: no bands to cut */
		CHECK(k.x == 0 && k.w == 720 && k.h == 576);
		k = uh_pip_crop_step(k, (UhRect){14, 10, 698, 548}, 1); /* «Авто» again: the bands are cut off again */
		CHECK(k.x == 14 && k.y == 10 && k.w == 698 && k.h == 548);
		k = uh_pip_crop_step(k, (UhRect){40, 10, 640, 548}, 0); /* a dark scene edge later: no smaller */
		CHECK(k.x == 14 && k.w == 698);
		k = uh_pip_crop_step(k, (UhRect){0, 0, 0, 0}, 1); /* a black frame tells nothing, even when learning */
		CHECK(k.x == 14 && k.w == 698);
	}
}

int main(void)
{
	test_query();
	test_settings_file();
	test_status_json();
	test_black_bands();
	if (failures) {
		fprintf(stderr, "%d failure(s)\n", failures);
		return 1;
	}
	printf("uh_pip_core: all passed\n");
	return 0;
}
