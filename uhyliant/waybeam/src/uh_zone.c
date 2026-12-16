/*
 * FPV Uhyliant «Зона» on Star6E (SSC30KQ) — see include/uh_zone.h.
 *
 * Threads: one worker owns VPE port1 (claimed "zone"), our MI_RGN overlay, the encoder's ROI region and, while
 * swapped, port0's crop. It drains port1 itself (an undrained port stalls the VPE): every frame it eases the crop
 * towards the station's target and draws the newest picture into the overlay as often as the stream takes frames. A
 * second thread takes the station's target from UDP 127.0.0.1:5771; the HTTP handler only touches the settings/target
 * under g_lock.
 *
 * Real SSC30KQ, 2026-12-10 (image 0.2.14): the window stayed black — every picture was read by MI_SYS_Mmap per plane
 * and the kernel refused the chroma plane each time, so nothing was ever drawn — and Waybeam died with CPU MMU faults
 * after quick resizes (a canvas taken and never given back on that path). Now the picture is read through the
 * buffer's own mapping (uh_zone_planes), the canvas is taken only to draw and always given back, and a window that
 * cannot draw for UH_ZONE_NO_PICTURE_MS goes away («no-picture») instead of staying black.
 *
 * NOT verified on a real SSC30KQ yet (test day: the picture at ×2…×8, the overlay in RGB565, the detail limit, CPU and
 * MMA memory with and without the USB picture, the ROI's effect at 100 kbit/s, resizes without MMU faults).
 */
#include "uh_zone.h"
#include "uh_zone_core.h"
#include "uh_pip.h"
#include "uh_rgn.h"
#include "uh_track_core.h"

#include "star6e.h"
#include "star6e_vpe_ports.h"
#include "venc_httpd.h"

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define UH_ZONE_CONF "/etc/uhzone.conf"
#define UH_ZONE_SCALE_UP_FLAG "/etc/uhzone-scale-up"  /* test day: let the scaler enlarge (else the CPU does) */
#define UH_ZONE_UDP_PORT 5771
#define UH_ZONE_RGN_HANDLE 8      /* ours; the USB picture's is 7, the debug OSD's 0 */
#define UH_ZONE_ROI_INDEX 7       /* Waybeam's own ROI bands use 0..3 */
#define UH_ZONE_PORT 1
#define UH_ZONE_PORT_OWNER "zone"
#define UH_ZONE_FPS_MAX 60  /* the window takes every frame of the stream (owner 2026-12-10: sharp, not smeared) */
#define UH_ZONE_PORT_MIN_OPEN_MS 750   /* never disable port1 sooner (Waybeam's luma tap: kernel panic otherwise) */
#define UH_ZONE_PORT_COOLDOWN_MS 500   /* nor reopen it sooner */
#define UH_ZONE_PORT_FIRST_FRAME_MS 1000
#define UH_ZONE_NO_PICTURE_MS 2000     /* frames come but none can be drawn this long: the window goes, not black */
#define UH_ZONE_RESIZE_SETTLE_MS 600   /* a new window size is made only once it stood this long (dragged sliders) */
#define UH_ZONE_SAVE_SETTLE_MS 1500    /* settings are written to flash once they stood this long (see take_query) */
#define UH_ZONE_TRK_OFF_FLAG "/etc/uhtrack-off"  /* test day: the camera's own tracker off (the station tracks) */
#define UH_ZONE_TRK_WHOLE_W 640        /* port1 for the tracker alone (no window): the whole field this wide */
#define UH_ZONE_TRK_STEPS 8            /* a capture on an older frame catches up in at most this many steps */

/* ── MI_SYS output buffers (layout from Waybeam's star6e_luma_tap.c) ───────────────────────────────────────── */
typedef struct {
	int eTileMode, ePixelFormat, eCompressMode, eFrameScanMode, eFieldType, ePhylayoutType;
	MI_U16 u16Width, u16Height;
	void *pVirAddr[3];
	MI_U64 phyAddr[3];
	MI_U32 u32Stride[3];
	MI_U32 u32BufSize;
	MI_U16 u16RingBufStartLine, u16RingBufRealTotalHeight;
	struct { int eType; union { MI_U32 u32GlobalGradient; } uIspInfo; } stFrameIspInfo;
	MI_U8 reserved_rect[16];
} ZoneFrameData;
typedef struct {
	MI_U64 u64Pts, u64SidebandMsg;
	int eBufType;
	MI_BOOL bEndOfStream, bUsrBuf;
	MI_U32 u32SequenceNumber;
	MI_BOOL bDrop;
	union { ZoneFrameData stFrameData; MI_U8 reserved_union[512]; };
	MI_U8 u8CusFlag;
} ZoneBufInfo;
#define ZONE_BUFDATA_FRAME 1

typedef struct {
	void *lib;
	MI_S32 (*get_fd)(MI_SYS_ChnPort_t *, MI_S32 *);
	MI_S32 (*close_fd)(MI_S32);
	MI_S32 (*get_buf)(MI_SYS_ChnPort_t *, ZoneBufInfo *, MI_S32 *);
	MI_S32 (*put_buf)(MI_S32);
	MI_S32 (*mmap_fn)(MI_U64, MI_U32, void **, MI_U8);
	MI_S32 (*munmap_fn)(void *, MI_U32);
	MI_S32 (*flush_fn)(void *, MI_U32);  /* MI_SYS_FlushInvCache, optional */
	int claimed, enabled;
	MI_SYS_ChnPort_t port;
	MI_S32 fd;
	uint32_t w, h;
	uint64_t open_us, close_us;
	i6_common_rect crop;
	int crop_set;
} Port;

typedef struct {
	int acquired, shown, fmt;
	UhZRect rect;
} Overlay;

/* ── State ──────────────────────────────────────────────────────────────────────────────────────────────────── */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static UhZoneStatus g_st;       /* settings + status, under g_lock */
static UhZoneTarget g_target;   /* under g_lock */
static int g_yield;             /* the USB picture needs the room, under g_lock */
static int g_loaded, g_routes;
static pthread_t g_worker, g_udp;
static int g_worker_started, g_udp_started;
static volatile int g_run;
static uint32_t g_fw, g_fh, g_in_w, g_in_h;
static int g_venc_chn, g_rgn_busy;
static const volatile uint32_t *g_fps;
static int g_port0_cropped;
static int g_roi_on;
static UhZRect g_roi_rect;
static int g_roi_qp;
/* The last ROI the encoder refused: the same one is not asked again every frame (2.1.26 on the drone: ~8 refusals
 * and log lines a second, 0.5 MB of /tmp/waybeam.log in 25 minutes); again only after UH_ZONE_ROI_RETRY_MS. */
static UhZRect g_roi_refused_rect;
static int g_roi_refused_qp;
static uint64_t g_roi_refused_at;
#define UH_ZONE_ROI_RETRY_MS 10000
static uint64_t g_save_due;     /* settings changed: write them at this time (0 = nothing to write), under g_lock */
/* the camera's own tracker: the station's commands (under g_lock) and where its lines go (the agent) */
static UhZoneTrackCmd g_cmd_lock;
static int g_point, g_point_x, g_point_y;  /* the capture's fixed ROI place (pt=1), under g_lock */
static int g_cmd_lock_pending, g_cmd_release;
static uint64_t g_arm_until;
static int g_udp_sock = -1;
static struct sockaddr_in g_reply;
static int g_reply_set;

static uint64_t now_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static uint64_t cpu_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void set_inactive(const char *error)
{
	pthread_mutex_lock(&g_lock);
	g_st.active = 0;
	g_st.fps = 0;
	g_st.usb_shown = 0;
	g_st.roi_on = 0;
	memset(&g_st.win, 0, sizeof(g_st.win));
	snprintf(g_st.error, sizeof(g_st.error), "%s", error ? error : "");
	pthread_mutex_unlock(&g_lock);
}

/* ── VPE port1 ──────────────────────────────────────────────────────────────────────────────────────────────── */
static int port_load(Port *p)
{
	if (p->lib)
		return 0;
	p->lib = dlopen("libmi_sys.so", RTLD_LAZY | RTLD_GLOBAL);
	if (!p->lib)
		return -1;
	p->get_fd = (MI_S32 (*)(MI_SYS_ChnPort_t *, MI_S32 *))dlsym(p->lib, "MI_SYS_GetFd");
	p->close_fd = (MI_S32 (*)(MI_S32))dlsym(p->lib, "MI_SYS_CloseFd");
	p->get_buf = (MI_S32 (*)(MI_SYS_ChnPort_t *, ZoneBufInfo *, MI_S32 *))dlsym(p->lib,
		"MI_SYS_ChnOutputPortGetBuf");
	p->put_buf = (MI_S32 (*)(MI_S32))dlsym(p->lib, "MI_SYS_ChnOutputPortPutBuf");
	p->mmap_fn = (MI_S32 (*)(MI_U64, MI_U32, void **, MI_U8))dlsym(p->lib, "MI_SYS_Mmap");
	p->munmap_fn = (MI_S32 (*)(void *, MI_U32))dlsym(p->lib, "MI_SYS_Munmap");
	p->flush_fn = (MI_S32 (*)(void *, MI_U32))dlsym(p->lib, "MI_SYS_FlushInvCache");
	if (!p->get_buf || !p->put_buf || !p->mmap_fn || !p->munmap_fn)
		return -1;
	return 0;
}

static i6_common_rect full_input(void)
{
	i6_common_rect r;
	r.x = 0;
	r.y = 0;
	r.width = (unsigned short)g_in_w;
	r.height = (unsigned short)g_in_h;
	return r;
}

static void port_drain(Port *p)
{
	for (int empty = 0, n = 0; empty < 2 && n < 64;) {
		ZoneBufInfo buf;
		MI_S32 handle = 0;
		memset(&buf, 0, sizeof(buf));
		if (p->get_buf(&p->port, &buf, &handle) != 0) {
			empty++;
			usleep(2000);
			continue;
		}
		empty = 0;
		n++;
		p->put_buf(handle);
	}
}

static void port_close(Port *p)
{
	if (!p->enabled && !p->claimed)
		return;
	if (p->enabled) {
		uint64_t safe = p->open_us + (uint64_t)UH_ZONE_PORT_MIN_OPEN_MS * 1000u;
		while (now_us() < safe) {
			port_drain(p);  /* keep it drained meanwhile */
			usleep(10000);
		}
		port_drain(p);
		/* the crop is sticky on i6e: a rect left behind would cut the next user's picture */
		{
			i6_common_rect all = full_input();
			(void)MI_VPE_SetPortCrop(0, UH_ZONE_PORT, &all);
		}
		(void)MI_SYS_SetChnOutputPortDepth(&p->port, 0, 0);
		(void)MI_VPE_DisablePort(0, UH_ZONE_PORT);
		p->enabled = 0;
	}
	if (p->fd >= 0 && p->close_fd)
		p->close_fd(p->fd);
	p->fd = -1;
	if (p->claimed) {
		star6e_vpe_port1_release(UH_ZONE_PORT_OWNER);
		p->claimed = 0;
	}
	p->crop_set = 0;
	p->close_us = now_us();
}

/* Port1 at w x h NV12. NULL = up and producing; else an error code for the station. */
static const char *port_open(Port *p, uint32_t w, uint32_t h)
{
	MI_VPE_PortAttr_t attr;
	uint64_t now = now_us();
	int got = 0;

	if (p->enabled && p->w == w && p->h == h)
		return NULL;
	port_close(p);
	if (p->close_us && now < p->close_us + (uint64_t)UH_ZONE_PORT_COOLDOWN_MS * 1000u)
		usleep((useconds_t)(p->close_us + (uint64_t)UH_ZONE_PORT_COOLDOWN_MS * 1000u - now));
	if (port_load(p) != 0)
		return "mi-sys";
	if (star6e_vpe_port1_claim(UH_ZONE_PORT_OWNER) != 0)
		return "port1-busy";
	p->claimed = 1;
	p->w = w;
	p->h = h;
	p->port = (MI_SYS_ChnPort_t){ .module = I6_SYS_MOD_VPE, .device = 0, .channel = 0, .port = UH_ZONE_PORT };
	memset(&attr, 0, sizeof(attr));
	attr.output.width = (unsigned short)w;
	attr.output.height = (unsigned short)h;
	attr.pixFmt = I6_PIXFMT_YUV420SP;
	attr.compress = I6_COMPR_NONE;
	if (MI_VPE_SetPortMode(0, UH_ZONE_PORT, &attr) != 0 || MI_VPE_EnablePort(0, UH_ZONE_PORT) != 0) {
		port_close(p);
		return "port1";
	}
	p->enabled = 1;
	p->open_us = now_us();
	(void)MI_SYS_SetChnOutputPortDepth(&p->port, 2, 4);
	if (!p->get_fd || p->get_fd(&p->port, &p->fd) != 0)
		p->fd = -1;
	/* prove it produces (the SCL accepts geometries it will not drive: Waybeam's luma tap measured it) */
	for (unsigned waited = 0; !got && waited < UH_ZONE_PORT_FIRST_FRAME_MS; waited += 10) {
		ZoneBufInfo buf;
		MI_S32 handle = 0;
		memset(&buf, 0, sizeof(buf));
		if (p->get_buf(&p->port, &buf, &handle) == 0) {
			got = buf.eBufType == ZONE_BUFDATA_FRAME;
			p->put_buf(handle);
		} else {
			usleep(10000);
		}
	}
	if (!got) {
		port_close(p);
		return "port1-no-frames";
	}
	fprintf(stderr, "[uh_zone] port1 %ux%u up\n", w, h);
	return NULL;
}

static void port_crop(Port *p, UhZRect r)
{
	i6_common_rect c;

	c.x = (unsigned short)r.x;
	c.y = (unsigned short)r.y;
	c.width = (unsigned short)r.w;
	c.height = (unsigned short)r.h;
	if (p->crop_set && !memcmp(&c, &p->crop, sizeof(c)))
		return;
	if (MI_VPE_SetPortCrop(0, UH_ZONE_PORT, &c) == 0) {
		p->crop = c;
		p->crop_set = 1;
	}
}

/* ── port0's crop (swapped: the whole frame is the zone) ────────────────────────────────────────────────────── */
static void port0_crop(UhZRect r)
{
	i6_common_rect c;
	c.x = (unsigned short)r.x;
	c.y = (unsigned short)r.y;
	c.width = (unsigned short)r.w;
	c.height = (unsigned short)r.h;
	if (MI_VPE_SetPortCrop(0, 0, &c) == 0)
		g_port0_cropped = 1;
}

static void port0_reset(void)
{
	if (g_port0_cropped) {
		i6_common_rect all = full_input();
		(void)MI_VPE_SetPortCrop(0, 0, &all);
		g_port0_cropped = 0;
	}
}

/* ── The encoder's ROI: more bits for the window ────────────────────────────────────────────────────────────── */
static void roi_off(void)
{
	if (g_roi_on) {
		MI_VENC_RoiCfg_t roi;
		memset(&roi, 0, sizeof(roi));
		roi.u32Index = UH_ZONE_ROI_INDEX;
		roi.bEnable = 0;
		(void)MI_VENC_SetRoiCfg(g_venc_chn, &roi);
		g_roi_on = 0;
	}
}

static void roi_set(UhZRect r, int qp)
{
	MI_VENC_RoiCfg_t roi;
	MI_S32 ret;

	if (!qp || !r.w || !r.h) {
		roi_off();
		return;
	}
	if (g_roi_on && g_roi_qp == qp && !memcmp(&g_roi_rect, &r, sizeof(r)))
		return;
	if (g_roi_refused_at && g_roi_refused_qp == qp && !memcmp(&g_roi_refused_rect, &r, sizeof(r)) &&
		now_us() - g_roi_refused_at < (uint64_t)UH_ZONE_ROI_RETRY_MS * 1000u)
		return;
	memset(&roi, 0, sizeof(roi));
	roi.u32Index = UH_ZONE_ROI_INDEX;
	roi.bEnable = 1;
	roi.bAbsQp = 0;
	roi.s32Qp = qp;
	roi.stRect.u32Left = r.x;
	roi.stRect.u32Top = r.y;
	roi.stRect.u32Width = r.w;
	roi.stRect.u32Height = r.h;
	ret = MI_VENC_SetRoiCfg(g_venc_chn, &roi);
	if (ret == 0) {
		g_roi_on = 1;
		g_roi_rect = r;
		g_roi_qp = qp;
		g_roi_refused_at = 0;
	} else {
		int again = g_roi_refused_at && g_roi_refused_qp == qp && !memcmp(&g_roi_refused_rect, &r, sizeof(r));
		if (!again)  /* once per new request, not at every retry */
			fprintf(stderr, "[uh_zone] ROI %ux%u at %u,%u qp %+d refused (0x%08x)\n", r.w, r.h, r.x, r.y, qp,
				(unsigned)ret);
		g_roi_refused_rect = r;
		g_roi_refused_qp = qp;
		g_roi_refused_at = now_us();
		g_roi_on = 0;
	}
}

/* ── The overlay ────────────────────────────────────────────────────────────────────────────────────────────── */
static void overlay_off(Overlay *o)
{
	if (o->shown) {
		uh_rgn_hide(UH_ZONE_RGN_HANDLE);
		o->shown = 0;
	}
	if (o->acquired) {
		uh_rgn_release();
		o->acquired = 0;
	}
	memset(&o->rect, 0, sizeof(o->rect));
}

/* The overlay at r: moved when only its place changed, made again when its size did. RGB565 first (6 bits of
 * green: the zone is for detail), ARGB1555 when this SDK does not take it. */
static int overlay_at(Overlay *o, UhZRect r)
{
	if (o->shown && o->rect.w == r.w && o->rect.h == r.h) {
		if (o->rect.x == r.x && o->rect.y == r.y)
			return 0;
		if (uh_rgn_move(UH_ZONE_RGN_HANDLE, r.x, r.y) == 0) {
			o->rect = r;
			return 0;
		}
	}
	if (o->shown) {
		uh_rgn_hide(UH_ZONE_RGN_HANDLE);
		o->shown = 0;
	}
	if (!o->acquired) {
		if (uh_rgn_acquire() != 0)
			return -1;
		o->acquired = 1;
	}
	if (uh_rgn_show(UH_ZONE_RGN_HANDLE, r.x, r.y, r.w, r.h,
		    o->fmt == UH_ZONE_FMT_RGB565 ? UH_RGN_RGB565 : UH_RGN_ARGB1555) != 0) {
		if (o->fmt != UH_ZONE_FMT_RGB565 ||
		    uh_rgn_show(UH_ZONE_RGN_HANDLE, r.x, r.y, r.w, r.h, UH_RGN_ARGB1555) != 0)
			return -1;
		o->fmt = UH_ZONE_FMT_ARGB1555;
		fprintf(stderr, "[uh_zone] RGB565 overlay refused, ARGB1555\n");
	}
	o->shown = 1;
	o->rect = r;
	fprintf(stderr, "[uh_zone] overlay %ux%u at %u,%u\n", r.w, r.h, r.x, r.y);
	return 0;
}

/* One picture from port1 into the overlay. 0 = drawn; -1 = not (the overlay was not touched). The picture is read
 * through the buffer's own mapping (uh_zone_planes): never MI_SYS_Mmap per plane, which this camera refuses for the
 * chroma plane. The canvas is taken only once the picture is readable and always given back (uh_rgn.h). */
static int compose(Port *p, Overlay *o, const ZoneFrameData *fr, uint32_t sub_x, uint32_t sub_y, uint32_t sub_w,
	uint32_t sub_h)
{
	uint32_t ys = fr->u32Stride[0] ? fr->u32Stride[0] : fr->u16Width;
	uint32_t uvs = fr->u32Stride[1] ? fr->u32Stride[1] : ys;
	UhZonePlanes pl;
	void *map = NULL;
	const uint8_t *y, *uv;
	uint8_t *px;
	uint32_t stride;
	int how;

	if (fr->u16Width < 2 || fr->u16Height < 2)
		return -1;
	how = uh_zone_planes(fr->pVirAddr[0], fr->pVirAddr[1], fr->phyAddr[0], fr->phyAddr[1], fr->u32BufSize, ys, uvs,
		fr->u16Height, &pl);
	if (how < 0)
		return -1;
	if (how == 0) {
		y = pl.y;
		uv = pl.uv;
		if (p->flush_fn) {  /* the buffer's mapping may be cached: see what the scaler wrote, not old lines */
			p->flush_fn((void *)(uintptr_t)y, pl.ylen);
			p->flush_fn((void *)(uintptr_t)uv, pl.uvlen);
		}
	} else {
		if (p->mmap_fn(pl.map_phys, pl.map_len, &map, 0) != 0 || !map)
			return -1;
		y = (const uint8_t *)map + pl.y_off;
		uv = (const uint8_t *)map + pl.uv_off;
	}
	if (uh_rgn_canvas(UH_ZONE_RGN_HANDLE, &px, &stride) != 0) {
		if (map)
			p->munmap_fn(map, pl.map_len);
		return -1;
	}
	uh_zone_nv12_to_rgb16(y, uv, fr->u16Width, fr->u16Height, ys, uvs, sub_x, sub_y, sub_w, sub_h, px, stride,
		o->rect.w, o->rect.h, o->fmt);
	uh_rgn_update(UH_ZONE_RGN_HANDLE);
	if (map)
		p->munmap_fn(map, pl.map_len);
	return 0;
}

/* The settings to flash once they stood still (or at once with force), outside g_lock; only when they differ from
 * what was written last. */
static void save_settled(int force)
{
	static UhZoneSettings saved;
	static int saved_known;
	UhZoneSettings set;
	uint64_t now = now_us();

	pthread_mutex_lock(&g_lock);
	if (!g_save_due || (!force && now < g_save_due)) {
		pthread_mutex_unlock(&g_lock);
		return;
	}
	g_save_due = 0;
	set = g_st.set;
	pthread_mutex_unlock(&g_lock);
	if (saved_known && !memcmp(&saved, &set, sizeof(set)))
		return;
	if (uh_zone_settings_save(UH_ZONE_CONF, &set) != 0) {
		fprintf(stderr, "[uh_zone] could not save %s\n", UH_ZONE_CONF);
		return;
	}
	saved = set;
	saved_known = 1;
}

/* ── Worker ─────────────────────────────────────────────────────────────────────────────────────────────────── */
static void stand_down(Port *p, Overlay *o)
{
	roi_off();
	port0_reset();
	port_close(p);
	overlay_off(o);
}

/* The capture's ROI (owner 2026-12-16, no window): where the camera's tracker holds the target, else at the
 * station's place (a fixed point on the screen, or the station's own tracker leading), else none. Its QP change is
 * UH_ZONE_CAP_ROI_QP (none: it only made the picture worse, uh_zone_core.h), whatever the settings' roi (that one is
 * the old zoom window's), so no ROI is set and a camera that kept roi=-6 from before is safe too. Published in the
 * status (roiOn). */
static void capture_roi(int on, int x, int y, int qp)
{
	(void)qp;
	if (on && UH_ZONE_CAP_ROI_QP)
		roi_set(uh_zone_cap_roi_rect(g_fw, g_fh, x, y), UH_ZONE_CAP_ROI_QP);
	else
		roi_off();
	pthread_mutex_lock(&g_lock);
	g_st.roi_on = g_roi_on;
	pthread_mutex_unlock(&g_lock);
}

/* No window: port1 and the overlay off, the capture's ROI kept at its place. */
static void stand_by(Port *p, Overlay *o, int point, int px, int py, int qp)
{
	port0_reset();
	port_close(p);
	overlay_off(o);
	capture_roi(point, px, py, qp);
}

/* ── The camera's own target tracker (owner 2026-12-15, uh_track_core.h) ─────────────────────────────────────── *
 * port1 is the camera's only picture the CPU can read. Its whole field (scaled by the SCL) feeds the tracker:
 *   - no window wanted (mark only, or the zone off): port1 shows the whole field all the time ("w");
 *   - the window shown: port1 alternates between the whole field and the window's crop ("m"). Which picture a frame
 *     carries is not certain (a crop asked for applies to the next frame or the one after): each frame is compared
 *     with what the last whole field and the asked crop of it look like (uh_track_signature).
 * While a capture may come (the station's arm=1) the newest frames are kept (UH_TRACK_HISTORY): the pilot's click is
 * captured on the frame he saw (`age` ms old) and followed up to now. The tracker keeps to its CPU budget (a token
 * bucket of UH_ZONE_TRK_BUDGET_PCT % of one core): frames are skipped rather than the encoder starved. */
#define TRK_WHOLE 1
#define TRK_CROP 0

typedef struct {
	UhTrack t;
	UhTrackRing ring;
	int ready, failed;
	int ww, wh;
	uint8_t *work;
	uint64_t out_since, tok_at, stat_from, cpu_sum;
	double tokens, cpu, fps;
	unsigned steps, seq;
	int asked[3];            /* mux: the kinds asked for, [0] the newest */
	int boot;                /* mux: whole fields asked for in a row at its start */
	int have_whole;          /* work holds a whole field */
	UhZRect last_crop;       /* mux: the crop asked for last (VPE input px) */
	char err[16];
} Trk;

static int trk_ready(Trk *k)
{
	if (k->ready)
		return 1;
	if (k->failed || !g_in_w || !g_in_h)
		return 0;
	k->ww = UH_TRACK_W;
	k->wh = (int)((uint64_t)UH_TRACK_W * g_in_h / g_in_w) & ~1;
	if (k->wh > UH_TRACK_H_MAX)
		k->wh = UH_TRACK_H_MAX;
	k->work = malloc((size_t)k->ww * (size_t)k->wh);
	if (!k->work || uh_track_init(&k->t, k->ww, k->wh) != 0 || uh_track_ring_init(&k->ring, k->ww, k->wh) != 0) {
		free(k->work);
		k->work = NULL;
		k->failed = 1;
		fprintf(stderr, "[uh_zone] tracker: no memory\n");
		return 0;
	}
	k->ready = 1;
	fprintf(stderr, "[uh_zone] tracker ready: %dx%d working picture\n", k->ww, k->wh);
	return 1;
}

/* The tracker's target in the station's units (0 when none). */
static void trk_unit(const Trk *k, int *x, int *y)
{
	*x = k->ready ? (int)(k->t.x * UH_ZONE_UNIT / (float)k->ww + 0.5f) : 0;
	*y = k->ready ? (int)(k->t.y * UH_ZONE_UNIT / (float)k->wh + 0.5f) : 0;
}

static void trk_publish(Trk *k, int mode)
{
	int x, y;
	trk_unit(k, &x, &y);
	pthread_mutex_lock(&g_lock);
	g_st.trk = k->ready ? k->t.state : 0;
	g_st.trk_x = x;
	g_st.trk_y = y;
	g_st.trk_q = k->ready ? (int)(k->t.score_now * 100.0f) : 0;
	g_st.trk_cpu = k->cpu;
	g_st.trk_fps = k->fps;
	snprintf(g_st.trk_mode, sizeof(g_st.trk_mode), "%s", mode == 1 ? "w" : mode == 2 ? "m" : "");
	snprintf(g_st.trk_err, sizeof(g_st.trk_err), "%s", k->err);
	pthread_mutex_unlock(&g_lock);
}

/* One line to the agent (it passes it to the pilot's station at once). */
static void trk_report(Trk *k)
{
	char line[80];
	struct sockaddr_in to;
	int have, s, x, y, n;
	pthread_mutex_lock(&g_lock);
	have = g_reply_set;
	to = g_reply;
	s = g_udp_sock;
	pthread_mutex_unlock(&g_lock);
	if (!have || s < 0)
		return;
	trk_unit(k, &x, &y);
	n = uh_zone_track_report(line, sizeof(line), k->ready ? k->t.state : 0, x, y,
		k->ready ? (int)(k->t.score_now * 100.0f) : 0, ++k->seq);
	if (n > 0)
		(void)sendto(s, line, (size_t)n, MSG_DONTWAIT, (struct sockaddr *)&to, sizeof(to));
}

static void trk_release(Trk *k, int forget_target)
{
	if (k->ready)
		uh_track_release(&k->t);
	k->out_since = 0;
	if (forget_target) {
		pthread_mutex_lock(&g_lock);
		g_target.known = 0;
		g_st.target = 0;
		pthread_mutex_unlock(&g_lock);
	}
}

/* Where port1's picture can be read (the buffer's own mapping first, uh_zone_planes); *map to be unmapped after. */
static int frame_planes(Port *p, const ZoneFrameData *fr, const uint8_t **y, const uint8_t **uv, uint32_t *ys,
	uint32_t *uvs, void **map, uint32_t *map_len)
{
	UhZonePlanes pl;
	int how;
	*ys = fr->u32Stride[0] ? fr->u32Stride[0] : fr->u16Width;
	*uvs = fr->u32Stride[1] ? fr->u32Stride[1] : *ys;
	*map = NULL;
	if (fr->u16Width < 2 || fr->u16Height < 2)
		return -1;
	how = uh_zone_planes(fr->pVirAddr[0], fr->pVirAddr[1], fr->phyAddr[0], fr->phyAddr[1], fr->u32BufSize, *ys,
		*uvs, fr->u16Height, &pl);
	if (how < 0)
		return -1;
	if (how == 0) {
		*y = pl.y;
		*uv = pl.uv;
		if (p->flush_fn) {  /* the buffer's mapping may be cached: see what the scaler wrote, not old lines */
			p->flush_fn((void *)(uintptr_t)pl.y, pl.ylen);
			p->flush_fn((void *)(uintptr_t)pl.uv, pl.uvlen);
		}
		return 0;
	}
	if (p->mmap_fn(pl.map_phys, pl.map_len, map, 0) != 0 || !*map) {
		*map = NULL;
		return -1;
	}
	*map_len = pl.map_len;
	*y = (const uint8_t *)*map + pl.y_off;
	*uv = (const uint8_t *)*map + pl.uv_off;
	return 0;
}

/* mux: does this frame carry the whole field or the window's crop? Compared with what each looks like now (from the
 * last whole field); unsure = as asked one frame before (the crop applies to the next frame). */
static int trk_kind(Trk *k, const uint8_t *y, uint32_t w, uint32_t h, uint32_t ys)
{
	int16_t sig[UH_TRACK_SIG], sw[UH_TRACK_SIG], sc[UH_TRACK_SIG];
	int guess = k->asked[1];
	float aw, ac;
	if (k->boot < 3 || !k->have_whole)
		return guess;
	uh_track_signature(y, (int)w, (int)h, (int)ys, sig);
	uh_track_signature(k->work, k->ww, k->wh, k->ww, sw);
	{
		/* the asked crop as the last whole field shows it */
		int cx = (int)((uint64_t)k->last_crop.x * (uint32_t)k->ww / g_in_w);
		int cy = (int)((uint64_t)k->last_crop.y * (uint32_t)k->wh / g_in_h);
		int cw = (int)((uint64_t)k->last_crop.w * (uint32_t)k->ww / g_in_w);
		int ch = (int)((uint64_t)k->last_crop.h * (uint32_t)k->wh / g_in_h);
		static uint8_t small[64 * 36];
		if (cw < 8 || ch < 8)
			return guess;
		if (cx + cw > k->ww)
			cw = k->ww - cx;
		if (cy + ch > k->wh)
			ch = k->wh - cy;
		uh_track_resample(k->work, k->ww, cx, cy, cw, ch, small, 64, 36);
		uh_track_signature(small, 64, 36, 64, sc);
	}
	aw = uh_track_signature_alike(sig, sw);
	ac = uh_track_signature_alike(sig, sc);
	if (aw - ac >= 0.15f && aw >= 0.5f)
		return TRK_WHOLE;
	if (ac - aw >= 0.15f && ac >= 0.5f)
		return TRK_CROP;
	return guess;
}

/* A whole-field frame: kept (armed), the click captured, the target followed. Returns 1 when tracked. */
static int trk_frame(Trk *k, Port *p, const ZoneFrameData *fr, uint64_t now, int keep, UhZoneTrackCmd *lock,
	int *lock_pending)
{
	const uint8_t *y, *uv;
	uint32_t ys, uvs, map_len = 0;
	void *map = NULL;
	uint64_t c0;
	int active = k->t.state != UH_TRACK_NONE, tracked = 0;

	if (!trk_ready(k))
		return 0;
	/* the CPU budget: UH_ZONE_TRK_BUDGET_PCT % of the time since, at most 60 ms saved up; a capture always runs */
	if (k->tok_at)
		k->tokens += (double)(now - k->tok_at) * UH_ZONE_TRK_BUDGET_PCT / 100.0;
	k->tok_at = now;
	if (k->tokens > 60000.0)
		k->tokens = 60000.0;
	if (k->tokens < 0 && !*lock_pending)
		return 0;
	c0 = cpu_us();
	if (frame_planes(p, fr, &y, &uv, &ys, &uvs, &map, &map_len) != 0)
		return 0;
	uh_track_resample(y, (int)ys, 0, 0, fr->u16Width, fr->u16Height, k->work, k->ww, k->wh);
	if (map)
		p->munmap_fn(map, map_len);
	k->have_whole = 1;
	if (keep || active || *lock_pending)
		uh_track_ring_push(&k->ring, k->work, k->ww, now);
	if (*lock_pending) {
		float x = (float)lock->x * (float)k->ww / UH_ZONE_UNIT, yy = (float)lock->y * (float)k->wh / UH_ZONE_UNIT;
		int from = uh_track_ring_find(&k->ring, now - (uint64_t)lock->age_ms * 1000u);
		int s = from >= 0 ? uh_track_lock_past(&k->t, &k->ring, from, x, yy, UH_ZONE_TRK_STEPS) : -1;
		*lock_pending = 0;
		k->out_since = 0;
		snprintf(k->err, sizeof(k->err), "%s", s < 0 ? "flat" : "");
		if (s < 0)
			uh_track_release(&k->t);
		fprintf(stderr, "[uh_zone] capture at %d,%d (%d ms ago, %d frames back): %s\n", lock->x, lock->y,
			lock->age_ms, from >= 0 ? k->ring.count - 1 - from : -1, s < 0 ? "nothing to follow" : "held");
		tracked = 1;
	} else if (active) {
		uh_track_frame(&k->t, k->work, k->ww);
		(void)uh_track_step(&k->t);
		tracked = 1;
	}
	{
		/* every frame taken counts against the budget, also one only kept while armed (2.1.26 charged only the
		 * tracked ones: armed, nothing held, every whole field at the sensor's 30 fps was resampled outside it) */
		uint64_t spent = cpu_us() - c0;
		k->tokens -= (double)spent;
		k->cpu_sum += spent;
	}
	if (tracked) {
		k->steps++;
		/* out of the frame UH_TRACK_OUT_MS = released (owner 2026-12-11), here too: the link may be gone */
		if (k->t.state == UH_TRACK_OUT) {
			if (!k->out_since)
				k->out_since = now;
			else if (now - k->out_since >= (uint64_t)UH_TRACK_OUT_MS * 1000u) {
				fprintf(stderr, "[uh_zone] target out of the frame %d ms: released\n", UH_TRACK_OUT_MS);
				trk_release(k, 1);
			}
		} else {
			k->out_since = 0;
		}
		trk_report(k);
	}
	return tracked;
}

static void trk_stats(Trk *k, uint64_t now, int mode)
{
	if (!k->stat_from)
		k->stat_from = now;
	if (now - k->stat_from >= 1000000u) {
		k->cpu = (double)k->cpu_sum * 100.0 / (double)(now - k->stat_from);
		k->fps = k->steps * 1e6 / (double)(now - k->stat_from);
		k->cpu_sum = 0;
		k->steps = 0;
		k->stat_from = now;
		trk_publish(k, mode);
	}
}

static void *worker(void *arg)
{
	Port port = { .fd = -1 };
	Overlay ov = { .fmt = UH_ZONE_FMT_RGB565 };
	Trk trk;
	uint64_t last = now_us(), last_compose = 0, stat_from = last, cpu_from = cpu_us();
	unsigned fps_count = 0, pics = 0, pic_err = 0;
	double fps = 0, cpu = 0;
	int cur16_x = -1, cur16_y = -1;
	/* the window is up (port1 + overlay) since / drew last at; it could not draw a picture with these settings */
	int up = 0, failed = 0;
	uint64_t drawn_us = 0, size_since = 0;
	UhZoneSettings failed_set = {0};
	UhZRect size_want = {0, 0, 0, 0};  /* the size asked for that is not made yet, since size_since */
	int scale_up = access(UH_ZONE_SCALE_UP_FLAG, F_OK) == 0;
	int trk_off = access(UH_ZONE_TRK_OFF_FLAG, F_OK) == 0;
	UhZoneTrackCmd lock = {0};
	int lock_pending = 0;
	(void)arg;

	memset(&trk, 0, sizeof(trk));
	if (trk_off)
		fprintf(stderr, "[uh_zone] tracker off (%s)\n", UH_ZONE_TRK_OFF_FLAG);

	while (g_run) {
		UhZoneSettings set;
		UhZoneTarget tgt;
		int yield, tx, ty, usb_shown, armed, release, mode, active, point, px, py;
		uint64_t now = now_us();
		uint32_t dt = (uint32_t)(now - last), ux, uy, uw, uh;
		const char *why = NULL;
		UhZRect size, win, crop_now = {0, 0, 0, 0};
		uint32_t sub_x = 0, sub_y = 0, sub_w = 0, sub_h = 0;
		int zoom_now = 0, native = 0;
		last = now;

		save_settled(0);
		pthread_mutex_lock(&g_lock);
		set = g_st.set;
		tgt = g_target;
		yield = g_yield;
		armed = now < g_arm_until;
		release = g_cmd_release;
		g_cmd_release = 0;
		point = g_point;
		px = g_point_x;
		py = g_point_y;
		if (g_cmd_lock_pending) {
			lock = g_cmd_lock;
			lock_pending = 1;
			g_cmd_lock_pending = 0;
		}
		pthread_mutex_unlock(&g_lock);
		if (trk_off)
			lock_pending = armed = 0;
		if (release) {
			lock_pending = 0;
			trk_release(&trk, 0);
			trk.err[0] = '\0';
		}
		active = trk.ready && trk.t.state != UH_TRACK_NONE;

		if (!set.enabled)
			failed = 0;
		if (failed && memcmp(&set, &failed_set, sizeof(set)))
			failed = 0;  /* other settings: try again */
		if (!set.enabled)
			why = "";
		else if (!g_in_w || !g_in_h)
			why = "no-input";
		else if (g_rgn_busy)
			why = "debug-osd";
		else if (uh_pip_port1_wanted())
			why = "usb-swap";
		else if (yield)
			why = "usb-priority";
		else if (!tgt.known && !active && !lock_pending)
			why = "no-target";
		else if (failed)
			why = "no-picture";

		/* what port1 is for now: 0 nothing, 1 the tracker alone (whole field), 2 window + tracker, 3 the window alone */
		{
			int trk_wanted = !trk_off && (armed || lock_pending || active);
			int port1_free = g_in_w && g_in_h && !uh_pip_port1_wanted();
			if (!why)
				mode = trk_wanted ? 2 : 3;
			else
				mode = trk_wanted && port1_free ? 1 : 0;
			if (trk_wanted && !port1_free) {
				snprintf(trk.err, sizeof(trk.err), "%s", uh_pip_port1_wanted() ? "usb-swap" : "no-input");
				if (active || lock_pending) {  /* blind: the station follows the target itself meanwhile */
					trk_release(&trk, 0);
					lock_pending = 0;
				}
			} else if (!strcmp(trk.err, "usb-swap") || !strcmp(trk.err, "no-input")) {
				trk.err[0] = '\0';
			}
		}
		if (mode != 2)
			trk.boot = 0;
		if (mode == 0) {
			up = 0;
			set_inactive(why);
			stand_by(&port, &ov, point, px, py, set.roi);
			cur16_x = cur16_y = -1;
			trk.have_whole = 0;
			trk_publish(&trk, 0);
			usleep(100000);
			continue;
		}
		if (mode == 1)
			set_inactive(why);

		/* where the window's crop goes: the camera's own target when it holds one, else the station's */
		if (active) {
			trk_unit(&trk, &tx, &ty);
		} else if (tgt.known) {
			uh_zone_target_now(&tgt, now, &tx, &ty);
		} else {
			tx = lock_pending ? lock.x : UH_ZONE_UNIT / 2;
			ty = lock_pending ? lock.y : UH_ZONE_UNIT / 2;
		}
		if (cur16_x < 0) {
			cur16_x = tx * 16;
			cur16_y = ty * 16;
		} else {
			uh_zone_ease(&cur16_x, &cur16_y, tx, ty, dt);
		}

		/* the window stays where the pilot put it, even over the target or the USB picture (owner 2026-12-10: it must
		 * not wander about the screen; the pilot moves it) */
		usb_shown = uh_pip_shown_rect(&ux, &uy, &uw, &uh);
		size = uh_zone_window_size(g_fw, g_fh, set.size);
		/* A new size means port1 and the overlay made again. The owner's camera died (MMU faults) right after
		 * several quick resizes: while the size keeps changing the window stays as it is, the new one is made once,
		 * after it stood UH_ZONE_RESIZE_SETTLE_MS. */
		if (port.enabled && (size.w != port.w || size.h != port.h) && mode != 1) {
			if (size.w != size_want.w || size.h != size_want.h) {
				size_want = size;
				size_since = now;
			}
			if (now - size_since < (uint64_t)UH_ZONE_RESIZE_SETTLE_MS * 1000u) {
				size.w = port.w;
				size.h = port.h;
			}
		}
		win = uh_zone_window_at(g_fw, g_fh, size, set.place, set.wx, set.wy);

		/* port1's size: the window's (also for the tracker alone while the zone is on: no new port at a capture) */
		{
			uint32_t pw = win.w, ph = win.h;
			if (mode == 1 && (!set.enabled || !pw || !ph)) {
				pw = UH_ZONE_TRK_WHOLE_W;
				ph = (uint32_t)((uint64_t)UH_ZONE_TRK_WHOLE_W * g_in_h / g_in_w) & ~1u;
			} else if (mode == 1 && port.enabled && port.w && port.h &&
				   (port.w != pw || port.h != ph) && now - size_since < (uint64_t)UH_ZONE_RESIZE_SETTLE_MS * 1000u) {
				pw = port.w;
				ph = port.h;
			}
			why = port_open(&port, pw, ph);
		}
		if (why) {
			up = 0;
			set_inactive(why);
			stand_by(&port, &ov, point, px, py, set.roi);
			snprintf(trk.err, sizeof(trk.err), "%s", why);
			trk_publish(&trk, 0);
			usleep(500000);
			continue;
		}
		if (mode == 1) {
			if (active)
				capture_roi(1, tx, ty, set.roi);
			else
				capture_roi(point, px, py, set.roi);
			port0_reset();
			overlay_off(&ov);
			up = 0;
		} else if (overlay_at(&ov, win) != 0) {
			up = 0;
			stand_down(&port, &ov);
			set_inactive("overlay");
			usleep(500000);
			continue;
		}

		/* the crops for the coming frames */
		{
			uint32_t cx = (uint32_t)((uint64_t)(cur16_x / 16) * g_in_w / UH_ZONE_UNIT);
			uint32_t cy = (uint32_t)((uint64_t)(cur16_y / 16) * g_in_h / UH_ZONE_UNIT);
			UhZRect all = {0, 0, g_in_w, g_in_h};
			int ask_whole = mode == 1;
			if (mode == 2) {
				/* the whole field every other frame (three in a row at the start, so its look is known) */
				ask_whole = trk.boot < 3 || !trk.asked[0];
				if (trk.boot < 3)
					trk.boot++;
			}
			if (mode != 1 && set.swap) {
				UhZoneCrop c0 = uh_zone_crop(g_in_w, g_in_h, cx, cy, set.zoom, g_fw, g_fh, scale_up);
				port0_crop(c0.hw);
				port_crop(&port, all);
				sub_x = sub_y = 0;
				sub_w = win.w << 16;
				sub_h = win.h << 16;
				crop_now = c0.hw;
				zoom_now = c0.hw.w ? (int)((uint64_t)g_in_w * 10 / c0.hw.w) : 0;
				native = uh_zone_native_zoom(g_in_w, g_fw);
				roi_off();
				ask_whole = mode == 2;  /* (swapped: port1 shows the whole field anyway) */
			} else if (mode != 1) {
				UhZoneCrop c = uh_zone_crop(g_in_w, g_in_h, cx, cy, set.zoom, win.w, win.h, scale_up);
				port0_reset();
				port_crop(&port, ask_whole ? all : c.hw);
				if (!ask_whole)
					trk.last_crop = c.hw;
				sub_x = c.sub_x;
				sub_y = c.sub_y;
				sub_w = c.sub_w;
				sub_h = c.sub_h;
				crop_now = c.want;
				zoom_now = set.zoom;
				native = uh_zone_native_zoom(g_in_w, win.w);
				roi_set(uh_zone_roi_rect(win, g_fw, g_fh), set.roi);
			} else {
				port_crop(&port, all);
			}
			trk.asked[2] = trk.asked[1];
			trk.asked[1] = trk.asked[0];
			trk.asked[0] = ask_whole;
		}

		/* a picture from port1: drained every frame; the window's drawn as often as the stream takes frames, the
		 * whole field's tracked */
		{
			ZoneBufInfo buf;
			MI_S32 handle = 0;
			uint32_t stream_fps = g_fps ? *g_fps : 0, rate;
			int got = 1;
			if (port.fd >= 0) {
				fd_set rf;
				struct timeval tv = {0, 50000};
				FD_ZERO(&rf);
				FD_SET(port.fd, &rf);
				if (select(port.fd + 1, &rf, NULL, NULL, &tv) <= 0)
					got = 0;
			}
			if (got) {
				memset(&buf, 0, sizeof(buf));
				if (port.get_buf(&port.port, &buf, &handle) != 0) {
					if (port.fd < 0)
						usleep(5000);
					got = 0;
				}
			}
			now = now_us();
			if (!up && mode != 1) {
				up = 1;
				drawn_us = now;
			}
			if (got) {
				int kind = mode == 1 ? TRK_WHOLE : mode == 3 ? TRK_CROP : TRK_CROP;
				if (buf.eBufType == ZONE_BUFDATA_FRAME && mode == 2) {
					if (set.swap) {
						kind = TRK_WHOLE;  /* swapped: port1 always shows the whole field; it is drawn too */
					} else {
						const uint8_t *yp, *uvp;
						uint32_t ys, uvs, ml = 0;
						void *mp = NULL;
						kind = trk.asked[1];
						if (frame_planes(&port, &buf.stFrameData, &yp, &uvp, &ys, &uvs, &mp, &ml) == 0) {
							kind = trk_kind(&trk, yp, buf.stFrameData.u16Width, buf.stFrameData.u16Height, ys);
							if (mp)
								port.munmap_fn(mp, ml);
						}
					}
				}
				if (buf.eBufType == ZONE_BUFDATA_FRAME && kind == TRK_WHOLE && mode != 3)
					(void)trk_frame(&trk, &port, &buf.stFrameData, now, armed, &lock, &lock_pending);
				rate = stream_fps ? stream_fps : UH_ZONE_FPS_MAX;
				if (rate > UH_ZONE_FPS_MAX)
					rate = UH_ZONE_FPS_MAX;
				if (rate < 5)
					rate = 5;
				if (mode != 1 && buf.eBufType == ZONE_BUFDATA_FRAME && (kind == TRK_CROP || set.swap) &&
					now - last_compose + 2000u >= 1000000u / rate) {
					last_compose = now;
					if (compose(&port, &ov, &buf.stFrameData, sub_x, sub_y, sub_w, sub_h) == 0) {
						fps_count++;
						pics++;
						drawn_us = now;
					} else {
						pic_err++;
					}
				}
				port.put_buf(handle);
			}
			trk_stats(&trk, now, mode == 1 ? 1 : mode == 2 ? 2 : 0);
			if (mode != 1 && now - drawn_us >= (uint64_t)UH_ZONE_NO_PICTURE_MS * 1000u) {
				/* no picture drawn for so long (frames not readable, or none come): no black window over the
				 * video; the station shows its own. Tried again when the pilot changes a setting. */
				fprintf(stderr, "[uh_zone] no picture for %u ms (%u drawn, %u not): window off\n",
					UH_ZONE_NO_PICTURE_MS, pics, pic_err);
				failed = 1;
				failed_set = set;
				up = 0;
				stand_down(&port, &ov);
				set_inactive("no-picture");
				pthread_mutex_lock(&g_lock);
				g_st.pics = pics;
				g_st.pic_err = pic_err;
				pthread_mutex_unlock(&g_lock);
				continue;
			}
			if (!got || mode == 1)
				continue;
		}
		if (now - stat_from >= 2000000u) {
			uint64_t c = cpu_us();
			fps = fps_count * 1e6 / (double)(now - stat_from);
			cpu = (double)(c - cpu_from) * 100.0 / (double)(now - stat_from);
			stat_from = now;
			cpu_from = c;
			fps_count = 0;
		}
		pthread_mutex_lock(&g_lock);
		g_st.active = 1;
		g_st.target = 1;
		g_st.usb_shown = usb_shown;
		g_st.fps = fps;
		g_st.cpu = cpu;
		g_st.win = win;
		g_st.native = native;
		g_st.zoom_now = zoom_now;
		g_st.crop = crop_now;
		g_st.pics = pics;
		g_st.pic_err = pic_err;
		snprintf(g_st.fmt, sizeof(g_st.fmt), "%s", ov.fmt == UH_ZONE_FMT_RGB565 ? "rgb565" : "argb1555");
		g_st.roi_on = g_roi_on;
		g_st.error[0] = '\0';
		pthread_mutex_unlock(&g_lock);
	}
	stand_down(&port, &ov);
	set_inactive("");
	save_settled(1);
	if (trk.ready) {
		uh_track_free(&trk.t);
		uh_track_ring_free(&trk.ring);
		free(trk.work);
	}
	if (port.lib)
		dlclose(port.lib);
	return NULL;
}

/* ── The station's commands ─────────────────────────────────────────────────────────────────────────────────── */
/* Under g_lock. Returns what apply_query returned. */
static int take_query(const char *query, char *err, size_t errlen)
{
	uint64_t now = now_us();
	UhZoneTrackCmd cmd;
	char rest[256];
	int changed, tk = uh_zone_track_split(query, &cmd, rest, sizeof(rest), err, errlen);
	if (tk < 0)
		return -1;
	if (tk > 0) {
		if (cmd.arm)
			g_arm_until = now + (uint64_t)UH_ZONE_ARM_MS * 1000u;
		if (cmd.release) {
			g_cmd_release = 1;
			g_cmd_lock_pending = 0;
		}
		if (cmd.lock) {
			g_cmd_lock = cmd;
			g_cmd_lock_pending = 1;
			g_cmd_release = 0;
		}
		if (cmd.point > 0) {
			g_point = 1;
			g_point_x = cmd.x;
			g_point_y = cmd.y;
		} else if (cmd.point < 0) {
			g_point = 0;
		}
		g_st.pt = g_point;
		g_st.pt_x = g_point_x;
		g_st.pt_y = g_point_y;
	}
	changed = uh_zone_apply_query(rest, &g_st.set, &g_target, now, err, errlen);
	/* Not written here: a dragged slider sends many queries a second, and each write of /etc (the flash's jffs2
	 * overlay) cost the camera's CPU (its garbage collector) right while the window was being resized. The worker
	 * writes them once they stood UH_ZONE_SAVE_SETTLE_MS (save_settled). */
	if (changed > 0 && (changed & UH_ZONE_Q_SETTINGS))
		g_save_due = now + (uint64_t)UH_ZONE_SAVE_SETTLE_MS * 1000u;
	g_st.target = g_target.known;
	return changed;
}

static int handle_zone(int fd, const HttpRequest *req, void *ctx)
{
	char json[600], err[64];
	int changed;
	(void)ctx;

	pthread_mutex_lock(&g_lock);
	changed = take_query(req->query, err, sizeof(err));
	g_st.frame_w = g_fw;
	g_st.frame_h = g_fh;
	g_st.in_w = g_in_w;
	g_st.in_h = g_in_h;
	if (changed >= 0 && uh_zone_status_json(json, sizeof(json), &g_st) < 0)
		snprintf(json, sizeof(json), "{\"ok\":false,\"error\":\"status\"}");
	pthread_mutex_unlock(&g_lock);
	if (changed < 0) {
		char body[128];
		snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", err);
		return httpd_send_json(fd, 400, body);
	}
	return httpd_send_json(fd, 200, json);
}

/* The agent's fast path: one query per datagram, from the camera itself only. */
static void *udp_loop(void *arg)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a;
	struct timeval tv = {0, 200000};
	(void)arg;

	if (s < 0)
		return NULL;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(UH_ZONE_UDP_PORT);
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
		fprintf(stderr, "[uh_zone] UDP 127.0.0.1:%d: %s\n", UH_ZONE_UDP_PORT, strerror(errno));
		close(s);
		return NULL;
	}
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	pthread_mutex_lock(&g_lock);
	g_udp_sock = s;
	pthread_mutex_unlock(&g_lock);
	while (g_run) {
		char buf[200], err[64];
		struct sockaddr_in from;
		socklen_t fl = sizeof(from);
		ssize_t n = recvfrom(s, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &fl);
		if (n <= 0)
			continue;
		if (from.sin_addr.s_addr != htonl(INADDR_LOOPBACK))
			continue;
		buf[n] = '\0';
		while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
			buf[--n] = '\0';
		pthread_mutex_lock(&g_lock);
		(void)take_query(buf, err, sizeof(err));
		g_reply = from;  /* the agent: the camera's tracker answers it (uh_zone_track_report) */
		g_reply_set = 1;
		pthread_mutex_unlock(&g_lock);
	}
	pthread_mutex_lock(&g_lock);
	g_udp_sock = -1;
	g_reply_set = 0;
	pthread_mutex_unlock(&g_lock);
	close(s);
	return NULL;
}

int uh_zone_active(void)
{
	int a;
	pthread_mutex_lock(&g_lock);
	a = g_st.active;
	pthread_mutex_unlock(&g_lock);
	return a;
}

void uh_zone_usb_yield(int yield)
{
	pthread_mutex_lock(&g_lock);
	g_yield = yield ? 1 : 0;
	pthread_mutex_unlock(&g_lock);
}

void uh_zone_start(uint32_t frame_w, uint32_t frame_h, uint32_t in_w, uint32_t in_h, int venc_chn,
	const volatile uint32_t *fps, int rgn_busy)
{
	pthread_mutex_lock(&g_lock);
	if (!g_loaded) {
		uh_zone_defaults(&g_st.set);
		(void)uh_zone_settings_load(UH_ZONE_CONF, &g_st.set);
		g_loaded = 1;
	}
	pthread_mutex_unlock(&g_lock);
	if (!g_routes) {
		if (venc_httpd_route("GET", "/api/v1/zone", handle_zone, NULL) == 0)
			g_routes = 1;
		else
			fprintf(stderr, "[uh_zone] could not add /api/v1/zone\n");
	}
	if (g_worker_started)
		return;
	g_fw = frame_w;
	g_fh = frame_h;
	g_in_w = in_w & ~1u;
	g_in_h = in_h & ~1u;
	g_venc_chn = venc_chn;
	g_fps = fps;
	g_rgn_busy = rgn_busy;
	g_port0_cropped = 0;
	g_roi_on = 0;
	g_run = 1;
	if (pthread_create(&g_worker, NULL, worker, NULL) == 0)
		g_worker_started = 1;
	else
		g_run = 0;
	if (g_run && pthread_create(&g_udp, NULL, udp_loop, NULL) == 0)
		g_udp_started = 1;
	fprintf(stderr, "[uh_zone] ready: frame %ux%u, sensor picture %ux%u\n", frame_w, frame_h, in_w, in_h);
}

void uh_zone_stop(void)
{
	if (!g_worker_started)
		return;
	g_run = 0;
	pthread_join(g_worker, NULL);
	g_worker_started = 0;
	if (g_udp_started) {
		pthread_join(g_udp, NULL);
		g_udp_started = 0;
	}
}
