/* Host tests for «Зона» on the camera (run by CI's lint job: gcc, no camera). */
#include "uh_zone_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static void test_query(void)
{
	UhZoneSettings s;
	UhZoneTarget t;
	char err[64];
	int m;

	uh_zone_defaults(&s);
	memset(&t, 0, sizeof(t));
	CHECK(!s.enabled && s.size == 30 && s.zoom == 40 && s.place == UH_ZONE_PLACE_BR && s.roi == -6);
	m = uh_zone_apply_query("enabled=1&zoom=55&place=tl", &s, &t, 5, err, sizeof(err));
	CHECK(m == UH_ZONE_Q_SETTINGS && s.enabled && s.zoom == 55 && s.place == UH_ZONE_PLACE_TL && !t.known);
	m = uh_zone_apply_query("x=5120&y=4300&vx=-200&vy=35", &s, &t, 1000, err, sizeof(err));
	CHECK(m == UH_ZONE_Q_TARGET && t.known && t.x == 5120 && t.y == 4300 && t.vx == -200 && t.at_us == 1000);
	/* the same settings again: nothing changed (nothing written to the flash) */
	CHECK(uh_zone_apply_query("enabled=1", &s, &t, 1, err, sizeof(err)) == 0);
	CHECK(uh_zone_apply_query("swap=toggle", &s, &t, 1, err, sizeof(err)) == UH_ZONE_Q_SETTINGS && s.swap);
	/* bad values change nothing */
	/* out of range: clamped (owner 2026-12-10: size 20–50 %, zoom ×2–×6) */
	CHECK(uh_zone_apply_query("zoom=81", &s, &t, 1, err, sizeof(err)) == UH_ZONE_Q_SETTINGS && s.zoom == 60);
	CHECK(uh_zone_apply_query("size=15&zoom=55", &s, &t, 1, err, sizeof(err)) == UH_ZONE_Q_SETTINGS && s.size == 20);
	/* corners only: an old free place goes to the nearest corner */
	CHECK(uh_zone_apply_query("place=free&wx=700&wy=20", &s, &t, 1, err, sizeof(err)) == UH_ZONE_Q_SETTINGS &&
		s.place == UH_ZONE_PLACE_TR);
	CHECK(uh_zone_apply_query("place=tl&size=30", &s, &t, 1, err, sizeof(err)) == UH_ZONE_Q_SETTINGS);
	/* bad values change nothing */
	CHECK(uh_zone_apply_query("zoom=abc", &s, &t, 1, err, sizeof(err)) == -1 && s.zoom == 55 && err[0]);
	CHECK(uh_zone_apply_query("size=30&x=10001", &s, &t, 1, err, sizeof(err)) == -1 && t.x == 5120 && s.size == 30);
	CHECK(uh_zone_apply_query("place=middle", &s, &t, 1, err, sizeof(err)) == -1);
	CHECK(uh_zone_apply_query("nope=1", &s, &t, 1, err, sizeof(err)) == -1);
	CHECK(uh_zone_apply_query("x", &s, &t, 1, err, sizeof(err)) == -1);
	/* off forgets the target */
	CHECK(uh_zone_apply_query("off=1", &s, &t, 1, err, sizeof(err)) == UH_ZONE_Q_TARGET && !t.known);
	CHECK(uh_zone_apply_query("off=1", &s, &t, 1, err, sizeof(err)) == 0);
	/* the longest request the agent passes (64 bytes of path) */
	CHECK(strlen("/api/v1/zone?x=10000&y=10000&vx=-40000&vy=-40000") <= 64);
}

static void test_conf(void)
{
	UhZoneSettings s, r;
	const char *path = "/tmp/test_uhzone.conf";

	uh_zone_defaults(&s);
	s.enabled = 1;
	s.size = 42;
	s.zoom = 55;
	s.place = UH_ZONE_PLACE_BL;
	s.wx = 120;
	s.wy = 640;
	s.roi = -10;
	CHECK(uh_zone_settings_save(path, &s) == 0);
	uh_zone_defaults(&r);
	CHECK(uh_zone_settings_load(path, &r) == 0);
	CHECK(!memcmp(&s, &r, sizeof(s)));
	remove(path);
	CHECK(uh_zone_settings_load(path, &r) == -1);
	/* an older camera's conf (15 %, ×8, a dragged place): into the new ranges, the nearest corner */
	{
		FILE *f = fopen(path, "w");
		CHECK(f != NULL);
		fputs("enabled=1\nsize=15\nzoom=80\nplace=free\nwx=120\nwy=640\n", f);
		fclose(f);
		uh_zone_defaults(&r);
		CHECK(uh_zone_settings_load(path, &r) == 0);
		CHECK(r.size == 20 && r.zoom == 60 && r.place == UH_ZONE_PLACE_BL);
		remove(path);
	}
}

static void test_json(void)
{
	UhZoneStatus st;
	char buf[600];
	int n;

	memset(&st, 0, sizeof(st));
	uh_zone_defaults(&st.set);
	st.set.place = UH_ZONE_PLACE_FREE;
	st.set.wx = st.set.wy = 1000;
	st.set.roi = -12;
	st.active = st.target = st.usb_shown = 1;
	st.fps = 30.0;
	st.cpu = 100.0;
	st.win = (UhZRect){1280, 720, 1280, 720};
	st.frame_w = 3840;
	st.frame_h = 2160;
	st.in_w = 2592;
	st.in_h = 1944;
	st.native = 999;
	st.zoom_now = 80;
	st.crop = (UhZRect){2592, 1944, 2592, 1944};
	st.pics = 4294967295u;
	st.pic_err = 4294967295u;
	strcpy(st.fmt, "argb1555");
	strcpy(st.error, "port1-no-frames\"\\");
	n = uh_zone_status_json(buf, sizeof(buf), &st);
	CHECK(n > 0 && n < 600);
	CHECK(strstr(buf, "\"place\":\"free\"") && strstr(buf, "\"active\":true") && !strstr(buf, "\\\""));
	CHECK(strstr(buf, "\"pics\":4294967295,\"picErr\":4294967295") != NULL);
	CHECK(strstr(buf, "\"roiOn\":false") != NULL);
}

static void test_window(void)
{
	UhZRect w = uh_zone_window_size(1280, 720, 30), r;
	CHECK(w.w == 384 && w.h == 216);
	w = uh_zone_window_size(1280, 720, 50);
	CHECK(w.w == 640 && w.h == 360);
	w = uh_zone_window_size(1280, 720, 5);  /* clamped to 20 % */
	CHECK(w.w == 256 && w.h == 144);
	w = uh_zone_window_size(1280, 720, 30);
	for (int p = UH_ZONE_PLACE_TR; p <= UH_ZONE_PLACE_FREE; p++) {
		r = uh_zone_window_at(1280, 720, w, p, 990, 990);
		CHECK(r.x % UH_ZONE_ALIGN_X == 0 && r.y % UH_ZONE_ALIGN_Y == 0);
		CHECK(r.x + r.w <= 1280 && r.y + r.h <= 720);
	}
	/* corners: flush against both edges, no gap (owner 2026-12-10) */
	r = uh_zone_window_at(1280, 720, w, UH_ZONE_PLACE_BR, 0, 0);
	CHECK(r.x + r.w == 1280 && r.y + r.h == 720);
	r = uh_zone_window_at(1280, 720, w, UH_ZONE_PLACE_TR, 0, 0);
	CHECK(r.x + r.w == 1280 && r.y == 0);
	r = uh_zone_window_at(1280, 720, w, UH_ZONE_PLACE_TL, 0, 0);
	CHECK(r.x == 0 && r.y == 0);
	r = uh_zone_window_at(1280, 720, w, UH_ZONE_PLACE_BL, 0, 0);
	CHECK(r.x == 0 && r.y + r.h == 720);
	/* every size, every usual frame: the corners touch the edges */
	{
		static const uint32_t frames[][2] = {{1280, 720}, {1920, 1080}, {2560, 1440}, {960, 540}, {640, 360}};
		for (unsigned f = 0; f < sizeof(frames) / sizeof(frames[0]); f++)
			for (int s = UH_ZONE_SIZE_MIN; s <= UH_ZONE_SIZE_MAX; s++) {
				uint32_t fw = frames[f][0], fh = frames[f][1];
				UhZRect sz = uh_zone_window_size(fw, fh, s);
				r = uh_zone_window_at(fw, fh, sz, UH_ZONE_PLACE_BR, 0, 0);
				CHECK(r.x + r.w == fw && r.y + r.h == fh);
				r = uh_zone_window_at(fw, fh, sz, UH_ZONE_PLACE_TR, 0, 0);
				CHECK(r.x + r.w == fw && r.y == 0);
			}
	}
	/* an old free place: the nearest corner, flush */
	r = uh_zone_window_at(1280, 720, w, UH_ZONE_PLACE_FREE, 699, 0);
	CHECK(r.x + r.w == 1280 && r.y == 0);
	r = uh_zone_window_at(1280, 720, w, UH_ZONE_PLACE_FREE, 8, 697);
	CHECK(r.x == 0 && r.y + r.h == 720);
	/* a frame width with no aligned flush place (1288 - 384 = 904): the nearest aligned one inside */
	r = uh_zone_window_at(1288, 720, w, UH_ZONE_PLACE_BR, 0, 0);
	CHECK(r.x == 896 && r.y + r.h == 720);
}

static void test_crop(void)
{
	UhZoneCrop c;

	/* the owner's IMX335: 2592 wide, 16:9 field 2592x1458; 30 % window = 384x216 */
	CHECK(uh_zone_native_zoom(2592, 384) == 67);
	c = uh_zone_crop(2592, 1458, 1296, 729, 40, 384, 216, 0);
	CHECK(c.want.w == 648 && c.want.h == 364);
	CHECK(!memcmp(&c.want, &c.hw, sizeof(c.want)));            /* above the window: the scaler does it all */
	CHECK(c.sub_x == 0 && c.sub_y == 0 && c.sub_w == 384u << 16 && c.sub_h == 216u << 16);
	CHECK(c.want.x == 1296 - 324 && c.want.y % 2 == 0);
	/* 8×: smaller than the window; the scaler takes the window's size, the CPU enlarges the middle */
	c = uh_zone_crop(2592, 1458, 1296, 729, 80, 384, 216, 0);
	CHECK(c.want.w == 324 && c.hw.w == 384 && c.hw.h == 216);
	CHECK(c.sub_w == 324u << 16 && (c.sub_x >> 16) == 30);
	/* ... unless the scaler may enlarge */
	c = uh_zone_crop(2592, 1458, 1296, 729, 80, 384, 216, 1);
	CHECK(!memcmp(&c.want, &c.hw, sizeof(c.want)) && c.sub_w == 384u << 16);
	/* at the field's edge: kept inside, the target off-centre */
	c = uh_zone_crop(2592, 1458, 0, 1458, 80, 384, 216, 0);
	CHECK(c.hw.x == 0 && c.hw.y + c.hw.h == 1458 && c.want.x == 0 && c.want.y + c.want.h <= 1458);
	CHECK(((c.sub_x + c.sub_w) >> 16) <= 384 && ((c.sub_y + c.sub_h) >> 16) <= 216);
	c = uh_zone_crop(2592, 1458, 2592, 0, 20, 640, 360, 0);
	CHECK(c.want.x + c.want.w == 2592 && c.want.y == 0 && c.want.w == 1296);
	/* swap: the zone is the whole frame (1280x720); 2× is the native one */
	c = uh_zone_crop(2592, 1458, 1296, 729, 40, 1280, 720, 0);
	CHECK(c.hw.w == 1280 && c.want.w == 648);
}

static void test_roi(void)
{
	UhZRect r = uh_zone_roi_rect((UhZRect){880, 482, 384, 216}, 1280, 720);
	CHECK(r.x == 864 && r.y == 480 && r.x + r.w == 1280 && r.y + r.h == 704);
	r = uh_zone_roi_rect((UhZRect){880, 500, 384, 216}, 1280, 720);
	CHECK(r.y + r.h == 720);
}

static void test_motion(void)
{
	UhZoneTarget t = {1, 5000, 5000, 1000, -2000, 1000000};
	int x, y, cx = 0, cy = 0;

	uh_zone_target_now(&t, 1000000, &x, &y);
	CHECK(x == 5000 && y == 5000);
	uh_zone_target_now(&t, 1100000, &x, &y);
	CHECK(x == 5100 && y == 4800);
	uh_zone_target_now(&t, 9000000, &x, &y);  /* no more than UH_ZONE_EXTRAPOLATE_MS ahead */
	CHECK(x == 5000 + UH_ZONE_EXTRAPOLATE_MS && y == 5000 - 2 * UH_ZONE_EXTRAPOLATE_MS);
	t.x = 9990;
	t.vx = 40000;
	uh_zone_target_now(&t, 1300000, &x, &y);
	CHECK(x == UH_ZONE_UNIT);
	/* a far jump snaps, a small one eases in */
	uh_zone_ease(&cx, &cy, 5000, 5000, 33000);
	CHECK(cx == 5000 * 16 && cy == 5000 * 16);
	uh_zone_ease(&cx, &cy, 5100, 5000, 33000);
	CHECK(cx > 5000 * 16 && cx < 5100 * 16 && cy == 5000 * 16);
	for (int i = 0; i < 30; i++)
		uh_zone_ease(&cx, &cy, 5100, 5000, 33000);
	CHECK(cx / 16 >= 5098);
}

static void test_pixels(void)
{
	enum { SW = 64, SH = 32 };
	static uint8_t y[SW * SH], uv[SW * SH / 2];
	static uint16_t out[SW * SH];
	uint16_t grey = uh_zone_rgb16(126, 128, 128, UH_ZONE_FMT_RGB565);

	/* neutral grey stays neutral, in both formats */
	CHECK((grey >> 11) == ((grey & 0x1f)) && ((grey >> 5) & 0x3f) / 2 == (grey & 0x1f));
	CHECK(uh_zone_rgb16(16, 128, 128, UH_ZONE_FMT_RGB565) == 0x0000);
	CHECK(uh_zone_rgb16(235, 128, 128, UH_ZONE_FMT_RGB565) == 0xffff);
	CHECK(uh_zone_rgb16(16, 128, 128, UH_ZONE_FMT_ARGB1555) == 0x8000);
	CHECK(uh_zone_rgb16(235, 128, 128, UH_ZONE_FMT_ARGB1555) == 0xffff);

	/* 1:1: every pixel its own; left half black, right half white */
	memset(uv, 128, sizeof(uv));
	for (int j = 0; j < SH; j++)
		for (int i = 0; i < SW; i++)
			y[j * SW + i] = i < SW / 2 ? 16 : 235;
	uh_zone_nv12_to_rgb16(y, uv, SW, SH, SW, SW, 0, 0, SW << 16, SH << 16, (uint8_t *)out, SW * 2, SW, SH,
		UH_ZONE_FMT_RGB565);
	CHECK(out[0] == 0x0000 && out[SW / 2 - 1] == 0x0000 && out[SW / 2] == 0xffff && out[SW * SH - 1] == 0xffff);
	/* 4× enlargement of the middle: the edge becomes a ramp, the far ends stay black / white */
	memset(out, 0, sizeof(out));
	uh_zone_nv12_to_rgb16(y, uv, SW, SH, SW, SW, 28u << 16, 12u << 16, 8u << 16, 4u << 16, (uint8_t *)out, SW * 2, 32,
		16, UH_ZONE_FMT_RGB565);
	CHECK(out[0] == 0x0000 && out[31] == 0xffff);
	{
		int mid = 0;
		for (int i = 1; i < 31; i++)
			if (out[i] != 0x0000 && out[i] != 0xffff)
				mid++;
		CHECK(mid >= 2);  /* bilinear, not blocks */
	}
	/* a flat grey between two RGB565 steps: dithered into both (fine grain, not one flat band), its mean kept */
	memset(y, 120, sizeof(y));
	uh_zone_nv12_to_rgb16(y, uv, SW, SH, SW, SW, 0, 0, SW << 16, SH << 16, (uint8_t *)out, SW * 2, SW, SH,
		UH_ZONE_FMT_RGB565);
	{
		int lo = 255, hi = 0;
		long sum = 0;
		for (int k = 0; k < 16 * SW; k++) {
			int r5 = out[k] >> 11;
			lo = r5 < lo ? r5 : lo;
			hi = r5 > hi ? r5 : hi;
			sum += r5;
		}
		/* Y 120 → about 120 of 255 → 14.8 of 31 */
		CHECK(hi == lo + 1);
		CHECK(sum * 100 / (16 * SW) > 1440 && sum * 100 / (16 * SW) < 1520);
	}
}

/* Where the picture of port1 is read (the real SSC30KQ, 2026-12-10: MI_SYS_Mmap of the chroma plane refused → black). */
static void test_planes(void)
{
	static uint8_t buf[8192];
	UhZonePlanes pl;
	/* 64 x 32, stride 64: Y 2048 B, UV 1024 B at 2048 */
	const uint64_t pa = 0x31400000u;

	/* the buffer came mapped: read as given, no MI_SYS_Mmap at all */
	CHECK(uh_zone_planes(buf, buf + 2048, pa, pa + 2048, 3072, 64, 64, 32, &pl) == 0);
	CHECK(pl.y == buf && pl.uv == buf + 2048 && pl.ylen == 2048 && pl.uvlen == 1024);
	/* only the luma plane's address: the chroma plane in the same mapping, inside the buffer's size */
	CHECK(uh_zone_planes(buf, NULL, pa, pa + 2560, 4096, 64, 64, 32, &pl) == 0);
	CHECK(pl.y == buf && pl.uv == buf + 2560);
	/* ... never past it, nor without a size: then one mapped range */
	CHECK(uh_zone_planes(buf, NULL, pa, pa + 2560, 3000, 64, 64, 32, &pl) == 1);
	CHECK(uh_zone_planes(buf, NULL, pa, pa + 2560, 0, 64, 64, 32, &pl) == 1);
	/* no mapping: ONE page-aligned range over both planes (never a map of the chroma plane's own address) */
	CHECK(uh_zone_planes(NULL, NULL, pa + 0x400, pa + 0x400 + 0x14400, 0, 384, 384, 216, &pl) == 1);
	CHECK(pl.map_phys == pa && pl.y_off == 0x400 && pl.uv_off == 0x400 + 0x14400);
	CHECK(pl.map_len % UH_ZONE_PAGE == 0 && pl.map_len >= pl.uv_off + pl.uvlen && pl.map_len < pl.uv_off + pl.uvlen + UH_ZONE_PAGE);
	/* nonsense: chroma inside the luma plane, no address, nothing to read, a huge span */
	CHECK(uh_zone_planes(NULL, NULL, pa, pa + 100, 0, 64, 64, 32, &pl) == -1);
	CHECK(uh_zone_planes(NULL, NULL, 0, 0, 0, 64, 64, 32, &pl) == -1);
	CHECK(uh_zone_planes(buf, buf, pa, pa, 0, 0, 64, 32, &pl) == -1);
	CHECK(uh_zone_planes(NULL, NULL, pa, pa + 64u * 1024u * 1024u, 0, 64, 64, 32, &pl) == -1);
}

/* A frame of port1 (a scene, not flat) drawn into the window the way uh_zone.c does it: the window must show the scene,
 * not stay one colour (the owner's drone, 2026-12-10: a solid black window). */
static void test_window_not_black(void)
{
	enum { SW = 384, SH = 216, DW = 384, DH = 216 };
	static uint8_t frame[SW * SH * 3 / 2];
	static uint16_t canvas[DW * DH];
	UhZonePlanes pl;
	int distinct = 0, black = 0;
	static uint8_t seen[65536];
	UhZoneCrop c;

	for (int j = 0; j < SH; j++)
		for (int i = 0; i < SW; i++)
			frame[j * SW + i] = (uint8_t)(16 + (i * 7 + j * 3) % 220);
	for (int j = 0; j < SH / 2; j++)
		for (int i = 0; i < SW; i += 2) {
			frame[SW * SH + j * SW + i] = (uint8_t)(90 + i % 80);
			frame[SW * SH + j * SW + i + 1] = (uint8_t)(170 - j % 80);
		}
	memset(canvas, 0, sizeof(canvas));  /* the overlay is made black (uh_rgn_show) */
	CHECK(uh_zone_planes(frame, frame + SW * SH, 0x31400000u, 0x31400000u + SW * SH, SW * SH * 3 / 2, SW, SW, SH,
		&pl) == 0);
	c = uh_zone_crop(2560, 1440, 1280, 720, 60, DW, DH, 0);
	uh_zone_nv12_to_rgb16(pl.y, pl.uv, SW, SH, SW, SW, c.sub_x, c.sub_y, c.sub_w, c.sub_h, (uint8_t *)canvas, DW * 2,
		DW, DH, UH_ZONE_FMT_RGB565);
	for (int k = 0; k < DW * DH; k++) {
		if (!seen[canvas[k]]) {
			seen[canvas[k]] = 1;
			distinct++;
		}
		black += canvas[k] == 0;
	}
	CHECK(distinct > 200);
	CHECK(black < DW * DH / 100);
}

int main(void)
{
	test_query();
	test_conf();
	test_json();
	test_window();
	test_crop();
	test_roi();
	test_motion();
	test_pixels();
	test_planes();
	test_window_not_black();
	if (failures) {
		fprintf(stderr, "%d failure(s)\n", failures);
		return 1;
	}
	printf("uh_zone_core: all good\n");
	return 0;
}
