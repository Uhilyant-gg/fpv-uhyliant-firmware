#ifndef UH_USBDEV_H
#define UH_USBDEV_H

/*
 * FPV Uhyliant: any USB video device as the camera's second stream (owner 2026-12-16: «в юсб може бути звичайна
 * денна аналогова камера чи цифровий тепловізор»). The parts without hardware (host-tested in our CI):
 *
 *  - what the device is (uh_usb_classify): an analogue grabber (MacroSilicon / EasyCap: it cannot tell a thermal
 *    core from a day camera), a digital USB thermal camera (InfiRay / Topdon / HIKMICRO / PureThermal type cores:
 *    Y16 or YUYV at 160x120 … 640x512, sometimes the picture and its temperature rows stacked in one frame), or any
 *    other UVC camera; by USB VID:PID first, then by what it offers;
 *  - which of its formats is taken: raw pictures into the camera's hardware H.265 encoder (YUYV / NV12 / UYVY, then
 *    Y16 / GREY made 8-bit with auto contrast). A device with no raw format we take: its MJPG, decoded on the
 *    camera's CPU (owner 2026-12-22; uh_mjpeg_core.h: as many pictures as the CPU can spare). H.264 only: «не
 *    підтримується» with the reason;
 *  - the second stream's quality (uh_usb_stream_params): the station's preset «Авто / Мінімум / Баланс / Максимум»
 *    scaled to the device's own resolution, and the agent's link level (owner decision A: on a weak link the second
 *    stream gives way FIRST: bitrate, then a smaller picture, then UH_USB_CRAWL_FPS frames a second, never none
 *    (owner 2026-12-24: «замість паузи сповільнити»); back by itself when the link recovers);
 *  - Y16 → 8-bit luma with auto contrast (2 %…98 % of a sampled histogram, smoothed so it does not flicker).
 */

#include <stddef.h>
#include <stdint.h>

#define UH_USB_FMT_MAX 8
#define UH_USB_SIZE_MAX 12

/* V4L2 fourccs (as <linux/videodev2.h>; repeated here so the host tests need no kernel headers). */
#define UH_FCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define UH_FCC_YUYV UH_FCC('Y', 'U', 'Y', 'V')
#define UH_FCC_UYVY UH_FCC('U', 'Y', 'V', 'Y')
#define UH_FCC_NV12 UH_FCC('N', 'V', '1', '2')
#define UH_FCC_Y16 UH_FCC('Y', '1', '6', ' ')
#define UH_FCC_GREY UH_FCC('G', 'R', 'E', 'Y')
#define UH_FCC_MJPG UH_FCC('M', 'J', 'P', 'G')
#define UH_FCC_H264 UH_FCC('H', '2', '6', '4')

typedef struct {
	uint32_t w, h, fps; /* fps: the most this size gives (0 = not told) */
} UhUsbSize;

typedef struct {
	uint32_t fourcc;
	int nsizes;
	UhUsbSize sizes[UH_USB_SIZE_MAX];
} UhUsbFormat;

typedef struct {
	uint16_t vid, pid;  /* 0 = not known */
	char card[33];      /* VIDIOC_QUERYCAP card */
	int nformats;
	UhUsbFormat formats[UH_USB_FMT_MAX];
} UhUsbInfo;

enum { UH_USB_GRABBER = 1, UH_USB_THERMAL = 2, UH_USB_CAMERA = 3 };

typedef struct {
	int kind;            /* UH_USB_GRABBER / THERMAL / CAMERA */
	int supported;       /* a format we take */
	char reason[16];     /* why not: "h264", "format", "mjpeg" (MJPG, but no size we take), "" */
	uint32_t fourcc;     /* the chosen format */
	uint32_t w, h, fps;  /* the chosen size (as the device sends it) and the frames asked for */
	uint32_t image_h;    /* rows of the picture itself (stacked picture + temperature rows: less than h) */
	int crop_bands;      /* analogue grabbers: their black bands are cut off */
	int half;            /* MJPG too big for the CPU at its full size: always decoded at half the width and height */
} UhUsbChoice;

/* What the device is and which of its formats/sizes is taken. */
void uh_usb_classify(const UhUsbInfo *in, UhUsbChoice *out);
/* The picture's own rows in a frame of w x h as the device really sends it (a thermal core's stacked frame: without its
 * temperature rows; anything else: h). For a stream that runs at another size than the one that would be chosen now. */
uint32_t uh_usb_image_rows(int kind, uint32_t w, uint32_t h);
/* Which of the n plugged in devices is used: the pilot's choice (want, "vvvv:pppp") while it is there, else the first
 * one that gives a picture we take, else the first one (the station says why not). -1 = none. */
typedef struct {
	char id[10];
	int supported;
} UhUsbSeen;
int uh_usb_pick(const UhUsbSeen *d, int n, const char *want);
/* The biggest MJPG picture decoded at its full size: 720x576 (a digital thermal core's 640x512 is under it). */
#define UH_USB_MJPG_FULL_PX (720u * 576u)
/* Everything the device offers in a few words, "MJPG 640x512@50 384x288@25; H264 …" (n bytes at most, whole words):
 * what a device not seen before gives is read in the camera's log and at the station (32c9:2004: nobody knew). */
void uh_usb_formats_text(const UhUsbInfo *in, char *buf, size_t n);
/* "grabber", "thermal", "camera" (the station names it in plain words). */
const char *uh_usb_kind_name(int kind);

/* The second stream's quality. */
enum { UH_USB_PRESET_AUTO = 0, UH_USB_PRESET_MIN = 1, UH_USB_PRESET_BAL = 2, UH_USB_PRESET_MAX = 3 };
/* A step of the station's one set of presets (owner 2026-12-17: «Авто 1 · Авто 2 · 0,1 · 0,2 · 0,3 · 0,6 · 1 · 1,9 ·
 * 3,4 · 6 Мбіт/с», each step's bitrate editable at the station): "k<kbit/s>" (as the encoder counts them, 1024 bits),
 * any UH_USB_AUTO_KBPS_MIN…MAX; the picture and the frames follow this device (uh_usb_stream_params_lim). The status
 * says "anyKbps":true. An older station's k1200 / k2560 / k4096 are steps like any other. */
#define UH_USB_PRESET_STEP 4
#define UH_USB_PRESET_LAST UH_USB_PRESET_STEP
#define UH_USB_STEP_KBPS_DEFAULT 1024
#define UH_USB_LEVEL_TOP 3 /* the agent's link level: 3 the preset's full, 2 less bitrate, 1 a smaller picture, 0 the crawl */
/* Level 0 (a very bad link, or no station heard): never a pause (owner 2026-12-24). So few pictures and so little bitrate
 * (the encoder's floor) that the main video loses nothing: the agent keeps the whole budget camera 2 has at its full
 * level out of the main video's bitrate at every level. The first picture after an outage is there with the main video's. */
#define UH_USB_CRAWL_FPS 5
#define UH_USB_CRAWL_KBPS 64

typedef struct {
	int paused;          /* no pictures now: the chip is overheated (uh_pip.c; never the link, never the processor) */
	uint32_t w, h;       /* the encoder's picture (the device's own, halved for «Мінімум» when it is big) */
	uint32_t fps;        /* pictures given to the encoder each second */
	uint32_t kbps;       /* the stream's bitrate */
} UhUsbStream;

/* src_w x src_h at src_fps: the device's picture (black bands already cut off); can_scale: the hardware scaler is
 * there (else the encoder takes the device's own size). */
void uh_usb_stream_params(int preset, int level, uint32_t src_w, uint32_t src_h, uint32_t src_fps, int can_scale,
	UhUsbStream *out);
/* The same with what the station sets (owner 2026-12-17): a step's bitrate (UH_USB_PRESET_STEP, step_kbps) and
 * «Авто»'s limits («Авто 1» / «Авто 2», each its own lowest and highest, kbit/s): «Авто» with amax > 0 runs between
 * them — the highest on a good link, then half, then a quarter and a smaller picture (never under amin), then the crawl;
 * the device's frames kept. amax 0 = the firmware's own «Авто». */
#define UH_USB_AUTO_KBPS_MIN 64
#define UH_USB_AUTO_KBPS_MAX 20000
void uh_usb_stream_params_lim(int preset, uint32_t step_kbps, int level, uint32_t amin, uint32_t amax, uint32_t src_w,
	uint32_t src_h, uint32_t src_fps, int can_scale, UhUsbStream *out);
/* The agent's share of the channel (cap, kbit/s; 0 = none) onto «Авто»'s stream *s: only its bitrate and frames, never the
 * picture's size, so a new share never opens the encoder anew. A share of UH_USB_CRAWL_KBPS is the crawl. A step chosen
 * by hand is not touched. */
void uh_usb_stream_cap(int preset, uint32_t cap, UhUsbStream *s);
/* What camera 2 can use at its best, kbit/s: a step's bitrate; «Авто»: its highest, but no more than this picture needs
 * (a 256x192 thermal has no use for megabits: the rest is the main video's). */
uint32_t uh_usb_stream_full(int preset, uint32_t step_kbps, uint32_t amin, uint32_t amax, uint32_t src_w, uint32_t src_h,
	uint32_t src_fps);
/* "auto", "min", "bal", "max" ↔ UH_USB_PRESET_*, "k<kbit/s>" → UH_USB_PRESET_STEP with *kbps (may be NULL); -1 for
 * anything else. */
int uh_usb_preset_parse(const char *v, uint32_t *kbps);
/* The preset's name ("k<kbit/s>" for a step, written into buf). */
const char *uh_usb_preset_name(int preset, uint32_t kbps, char *buf, size_t n);

/* Which of the device's pictures go on when fewer are wanted than it gives. By a schedule (one every 1/want_fps s, the
 * picture nearest to each moment), not by the time since the last one: a picture 3 ms early used to be refused and the
 * next came a whole source picture later, so 25 wanted gave ~17 (bench 2.1.48 bug 3). Start with zeros. */
typedef struct {
	uint64_t due, last; /* us */
	uint32_t gap;       /* the device's own time between pictures, us, smoothed */
} UhUsbPace;
/* 1 = this picture (its own time) goes on; want_fps 0 = every one. */
int uh_usb_pace(UhUsbPace *p, uint64_t pts_us, uint32_t want_fps);

/* The encoder is told a new bitrate only because the number of pictures changed (it spreads its bits over the rate it
 * was opened for): have = what it runs at, need = what the pictures coming now would need, kbit/s; since_us = since it
 * was last told, gap_us = the least time between two raises. Every new bitrate makes the encoder begin with a whole
 * picture (bench 2.1.48, 2.1.49: one every 3,5 s was the jerking), so only a real step: down (more pictures come, the
 * stream would go over what the link was promised) from a tenth, at once; up (fewer pictures, the stream is only
 * thinner than it may be) from a quarter, and not sooner than gap_us after the last change. 1 = tell it. */
#define UH_USB_RATE_DOWN_PCT 10
#define UH_USB_RATE_UP_PCT 25
int uh_usb_rate_step(uint32_t have, uint32_t need, uint64_t since_us, uint64_t gap_us);
/* A whole picture (the only place a decoder can begin at, or heal after a loss) is due: the encoder makes one every
 * open_fps pictures = a second at its full rate, but every 5 s at 5 a second. since_us = since the last one. */
#define UH_USB_KEY_US 2000000u
int uh_usb_key_due(uint32_t open_fps, uint32_t want_fps, uint64_t since_us);
/* The bitrate the encoder is told, so that want_kbps really goes out when want_fps pictures a second come and it was
 * opened for open_fps (CBR spreads its bits over the pictures it expects, one of them whole every open_fps). When whole
 * ones are asked by time (uh_usb_key_due) there are more of them than it counts on, and a whole one weighs about
 * UH_USB_KEY_WEIGHT ordinary ones (bench 2.1.53: 91 kbit/s went out for 64 wanted at 5 of 25 = 10.7; 85-104 on
 * 2.1.54-rc3): they are taken off. Only at the crawl, where it was measured: at a higher bitrate (the processor or the
 * heat took the pictures) a whole one probably weighs less (not measured), and the picture would only get softer. */
#define UH_USB_KEY_WEIGHT 11
uint32_t uh_usb_enc_kbps(uint32_t want_kbps, uint32_t open_fps, uint32_t want_fps);

/* Y16 (little endian, any bit depth) → 8-bit luma 16…235 with auto contrast. *lo / *hi carry the range between
 * frames (start them at 0 / 0): they follow the picture smoothly. */
void uh_usb_y16_to_y8(const uint16_t *src, uint32_t w, uint32_t h, uint32_t stride_px, uint8_t *dst,
	uint32_t dstride, uint32_t *lo, uint32_t *hi);

#endif /* UH_USBDEV_H */
