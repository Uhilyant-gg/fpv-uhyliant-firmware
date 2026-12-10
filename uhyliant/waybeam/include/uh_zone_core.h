#ifndef UH_ZONE_CORE_H
#define UH_ZONE_CORE_H

/*
 * FPV Uhyliant «Зона» on the camera: the parts without hardware (host-tested in our CI).
 *
 * Owner, 2026-12-10: the camera itself crops the chosen ground from the sensor at full resolution and composes it as
 * a window INTO the main video, like the USB picture-in-picture: one stream, so the zone is in the recording and the
 * broadcast too. The station chooses the target (right click), its tracker follows the point and sends where it is;
 * the camera moves the crop every frame and moves the window away so it never covers the target.
 *
 * Coordinates the station sends: the target in the main picture, 0..10000 across and down (UH_ZONE_UNIT), and how
 * fast it moves there (units a second), so the camera keeps the crop moving smoothly between two commands.
 */

#include <stddef.h>
#include <stdint.h>

#define UH_ZONE_UNIT 10000      /* the main picture's width/height in the station's coordinates */
#define UH_ZONE_SIZE_MIN 15     /* window width, % of the frame's */
#define UH_ZONE_SIZE_MAX 50
#define UH_ZONE_SIZE_DEFAULT 30
#define UH_ZONE_ZOOM_MIN 20     /* zoom × 10: 2× .. 8× of the main picture */
#define UH_ZONE_ZOOM_MAX 80
#define UH_ZONE_ZOOM_DEFAULT 40
#define UH_ZONE_ROI_MIN -12     /* the encoder's QP change inside the window (fewer = more bits there) */
#define UH_ZONE_ROI_MAX 0
#define UH_ZONE_ROI_DEFAULT -6
#define UH_ZONE_ALIGN_X 16      /* MI_RGN on Infinity6E: x and width in steps of 16 px, y and height of 2 */
#define UH_ZONE_ALIGN_Y 2
#define UH_ZONE_BORDER 2        /* px of a light frame around the window */
#define UH_ZONE_ROI_ALIGN 32    /* the encoder's ROI rect: whole H.265 CTUs */
#define UH_ZONE_VEL_MAX 40000   /* units a second (4 picture widths a second: more is a bad match) */
#define UH_ZONE_EXTRAPOLATE_MS 300  /* past the last command the crop stops moving on its own */
#define UH_ZONE_SMOOTH_MS 60    /* the crop's own easing towards the target (time constant) */

enum { UH_ZONE_PLACE_TR = 0, UH_ZONE_PLACE_TL, UH_ZONE_PLACE_BR, UH_ZONE_PLACE_BL, UH_ZONE_PLACE_FREE };

typedef struct {
	uint32_t x, y, w, h;
} UhZRect;

typedef struct {
	int enabled;  /* the station wants the window (shown once it has a target) */
	int swap;     /* 1 = the zone fills the frame, the whole field small in the window */
	int size;     /* window width, % of the frame (UH_ZONE_SIZE_MIN..MAX) */
	int zoom;     /* × 10 (UH_ZONE_ZOOM_MIN..MAX) */
	int place;    /* UH_ZONE_PLACE_*: the pilot's corner, or FREE at (wx, wy) */
	int wx, wy;   /* FREE: the window's top-left, ‰ of the frame */
	int roi;      /* QP change for the window (UH_ZONE_ROI_MIN..MAX) */
} UhZoneSettings;

typedef struct {
	int known;        /* the station gave a target since the start (and did not take it back) */
	int x, y;         /* the target, UH_ZONE_UNIT */
	int vx, vy;       /* units a second */
	uint64_t at_us;   /* when it came (the camera's clock) */
} UhZoneTarget;

/* What a query carried: settings (saved) and/or the target (never saved). */
#define UH_ZONE_Q_SETTINGS 1
#define UH_ZONE_Q_TARGET 2

typedef struct {
	UhZoneSettings set;
	int active;           /* the window is composed into the stream now */
	int target;           /* a target is known */
	int usb_shown;        /* the USB picture is in its corner too */
	double fps;           /* window pictures drawn per second */
	unsigned pics;        /* pictures drawn into the window since the start */
	unsigned pic_err;     /* pictures that could not be drawn (not readable, no canvas) since the start */
	double cpu;           /* % of one CPU core the zone's thread took */
	UhZRect win;          /* the window in the frame now (px) */
	uint32_t in_w, in_h;  /* the sensor picture the crop is cut from (VPE input) */
	uint32_t frame_w, frame_h;
	int native;           /* × 10: the biggest zoom with every window pixel a sensor pixel */
	int zoom_now;         /* × 10: the zoom really shown (swap may be capped) */
	UhZRect crop;         /* the crop now, in VPE input px */
	char fmt[10];         /* the overlay's pixel format: "rgb565" / "argb1555" */
	char error[24];       /* why it is not active, "" = no problem */
} UhZoneStatus;

void uh_zone_defaults(UhZoneSettings *s);
void uh_zone_sanitize(UhZoneSettings *s);

/* "enabled=1&zoom=40&x=5120&y=4300" (any subset, any order) onto *s and *t (t->at_us = now_us when the target
 * changed). Returns a mask of UH_ZONE_Q_* that changed (0 = nothing), -1 on a bad key or value (err says which;
 * nothing changed then). "off=1" forgets the target. Keys: enabled swap(0|1|toggle) size zoom place(tr|tl|br|bl|
 * free) wx wy roi x y vx vy off. */
int uh_zone_apply_query(const char *query, UhZoneSettings *s, UhZoneTarget *t, uint64_t now_us, char *err,
	size_t errlen);

/* /etc/uhzone.conf ("enabled=0\nswap=0\nsize=30\nzoom=40\nplace=tr\nwx=0\nwy=0\nroi=-6\n"). load: 0 read, -1 none. */
int uh_zone_settings_load(const char *path, UhZoneSettings *s);
int uh_zone_settings_save(const char *path, const UhZoneSettings *s);
const char *uh_zone_place_name(int place);

/* The status answer (compact JSON, under the agent's 600-byte bridge limit). Returns the length or -1. */
int uh_zone_status_json(char *buf, size_t n, const UhZoneStatus *st);

/* ── Geometry ────────────────────────────────────────────────────────────────────────────────────────────── */

/* The window's size for a frame (width = size %, the frame's own shape), aligned for MI_RGN, at most half the
 * frame high. x/y = 0. */
UhZRect uh_zone_window_size(uint32_t frame_w, uint32_t frame_h, int size_pct);
/* The window placed at a corner (margins as the USB picture's) or, for FREE, at (wx, wy) ‰ kept inside. */
UhZRect uh_zone_window_at(uint32_t frame_w, uint32_t frame_h, UhZRect size, int place, int wx, int wy);
/* 1 when the window covers the target (frame px) with a margin around it. */
int uh_zone_covers(UhZRect win, uint32_t tx, uint32_t ty, uint32_t margin);
int uh_zone_overlaps(UhZRect a, UhZRect b);

/* Where the window goes: the pilot's place (place, wx, wy) unless it covers the target (tx, ty) or the USB picture
 * (usb.w = 0: none), else the corner farthest from the target that is clear. `cur` = where it is now (keeps it
 * there while that is clear, so it does not jump about); `pilot_clear_ms` = how long the pilot's place has been
 * clear (it goes back there after UH_ZONE_BACK_MS). Returns the chosen place in *out_place. */
#define UH_ZONE_BACK_MS 1500
UhZRect uh_zone_choose_place(uint32_t frame_w, uint32_t frame_h, UhZRect size, int place, int wx, int wy,
	int have_target, uint32_t tx, uint32_t ty, UhZRect usb, int cur_place, int pilot_clear_ms, int *out_place);

/* The crop: what the window shows, cut from the VPE input (in_w × in_h, the main picture's whole field), centred on
 * the target (cx, cy in input px, clamped inside), `zoom10` × 10 the main picture's, shaped like the window (ww × wh).
 * want = what should be shown; hw = what the scaler is asked for: never smaller than the window itself (the scaler
 * is never asked to enlarge, unless scale_up), so above the native zoom the rest is enlarged on the CPU from `sub`
 * (the part of the scaler's picture, ww × wh px, that is `want`). Aligned to 2 px (the VPE). */
typedef struct {
	UhZRect want, hw;
	uint32_t sub_x, sub_y, sub_w, sub_h;  /* in the scaler's output (ww × wh), 16.16 fixed point */
} UhZoneCrop;
UhZoneCrop uh_zone_crop(uint32_t in_w, uint32_t in_h, uint32_t cx, uint32_t cy, int zoom10, uint32_t ww,
	uint32_t wh, int scale_up);
/* × 10: the biggest zoom at which each window pixel is still a sensor pixel. */
int uh_zone_native_zoom(uint32_t in_w, uint32_t ww);

/* The encoder's ROI rect for the window: grown to whole CTUs, inside the frame. */
UhZRect uh_zone_roi_rect(UhZRect win, uint32_t frame_w, uint32_t frame_h);

/* The target where it should be now: extrapolated along its speed for at most UH_ZONE_EXTRAPOLATE_MS past the
 * command, in UH_ZONE_UNIT. */
void uh_zone_target_now(const UhZoneTarget *t, uint64_t now_us, int *x, int *y);
/* One easing step of the shown centre towards the target (both UH_ZONE_UNIT, ×16 for sub-unit steps). */
void uh_zone_ease(int *cur16_x, int *cur16_y, int tx, int ty, uint32_t dt_us);

/* ── Pixels ──────────────────────────────────────────────────────────────────────────────────────────────── */
enum { UH_ZONE_FMT_RGB565 = 0, UH_ZONE_FMT_ARGB1555 = 1 };

/* An NV12 picture's part (sub_* 16.16 fixed point in source px, as uh_zone_crop gives) scaled into dw × dh pixels of
 * a 16-bit canvas at dst (luma bilinear, colour nearest). Opaque. */
void uh_zone_nv12_to_rgb16(const uint8_t *y, const uint8_t *uv, uint32_t sw, uint32_t sh, uint32_t ystride,
	uint32_t uvstride, uint32_t sub_x, uint32_t sub_y, uint32_t sub_w, uint32_t sub_h, uint8_t *dst,
	uint32_t dstride, uint32_t dw, uint32_t dh, int fmt);
uint16_t uh_zone_rgb16(int y, int u, int v, int fmt);
/* A border of `px` inside rect r of a 16-bit canvas, light grey. */
void uh_zone_frame16(uint8_t *dst, uint32_t dstride, UhZRect r, uint32_t px, int fmt);
void uh_zone_fill16(uint8_t *dst, uint32_t dstride, UhZRect r, uint16_t colour);

/* Where the CPU reads an NV12 picture of port1 (an MI_SYS output buffer). MI_SYS_ChnOutputPortGetBuf maps the whole
 * buffer into this process itself (pVirAddr), the way the SDK's own samples read frames: that is used first. Mapping
 * a plane's own address again with MI_SYS_Mmap is NOT safe on this camera: the real SSC30KQ (2026-12-10, image 0.2.14)
 * refused every chroma-plane map («MI_SYS_IMPL_Mmap phyAddr… u32Size…» in the kernel log ~20/s), so the window stayed
 * the black it was made with. Only when the buffer came without a mapping: ONE page-aligned range over both planes.
 * Returns 0 = read y/uv as given (the buffer's own mapping), 1 = map [map_phys, map_phys + map_len) and read at
 * y_off/uv_off, -1 = no way (nothing must be drawn). */
#define UH_ZONE_PAGE 4096u
#define UH_ZONE_MAP_MAX (32u * 1024u * 1024u)
typedef struct {
	const uint8_t *y, *uv;      /* result 0 */
	uint64_t map_phys;          /* result 1: page aligned */
	uint32_t map_len, y_off, uv_off;
	uint32_t ylen, uvlen;       /* bytes the conversion reads from each plane */
} UhZonePlanes;
int uh_zone_planes(const void *va_y, const void *va_uv, uint64_t pa_y, uint64_t pa_uv, uint32_t buf_size,
	uint32_t ystride, uint32_t uvstride, uint32_t h, UhZonePlanes *out);

#endif /* UH_ZONE_CORE_H */
