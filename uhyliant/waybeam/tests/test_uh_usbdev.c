/* Host tests of uh_usbdev: USB video devices as the camera's second stream. Descriptors as the devices report them
 * (E3822A's MacroSilicon grabber read on the camera 2026-12-16; the others from their published UVC descriptors). */
#include "uh_usbdev.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void add(UhUsbInfo *in, uint32_t fourcc, const uint32_t (*sizes)[3], int n)
{
	UhUsbFormat *f = &in->formats[in->nformats++];
	f->fourcc = fourcc;
	for (int i = 0; i < n; i++)
		f->sizes[f->nsizes++] = (UhUsbSize){sizes[i][0], sizes[i][1], sizes[i][2]};
}

/* E3822A: MacroSilicon 534d:2109, «USB Video: USB Video», YUYV 720x576@25 … and MJPG up to 1920x1080. */
static void macrosilicon(UhUsbInfo *in, uint16_t vid)
{
	static const uint32_t yuyv[][3] = {{720, 576, 25}, {720, 480, 30}, {640, 480, 30}, {480, 320, 30}, {320, 240, 30}};
	static const uint32_t mjpg[][3] = {{1920, 1080, 30}, {1280, 720, 60}, {720, 576, 50}, {640, 480, 60}};
	memset(in, 0, sizeof(*in));
	in->vid = vid;
	in->pid = 0x2109;
	snprintf(in->card, sizeof(in->card), "USB Video: USB Video");
	add(in, UH_FCC_MJPG, mjpg, 4);
	add(in, UH_FCC_YUYV, yuyv, 5);
}

static void test_grabber(void)
{
	UhUsbInfo in;
	UhUsbChoice c;
	macrosilicon(&in, 0x534d);
	uh_usb_classify(&in, &c);
	assert(c.kind == UH_USB_GRABBER && c.supported && c.fourcc == UH_FCC_YUYV);
	assert(c.w == 720 && c.h == 576 && c.fps == 25 && c.image_h == 576 && c.crop_bands);
	/* the same grabber under an unknown id: told by its PAL/NTSC sizes */
	macrosilicon(&in, 0x1234);
	snprintf(in.card, sizeof(in.card), "Generic");
	uh_usb_classify(&in, &c);
	assert(c.kind == UH_USB_GRABBER && c.w == 720 && c.h == 576);
	assert(!strcmp(uh_usb_kind_name(c.kind), "grabber"));
}

/* The same device with this format alone. */
static void only(UhUsbInfo *in, uint32_t fourcc, const uint32_t (*sizes)[3], int n)
{
	memset(in->formats, 0, sizeof(in->formats));
	in->nformats = 0;
	add(in, fourcc, sizes, n);
}

/* Owner 2026-12-22: «камера має працювати і з uvc і з картою захоплення, оприділяти автоматично». His card is 534d:0021
 * and calls itself only «USB Video»; what sizes it gives nobody wrote down, so it is known whatever they are. */
static void test_capture_cards(void)
{
	static const uint32_t big[][3] = {{1280, 720, 10}, {720, 576, 25}, {720, 480, 30}, {640, 480, 30}};
	static const uint32_t d1[][3] = {{720, 576, 25}, {720, 480, 30}, {640, 480, 30}, {384, 288, 25}, {320, 240, 30},
		{160, 120, 30}};
	static const uint32_t cif4[][3] = {{704, 480, 30}, {704, 576, 25}, {352, 288, 25}};
	static const uint32_t vga[][3] = {{1280, 720, 30}, {640, 480, 30}, {320, 240, 30}, {160, 120, 30}};
	static const uint32_t small[][3] = {{160, 120, 9}};
	static const uint32_t core[][3] = {{256, 192, 25}, {640, 480, 25}};
	UhUsbInfo in;
	UhUsbChoice c;
	static const uint16_t ids[][2] = {{0x534d, 0x0021}, {0x534d, 0x2109}, {0x345f, 0x2131}};
	for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) { /* any of this maker's chips: they only capture */
		memset(&in, 0, sizeof(in));
		in.vid = ids[i][0];
		in.pid = ids[i][1];
		snprintf(in.card, sizeof(in.card), "USB Video");
		add(&in, UH_FCC_YUYV, big, 4);
		uh_usb_classify(&in, &c);
		assert(c.kind == UH_USB_GRABBER && c.supported && c.fourcc == UH_FCC_YUYV && c.crop_bands);
		assert(c.w == 720 && c.h == 576 && c.fps == 25);
	}
	/* a card nobody knows, no name of use: the analogue size is its biggest. Its small sizes (160x120, 384x288) are also
	 * a thermal core's: they made it «тепловізор», and its bands stayed */
	memset(&in, 0, sizeof(in));
	in.vid = 0x1234;
	snprintf(in.card, sizeof(in.card), "USB Video");
	add(&in, UH_FCC_YUYV, d1, 6);
	uh_usb_classify(&in, &c);
	assert(c.kind == UH_USB_GRABBER && c.w == 720 && c.h == 576 && c.crop_bands && c.image_h == 576);
	only(&in, UH_FCC_UYVY, cif4, 3);
	uh_usb_classify(&in, &c);
	assert(c.kind == UH_USB_GRABBER && c.w == 704 && c.h == 576 && c.crop_bands);
	/* …and one with MJPG only: a card too, decoded whole */
	only(&in, UH_FCC_MJPG, d1, 6);
	uh_usb_classify(&in, &c);
	assert(c.kind == UH_USB_GRABBER && c.supported && c.w == 720 && c.h == 576 && !c.half && !c.crop_bands);
	/* a webcam that also has 160x120 is a webcam; 160x120 alone is a thermal core; so is a size only cores have */
	only(&in, UH_FCC_YUYV, vga, 4);
	uh_usb_classify(&in, &c);
	assert(c.kind == UH_USB_CAMERA && c.w == 1280 && !c.crop_bands);
	only(&in, UH_FCC_YUYV, small, 1);
	uh_usb_classify(&in, &c);
	assert(c.kind == UH_USB_THERMAL);
	only(&in, UH_FCC_YUYV, core, 2);
	uh_usb_classify(&in, &c);
	assert(c.kind == UH_USB_THERMAL);
}

/* Which of the plugged in devices is used. */
static void test_pick(void)
{
	UhUsbSeen d[4];
	memset(d, 0, sizeof(d));
	assert(uh_usb_pick(d, 0, "") == -1 && uh_usb_pick(d, 0, "534d:0021") == -1);
	snprintf(d[0].id, sizeof(d[0].id), "32c9:2004");
	d[0].supported = 1;
	assert(uh_usb_pick(d, 1, "") == 0);
	assert(uh_usb_pick(d, 1, "534d:0021") == 0); /* the one chosen earlier is not there: what is there is shown */
	snprintf(d[1].id, sizeof(d[1].id), "534d:0021");
	d[1].supported = 1;
	assert(uh_usb_pick(d, 2, "") == 0 && uh_usb_pick(d, 2, "534d:0021") == 1);
	d[0].supported = 0;
	assert(uh_usb_pick(d, 2, "") == 1);          /* nothing chosen: one that gives a picture */
	assert(uh_usb_pick(d, 2, "32c9:2004") == 0); /* the pilot's own choice is told why not */
	assert(uh_usb_pick(d, 1, "") == 0);          /* the only one: told why not */
	/* one device with two video nodes, only the first gives a picture: that one, not the last of its id */
	d[0].supported = 1;
	d[2] = d[0];
	d[2].supported = 0;
	assert(uh_usb_pick(d, 3, "32c9:2004") == 0);
	d[0].supported = 0;
	d[2].supported = 1;
	assert(uh_usb_pick(d, 3, "32c9:2004") == 2);
}

static void test_infiray_stacked(void)
{
	/* InfiRay P2 Pro: YUYV 256x384 = picture 256x192 + temperature rows; also 256x192 Y16 */
	static const uint32_t yuyv[][3] = {{256, 384, 25}};
	static const uint32_t y16[][3] = {{256, 192, 25}};
	UhUsbInfo in;
	UhUsbChoice c;
	memset(&in, 0, sizeof(in));
	in.vid = 0x0bda;
	in.pid = 0x5840;
	snprintf(in.card, sizeof(in.card), "USB Camera");
	add(&in, UH_FCC_Y16, y16, 1);
	add(&in, UH_FCC_YUYV, yuyv, 1);
	uh_usb_classify(&in, &c);
	assert(c.kind == UH_USB_THERMAL && c.supported && c.fourcc == UH_FCC_YUYV);
	assert(c.w == 256 && c.h == 384 && c.image_h == 192 && !c.crop_bands);
	assert(!strcmp(uh_usb_kind_name(c.kind), "thermal"));
}

static void test_y16_only_thermal(void)
{
	/* PureThermal (FLIR Lepton 3.5): Y16 160x120 only, unknown id: told by Y16 */
	static const uint32_t y16[][3] = {{160, 120, 9}};
	UhUsbInfo in;
	UhUsbChoice c;
	memset(&in, 0, sizeof(in));
	in.vid = 0x1111;
	add(&in, UH_FCC_Y16, y16, 1);
	uh_usb_classify(&in, &c);
	assert(c.kind == UH_USB_THERMAL && c.supported && c.fourcc == UH_FCC_Y16 && c.w == 160 && c.fps == 9);
	/* HIKMICRO 640x512 with its 4 header rows stacked: picture rows found */
	static const uint32_t h[][3] = {{640, 1024, 25}};
	memset(&in, 0, sizeof(in));
	in.vid = 0x2bdf;
	in.pid = 0x0102;
	add(&in, UH_FCC_YUYV, h, 1);
	uh_usb_classify(&in, &c);
	assert(c.kind == UH_USB_THERMAL && c.image_h == 512);
}

static void test_webcam_and_unsupported(void)
{
	static const uint32_t yuyv[][3] = {{1920, 1080, 5}, {1280, 720, 10}, {640, 480, 30}};
	static const uint32_t nv12[][3] = {{1280, 720, 30}};
	static const uint32_t mjpg[][3] = {{1920, 1080, 30}};
	UhUsbInfo in;
	UhUsbChoice c;
	memset(&in, 0, sizeof(in));
	in.vid = 0x046d;
	in.pid = 0x0825;
	snprintf(in.card, sizeof(in.card), "HD Webcam C270");
	add(&in, UH_FCC_YUYV, yuyv, 3);
	uh_usb_classify(&in, &c);
	/* a webcam: its big sizes at 5-10 fps are passed over for a fast one */
	assert(c.kind == UH_USB_CAMERA && c.fourcc == UH_FCC_YUYV && c.w == 640 && c.h == 480 && c.fps == 30);
	add(&in, UH_FCC_NV12, nv12, 1);
	uh_usb_classify(&in, &c);
	assert(c.fourcc == UH_FCC_YUYV && c.w == 640); /* YUYV first, then the size */
	memset(&in, 0, sizeof(in));
	add(&in, UH_FCC_H264, mjpg, 1);
	uh_usb_classify(&in, &c);
	assert(!c.supported && !strcmp(c.reason, "h264"));
	memset(&in, 0, sizeof(in));
	uh_usb_classify(&in, &c);
	assert(!c.supported && !strcmp(c.reason, "format"));
}

/* No raw format at all (owner 2026-12-22): the MJPG size the camera's CPU carries. */
static void test_mjpg_only(void)
{
	static const uint32_t core[][3] = {{640, 512, 50}};
	static const uint32_t webcam[][3] = {{1920, 1080, 30}, {1280, 720, 30}, {800, 600, 30}, {640, 480, 30}, {320, 240, 30}};
	static const uint32_t slow[][3] = {{640, 480, 5}, {320, 240, 30}};
	static const uint32_t slowest[][3] = {{640, 480, 5}, {320, 240, 7}};
	static const uint32_t huge[][3] = {{3840, 2160, 30}, {2560, 1440, 30}};
	static const uint32_t bad[][3] = {{0, 0, 30}, {32, 32, 30}, {640, 480, 0}};
	static const uint32_t y16[][3] = {{640, 512, 25}};
	static const uint32_t raw_huge[][3] = {{3840, 2160, 30}};
	UhUsbInfo in;
	UhUsbChoice c;
	char text[72];
	/* the owner's thermal core, as Windows read it: a thermal camera, its whole picture */
	memset(&in, 0, sizeof(in));
	in.vid = 0x32c9;
	in.pid = 0x2004;
	snprintf(in.card, sizeof(in.card), "ircam-composite");
	add(&in, UH_FCC_MJPG, core, 1);
	uh_usb_classify(&in, &c);
	assert(c.supported && c.kind == UH_USB_THERMAL && c.fourcc == UH_FCC_MJPG && !c.reason[0]);
	assert(c.w == 640 && c.h == 512 && c.image_h == 512 && !c.half && !c.crop_bands);
	uh_usb_formats_text(&in, text, sizeof(text));
	assert(!strcmp(text, "MJPG 640x512@50"));
	in.vid = 0x1234; /* another core of its kind: told by its name, or by its size alone */
	uh_usb_classify(&in, &c);
	assert(c.kind == UH_USB_THERMAL);
	snprintf(in.card, sizeof(in.card), "UVC Camera");
	uh_usb_classify(&in, &c);
	assert(c.kind == UH_USB_THERMAL && c.supported);
	/* a raw format always comes first, whatever its size and however fine the MJPG */
	add(&in, UH_FCC_Y16, y16, 1);
	uh_usb_classify(&in, &c);
	assert(c.fourcc == UH_FCC_Y16 && !c.half);
	/* a webcam with MJPG only: the biggest size decoded whole */
	memset(&in, 0, sizeof(in));
	snprintf(in.card, sizeof(in.card), "HD Webcam");
	add(&in, UH_FCC_MJPG, webcam, 5);
	uh_usb_classify(&in, &c);
	assert(c.supported && c.kind == UH_USB_CAMERA && c.w == 640 && c.h == 480 && !c.half && c.fps == 30);
	/* …only big ones: the smallest of them at half its size */
	memset(&in, 0, sizeof(in));
	add(&in, UH_FCC_MJPG, webcam, 2);
	uh_usb_classify(&in, &c);
	assert(c.supported && c.w == 1280 && c.h == 720 && c.half);
	memset(&in, 0, sizeof(in));
	add(&in, UH_FCC_MJPG, webcam, 1);
	uh_usb_classify(&in, &c);
	assert(c.supported && c.w == 1920 && c.h == 1080 && c.half);
	/* a slow size only when there is nothing faster */
	memset(&in, 0, sizeof(in));
	add(&in, UH_FCC_MJPG, slow, 2);
	uh_usb_classify(&in, &c);
	assert(c.w == 320 && c.fps == 30);
	memset(&in, 0, sizeof(in));
	add(&in, UH_FCC_MJPG, slowest, 2);
	uh_usb_classify(&in, &c);
	assert(c.w == 640 && c.fps == 5);
	/* a grabber with no raw picture: whole, its bands are not cut */
	macrosilicon(&in, 0x534d);
	in.nformats = 1;
	uh_usb_classify(&in, &c);
	assert(c.supported && c.kind == UH_USB_GRABBER && c.w == 720 && c.h == 576 && !c.half && !c.crop_bands);
	/* raw in sizes we do not take, MJPG in one we do */
	memset(&in, 0, sizeof(in));
	add(&in, UH_FCC_YUYV, raw_huge, 1);
	add(&in, UH_FCC_MJPG, webcam, 5);
	uh_usb_classify(&in, &c);
	assert(c.supported && c.fourcc == UH_FCC_MJPG && c.w == 640);
	/* no size we can decode: said so */
	memset(&in, 0, sizeof(in));
	add(&in, UH_FCC_MJPG, huge, 2);
	uh_usb_classify(&in, &c);
	assert(!c.supported && !strcmp(c.reason, "mjpeg"));
	/* nonsense in the descriptor is passed over; a size with no rate is taken */
	memset(&in, 0, sizeof(in));
	add(&in, UH_FCC_MJPG, bad, 3);
	uh_usb_classify(&in, &c);
	assert(c.supported && c.w == 640 && c.fps == 30);
}

static void test_formats_text(void)
{
	UhUsbInfo in;
	char text[72], small[20];
	macrosilicon(&in, 0x534d);
	uh_usb_formats_text(&in, text, sizeof(text));
	assert(!strcmp(text, "MJPG 1920x1080@30 1280x720@60 720x576@50 640x480@60; YUYV 720x576@25")); /* whole words */
	uh_usb_formats_text(&in, small, sizeof(small));
	assert(!strcmp(small, "MJPG 1920x1080@30"));
	in.formats[0].sizes[0] = (UhUsbSize){0xffffffffu, 0xffffffffu, 0xffffffffu};
	uh_usb_formats_text(&in, small, sizeof(small));
	assert(strlen(small) < sizeof(small));
	memset(&in, 0, sizeof(in));
	uh_usb_formats_text(&in, text, sizeof(text));
	assert(!text[0]);
}

static void test_presets(void)
{
	UhUsbStream s;
	/* the owner's numbers for an analogue 720x576 picture (bands cut: 704x560) */
	uh_usb_stream_params(UH_USB_PRESET_MIN, 3, 720, 576, 25, 1, &s);
	assert(!s.paused && s.fps == 10 && s.w == 352 && s.h == 288 && s.kbps >= 64 && s.kbps <= 150);
	uh_usb_stream_params(UH_USB_PRESET_MIN, 3, 720, 576, 25, 0, &s); /* no scaler: its own size */
	assert(s.w == 720 && s.h == 576 && s.kbps == 150 && s.fps == 10);
	uh_usb_stream_params(UH_USB_PRESET_BAL, 3, 720, 576, 25, 1, &s);
	assert(s.fps == 25 && s.kbps == 400 && s.w == 720);
	uh_usb_stream_params(UH_USB_PRESET_MAX, 3, 720, 576, 25, 1, &s);
	assert(s.fps == 25 && s.kbps == 1000 && s.w == 720 && s.h == 576);
	/* a 256x192 thermal core: scaled down, never under 64 kbit/s */
	uh_usb_stream_params(UH_USB_PRESET_MAX, 3, 256, 192, 25, 1, &s);
	assert(s.kbps == 350 && s.w == 256);
	uh_usb_stream_params(UH_USB_PRESET_MIN, 3, 256, 192, 9, 1, &s);
	assert(s.kbps == 64 && s.fps == 9 && s.w == 256);
	/* 1280x720 webcam: more, capped */
	uh_usb_stream_params(UH_USB_PRESET_MAX, 3, 1280, 720, 30, 1, &s);
	assert(s.kbps == 1600 && s.fps == 25);
	assert(uh_usb_preset_parse("bal", NULL) == UH_USB_PRESET_BAL && uh_usb_preset_parse("x", NULL) == -1);
	assert(!strcmp(uh_usb_preset_name(UH_USB_PRESET_AUTO, 0, NULL, 0), "auto"));
}

static void test_auto_yields_first(void)
{
	UhUsbStream s;
	uint32_t k3, k2, k1;
	uh_usb_stream_params(UH_USB_PRESET_AUTO, 3, 720, 576, 25, 1, &s);
	assert(!s.paused && s.fps == 25);
	k3 = s.kbps;
	uh_usb_stream_params(UH_USB_PRESET_AUTO, 2, 720, 576, 25, 1, &s); /* first the bitrate */
	assert(!s.paused && s.fps == 25 && s.w == 720);
	k2 = s.kbps;
	uh_usb_stream_params(UH_USB_PRESET_AUTO, 1, 720, 576, 25, 1, &s); /* then a smaller picture, frames kept */
	assert(!s.paused && s.fps == 25 && s.w == 352 && s.h == 288);
	k1 = s.kbps;
	assert(k3 == 400 && k2 == 200 && k1 == 100);
	/* a thermal core's 9 frames stay 9; no scaler: the frames still stay (owner: smooth over sharp) */
	uh_usb_stream_params(UH_USB_PRESET_AUTO, 1, 720, 576, 25, 0, &s);
	assert(s.fps == 25 && s.w == 720);
	uh_usb_stream_params(UH_USB_PRESET_AUTO, 0, 720, 576, 25, 1, &s); /* then the crawl, never a pause (owner 2026-12-24) */
	assert(!s.paused && s.fps == UH_USB_CRAWL_FPS && s.kbps == UH_USB_CRAWL_KBPS && s.w == 352 && s.h == 288);
	uh_usb_stream_params(UH_USB_PRESET_AUTO, 0, 256, 192, 3, 1, &s); /* a device slower than that: its own */
	assert(!s.paused && s.fps == 3 && s.w == 256);
	/* a preset chosen by hand stays, slowed only on a very bad link: its picture's size too (no new encoder) */
	uh_usb_stream_params(UH_USB_PRESET_MAX, 1, 720, 576, 25, 1, &s);
	assert(!s.paused && s.kbps == 1000);
	uh_usb_stream_params(UH_USB_PRESET_MAX, 0, 720, 576, 25, 1, &s);
	assert(!s.paused && s.fps == 5 && s.kbps == 64 && s.w == 720);
	/* whole pictures: as the encoder makes them at its rate, by time when few come */
	assert(!uh_usb_key_due(25, 25, 9000000) && !uh_usb_key_due(25, 13, 9000000) && !uh_usb_key_due(9, 5, 9000000));
	assert(!uh_usb_key_due(25, 5, 1900000) && uh_usb_key_due(25, 5, 2000000) && uh_usb_key_due(25, 8, 2100000));
	assert(!uh_usb_key_due(25, 0, 9000000));
	/* what the encoder is told: as many bits a picture as the wanted rate has */
	assert(uh_usb_enc_kbps(1000, 25, 0) == 1000 && uh_usb_enc_kbps(1000, 25, 25) == 1000);
	assert(uh_usb_enc_kbps(1000, 15, 25) == 1000 && uh_usb_enc_kbps(150, 25, 15) == 250);
	/* whole pictures by time: of 64 wanted 64 goes out, not 91 (weight 11: one whole + 9 in 2 s, it expects one + 24) */
	assert(uh_usb_enc_kbps(64, 25, 5) == 224 && uh_usb_enc_kbps(64, 30, 5) == 256);
	for (uint32_t open = 9; open <= 30; open++)
		for (uint32_t want = 1; want < open; want++) {
			uint32_t told = uh_usb_enc_kbps(1000, open, want);
			int by_time = uh_usb_key_due(open, want, UH_USB_KEY_US);
			/* a second of what goes out, in ordinary pictures, when the encoder gives told / (open + 10) to each */
			double whole = by_time ? 0.5 : (double)want / open;
			double out = told * (want + whole * 10) / (open + 10);
			assert(out > 990 && out < 1001);
			assert(told >= 1000 && told <= 1000 * open / want);
		}
}

static uint32_t step_of(const char *name)
{
	uint32_t k = 0;
	assert(uh_usb_preset_parse(name, &k) == UH_USB_PRESET_STEP);
	return k;
}

static void step(const char *name, int level, uint32_t w, uint32_t h, uint32_t fps, UhUsbStream *s)
{
	uh_usb_stream_params_lim(UH_USB_PRESET_STEP, step_of(name), level, 0, 0, w, h, fps, 1, s);
}

static void test_steps(void)
{
	UhUsbStream s;
	char buf[16];
	/* the station's steps (owner 2026-12-17: 0,1 · 0,2 · 0,3 · 0,6 · 1 · 1,9 · 3,4 · 6, each editable there): the
	 * bitrate exactly, this device's frames, the picture halved below 0,6 Mbit/s */
	assert(step_of("k1024") == 1024 && step_of("k200") == 200 && step_of("k2560") == 2560 && step_of("k1229") == 1229);
	assert(uh_usb_preset_parse("k0", NULL) == -1 && uh_usb_preset_parse("k12x", NULL) == -1);
	assert(uh_usb_preset_parse("k", NULL) == -1 && uh_usb_preset_parse("k99999", NULL) == -1);
	assert(uh_usb_preset_parse("k063", NULL) == -1 && uh_usb_preset_parse("k30", NULL) == -1);
	assert(!strcmp(uh_usb_preset_name(UH_USB_PRESET_STEP, 3482, buf, sizeof(buf)), "k3482"));
	assert(step_of(uh_usb_preset_name(UH_USB_PRESET_STEP, 6144, buf, sizeof(buf))) == 6144);
	step("k100", 3, 720, 576, 25, &s);
	assert(s.kbps == 100 && s.fps == 15 && s.w == 352 && s.h == 288 && !s.paused);
	step("k300", 3, 720, 576, 25, &s);
	assert(s.kbps == 300 && s.fps == 25 && s.w == 352);
	step("k600", 3, 720, 576, 25, &s);
	assert(s.kbps == 600 && s.fps == 25 && s.w == 720 && s.h == 576);
	step("k2560", 3, 720, 576, 25, &s);
	assert(s.kbps == 2560 && s.fps == 25 && s.w == 720);
	/* a 256x192 thermal core at 9 frames: never halved, its own 9 */
	step("k100", 3, 256, 192, 9, &s);
	assert(s.kbps == 100 && s.fps == 9 && s.w == 256 && s.h == 192);
	/* by hand: the link level slows it only at 0 */
	step("k1946", 1, 720, 576, 25, &s);
	assert(!s.paused && s.kbps == 1946);
	step("k1946", 0, 720, 576, 25, &s);
	assert(!s.paused && s.fps == 5 && s.kbps == 64 && s.w == 720 && s.h == 576);
	/* a step with no bitrate: 1 Mbit/s */
	uh_usb_stream_params(UH_USB_PRESET_STEP, 3, 720, 576, 25, 1, &s);
	assert(s.kbps == UH_USB_STEP_KBPS_DEFAULT);
}

static void test_auto_limits(void)
{
	UhUsbStream s;
	/* «Авто 2» 0,1…1,2 (owner 2026-12-17): the highest on a good link, then half, a quarter with a smaller picture */
	uh_usb_stream_params_lim(UH_USB_PRESET_AUTO, 0, 3, 100, 1229, 720, 576, 25, 1, &s);
	assert(s.kbps == 1229 && s.fps == 25 && s.w == 720 && s.h == 576 && !s.paused);
	uh_usb_stream_params_lim(UH_USB_PRESET_AUTO, 0, 2, 100, 1229, 720, 576, 25, 1, &s);
	assert(s.kbps == 614 && s.w == 720);
	uh_usb_stream_params_lim(UH_USB_PRESET_AUTO, 0, 1, 100, 1229, 720, 576, 25, 1, &s);
	assert(s.kbps == 307 && s.w == 352 && s.h == 288 && s.fps == 25);
	uh_usb_stream_params_lim(UH_USB_PRESET_AUTO, 0, 0, 100, 1229, 720, 576, 25, 1, &s);
	assert(!s.paused && s.fps == 5 && s.kbps == 64 && s.w == 352 && s.h == 288); /* the size of the step above */
	/* never under the lowest; under 0,2 at most 15 frames */
	uh_usb_stream_params_lim(UH_USB_PRESET_AUTO, 0, 1, 600, 1229, 720, 576, 25, 1, &s);
	assert(s.kbps == 600);
	uh_usb_stream_params_lim(UH_USB_PRESET_AUTO, 0, 1, 100, 400, 720, 576, 25, 1, &s);
	assert(s.kbps == 100 && s.fps == 15);
	/* a thermal core keeps its size and frames */
	uh_usb_stream_params_lim(UH_USB_PRESET_AUTO, 0, 1, 100, 6144, 256, 192, 9, 1, &s);
	assert(s.kbps == 1536 && s.w == 256 && s.fps == 9);
	/* no limits (an older station) or a preset: as before */
	UhUsbStream old;
	uh_usb_stream_params_lim(UH_USB_PRESET_AUTO, 0, 3, 0, 0, 720, 576, 25, 1, &s);
	uh_usb_stream_params(UH_USB_PRESET_AUTO, 3, 720, 576, 25, 1, &old);
	assert(!memcmp(&s, &old, sizeof(s)));
	uh_usb_stream_params_lim(UH_USB_PRESET_STEP, 100, 3, 100, 1229, 720, 576, 25, 1, &s);
	assert(s.kbps == 100);
}

/* The agent's share of the channel (owner 2026-12-24: the camera on the full screen first). */
static UhUsbStream shared(int preset, uint32_t step, int level, uint32_t amax, uint32_t cap)
{
	UhUsbStream s;
	uh_usb_stream_params_lim(preset, step, level, 100, amax, 720, 576, 25, 1, &s);
	uh_usb_stream_cap(preset, cap, &s);
	return s;
}

static void test_the_agents_share(void)
{
	UhUsbStream s = shared(UH_USB_PRESET_AUTO, 0, 3, 6144, 0), whole = s;
	assert(s.kbps == 6144 && s.fps == 25);
	/* only the bitrate and the frames: a picture of another size would open the encoder anew at every swap */
	static const struct { uint32_t cap, kbps, fps; } T[] = {
		{9000, 6144, 25}, {3000, 3000, 25}, {500, 500, 25}, {199, 199, 15}, {100, 100, 15}, {64, 64, 5}};
	for (unsigned i = 0; i < sizeof(T) / sizeof(T[0]); i++) {
		s = shared(UH_USB_PRESET_AUTO, 0, 3, 6144, T[i].cap);
		assert(s.kbps == T[i].kbps && s.fps == T[i].fps && s.w == whole.w && s.h == whole.h && !s.paused);
	}
	/* the share wins over the station's lowest; the link's crawl stays; a step by hand is not touched */
	uh_usb_stream_params_lim(UH_USB_PRESET_AUTO, 0, 3, 1000, 6144, 720, 576, 25, 1, &s);
	uh_usb_stream_cap(UH_USB_PRESET_AUTO, 300, &s);
	assert(s.kbps == 300);
	s = shared(UH_USB_PRESET_AUTO, 0, 0, 6144, 3000);
	assert(s.kbps == 64 && s.fps == 5);
	s = shared(UH_USB_PRESET_STEP, 2560, 3, 6144, 300);
	assert(s.kbps == 2560 && s.fps == 25);
	/* what it can use at most: no more than the picture needs */
	assert(uh_usb_stream_full(UH_USB_PRESET_AUTO, 0, 100, 6144, 256, 192, 25) == 360);
	assert(uh_usb_stream_full(UH_USB_PRESET_AUTO, 0, 100, 6144, 256, 192, 9) == 350);
	assert(uh_usb_stream_full(UH_USB_PRESET_AUTO, 0, 100, 6144, 720, 576, 25) == 3037);
	assert(uh_usb_stream_full(UH_USB_PRESET_AUTO, 0, 100, 1229, 720, 576, 25) == 1229);
	assert(uh_usb_stream_full(UH_USB_PRESET_AUTO, 0, 1000, 6144, 256, 192, 25) == 1000);
	assert(uh_usb_stream_full(UH_USB_PRESET_AUTO, 0, 100, 6144, 640, 512, 50) == 2400); /* 50 a second: sent at 25 */
	assert(uh_usb_stream_full(UH_USB_PRESET_STEP, 4096, 100, 6144, 256, 192, 25) == 4096);
	assert(uh_usb_stream_full(UH_USB_PRESET_AUTO, 0, 0, 0, 720, 576, 25) >= 350);
}

static void test_y16(void)
{
	static uint16_t src[64 * 48];
	static uint8_t dst[64 * 48];
	uint32_t lo = 0, hi = 0;
	for (int y = 0; y < 48; y++)
		for (int x = 0; x < 64; x++)
			src[y * 64 + x] = (uint16_t)(7000 + x * 20); /* a scene 7000…8260 (14-bit raw) */
	src[0] = 16000; /* one hot pixel: does not squash the contrast */
	uh_usb_y16_to_y8(src, 64, 48, 64, dst, 64, &lo, &hi);
	assert(lo >= 7000 && lo < 7100 && hi > 8100 && hi < 8400);
	assert(dst[64 * 10 + 0] <= 30 && dst[64 * 10 + 63] >= 225); /* the scene spreads over the range */
	for (int i = 0; i < 64 * 48; i++)
		assert(dst[i] >= 16 && dst[i] <= 235);
	/* the scene warms: the range follows smoothly */
	for (int i = 0; i < 64 * 48; i++)
		src[i] = (uint16_t)(src[i] + 1000);
	uint32_t was = lo;
	uh_usb_y16_to_y8(src, 64, 48, 64, dst, 64, &lo, &hi);
	assert(lo > was && lo < was + 1000);
	/* flat picture: no division by zero */
	for (int i = 0; i < 64 * 48; i++)
		src[i] = 5000;
	lo = hi = 0;
	uh_usb_y16_to_y8(src, 64, 48, 64, dst, 64, &lo, &hi);
	assert(hi > lo);
}

/* Pictures of a device giving `src` a second, each up to `jitter` ms early or late: how many a second are taken. */
static double paced(double src, uint32_t want, int jitter)
{
	UhUsbPace p = {0, 0, 0};
	uint32_t taken = 0, seed = 7;
	for (int i = 0; i < (int)(src * 60); i++) {
		seed = seed * 1103515245u + 12345u;
		int off = jitter ? (int)((seed >> 16) % (2000u * (uint32_t)jitter)) - 1000 * jitter : 0;
		taken += (uint32_t)uh_usb_pace(&p, (uint64_t)(1000000 + i * 1e6 / src + off), want);
	}
	return taken / 60.0;
}

/* Bench 2.1.48 bug 3: 25 allowed gave 13 pictures, 17 gave 9,5. A picture a few ms early was refused and the next one
 * came a whole source picture later. */
static void test_pace(void)
{
	static const double SRC[] = {50, 30, 25, 9};
	static const uint32_t WANT[] = {25, 17, 13, 10, 5};
	for (int s = 0; s < 4; s++)
		for (int w = 0; w < 5; w++)
			for (int j = 0; j <= 6; j += 2) {
				double should = WANT[w] < SRC[s] ? WANT[w] : SRC[s], got = paced(SRC[s], WANT[w], j);
				if (got < should * 0.96 || got > should * 1.05)
					printf("src %.0f want %u jitter %d: %.1f\n", SRC[s], WANT[w], j, got);
				assert(got >= should * 0.96 && got <= should * 1.05);
			}
	/* a silence is not made up for with a burst, a clock set back does not stop the pictures */
	UhUsbPace p = {0, 0, 0};
	uint64_t t = 1000000;
	int n = 0;
	for (int i = 0; i < 50; i++, t += 20000)
		(void)uh_usb_pace(&p, t, 10);
	t += 5000000;
	for (int i = 0; i < 50; i++, t += 20000)
		n += uh_usb_pace(&p, t, 10);
	assert(n >= 10 && n <= 11);
	assert(uh_usb_pace(&p, 5, 10));
	assert(uh_usb_pace(&p, 6, 0)); /* no limit */
}

/* bench 2.1.49: 747 new bitrates in 43 min, each one a whole picture. Only a real step is told to the encoder. */
static void test_rate_step(void)
{
	const uint64_t gap = 5000000, long_ago = 60000000;
	assert(!uh_usb_rate_step(400, 400, long_ago, gap));
	/* fewer pictures (25 -> 22 of 25): 454 instead of 400, the stream is only a little thinner: left alone */
	assert(!uh_usb_rate_step(400, 454, long_ago, gap));
	assert(!uh_usb_rate_step(400, 499, long_ago, gap));
	assert(uh_usb_rate_step(400, 500, long_ago, gap)); /* a quarter: told… */
	assert(!uh_usb_rate_step(400, 800, gap - 1, gap)); /* …but not twice within the gap */
	assert(uh_usb_rate_step(400, 800, gap, gap));
	/* more pictures again: the stream would be over what the link was promised: from a tenth, at once */
	assert(!uh_usb_rate_step(800, 730, 0, gap));
	assert(uh_usb_rate_step(800, 720, 0, gap));
	assert(uh_usb_rate_step(800, 400, 0, gap));
	assert(uh_usb_rate_step(0, 400, 0, gap)); /* nothing set yet */
	{
		/* a number of pictures that wobbles by one or two (22…25 of 25, by the second): the stream is at most an
		 * eighth thinner than it may be, and the encoder is left in peace; 2.1.49 told it every change */
		uint32_t have = 400, told = 0, told_old = 0, old_have = 400;
		uint64_t at = 0, old_at = 0;
		unsigned seed = 3;
		for (uint64_t t = 0; t < 2580; t++) {
			uint32_t fps, need;
			seed = seed * 1103515245u + 12345u;
			fps = 22 + (seed >> 16) % 4;
			need = 400 * 25 / fps;
			if (uh_usb_rate_step(have, need, (t - at) * 1000000, gap)) {
				have = need;
				at = t;
				told++;
			}
			if (need != old_have && (need < old_have || (t - old_at) * 1000000 >= gap)) { /* 2.1.49 */
				old_have = need;
				old_at = t;
				told_old++;
			}
		}
		printf("pictures wobbling 22-25 a second: %u new bitrates in 43 min (2.1.49: %u)\n", told, told_old);
		assert(told == 0 && told_old > 300);
	}
}

int main(void)
{
	test_pace();
	test_rate_step();
	test_grabber();
	test_capture_cards();
	test_pick();
	test_infiray_stacked();
	test_y16_only_thermal();
	test_webcam_and_unsupported();
	test_mjpg_only();
	test_formats_text();
	test_presets();
	test_auto_yields_first();
	test_steps();
	test_auto_limits();
	test_the_agents_share();
	test_y16();
	puts("uh_usbdev: all passed");
	return 0;
}
