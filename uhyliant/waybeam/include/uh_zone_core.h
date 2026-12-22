#ifndef UH_ZONE_CORE_H
#define UH_ZONE_CORE_H

/*
 * FPV Uhyliant «Зона» on the camera: the parts without hardware (host-tested in our CI).
 *
 * Owner, 2026-12-10: the camera itself crops the chosen ground from the sensor at full resolution and composes it as
 * a window INTO the main video: one stream, so the zone is in the recording and the
 * broadcast too. The station chooses the target (right click), its tracker follows the point and sends where it is;
 * the camera moves the crop every frame. The window itself stays where the pilot put it (owner 2026-12-10: «щоб воно
 * не гуляло по екрану»): a corner flush against the frame's edges, or the place dragged while arranging the OSD.
 *
 * Coordinates the station sends: the target in the main picture, 0..10000 across and down (UH_ZONE_UNIT), and how
 * fast it moves there (units a second), so the camera keeps the crop moving smoothly between two commands.
 */

#include <stddef.h>
#include <stdint.h>

#define UH_ZONE_UNIT 10000      /* the main picture's width/height in the station's coordinates */
#define UH_ZONE_SIZE_MIN 20     /* window width, % of the frame's (owner 2026-12-10: 20–50 %) */
#define UH_ZONE_SIZE_MAX 50
#define UH_ZONE_SIZE_DEFAULT 30
#define UH_ZONE_ZOOM_MIN 20     /* zoom × 10: 2× .. 6× of the main picture */
#define UH_ZONE_ZOOM_MAX 60     /* ×6 (owner 2026-12-10: ×2–×6) */
#define UH_ZONE_ZOOM_DEFAULT 40
#define UH_ZONE_ROI_MIN -12     /* the encoder's QP change inside the window (fewer = more bits there) */
#define UH_ZONE_ROI_MAX 0
#define UH_ZONE_ROI_DEFAULT 0   /* none: on the SSC30KQ a QP change only made things worse (UH_ZONE_CAP_ROI_QP) */
#define UH_ZONE_ALIGN_X 16      /* MI_RGN on Infinity6E: x and width in steps of 16 px, y and height of 2 */
#define UH_ZONE_ALIGN_Y 2
#define UH_ZONE_ROI_ALIGN 32    /* the encoder's ROI rect: whole H.265 CTUs, inside the 32-aligned frame */
#define UH_ZONE_CAP_ROI_PCT 20  /* the capture's ROI box: this % of the frame's width, square (owner 2026-12-16) */
/* The capture's ROI QP change: none. Measured on the owner's drone E3822A (SSC30KQ + IMX335, 2026-12-16, «Точка» in the
 * middle, the stream recorded on the camera): at 100 kbit/s 10 fps, 1.3 and 3.7 Mbit/s 30 fps, and at -2, -3, -4, -6,
 * the box got 2-5x more grain flickering frame to frame (the sensor's noise, 3DNR off) and the rest of the frame
 * stopped updating (frame-to-frame change 1.1 -> 0.03 at 1.3 Mbit/s): the encoder's rate control pays for the box by
 * raising the whole frame's QP about 1:1 (Waybeam HISTORY: roiQp). The owner «захват робить перешкоди в районі цілі».
 * So the capture frame only marks the target; the encoder's quality stays even over the picture. */
#define UH_ZONE_CAP_ROI_QP 0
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
	int place;    /* UH_ZONE_PLACE_*: the pilot's corner (FREE only in an old /etc/uhzone.conf or query: turned into
	               * the corner nearest to wx, wy) */
	int wx, wy;   /* an old FREE place: the window's top-left, ‰ of the frame (kept only to choose that corner) */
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
	int roi_on;           /* the encoder took the ROI (the window's or the capture's: more bits there): 0 = refused or none */
	int pt, pt_x, pt_y;   /* the capture's fixed ROI place (pt=1, UH_ZONE_UNIT) is known */
	char error[24];       /* why it is not active, "" = no problem */
	/* the camera's own target tracker (uh_track_core.h, owner 2026-12-15) */
	int trk;              /* UH_TRACK_*: 0 none, 1 holds, 2 searches, 3 out of the frame */
	int trk_x, trk_y;     /* the target, UH_ZONE_UNIT */
	int trk_q;            /* the match, % */
	double trk_cpu;       /* % of one CPU core the tracker took (its budget: UH_ZONE_TRK_BUDGET_PCT) */
	double trk_fps;       /* frames tracked a second */
	char trk_mode[4];     /* "w" = whole-field frames, "m" = shared with the window (every other frame), "" = off */
	char trk_err[16];     /* why it cannot track: "no-input", "flat" (nothing to follow at the click) */
} UhZoneStatus;

/* The tracker's own commands in the station's query (owner 2026-12-15): "lock=1&x=..&y=..&age=<ms>" = capture the
 * object at (x, y) on the frame the pilot saw `age` ms ago (the window opens there at once: x, y stay in `rest`);
 * "arm=1" = a capture may come (keep a short history of frames, UH_ZONE_ARM_MS); "off=1" (kept in `rest` too) also
 * releases the tracker and forgets the ROI place. "pt=1&x=..&y=.." (owner 2026-12-16) = the capture's ROI place: the
 * encoder gives that place more bits while the camera's own tracker holds nothing (a fixed point on the screen, or the
 * station's tracker leading); "pt=0" = none. Everything else is copied to `rest` for uh_zone_apply_query. Returns 1
 * when a tracker key was there, 0 when not, -1 on a bad value (err says which). */
#define UH_ZONE_ARM_MS 3000
#define UH_ZONE_AGE_MAX 2000
#define UH_ZONE_TRK_BUDGET_PCT 10
typedef struct {
	int lock, arm, release;
	int point;  /* 1 = the ROI place is (x, y), -1 = no ROI place, 0 = not said */
	int x, y, age_ms;
} UhZoneTrackCmd;
int uh_zone_track_split(const char *query, UhZoneTrackCmd *cmd, char *rest, size_t restlen, char *err, size_t errlen);
/* The tracker's line for the agent (one datagram a tracked frame): "trk s=1 x=5120 y=4300 q=93 n=17". */
int uh_zone_track_report(char *buf, size_t n, int state, int x, int y, int q, unsigned seq);

void uh_zone_defaults(UhZoneSettings *s);
void uh_zone_sanitize(UhZoneSettings *s);

/* "enabled=1&zoom=40&x=5120&y=4300" (any subset, any order) onto *s and *t (t->at_us = now_us when the target
 * changed). Returns a mask of UH_ZONE_Q_* that changed (0 = nothing), -1 on a bad key or value (err says which;
 * nothing changed then). "off=1" forgets the target. Keys: enabled swap(0|1|toggle) size zoom place(tr|tl|br|bl|
 * free) wx wy roi x y vx vy off. size and zoom out of their ranges are clamped into them (an older station's or an
 * older conf's 15 % / ×8 too); place=free goes to the corner nearest to wx, wy (owner 2026-12-10: corners only). */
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
/* The window in the pilot's corner and nowhere else (it is never moved aside by itself, owner 2026-12-10), flush
 * against the frame's two edges, no margin («прибрати щілинки»). An old FREE place: the corner nearest to it. */
UhZRect uh_zone_window_at(uint32_t frame_w, uint32_t frame_h, UhZRect size, int place, int wx, int wy);
/* The corner nearest to a window whose top-left is (wx, wy) ‰ and whose width is size_pct % of the frame. */
int uh_zone_nearest_corner(int wx, int wy, int size_pct);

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

/* The encoder's ROI rect for the window: grown to whole CTUs, inside the 32-aligned frame (the encoder refuses a rect
 * that reaches into the last partial CTU row: 720 → 704, the drone 2026-12-15 «ROI 384x240 at 896,480 refused»). */
UhZRect uh_zone_roi_rect(UhZRect win, uint32_t frame_w, uint32_t frame_h);
/* The capture's ROI box (owner 2026-12-16): UH_ZONE_CAP_ROI_PCT % of the frame's width, square, round (x, y)
 * (UH_ZONE_UNIT), whole CTUs, moved inside the 32-aligned frame. */
UhZRect uh_zone_cap_roi_rect(uint32_t frame_w, uint32_t frame_h, int x, int y);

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

/* ── Port1 on and off ────────────────────────────────────────────────────────────────────────────────────── */
/* The camera hung in flight (the drone 2026-12-22, Uhiles 2.1.47): kernel BUG «u32OutputPortBufCntQuota == 0» in the
 * vendor's mi_sys, thread vpe0_P0_MAIN. For every enabled port that thread first looks at the user's depth (0 = the
 * port is passed over), does other work, and only then reads the number of buffers, where 0 is a BUG.
 * MI_SYS_SetChnOutputPortDepth(port, 0, 0) puts both to 0 without a lock: between the two looks it kills the kernel.
 * So the number of buffers is never 0: «off» is (0, UH_ZONE_PORT_BUFS), what the driver itself makes a port with. */
#define UH_ZONE_PORT_USER 2u
#define UH_ZONE_PORT_BUFS 4u
typedef struct {
	int (*depth)(void *ctx, uint32_t user, uint32_t bufs); /* MI_SYS_SetChnOutputPortDepth */
	int (*enable)(void *ctx, int on);                      /* MI_VPE_EnablePort / MI_VPE_DisablePort */
	void *ctx;
} UhZonePortOps;
/* 0 = done, -1 = the port was not enabled (nothing to undo). */
int uh_zone_port_on(const UhZonePortOps *o);
void uh_zone_port_off(const UhZonePortOps *o);

#endif /* UH_ZONE_CORE_H */
