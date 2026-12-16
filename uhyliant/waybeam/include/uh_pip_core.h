#ifndef UH_PIP_CORE_H
#define UH_PIP_CORE_H

/*
 * FPV Uhyliant picture-in-picture: the parts without hardware (host-tested in our CI).
 *
 * One video stream composed on the camera (owner, 2026-12-07): the main camera plus a USB (UVC) camera, the small
 * picture in the top-right corner. The station switches it on/off, swaps the two and sets the small picture's size.
 */

#include <stddef.h>
#include <stdint.h>

#define UH_PIP_SIZE_MIN 15     /* % of the frame's width */
#define UH_PIP_SIZE_MAX 50
#define UH_PIP_SIZE_DEFAULT 30
#define UH_PIP_ALIGN_X 16      /* MI_RGN on Infinity6E: x and width in steps of 16 px, y and height of 2 */
#define UH_PIP_ALIGN_Y 2
#define UH_PIP_BORDER 2        /* px of a light frame around the small picture */

typedef struct {
	int enabled; /* the small picture is shown (when a USB camera is there) */
	int swap;    /* 1 = the USB camera is the big picture, the main camera the small one */
	int size;    /* the small picture's width in % of the frame (UH_PIP_SIZE_MIN..MAX) */
} UhPipSettings;

typedef struct {
	uint32_t x, y, w, h;
} UhRect;

typedef struct {
	int present;     /* a V4L2 capture device is there */
	int supported;   /* it gives a format we compose (YUYV / UYVY / NV12) */
	char name[33];   /* the device's own name (VIDIOC_QUERYCAP card) */
	char format[5];  /* "YUYV", "UYVY", "NV12", "MJPG", ... */
	uint32_t width, height, fps;
} UhPipUsb;

typedef struct {
	UhPipSettings set;
	UhPipUsb usb;
	int active;      /* the small picture is composed into the stream now */
	double fps;      /* composed pictures per second */
	double src_fps;  /* pictures per second the USB camera really delivers */
	double ms;       /* one composed picture's CPU time, ms (average) */
	char error[64];  /* why it is not active, "" = no problem */
} UhPipStatus;

void uh_pip_defaults(UhPipSettings *s);
/* Clamp to the allowed values. */
void uh_pip_sanitize(UhPipSettings *s);

/* The small picture's place: top-right corner with a margin, width = size % of the frame, height by the source's
 * aspect (src_w:src_h), aligned for MI_RGN, never more than half the frame high. */
UhRect uh_pip_small_rect(uint32_t frame_w, uint32_t frame_h, uint32_t size_pct, uint32_t src_w, uint32_t src_h);
/* The biggest rect of the source's aspect centred in the frame (the USB camera as the big picture). */
UhRect uh_pip_fit_rect(uint32_t frame_w, uint32_t frame_h, uint32_t src_w, uint32_t src_h);

/* "enabled=1&swap=0&size=30" (any subset, any order) onto *s. Returns 1 when something changed, 0 when not,
 * -1 on a bad key or value (err says which; *s unchanged then). */
int uh_pip_apply_query(const char *query, UhPipSettings *s, char *err, size_t errlen);

/* /etc/uhpip.conf: "enabled=1\nswap=0\nsize=30\n". load: 0 when read (missing keys keep defaults), -1 none. */
int uh_pip_settings_load(const char *path, UhPipSettings *s);
int uh_pip_settings_save(const char *path, const UhPipSettings *s);

/* The status answer (compact JSON, under the agent's 600-byte bridge limit). Returns the length or -1. */
int uh_pip_status_json(char *buf, size_t n, const UhPipStatus *st);

/* Pixels: nearest-neighbour scale of a source picture into a dw x dh ARGB1555 area (opaque) at dst. */
void uh_pip_yuyv_to_argb1555(const uint8_t *src, uint32_t sw, uint32_t sh, uint32_t sstride, int uyvy,
	uint8_t *dst, uint32_t dstride, uint32_t dw, uint32_t dh);
void uh_pip_nv12_to_argb1555(const uint8_t *y, const uint8_t *uv, uint32_t sw, uint32_t sh, uint32_t ystride,
	uint32_t uvstride, uint8_t *dst, uint32_t dstride, uint32_t dw, uint32_t dh);
/* Fill a rect of an ARGB1555 canvas with one colour; the frame: a border of `px` around the rect. */
void uh_pip_fill_argb1555(uint8_t *dst, uint32_t dstride, UhRect r, uint16_t colour);
void uh_pip_frame_argb1555(uint8_t *dst, uint32_t dstride, UhRect r, uint32_t px, uint16_t colour);

#define UH_PIP_BLACK 0x8000u   /* opaque black */
#define UH_PIP_FRAME 0xEF7Bu   /* opaque light grey */
#define UH_PIP_CLEAR 0x0000u   /* transparent */

uint16_t uh_pip_yuv_to_argb1555(int y, int u, int v);

#endif /* UH_PIP_CORE_H */
