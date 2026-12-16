#ifndef UH_PIP_CORE_H
#define UH_PIP_CORE_H

/*
 * FPV Uhyliant picture-in-picture: the parts without hardware (host-tested in our CI).
 *
 * One video stream composed on the camera (owner, 2026-12-07): the main camera plus a USB (UVC) camera, the small
 * picture in a corner (top-right by default). The station switches it on/off, swaps the two («тепловізор на весь
 * екран»), sets the small picture's size and its corner (owner 2026-12-16, E3822A's thermal core).
 */

#include <stddef.h>
#include <stdint.h>

#define UH_PIP_SIZE_MIN 15     /* % of the frame's width */
#define UH_PIP_SIZE_MAX 50
#define UH_PIP_SIZE_DEFAULT 30
#define UH_PIP_ALIGN_X 16      /* MI_RGN on Infinity6E: x and width in steps of 16 px, y and height of 2 */
#define UH_PIP_ALIGN_Y 2
#define UH_PIP_BORDER 2        /* px of a light frame around the small picture */

/* The small picture's corner. */
enum { UH_PIP_TL = 0, UH_PIP_TR = 1, UH_PIP_BL = 2, UH_PIP_BR = 3 };
#define UH_PIP_CORNER_DEFAULT UH_PIP_TR

typedef struct {
	int enabled; /* the small picture is shown (when a USB camera is there) */
	int swap;    /* 1 = the USB camera is the big picture, the main camera the small one */
	int size;    /* the small picture's width in % of the frame (UH_PIP_SIZE_MIN..MAX) */
	int corner;  /* UH_PIP_TL / TR / BL / BR: where the small picture sits (the main camera's too when swapped) */
	int stream;  /* the station takes the USB picture as its OWN stream (uh_thermal.h); not saved: a station that
	              * never asks (an older one) gets the picture composed into the video */
	int preset;  /* the own stream's quality: UH_USB_PRESET_AUTO / MIN / BAL / MAX (uh_usbdev.h); saved */
	char dev[10];/* the USB video device the station chose ("vvvv:pppp"; "" = the first one that works); saved */
	int level;   /* the agent's link level 0..3 (owner decision A: the own stream gives way first); not saved */
	int pdelta;  /* the own stream's port = the video's port + pdelta (1; the station's router may map it
	              * elsewhere); not saved */
	int hold;    /* the station is not flying (owner 2026-12-16, «Автоперевірка 2.1.31»): the USB picture is not
	              * read, encoded, sent or composed; the device and every setting stay. Not saved: 0 at start */
} UhPipSettings;

typedef struct {
	uint32_t x, y, w, h;
} UhRect;

/* One USB video device the camera sees (the station lists them in «USB-пристрої»). */
#define UH_PIP_DEVS 4
typedef struct {
	char id[10];     /* "vvvv:pppp" (USB vendor:product), "" = not known */
	char name[25];
	int kind;        /* UH_USB_GRABBER / THERMAL / CAMERA */
	int supported;
	char reason[8];  /* why not: "mjpeg", "h264", "format" */
	char format[5];
	uint32_t width, height, fps;
} UhPipDev;

typedef struct {
	int present;     /* a V4L2 capture device is there */
	int supported;   /* it gives a format we compose (YUYV / UYVY / NV12) */
	char name[33];   /* the device's own name (VIDIOC_QUERYCAP card) */
	char format[5];  /* "YUYV", "UYVY", "NV12", "MJPG", ... */
	uint32_t width, height, fps;
	int kind;        /* UH_USB_GRABBER / THERMAL / CAMERA */
	char id[10];     /* "vvvv:pppp" */
} UhPipUsb;

typedef struct {
	UhPipSettings set;
	UhPipUsb usb;
	int active;      /* the small picture is composed into the stream now */
	double fps;      /* composed pictures per second */
	double src_fps;  /* pictures per second the USB camera really delivers */
	double ms;       /* one composed picture's CPU time, ms (average) */
	UhRect crop;     /* the part of the USB picture shown (analogue black bands cut off); w = 0: not known yet */
	char error[64];  /* why it is not active, "" = no problem */
	int stream_on;            /* the USB picture goes as its own stream now (nothing composed) */
	char stream_error[24];    /* why the own stream could not start ("" = none): composed meanwhile */
	uint32_t stream_kbps;     /* its encoder's bitrate */
	double stream_fps, stream_kbps_real, stream_ms;
	uint32_t stream_errors;   /* pictures the encoder did not take */
	uint32_t stream_w, stream_h, stream_fps_set; /* the own stream's picture and frames (its preset, the link) */
	int stream_paused;        /* the link is very bad: no pictures now (the main video keeps all of it) */
	int ndevs;
	UhPipDev devs[UH_PIP_DEVS];
} UhPipStatus;

void uh_pip_defaults(UhPipSettings *s);
/* Clamp to the allowed values. */
void uh_pip_sanitize(UhPipSettings *s);

/* The small picture's place: flush in `corner` (no gap to the edges), width = size % of the frame, height by the source's aspect
 * (src_w:src_h), aligned for MI_RGN, never more than half the frame high. */
UhRect uh_pip_small_rect(uint32_t frame_w, uint32_t frame_h, uint32_t size_pct, uint32_t src_w, uint32_t src_h,
	int corner);
/* "tl", "tr", "bl", "br" ↔ UH_PIP_TL...; -1 / "tr" for anything else. */
int uh_pip_corner_parse(const char *v);
const char *uh_pip_corner_name(int corner);
/* «Тепловізор на весь екран»: the source's aspect, UH_PIP_FULL_PCT of the frame at most, centred, aligned for MI_RGN
 * (a whole-frame overlay is not shown on the SSC30KQ: E3822A, 2026-12-16). */
#define UH_PIP_FULL_PCT 90
UhRect uh_pip_full_rect(uint32_t frame_w, uint32_t frame_h, uint32_t src_w, uint32_t src_h);
/* The biggest rect of the source's aspect centred in the frame. */
UhRect uh_pip_fit_rect(uint32_t frame_w, uint32_t frame_h, uint32_t src_w, uint32_t src_h);

/* "enabled=1&swap=0&size=30&corner=tr" (any subset, any order) onto *s. Returns 1 when something changed, 0 when not,
 * -1 on a bad key or value (err says which; *s unchanged then). */
int uh_pip_apply_query(const char *query, UhPipSettings *s, char *err, size_t errlen);

/* /etc/uhpip.conf: "enabled=1\nswap=0\nsize=30\ncorner=tr\n" (an older file without corner: top-right). load: 0 when read (missing keys keep defaults), -1 none. */
int uh_pip_settings_load(const char *path, UhPipSettings *s);
int uh_pip_settings_save(const char *path, const UhPipSettings *s);

/* The status answer (compact JSON, under the agent's 1400-byte bridge limit). Returns the length or -1. */
int uh_pip_status_json(char *buf, size_t n, const UhPipStatus *st);

/* Pixels: nearest-neighbour scale of a source picture into a dw x dh ARGB1555 area (opaque) at dst. */
void uh_pip_yuyv_to_argb1555(const uint8_t *src, uint32_t sw, uint32_t sh, uint32_t sstride, int uyvy,
	uint8_t *dst, uint32_t dstride, uint32_t dw, uint32_t dh);
void uh_pip_nv12_to_argb1555(const uint8_t *y, const uint8_t *uv, uint32_t sw, uint32_t sh, uint32_t ystride,
	uint32_t uvstride, uint8_t *dst, uint32_t dstride, uint32_t dw, uint32_t dh);
/* Analogue grabbers (a thermal camera over PAL/NTSC) put black bands around the picture. The picture part of one
 * YUYV/UYVY frame: from each edge, rows/columns that are black (nearly every sampled luma at most UH_PIP_BAND_Y)
 * are cut off, at most 1/8 of the size per side; x and w even (a YUYV pair). A frame black all over (a grabber's
 * first frames, no signal) tells nothing: w = h = 0. Black is luma 16; the dark of a scene stays above 28. */
#define UH_PIP_BAND_Y 28
UhRect uh_pip_yuyv_active(const uint8_t *src, uint32_t w, uint32_t h, uint32_t stride, int uyvy);
/* The same for NV12 (luma plane only). */
UhRect uh_pip_nv12_active(const uint8_t *y, uint32_t w, uint32_t h, uint32_t stride);
/* Bands are the grabber's own and do not move: the crop kept is the smallest seen (a dark edge of the scene may
 * look like a band for a while). `kept` w = 0 = nothing seen yet. */
UhRect uh_pip_crop_merge(UhRect kept, UhRect seen);
/* The aspect a w x h crop of a src_w x src_h picture is shown at, as aw:ah. Analogue frames (720 wide, 576 or
 * 480 high) have non-square pixels: PAL 16:15, NTSC 8:9 (4:3 on screen for the whole frame). */
void uh_pip_display_aspect(uint32_t src_w, uint32_t src_h, UhRect crop, uint32_t *aw, uint32_t *ah);

/* Fill a rect of an ARGB1555 canvas with one colour; the frame: a border of `px` around the rect. */
void uh_pip_fill_argb1555(uint8_t *dst, uint32_t dstride, UhRect r, uint16_t colour);
void uh_pip_frame_argb1555(uint8_t *dst, uint32_t dstride, UhRect r, uint32_t px, uint16_t colour);

#define UH_PIP_BLACK 0x8000u   /* opaque black */
#define UH_PIP_FRAME 0xEF7Bu   /* opaque light grey */
#define UH_PIP_CLEAR 0x0000u   /* transparent */

uint16_t uh_pip_yuv_to_argb1555(int y, int u, int v);

#endif /* UH_PIP_CORE_H */
