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
	add(&in, UH_FCC_MJPG, mjpg, 1);
	uh_usb_classify(&in, &c);
	assert(!c.supported && !strcmp(c.reason, "mjpeg"));
	memset(&in, 0, sizeof(in));
	add(&in, UH_FCC_H264, mjpg, 1);
	uh_usb_classify(&in, &c);
	assert(!c.supported && !strcmp(c.reason, "h264"));
	memset(&in, 0, sizeof(in));
	uh_usb_classify(&in, &c);
	assert(!c.supported && !strcmp(c.reason, "format"));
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
	assert(uh_usb_preset_parse("bal") == UH_USB_PRESET_BAL && uh_usb_preset_parse("x") == -1);
	assert(!strcmp(uh_usb_preset_name(UH_USB_PRESET_AUTO), "auto"));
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
	uh_usb_stream_params(UH_USB_PRESET_AUTO, 0, 720, 576, 25, 1, &s); /* then a pause */
	assert(s.paused);
	/* a preset chosen by hand stays, paused only on a very bad link */
	uh_usb_stream_params(UH_USB_PRESET_MAX, 1, 720, 576, 25, 1, &s);
	assert(!s.paused && s.kbps == 1000);
	uh_usb_stream_params(UH_USB_PRESET_MAX, 0, 720, 576, 25, 1, &s);
	assert(s.paused);
}

static void test_ladder(void)
{
	UhUsbStream s;
	/* the station's ladder (owner 2026-12-17: 0,1 · 0,2 · 0,3 · 0,6 · 1 · 1,9 · 3,4 · 6): the bitrate as it is, this
	 * device's frames, the picture halved below 0,6 Mbit/s */
	assert(uh_usb_preset_parse("k1024") == UH_USB_PRESET_LADDER + 4 && uh_usb_preset_parse("k200") == UH_USB_PRESET_LADDER + 1);
	/* an older station's steps: the nearest */
	assert(uh_usb_preset_parse("k1200") == UH_USB_PRESET_LADDER + 4 && uh_usb_preset_parse("k2560") == UH_USB_PRESET_LADDER + 5);
	assert(uh_usb_preset_parse("k4096") == UH_USB_PRESET_LADDER + 6 && uh_usb_preset_parse("k1000") == UH_USB_PRESET_LADDER + 4);
	assert(uh_usb_preset_parse("k0") == -1 && uh_usb_preset_parse("k12x") == -1 && uh_usb_preset_parse("k") == -1);
	assert(uh_usb_preset_parse("k99999") == -1 && uh_usb_preset_parse("k063") == -1);
	for (int i = UH_USB_PRESET_LADDER; i <= UH_USB_PRESET_LAST; i++)
		assert(uh_usb_preset_parse(uh_usb_preset_name(i)) == i);
	assert(!strcmp(uh_usb_preset_name(UH_USB_PRESET_LADDER + 6), "k3482"));
	assert(!strcmp(uh_usb_preset_name(UH_USB_PRESET_LADDER), "k100"));
	assert(!strcmp(uh_usb_preset_name(UH_USB_PRESET_LAST), "k6144"));
	assert(uh_usb_preset_parse(uh_usb_preset_name(UH_USB_PRESET_LAST)) == UH_USB_PRESET_LAST);
	uh_usb_stream_params(uh_usb_preset_parse("k100"), 3, 720, 576, 25, 1, &s);
	assert(s.kbps == 100 && s.fps == 15 && s.w == 352 && s.h == 288 && !s.paused);
	uh_usb_stream_params(uh_usb_preset_parse("k300"), 3, 720, 576, 25, 1, &s);
	assert(s.kbps == 300 && s.fps == 25 && s.w == 352);
	uh_usb_stream_params(uh_usb_preset_parse("k600"), 3, 720, 576, 25, 1, &s);
	assert(s.kbps == 600 && s.fps == 25 && s.w == 720 && s.h == 576);
	uh_usb_stream_params(uh_usb_preset_parse("k6144"), 3, 720, 576, 25, 1, &s);
	assert(s.kbps == 6144 && s.fps == 25 && s.w == 720);
	/* a 256x192 thermal core at 9 frames: never halved, its own 9 */
	uh_usb_stream_params(uh_usb_preset_parse("k100"), 3, 256, 192, 9, 1, &s);
	assert(s.kbps == 100 && s.fps == 9 && s.w == 256 && s.h == 192);
	/* by hand: the link level pauses it only at 0 */
	uh_usb_stream_params(uh_usb_preset_parse("k1946"), 1, 720, 576, 25, 1, &s);
	assert(!s.paused && s.kbps == 1946);
	uh_usb_stream_params(uh_usb_preset_parse("k1946"), 0, 720, 576, 25, 1, &s);
	assert(s.paused);
}

static void test_auto_limits(void)
{
	UhUsbStream s;
	/* «Авто 2» 0,1…1,2 (owner 2026-12-17): the highest on a good link, then half, a quarter with a smaller picture */
	uh_usb_stream_params_lim(UH_USB_PRESET_AUTO, 3, 100, 1229, 720, 576, 25, 1, &s);
	assert(s.kbps == 1229 && s.fps == 25 && s.w == 720 && s.h == 576 && !s.paused);
	uh_usb_stream_params_lim(UH_USB_PRESET_AUTO, 2, 100, 1229, 720, 576, 25, 1, &s);
	assert(s.kbps == 614 && s.w == 720);
	uh_usb_stream_params_lim(UH_USB_PRESET_AUTO, 1, 100, 1229, 720, 576, 25, 1, &s);
	assert(s.kbps == 307 && s.w == 352 && s.h == 288 && s.fps == 25);
	uh_usb_stream_params_lim(UH_USB_PRESET_AUTO, 0, 100, 1229, 720, 576, 25, 1, &s);
	assert(s.paused);
	/* never under the lowest; under 0,2 at most 15 frames */
	uh_usb_stream_params_lim(UH_USB_PRESET_AUTO, 1, 600, 1229, 720, 576, 25, 1, &s);
	assert(s.kbps == 600);
	uh_usb_stream_params_lim(UH_USB_PRESET_AUTO, 1, 100, 400, 720, 576, 25, 1, &s);
	assert(s.kbps == 100 && s.fps == 15);
	/* a thermal core keeps its size and frames */
	uh_usb_stream_params_lim(UH_USB_PRESET_AUTO, 1, 100, 6144, 256, 192, 9, 1, &s);
	assert(s.kbps == 1536 && s.w == 256 && s.fps == 9);
	/* no limits (an older station) or a preset: as before */
	UhUsbStream old;
	uh_usb_stream_params_lim(UH_USB_PRESET_AUTO, 3, 0, 0, 720, 576, 25, 1, &s);
	uh_usb_stream_params(UH_USB_PRESET_AUTO, 3, 720, 576, 25, 1, &old);
	assert(!memcmp(&s, &old, sizeof(s)));
	uh_usb_stream_params_lim(UH_USB_PRESET_LADDER, 3, 100, 1229, 720, 576, 25, 1, &s);
	assert(s.kbps == 100);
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

int main(void)
{
	test_grabber();
	test_infiray_stacked();
	test_y16_only_thermal();
	test_webcam_and_unsupported();
	test_presets();
	test_auto_yields_first();
	test_ladder();
	test_auto_limits();
	test_y16();
	puts("uh_usbdev: all passed");
	return 0;
}
