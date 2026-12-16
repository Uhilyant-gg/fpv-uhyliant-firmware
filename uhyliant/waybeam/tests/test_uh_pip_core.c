/* Host tests for the picture-in-picture core (run by CI's lint job: gcc, no camera). */
#include "uh_pip_core.h"
#include "uh_usbdev.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static void test_small_rect(void)
{
	UhRect r = uh_pip_small_rect(1280, 720, 30, 640, 480, UH_PIP_TR);
	CHECK(r.w == 384);            /* 30 % of 1280 */
	CHECK(r.h == 288);            /* 4:3 */
	CHECK(r.w % UH_PIP_ALIGN_X == 0 && r.x % UH_PIP_ALIGN_X == 0);
	CHECK(r.h % UH_PIP_ALIGN_Y == 0 && r.y % UH_PIP_ALIGN_Y == 0);
	CHECK(r.x + r.w == 1280 && r.y == 0);  /* flush in the top-right corner, no gap */
	/* the biggest size never takes more than half the height */
	r = uh_pip_small_rect(1280, 720, 50, 640, 480, UH_PIP_TR);
	CHECK(r.h <= 360 && r.w % 16 == 0);
	/* out-of-range size is clamped, unknown source aspect = 4:3 */
	r = uh_pip_small_rect(1280, 720, 5, 0, 0, UH_PIP_TR);
	CHECK(r.w == 192 && r.h == 144);
	/* 16:9 main camera into the small window (swap) */
	r = uh_pip_small_rect(1280, 720, 25, 1280, 720, UH_PIP_TR);
	CHECK(r.w == 320 && r.h == 180);
	/* the four corners: same size, flush with their edges (a margin), aligned */
	{
		UhRect tr = uh_pip_small_rect(1280, 720, 30, 640, 480, UH_PIP_TR);
		UhRect tl = uh_pip_small_rect(1280, 720, 30, 640, 480, UH_PIP_TL);
		UhRect bl = uh_pip_small_rect(1280, 720, 30, 640, 480, UH_PIP_BL);
		UhRect br = uh_pip_small_rect(1280, 720, 30, 640, 480, UH_PIP_BR);
		CHECK(tl.w == tr.w && bl.h == tr.h && br.w == tr.w);
		CHECK(tl.x == 0 && tl.y == 0 && tr.y == 0 && bl.x == 0 && br.x + br.w == 1280);
		CHECK(bl.y == br.y && bl.y + bl.h == 720);
		CHECK(tl.x % UH_PIP_ALIGN_X == 0 && bl.y % UH_PIP_ALIGN_Y == 0);
		/* an unknown corner = top-right */
		UhRect odd = uh_pip_small_rect(1280, 720, 30, 640, 480, 9);
		CHECK(odd.x == tr.x && odd.y == tr.y);
	}
}

static void test_fit_rect(void)
{
	UhRect r = uh_pip_fit_rect(1280, 720, 640, 480);
	CHECK(r.h == 720 && r.w == 960 && r.x == 160 && r.y == 0);
	r = uh_pip_fit_rect(1280, 720, 1920, 1080);
	CHECK(r.x == 0 && r.y == 0 && r.w == 1280 && r.h == 720);
}

static void test_full_rect(void)
{
	/* the PAL thermal picture (16:15 pixels, 672x529 seen): 864x648 in the middle of 1280x720 (E3822A shows it) */
	UhRect r = uh_pip_full_rect(1280, 720, 4, 3);
	CHECK(r.w == 864 && r.h == 648 && r.x == 208 && r.y == 36);
	CHECK(r.w * r.h * 2 < 960 * 720 * 2);  /* 960x720 was not shown */
	r = uh_pip_full_rect(1280, 720, 16, 9);
	CHECK(r.w <= 1152 && r.h <= 648 && r.x % UH_PIP_ALIGN_X == 0 && r.y % UH_PIP_ALIGN_Y == 0);
}

static void test_query(void)
{
	UhPipSettings s;
	char err[64];
	uh_pip_defaults(&s);
	CHECK(s.enabled == 1 && s.swap == 0 && s.size == 30);
	CHECK(uh_pip_apply_query("", &s, err, sizeof(err)) == 0);
	CHECK(uh_pip_apply_query("size=30", &s, err, sizeof(err)) == 0);
	CHECK(uh_pip_apply_query("enabled=0&size=40", &s, err, sizeof(err)) == 1);
	CHECK(s.enabled == 0 && s.size == 40);
	CHECK(uh_pip_apply_query("swap=toggle", &s, err, sizeof(err)) == 1 && s.swap == 1);
	CHECK(uh_pip_apply_query("swap=toggle", &s, err, sizeof(err)) == 1 && s.swap == 0);
	CHECK(uh_pip_apply_query("size=99", &s, err, sizeof(err)) == -1 && s.size == 40 && strstr(err, "size"));
	CHECK(uh_pip_apply_query("enabled=1&bogus=1", &s, err, sizeof(err)) == -1 && s.enabled == 0);
	CHECK(uh_pip_apply_query("enabled", &s, err, sizeof(err)) == -1);
	CHECK(uh_pip_apply_query("size=3x", &s, err, sizeof(err)) == -1);
	CHECK(s.corner == UH_PIP_TR);
	CHECK(uh_pip_apply_query("corner=tr", &s, err, sizeof(err)) == 0);
	CHECK(uh_pip_apply_query("corner=bl", &s, err, sizeof(err)) == 1 && s.corner == UH_PIP_BL);
	CHECK(uh_pip_apply_query("corner=middle", &s, err, sizeof(err)) == -1 && s.corner == UH_PIP_BL && strstr(err, "corner"));
	CHECK(uh_pip_corner_parse("tl") == UH_PIP_TL && uh_pip_corner_parse("br") == UH_PIP_BR && uh_pip_corner_parse("") == -1);
	CHECK(!strcmp(uh_pip_corner_name(UH_PIP_BR), "br") && !strcmp(uh_pip_corner_name(7), "tr"));
	/* the own stream: asked by the station, never saved (2 = changed, nothing to write) */
	CHECK(s.stream == 0);
	CHECK(uh_pip_apply_query("stream=1", &s, err, sizeof(err)) == 2 && s.stream == 1);
	CHECK(uh_pip_apply_query("stream=1", &s, err, sizeof(err)) == 0);
	CHECK(uh_pip_apply_query("stream=0&size=25", &s, err, sizeof(err)) == 1 && s.stream == 0 && s.size == 25);
	CHECK(uh_pip_apply_query("stream=2", &s, err, sizeof(err)) == -1 && strstr(err, "stream"));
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
	CHECK(uh_pip_apply_query("preset=k600", &s, err, sizeof(err)) == 1 && s.preset == UH_USB_PRESET_LADDER + 2);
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
	UhPipSettings a = {0, 1, 45, UH_PIP_BL, 1, UH_USB_PRESET_MIN, "0bda:5830", 1, 5, 1}, b;
	CHECK(uh_pip_settings_save(path, &a) == 0);
	uh_pip_defaults(&b);
	CHECK(uh_pip_settings_load(path, &b) == 0);
	CHECK(b.enabled == 0 && b.swap == 1 && b.size == 45 && b.corner == UH_PIP_BL && b.stream == 0);
	CHECK(b.preset == UH_USB_PRESET_MIN && !strcmp(b.dev, "0bda:5830") && b.level == UH_USB_LEVEL_TOP && b.pdelta == 1 && b.hold == 0);
	/* an older file without corner: top-right */
	{
		FILE *f = fopen(path, "w");
		fputs("enabled=1\nswap=0\nsize=40\n", f);
		fclose(f);
		uh_pip_defaults(&b);
		CHECK(uh_pip_settings_load(path, &b) == 0 && b.size == 40 && b.corner == UH_PIP_TR);
	}
	remove(path);
	uh_pip_defaults(&b);
	CHECK(uh_pip_settings_load(path, &b) == -1 && b.enabled == 1);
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
	st.active = 1; st.fps = 14.96;
	/* the longest possible answer still fits the agent's bridge */
	memset(st.usb.name, 'N', sizeof(st.usb.name) - 1);
	memset(st.error, 'E', sizeof(st.error) - 1);
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) > 0);
	CHECK(strlen(buf) < 1400);
	strcpy(st.usb.name, "USB \"Cam\"\\x");
	st.error[0] = '\0';
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) > 0);
	CHECK(strstr(buf, "\"name\":\"USB  Cam  x\"") != NULL);
	CHECK(strstr(buf, "\"fps\":15.0,") != NULL);
	CHECK(strstr(buf, "\"size\":30,\"corner\":\"tr\",") != NULL);
	st.src_fps = 25.04; st.ms = 7.26;
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) > 0);
	CHECK(strstr(buf, "\"srcFps\":25.0,\"ms\":7.3,") != NULL);
	memset(st.usb.name, 'N', sizeof(st.usb.name) - 1);
	memset(st.error, 'E', sizeof(st.error) - 1);
	st.fps = 999.9; st.src_fps = 999.9; st.ms = 9999.9;
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) > 0 && strlen(buf) < 1400);
	CHECK(strstr(buf, "\"present\":true") != NULL);
	/* the own stream's figures; the longest answer still fits the agent's bridge (ENC_BODY_MAX 1000) */
	st.set.stream = 1; st.stream_on = 1; st.stream_kbps = 500; st.stream_fps = 25.0; st.stream_kbps_real = 9999;
	st.stream_ms = 99.99; st.stream_errors = 4000000000u;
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
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) > 0 && strlen(buf) < 1400);
	CHECK(strstr(buf, "\"devices\":[{\"id\":\"ffff:ffff\"") != NULL && strstr(buf, "\"kind\":\"thermal\"") != NULL);
	CHECK(strstr(buf, "\"kind\":\"grabber\",\"id\":\"ffff:ffff\"") != NULL);
	CHECK(strstr(buf, "\"preset\":\"auto\",\"ladder\":true,\"dev\":\"ffff:ffff\",\"level\":3,\"hold\":false") != NULL);
	st.set.hold = 1;
	CHECK(uh_pip_status_json(buf, sizeof(buf), &st) > 0 && strlen(buf) < 1400 && strstr(buf, "\"hold\":true"));
	CHECK(buf[strlen(buf) - 1] == '}' && buf[strlen(buf) - 2] == ']');
	CHECK(uh_pip_status_json(buf, 900, &st) == -1);
	CHECK(uh_pip_status_json(buf, 20, &st) == -1);
}

static void test_pixels(void)
{
	/* black, white, pure-ish red in BT.601 */
	CHECK(uh_pip_yuv_to_argb1555(16, 128, 128) == 0x8000);
	CHECK(uh_pip_yuv_to_argb1555(235, 128, 128) == 0xFFFF);
	CHECK((uh_pip_yuv_to_argb1555(81, 90, 240) & 0x7C00) == 0x7C00);

	/* a 4x2 YUYV picture: left half black, right half white, scaled to 8x4 */
	uint8_t yuyv[2][8] = {
		{16, 128, 16, 128, 235, 128, 235, 128},
		{16, 128, 16, 128, 235, 128, 235, 128},
	};
	uint16_t out[4][8];
	memset(out, 0, sizeof(out));
	uh_pip_yuyv_to_argb1555(&yuyv[0][0], 4, 2, 8, 0, (uint8_t *)out, 16, 8, 4);
	CHECK(out[0][0] == 0x8000 && out[3][3] == 0x8000);
	CHECK(out[0][4] == 0xFFFF && out[3][7] == 0xFFFF);

	/* the same in UYVY */
	uint8_t uyvy[1][8] = {{128, 16, 128, 16, 128, 235, 128, 235}};
	memset(out, 0, sizeof(out));
	uh_pip_yuyv_to_argb1555(&uyvy[0][0], 4, 1, 8, 1, (uint8_t *)out, 16, 8, 1);
	CHECK(out[0][1] == 0x8000 && out[0][6] == 0xFFFF);

	/* NV12 2x2 grey */
	uint8_t y[4] = {126, 126, 126, 126}, uv[2] = {128, 128};
	uint16_t o2[2][4];
	uh_pip_nv12_to_argb1555(y, uv, 2, 2, 2, 2, (uint8_t *)o2, 8, 4, 2);
	CHECK(o2[0][0] == o2[1][3] && (o2[0][0] & 0x8000));

	/* frame and fill stay inside their rect */
	uint16_t c[6][6];
	memset(c, 0, sizeof(c));
	UhRect r = {1, 1, 4, 4};
	uh_pip_frame_argb1555((uint8_t *)c, 12, r, 1, UH_PIP_FRAME);
	CHECK(c[1][1] == UH_PIP_FRAME && c[4][4] == UH_PIP_FRAME && c[2][2] == 0 && c[0][0] == 0 && c[5][5] == 0);
}

/* The table conversion (E3822A thermal at 25 fps) gives exactly the reference sums for every Y, U, V and keeps the
 * scaling's pixel choice: a whole 720x576 YUYV / UYVY / NV12 picture into the small window, all random. */
static void test_fast_conversion_is_exact(void)
{
	enum { SW = 720, SH = 576, DW = 380, DH = 304 };
	static uint8_t src[SW * SH * 2], nv[SW * SH * 3 / 2];
	static uint16_t out[DH][DW];
	uint32_t seed = 12345;

	for (int y = 0; y < 256; y++)
		for (int u = 0; u < 256; u += 3)
			for (int v = 0; v < 256; v += 5) {
				uint8_t one[4] = {(uint8_t)y, (uint8_t)u, (uint8_t)y, (uint8_t)v};
				uint16_t o[2];
				uh_pip_yuyv_to_argb1555(one, 2, 1, 4, 0, (uint8_t *)o, 4, 2, 1);
				if (o[0] != uh_pip_yuv_to_argb1555(y, u, v) || o[1] != o[0]) {
					CHECK(!"yuyv pixel differs from the reference");
					return;
				}
			}
	for (size_t i = 0; i < sizeof(src); i++) {
		seed = seed * 1103515245u + 12345u;
		src[i] = (uint8_t)(seed >> 16);
	}
	for (int uyvy = 0; uyvy < 2; uyvy++) {
		int yo = uyvy ? 1 : 0, uo = uyvy ? 0 : 1, vo = uyvy ? 2 : 3;
		uh_pip_yuyv_to_argb1555(src, SW, SH, SW * 2, uyvy, (uint8_t *)out, DW * 2, DW, DH);
		for (int j = 0; j < DH; j++)
			for (int i = 0; i < DW; i++) {
				uint32_t sx = (uint32_t)((((uint64_t)SW << 16) / DW * (uint64_t)i + (((uint64_t)SW << 16) / DW) / 2) >> 16);
				uint32_t sy = (uint32_t)((((uint64_t)SH << 16) / DH * (uint64_t)j + (((uint64_t)SH << 16) / DH) / 2) >> 16);
				const uint8_t *pair = src + (size_t)sy * SW * 2 + (sx & ~1u) * 2;
				if (out[j][i] != uh_pip_yuv_to_argb1555(pair[(sx & 1u) ? yo + 2 : yo], pair[uo], pair[vo])) {
					CHECK(!"yuyv picture differs from the reference");
					return;
				}
			}
	}
	memcpy(nv, src, sizeof(nv));
	uh_pip_nv12_to_argb1555(nv, nv + SW * SH, SW, SH, SW, SW, (uint8_t *)out, DW * 2, DW, DH);
	for (int j = 0; j < DH; j++)
		for (int i = 0; i < DW; i++) {
			uint32_t sx = (uint32_t)((((uint64_t)SW << 16) / DW * (uint64_t)i + (((uint64_t)SW << 16) / DW) / 2) >> 16);
			uint32_t sy = (uint32_t)((((uint64_t)SH << 16) / DH * (uint64_t)j + (((uint64_t)SH << 16) / DH) / 2) >> 16);
			const uint8_t *c = nv + SW * SH + (size_t)(sy / 2) * SW + (sx & ~1u);
			if (out[j][i] != uh_pip_yuv_to_argb1555(nv[(size_t)sy * SW + sx], c[0], c[1])) {
				CHECK(!"nv12 picture differs from the reference");
				return;
			}
		}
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
	/* the aspect on screen: PAL pixels are 16:15, NTSC 8:9, others square */
	{
		uint32_t aw, ah;
		uh_pip_display_aspect(720, 576, (UhRect){0, 0, 0, 0}, &aw, &ah);
		CHECK((uint64_t)aw * 3 == (uint64_t)ah * 4);
		uh_pip_display_aspect(720, 480, (UhRect){0, 0, 720, 480}, &aw, &ah);
		CHECK((uint64_t)aw * 3 == (uint64_t)ah * 4);
		uh_pip_display_aspect(640, 480, (UhRect){0, 6, 630, 474}, &aw, &ah);
		CHECK(aw == 630 && ah == 474);
	}
}

int main(void)
{
	test_small_rect();
	test_fit_rect();
	test_full_rect();
	test_query();
	test_settings_file();
	test_status_json();
	test_pixels();
	test_fast_conversion_is_exact();
	test_black_bands();
	if (failures) {
		fprintf(stderr, "%d failure(s)\n", failures);
		return 1;
	}
	printf("uh_pip_core: all passed\n");
	return 0;
}
