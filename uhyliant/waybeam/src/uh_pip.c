/*
 * FPV Uhyliant picture-in-picture on Star6E (SSC30KQ) — see include/uh_pip.h.
 *
 * Threads: one worker owns the USB camera (V4L2), the MI_RGN overlay and VPE port1; while swapped, a reader drains
 * port1 at line rate (an undrained port stalls the VPE) and keeps the newest small NV12 frame. HTTP handlers only
 * touch the settings/status under g_lock.
 *
 * Load on the camera's CPU: the small picture is composed at most UH_PIP_FPS times a second (nearest-neighbour,
 * YUV → ARGB1555 into the overlay canvas); when swapped the whole frame is drawn at UH_PIP_FPS_SWAP. NOT verified
 * on a real SSC30KQ yet (test day: CPU, the overlay format, port1 geometry, UVC cameras and capture cards).
 */
#include "uh_pip.h"
#include "uh_pip_core.h"

#include "star6e.h"
#include "star6e_vpe_ports.h"
#include "venc_httpd.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>

#define UH_PIP_CONF "/etc/uhpip.conf"
#define UH_PIP_FPS 15           /* small picture, composed per second */
#define UH_PIP_FPS_SWAP 10      /* the whole frame when swapped */
#define UH_PIP_SCAN_MS 2000     /* look for a USB camera this often */
#define UH_PIP_MAX_W 720        /* biggest USB picture taken (analog capture cards: 720x576) */
#define UH_PIP_MAX_H 576
#define UH_PIP_BUFS 3
#define UH_PIP_RGN_HANDLE 7     /* ours; the debug OSD uses 0 */
#define UH_PIP_RGN_SETTLE_US 50000
#define UH_PIP_PORT 1
#define UH_PIP_PORT_OWNER "pip"
#define UH_PIP_PORT_MIN_OPEN_MS 750   /* never disable port1 sooner (Waybeam's luma tap: kernel panic otherwise) */
#define UH_PIP_PORT_COOLDOWN_MS 500   /* nor reopen it sooner */
#define UH_PIP_PORT_FIRST_FRAME_MS 1000

/* ── MI_RGN (layouts as in Waybeam's debug_osd.c, the SigmaStar SDK's) ─────────────────────────────────────── */
enum { RGN_PIXFMT_ARGB1555 = 0 };
enum { RGN_TYPE_OSD = 0 };
typedef struct { unsigned int width, height; } RgnSize;
typedef struct { int type; int pix_fmt; RgnSize size; } RgnCnf;
typedef struct { int inv_col_on; int lower_than_thresh; unsigned int lum_thresh;
	unsigned short div_w, div_h; } RgnInv;
typedef struct { unsigned int layer; int const_alpha_on; unsigned char bg_fg_alpha[2]; RgnInv invert; } RgnOsd;
typedef struct { unsigned int x, y; } RgnPoint;
typedef struct { unsigned int layer; RgnSize size; unsigned int color; } RgnCover;
typedef struct { int show; RgnPoint point; union { RgnCover cover; RgnOsd osd; }; } RgnChn;
typedef struct { unsigned char alpha, red, green, blue; } RgnPale;
typedef struct { RgnPale element[256]; } RgnPal;
typedef struct {
	uint64_t phy;
	unsigned long virt;
	struct { uint32_t w, h; } size;
	uint32_t stride;
	int pix_fmt;
} RgnCanvas;
#define RGN_MODID_VPE 0

typedef struct {
	void *lib;
	int (*init)(RgnPal *);
	int (*deinit)(void);
	int (*create)(unsigned int, RgnCnf *);
	int (*destroy)(unsigned int);
	int (*attach)(unsigned int, i6_sys_bind *, RgnChn *);
	int (*detach)(unsigned int, i6_sys_bind *);
	int (*canvas)(unsigned int, RgnCanvas *);
	int (*update)(unsigned int);
	int inited;
	int attached;
	UhRect rect;  /* where the region sits in the frame, and its size */
	i6_sys_bind bind;
} Rgn;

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
} PipFrameData;
typedef struct {
	MI_U64 u64Pts, u64SidebandMsg;
	int eBufType;
	MI_BOOL bEndOfStream, bUsrBuf;
	MI_U32 u32SequenceNumber;
	MI_BOOL bDrop;
	union { PipFrameData stFrameData; MI_U8 reserved_union[512]; };
	MI_U8 u8CusFlag;
} PipBufInfo;
#define PIP_BUFDATA_FRAME 1

typedef struct {
	void *lib;
	MI_S32 (*get_fd)(MI_SYS_ChnPort_t *, MI_S32 *);
	MI_S32 (*close_fd)(MI_S32);
	MI_S32 (*get_buf)(MI_SYS_ChnPort_t *, PipBufInfo *, MI_S32 *);
	MI_S32 (*put_buf)(MI_S32);
	MI_S32 (*mmap_fn)(MI_U64, MI_U32, void **, MI_U8);
	MI_S32 (*munmap_fn)(void *, MI_U32);
	int claimed, enabled;
	MI_SYS_ChnPort_t port;
	uint32_t w, h;
	pthread_t reader;
	int reader_started;
	volatile int reader_run;
	pthread_mutex_t lock;
	uint8_t *frame;       /* newest picture: NV12, packed (stride = w) */
	int have_frame;
	uint64_t frames;
	uint64_t open_us, close_us;
	uint64_t copy_us;
} Tap;

/* ── USB camera (V4L2) ──────────────────────────────────────────────────────────────────────────────────────── */
typedef struct {
	int fd;
	char path[16];
	uint32_t fourcc;      /* chosen format, 0 = none we compose */
	uint32_t w, h, stride;
	int streaming;
	void *mem[UH_PIP_BUFS];
	size_t len[UH_PIP_BUFS];
	int nbufs;
} Usb;

/* ── State ──────────────────────────────────────────────────────────────────────────────────────────────────── */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static UhPipStatus g_st;        /* settings + status, under g_lock */
static int g_loaded;
static int g_routes;
static pthread_t g_worker;
static int g_worker_started;
static volatile int g_run;
static uint32_t g_fw, g_fh;
static int g_rgn_busy;

static uint64_t now_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void set_error(const char *code)
{
	pthread_mutex_lock(&g_lock);
	snprintf(g_st.error, sizeof(g_st.error), "%s", code ? code : "");
	pthread_mutex_unlock(&g_lock);
}

static void set_active(int active, double fps)
{
	pthread_mutex_lock(&g_lock);
	g_st.active = active;
	g_st.fps = fps;
	pthread_mutex_unlock(&g_lock);
}

static const char *fourcc_text(uint32_t f, char out[5])
{
	out[0] = (char)(f & 0xff);
	out[1] = (char)((f >> 8) & 0xff);
	out[2] = (char)((f >> 16) & 0xff);
	out[3] = (char)((f >> 24) & 0xff);
	out[4] = '\0';
	return out;
}

/* ── V4L2 ───────────────────────────────────────────────────────────────────────────────────────────────────── */
static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;
	do
		r = ioctl(fd, req, arg);
	while (r < 0 && errno == EINTR);
	return r;
}

static int fourcc_rank(uint32_t f)
{
	switch (f) {
	case V4L2_PIX_FMT_YUYV: return 3;
	case V4L2_PIX_FMT_NV12: return 2;
	case V4L2_PIX_FMT_UYVY: return 1;
	default: return 0;
	}
}

/* The biggest size not over UH_PIP_MAX_W x UH_PIP_MAX_H (else the smallest the camera has). */
static void pick_size(int fd, uint32_t fourcc, uint32_t *w, uint32_t *h)
{
	struct v4l2_frmsizeenum fs;
	uint32_t best_w = 0, best_h = 0, small_w = 0, small_h = 0;

	*w = 640;
	*h = 480;
	memset(&fs, 0, sizeof(fs));
	fs.pixel_format = fourcc;
	for (fs.index = 0; xioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fs) == 0; fs.index++) {
		if (fs.type != V4L2_FRMSIZE_TYPE_DISCRETE) {
			uint32_t mw = fs.stepwise.max_width, mh = fs.stepwise.max_height;
			*w = mw < 640 ? mw : 640;
			*h = mh < 480 ? mh : 480;
			return;
		}
		uint32_t fw = fs.discrete.width, fh = fs.discrete.height;
		if (fw <= UH_PIP_MAX_W && fh <= UH_PIP_MAX_H && fw * fh > best_w * best_h) {
			best_w = fw;
			best_h = fh;
		}
		if (!small_w || fw * fh < small_w * small_h) {
			small_w = fw;
			small_h = fh;
		}
	}
	if (best_w) {
		*w = best_w;
		*h = best_h;
	} else if (small_w) {
		*w = small_w;
		*h = small_h;
	}
}

static void usb_close(Usb *u)
{
	if (u->fd < 0)
		return;
	if (u->streaming) {
		enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		(void)xioctl(u->fd, VIDIOC_STREAMOFF, &t);
		u->streaming = 0;
	}
	for (int i = 0; i < u->nbufs; i++)
		if (u->mem[i] && u->mem[i] != MAP_FAILED)
			munmap(u->mem[i], u->len[i]);
	u->nbufs = 0;
	close(u->fd);
	u->fd = -1;
}

static void usb_publish(const Usb *u, const struct v4l2_capability *cap, uint32_t any_fourcc, uint32_t fps)
{
	pthread_mutex_lock(&g_lock);
	memset(&g_st.usb, 0, sizeof(g_st.usb));
	if (u && u->fd >= 0) {
		g_st.usb.present = 1;
		g_st.usb.supported = u->fourcc != 0;
		snprintf(g_st.usb.name, sizeof(g_st.usb.name), "%s", cap ? (const char *)cap->card : "");
		fourcc_text(u->fourcc ? u->fourcc : any_fourcc, g_st.usb.format);
		g_st.usb.width = u->w;
		g_st.usb.height = u->h;
		g_st.usb.fps = fps;
	}
	pthread_mutex_unlock(&g_lock);
}

/* Look for a capture device; open it and choose a format and size (not streaming yet). */
static int usb_find(Usb *u)
{
	for (int n = 0; n < 8; n++) {
		struct v4l2_capability cap;
		struct v4l2_fmtdesc fd;
		struct v4l2_format fmt;
		struct v4l2_streamparm parm;
		uint32_t best = 0, any = 0, fps = 0;
		int rank = 0;

		snprintf(u->path, sizeof(u->path), "/dev/video%d", n);
		u->fd = open(u->path, O_RDWR | O_NONBLOCK);
		if (u->fd < 0)
			continue;
		memset(&cap, 0, sizeof(cap));
		if (xioctl(u->fd, VIDIOC_QUERYCAP, &cap) < 0) {
			usb_close(u);
			continue;
		}
		{
			uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
			if (!(caps & V4L2_CAP_VIDEO_CAPTURE) || !(caps & V4L2_CAP_STREAMING)) {
				usb_close(u);
				continue;
			}
		}
		memset(&fd, 0, sizeof(fd));
		fd.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		for (fd.index = 0; xioctl(u->fd, VIDIOC_ENUM_FMT, &fd) == 0; fd.index++) {
			if (!any)
				any = fd.pixelformat;
			if (fourcc_rank(fd.pixelformat) > rank) {
				rank = fourcc_rank(fd.pixelformat);
				best = fd.pixelformat;
			}
		}
		u->fourcc = 0;
		u->w = u->h = u->stride = 0;
		if (best) {
			uint32_t w, h;
			pick_size(u->fd, best, &w, &h);
			memset(&fmt, 0, sizeof(fmt));
			fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
			fmt.fmt.pix.width = w;
			fmt.fmt.pix.height = h;
			fmt.fmt.pix.pixelformat = best;
			fmt.fmt.pix.field = V4L2_FIELD_ANY;
			if (xioctl(u->fd, VIDIOC_S_FMT, &fmt) == 0 && fmt.fmt.pix.pixelformat == best &&
			    fmt.fmt.pix.width >= 64 && fmt.fmt.pix.height >= 48) {
				u->fourcc = best;
				u->w = fmt.fmt.pix.width;
				u->h = fmt.fmt.pix.height;
				u->stride = fmt.fmt.pix.bytesperline ? fmt.fmt.pix.bytesperline
					: (best == V4L2_PIX_FMT_NV12 ? u->w : u->w * 2);
				memset(&parm, 0, sizeof(parm));
				parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
				parm.parm.capture.timeperframe.numerator = 1;
				parm.parm.capture.timeperframe.denominator = 30;
				(void)xioctl(u->fd, VIDIOC_S_PARM, &parm);
				if (xioctl(u->fd, VIDIOC_G_PARM, &parm) == 0 && parm.parm.capture.timeperframe.numerator)
					fps = parm.parm.capture.timeperframe.denominator /
						parm.parm.capture.timeperframe.numerator;
			}
		}
		usb_publish(u, &cap, any, fps);
		fprintf(stderr, "[uh_pip] USB camera %s \"%s\": %s %ux%u %u fps\n", u->path, (const char *)cap.card,
			u->fourcc ? "using" : "no format we compose", u->w, u->h, fps);
		return 0;
	}
	usb_publish(NULL, NULL, 0, 0);
	return -1;
}

static int usb_alive(Usb *u)
{
	struct v4l2_capability cap;
	return xioctl(u->fd, VIDIOC_QUERYCAP, &cap) == 0;
}

static int usb_start(Usb *u)
{
	struct v4l2_requestbuffers req;
	enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;

	if (u->streaming)
		return 0;
	memset(&req, 0, sizeof(req));
	req.count = UH_PIP_BUFS;
	req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	req.memory = V4L2_MEMORY_MMAP;
	if (xioctl(u->fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 2)
		return -1;
	u->nbufs = (int)(req.count > UH_PIP_BUFS ? UH_PIP_BUFS : req.count);
	for (int i = 0; i < u->nbufs; i++) {
		struct v4l2_buffer b;
		memset(&b, 0, sizeof(b));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = (uint32_t)i;
		if (xioctl(u->fd, VIDIOC_QUERYBUF, &b) < 0)
			return -1;
		u->len[i] = b.length;
		u->mem[i] = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, u->fd, b.m.offset);
		if (u->mem[i] == MAP_FAILED)
			return -1;
		if (xioctl(u->fd, VIDIOC_QBUF, &b) < 0)
			return -1;
	}
	if (xioctl(u->fd, VIDIOC_STREAMON, &t) < 0)
		return -1;
	u->streaming = 1;
	return 0;
}

/* Stop streaming but keep the device open (the station still sees it plugged in). */
static void usb_stop(Usb *u)
{
	struct v4l2_requestbuffers req;
	enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;

	if (!u->streaming)
		return;
	(void)xioctl(u->fd, VIDIOC_STREAMOFF, &t);
	for (int i = 0; i < u->nbufs; i++)
		if (u->mem[i] && u->mem[i] != MAP_FAILED)
			munmap(u->mem[i], u->len[i]);
	u->nbufs = 0;
	memset(&req, 0, sizeof(req));
	req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	req.memory = V4L2_MEMORY_MMAP;
	(void)xioctl(u->fd, VIDIOC_REQBUFS, &req);
	u->streaming = 0;
}

/* ── MI_RGN overlay ─────────────────────────────────────────────────────────────────────────────────────────── */
static int rgn_load(Rgn *r)
{
	if (r->lib)
		return 0;
	r->lib = dlopen("libmi_rgn.so", RTLD_LAZY | RTLD_GLOBAL);
	if (!r->lib)
		return -1;
	r->init = (int (*)(RgnPal *))dlsym(r->lib, "MI_RGN_Init");
	r->deinit = (int (*)(void))dlsym(r->lib, "MI_RGN_DeInit");
	r->create = (int (*)(unsigned int, RgnCnf *))dlsym(r->lib, "MI_RGN_Create");
	r->destroy = (int (*)(unsigned int))dlsym(r->lib, "MI_RGN_Destroy");
	r->attach = (int (*)(unsigned int, i6_sys_bind *, RgnChn *))dlsym(r->lib, "MI_RGN_AttachToChn");
	r->detach = (int (*)(unsigned int, i6_sys_bind *))dlsym(r->lib, "MI_RGN_DetachFromChn");
	r->canvas = (int (*)(unsigned int, RgnCanvas *))dlsym(r->lib, "MI_RGN_GetCanvasInfo");
	r->update = (int (*)(unsigned int))dlsym(r->lib, "MI_RGN_UpdateCanvas");
	if (!r->init || !r->deinit || !r->create || !r->destroy || !r->attach || !r->detach || !r->canvas ||
	    !r->update) {
		dlclose(r->lib);
		r->lib = NULL;
		return -1;
	}
	return 0;
}

static void rgn_off(Rgn *r)
{
	if (r->attached) {
		r->detach(UH_PIP_RGN_HANDLE, &r->bind);
		/* a frame mid-composite may still read the canvas (Waybeam's debug OSD: MMU fault otherwise) */
		usleep(UH_PIP_RGN_SETTLE_US);
		r->destroy(UH_PIP_RGN_HANDLE);
		r->attached = 0;
	}
	memset(&r->rect, 0, sizeof(r->rect));
}

static void rgn_deinit(Rgn *r)
{
	rgn_off(r);
	if (r->inited) {
		r->deinit();
		r->inited = 0;
	}
	if (r->lib) {
		dlclose(r->lib);
		r->lib = NULL;
	}
}

/* The overlay at rect (created again only when it moved or changed size). */
static int rgn_set(Rgn *r, UhRect rect)
{
	RgnCnf cnf;
	RgnChn chn;
	RgnCanvas cv;

	if (r->attached && !memcmp(&r->rect, &rect, sizeof(rect)))
		return 0;
	rgn_off(r);
	if (rgn_load(r) != 0)
		return -1;
	if (!r->inited) {
		RgnPal pal;
		memset(&pal, 0, sizeof(pal));
		if (r->init(&pal) != 0)
			return -1;
		r->inited = 1;
	}
	memset(&cnf, 0, sizeof(cnf));
	cnf.type = RGN_TYPE_OSD;
	cnf.pix_fmt = RGN_PIXFMT_ARGB1555;
	cnf.size.width = rect.w;
	cnf.size.height = rect.h;
	if (r->create(UH_PIP_RGN_HANDLE, &cnf) != 0)
		return -1;
	memset(&chn, 0, sizeof(chn));
	chn.show = 1;
	chn.point.x = rect.x;
	chn.point.y = rect.y;
	chn.osd.layer = 0;
	chn.osd.const_alpha_on = 0;
	chn.osd.bg_fg_alpha[0] = 0x00;  /* ARGB1555 alpha bit 0: see-through */
	chn.osd.bg_fg_alpha[1] = 0xFF;  /* alpha bit 1: opaque */
	r->bind.module = RGN_MODID_VPE;
	r->bind.device = 0;
	r->bind.channel = 0;
	r->bind.port = 0;
	if (r->attach(UH_PIP_RGN_HANDLE, &r->bind, &chn) != 0) {
		r->destroy(UH_PIP_RGN_HANDLE);
		return -1;
	}
	r->attached = 1;
	r->rect = rect;
	if (r->canvas(UH_PIP_RGN_HANDLE, &cv) == 0 && cv.virt) {
		UhRect all = {0, 0, rect.w, rect.h};
		uh_pip_fill_argb1555((uint8_t *)(uintptr_t)cv.virt, cv.stride, all, UH_PIP_BLACK);
		r->update(UH_PIP_RGN_HANDLE);
	}
	fprintf(stderr, "[uh_pip] overlay %ux%u at %u,%u\n", rect.w, rect.h, rect.x, rect.y);
	return 0;
}

/* ── VPE port1: the main camera, small (only while swapped) ─────────────────────────────────────────────────── */
static Tap g_tap = { .lock = PTHREAD_MUTEX_INITIALIZER };

static int tap_load(Tap *t)
{
	if (t->lib)
		return 0;
	t->lib = dlopen("libmi_sys.so", RTLD_LAZY | RTLD_GLOBAL);
	if (!t->lib)
		return -1;
	t->get_fd = (MI_S32 (*)(MI_SYS_ChnPort_t *, MI_S32 *))dlsym(t->lib, "MI_SYS_GetFd");
	t->close_fd = (MI_S32 (*)(MI_S32))dlsym(t->lib, "MI_SYS_CloseFd");
	t->get_buf = (MI_S32 (*)(MI_SYS_ChnPort_t *, PipBufInfo *, MI_S32 *))dlsym(t->lib,
		"MI_SYS_ChnOutputPortGetBuf");
	t->put_buf = (MI_S32 (*)(MI_S32))dlsym(t->lib, "MI_SYS_ChnOutputPortPutBuf");
	t->mmap_fn = (MI_S32 (*)(MI_U64, MI_U32, void **, MI_U8))dlsym(t->lib, "MI_SYS_Mmap");
	t->munmap_fn = (MI_S32 (*)(void *, MI_U32))dlsym(t->lib, "MI_SYS_Munmap");
	if (!t->get_buf || !t->put_buf || !t->mmap_fn || !t->munmap_fn)
		return -1;
	return 0;
}

static void tap_copy(Tap *t, const PipFrameData *fr)
{
	uint32_t ys = fr->u32Stride[0] ? fr->u32Stride[0] : fr->u16Width;
	uint32_t uvs = fr->u32Stride[1] ? fr->u32Stride[1] : ys;
	uint32_t w = fr->u16Width < t->w ? fr->u16Width : t->w;
	uint32_t h = fr->u16Height < t->h ? fr->u16Height : t->h;
	void *yv = NULL, *uvv = NULL;

	if (!fr->phyAddr[0] || !fr->phyAddr[1] || !w || !h)
		return;
	if (t->mmap_fn(fr->phyAddr[0], ys * fr->u16Height, &yv, 0) != 0 || !yv)
		return;
	if (t->mmap_fn(fr->phyAddr[1], uvs * (fr->u16Height / 2u), &uvv, 0) != 0 || !uvv) {
		t->munmap_fn(yv, ys * fr->u16Height);
		return;
	}
	pthread_mutex_lock(&t->lock);
	for (uint32_t j = 0; j < h; j++)
		memcpy(t->frame + (size_t)j * t->w, (const uint8_t *)yv + (size_t)j * ys, w);
	for (uint32_t j = 0; j < h / 2; j++)
		memcpy(t->frame + (size_t)t->w * t->h + (size_t)j * t->w, (const uint8_t *)uvv + (size_t)j * uvs, w);
	t->have_frame = 1;
	pthread_mutex_unlock(&t->lock);
	t->munmap_fn(uvv, uvs * (fr->u16Height / 2u));
	t->munmap_fn(yv, ys * fr->u16Height);
}

/* Drains every frame (an undrained port stalls the VPE); copies one only as often as it is composed. */
static void *tap_reader(void *arg)
{
	Tap *t = arg;
	MI_S32 fd = -1;

	if (t->get_fd && t->get_fd(&t->port, &fd) != 0)
		fd = -1;
	while (t->reader_run) {
		PipBufInfo buf;
		MI_S32 handle = 0;
		if (fd >= 0) {
			fd_set rf;
			struct timeval tv = {0, 50000};
			FD_ZERO(&rf);
			FD_SET(fd, &rf);
			if (select(fd + 1, &rf, NULL, NULL, &tv) <= 0)
				continue;
		}
		memset(&buf, 0, sizeof(buf));
		if (t->get_buf(&t->port, &buf, &handle) != 0) {
			if (fd < 0)
				usleep(2000);
			continue;
		}
		if (buf.eBufType == PIP_BUFDATA_FRAME) {
			uint64_t now = now_us();
			__atomic_fetch_add(&t->frames, 1, __ATOMIC_RELAXED);
			if (now - t->copy_us >= 1000000u / UH_PIP_FPS_SWAP) {
				t->copy_us = now;
				tap_copy(t, &buf.stFrameData);
			}
		}
		t->put_buf(handle);
	}
	if (fd >= 0 && t->close_fd)
		t->close_fd(fd);
	return NULL;
}

static void tap_close(Tap *t)
{
	if (!t->enabled && !t->claimed)
		return;
	if (t->enabled) {
		uint64_t safe = t->open_us + (uint64_t)UH_PIP_PORT_MIN_OPEN_MS * 1000u, now = now_us();
		if (now < safe)
			usleep((useconds_t)(safe - now));  /* the reader keeps draining meanwhile */
	}
	if (t->reader_started) {
		t->reader_run = 0;
		pthread_join(t->reader, NULL);
		t->reader_started = 0;
	}
	if (t->enabled) {
		/* drain what is buffered, then depth 0, then disable (Waybeam's safe order) */
		for (int empty = 0, n = 0; empty < 2 && n < 64;) {
			PipBufInfo buf;
			MI_S32 handle = 0;
			memset(&buf, 0, sizeof(buf));
			if (t->get_buf(&t->port, &buf, &handle) != 0) {
				empty++;
				usleep(2000);
				continue;
			}
			empty = 0;
			n++;
			t->put_buf(handle);
		}
		(void)MI_SYS_SetChnOutputPortDepth(&t->port, 0, 0);
		(void)MI_VPE_DisablePort(0, UH_PIP_PORT);
		t->enabled = 0;
	}
	if (t->claimed) {
		star6e_vpe_port1_release(UH_PIP_PORT_OWNER);
		t->claimed = 0;
	}
	pthread_mutex_lock(&t->lock);
	free(t->frame);
	t->frame = NULL;
	t->have_frame = 0;
	pthread_mutex_unlock(&t->lock);
	t->close_us = now_us();
}

/* Port1 at w x h NV12. 0 = up and producing; else an error code for the station. */
static const char *tap_open(Tap *t, uint32_t w, uint32_t h)
{
	MI_VPE_PortAttr_t attr;
	uint64_t now = now_us();

	if (t->enabled && t->w == w && t->h == h)
		return NULL;
	tap_close(t);
	if (t->close_us && now < t->close_us + (uint64_t)UH_PIP_PORT_COOLDOWN_MS * 1000u)
		usleep((useconds_t)(t->close_us + (uint64_t)UH_PIP_PORT_COOLDOWN_MS * 1000u - now));
	if (tap_load(t) != 0)
		return "mi-sys";
	if (star6e_vpe_port1_claim(UH_PIP_PORT_OWNER) != 0)
		return "port1-busy";
	t->claimed = 1;
	t->w = w;
	t->h = h;
	t->frame = calloc(1, (size_t)w * h * 3 / 2);
	if (!t->frame) {
		tap_close(t);
		return "memory";
	}
	t->port = (MI_SYS_ChnPort_t){ .module = I6_SYS_MOD_VPE, .device = 0, .channel = 0, .port = UH_PIP_PORT };
	memset(&attr, 0, sizeof(attr));
	attr.output.width = (unsigned short)w;
	attr.output.height = (unsigned short)h;
	attr.pixFmt = I6_PIXFMT_YUV420SP;
	attr.compress = I6_COMPR_NONE;
	if (MI_VPE_SetPortMode(0, UH_PIP_PORT, &attr) != 0 || MI_VPE_EnablePort(0, UH_PIP_PORT) != 0) {
		tap_close(t);
		return "port1";
	}
	t->enabled = 1;
	t->open_us = now_us();
	(void)MI_SYS_SetChnOutputPortDepth(&t->port, 2, 4);
	__atomic_store_n(&t->frames, 0, __ATOMIC_RELAXED);
	t->copy_us = 0;
	t->reader_run = 1;
	if (pthread_create(&t->reader, NULL, tap_reader, t) != 0) {
		t->reader_run = 0;
		tap_close(t);
		return "thread";
	}
	t->reader_started = 1;
	for (unsigned waited = 0; !__atomic_load_n(&t->frames, __ATOMIC_RELAXED) &&
	     waited < UH_PIP_PORT_FIRST_FRAME_MS; waited += 10)
		usleep(10000);
	if (!__atomic_load_n(&t->frames, __ATOMIC_RELAXED)) {
		tap_close(t);
		return "port1-no-frames";
	}
	fprintf(stderr, "[uh_pip] port1 %ux%u up\n", w, h);
	return NULL;
}

/* ── Composition ────────────────────────────────────────────────────────────────────────────────────────────── */
static void draw_usb(const Usb *u, const uint8_t *src, uint8_t *dst, uint32_t dstride, UhRect r)
{
	uint8_t *at = dst + (size_t)r.y * dstride + (size_t)r.x * 2;
	if (u->fourcc == V4L2_PIX_FMT_NV12)
		uh_pip_nv12_to_argb1555(src, src + (size_t)u->stride * u->h, u->w, u->h, u->stride, u->stride, at,
			dstride, r.w, r.h);
	else
		uh_pip_yuyv_to_argb1555(src, u->w, u->h, u->stride, u->fourcc == V4L2_PIX_FMT_UYVY, at, dstride, r.w,
			r.h);
}

static UhRect inner(UhRect r)
{
	UhRect i = {r.x + UH_PIP_BORDER, r.y + UH_PIP_BORDER, r.w - 2 * UH_PIP_BORDER, r.h - 2 * UH_PIP_BORDER};
	return i;
}

/* One composed picture into the overlay. */
static void compose(Rgn *r, const Usb *u, const uint8_t *src, int swap, UhRect small)
{
	RgnCanvas cv;
	uint8_t *px;

	if (r->canvas(UH_PIP_RGN_HANDLE, &cv) != 0 || !cv.virt)
		return;
	px = (uint8_t *)(uintptr_t)cv.virt;
	if (!swap) {
		/* the overlay is the small picture itself */
		UhRect all = {0, 0, r->rect.w, r->rect.h};
		draw_usb(u, src, px, cv.stride, inner(all));
		uh_pip_frame_argb1555(px, cv.stride, all, UH_PIP_BORDER, UH_PIP_FRAME);
	} else {
		/* the overlay is the whole frame: USB big (with black bars), the main camera small in the corner */
		UhRect fit = uh_pip_fit_rect(r->rect.w, r->rect.h, u->w, u->h);
		UhRect bar;
		if (fit.x) {
			bar = (UhRect){0, 0, fit.x, r->rect.h};
			uh_pip_fill_argb1555(px, cv.stride, bar, UH_PIP_BLACK);
			bar = (UhRect){fit.x + fit.w, 0, r->rect.w - fit.x - fit.w, r->rect.h};
			uh_pip_fill_argb1555(px, cv.stride, bar, UH_PIP_BLACK);
		}
		if (fit.y) {
			bar = (UhRect){0, 0, r->rect.w, fit.y};
			uh_pip_fill_argb1555(px, cv.stride, bar, UH_PIP_BLACK);
			bar = (UhRect){0, fit.y + fit.h, r->rect.w, r->rect.h - fit.y - fit.h};
			uh_pip_fill_argb1555(px, cv.stride, bar, UH_PIP_BLACK);
		}
		draw_usb(u, src, px, cv.stride, fit);
		{
			UhRect in = inner(small);
			pthread_mutex_lock(&g_tap.lock);
			if (g_tap.have_frame && g_tap.frame) {
				uint8_t *at = px + (size_t)in.y * cv.stride + (size_t)in.x * 2;
				uh_pip_nv12_to_argb1555(g_tap.frame, g_tap.frame + (size_t)g_tap.w * g_tap.h, g_tap.w,
					g_tap.h, g_tap.w, g_tap.w, at, cv.stride, in.w, in.h);
			} else {
				uh_pip_fill_argb1555(px, cv.stride, in, UH_PIP_BLACK);
			}
			pthread_mutex_unlock(&g_tap.lock);
		}
		uh_pip_frame_argb1555(px, cv.stride, small, UH_PIP_BORDER, UH_PIP_FRAME);
	}
	r->update(UH_PIP_RGN_HANDLE);
}

/* ── Worker ─────────────────────────────────────────────────────────────────────────────────────────────────── */
static void *worker(void *arg)
{
	Usb u = { .fd = -1 };
	Rgn rgn;
	uint64_t next_scan = 0, last_compose = 0, fps_from = now_us();
	unsigned fps_count = 0;
	double fps = 0;
	(void)arg;

	memset(&rgn, 0, sizeof(rgn));
	while (g_run) {
		UhPipSettings set;
		uint64_t now = now_us();
		int want;

		pthread_mutex_lock(&g_lock);
		set = g_st.set;
		pthread_mutex_unlock(&g_lock);

		if (u.fd < 0) {
			if (now >= next_scan) {
				next_scan = now + (uint64_t)UH_PIP_SCAN_MS * 1000u;
				(void)usb_find(&u);
			}
		} else if (!u.streaming && now >= next_scan) {
			next_scan = now + (uint64_t)UH_PIP_SCAN_MS * 1000u;
			if (!usb_alive(&u)) {
				fprintf(stderr, "[uh_pip] USB camera gone\n");
				usb_close(&u);
				usb_publish(NULL, NULL, 0, 0);
			}
		}

		want = set.enabled && u.fd >= 0 && u.fourcc && !g_rgn_busy;
		if (!want) {
			tap_close(&g_tap);
			rgn_off(&rgn);
			usb_stop(&u);
			set_active(0, 0);
			set_error(g_rgn_busy ? "debug-osd" : (u.fd < 0 ? "no-usb" : (!u.fourcc ? "format" : "")));
			usleep(200000);
			continue;
		}

		if (!u.streaming && usb_start(&u) != 0) {
			fprintf(stderr, "[uh_pip] USB camera does not stream: %s\n", strerror(errno));
			set_error("usb-stream");
			usb_close(&u);
			usb_publish(NULL, NULL, 0, 0);
			continue;
		}

		/* where things go */
		UhRect small = set.swap ? uh_pip_small_rect(g_fw, g_fh, (uint32_t)set.size, g_fw, g_fh)
			: uh_pip_small_rect(g_fw, g_fh, (uint32_t)set.size, u.w, u.h);
		UhRect region = set.swap ? (UhRect){0, 0, g_fw, g_fh} : small;
		const char *err = NULL;
		if (rgn_set(&rgn, region) != 0) {
			err = "overlay";
			set_error(err);
			set_active(0, 0);
			usleep(500000);
			continue;
		}
		if (set.swap) {
			UhRect in = inner(small);
			err = tap_open(&g_tap, in.w, in.h);
		} else {
			tap_close(&g_tap);
		}
		set_error(err ? err : "");

		/* a picture from the USB camera */
		{
			fd_set rf;
			struct timeval tv = {0, 200000};
			struct v4l2_buffer b;
			FD_ZERO(&rf);
			FD_SET(u.fd, &rf);
			if (select(u.fd + 1, &rf, NULL, NULL, &tv) <= 0)
				continue;
			memset(&b, 0, sizeof(b));
			b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
			b.memory = V4L2_MEMORY_MMAP;
			if (xioctl(u.fd, VIDIOC_DQBUF, &b) < 0) {
				if (errno == EAGAIN)
					continue;
				fprintf(stderr, "[uh_pip] USB camera: %s\n", strerror(errno));
				rgn_off(&rgn);
				tap_close(&g_tap);
				usb_close(&u);
				usb_publish(NULL, NULL, 0, 0);
				set_active(0, 0);
				continue;
			}
			now = now_us();
			if (b.index < (uint32_t)u.nbufs &&
			    now - last_compose >= 1000000u / (set.swap ? UH_PIP_FPS_SWAP : UH_PIP_FPS)) {
				last_compose = now;
				compose(&rgn, &u, (const uint8_t *)u.mem[b.index], set.swap, small);
				fps_count++;
			}
			(void)xioctl(u.fd, VIDIOC_QBUF, &b);
		}
		if (now - fps_from >= 2000000u) {
			fps = fps_count * 1e6 / (double)(now - fps_from);
			fps_from = now;
			fps_count = 0;
		}
		set_active(1, fps);
	}
	tap_close(&g_tap);
	rgn_deinit(&rgn);
	usb_close(&u);
	set_active(0, 0);
	return NULL;
}

/* ── HTTP ───────────────────────────────────────────────────────────────────────────────────────────────────── */
static int handle_pip(int fd, const HttpRequest *req, void *ctx)
{
	char json[600], err[64];
	int changed;
	(void)ctx;

	pthread_mutex_lock(&g_lock);
	changed = uh_pip_apply_query(req->query, &g_st.set, err, sizeof(err));
	if (changed > 0 && uh_pip_settings_save(UH_PIP_CONF, &g_st.set) != 0)
		fprintf(stderr, "[uh_pip] could not save %s\n", UH_PIP_CONF);
	if (changed >= 0 && uh_pip_status_json(json, sizeof(json), &g_st) < 0)
		snprintf(json, sizeof(json), "{\"ok\":false,\"error\":\"status\"}");
	pthread_mutex_unlock(&g_lock);
	if (changed < 0) {
		char body[128];
		snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", err);
		return httpd_send_json(fd, 400, body);
	}
	return httpd_send_json(fd, 200, json);
}

void uh_pip_start(uint32_t frame_w, uint32_t frame_h, int rgn_busy)
{
	pthread_mutex_lock(&g_lock);
	if (!g_loaded) {
		uh_pip_defaults(&g_st.set);
		(void)uh_pip_settings_load(UH_PIP_CONF, &g_st.set);
		g_loaded = 1;
	}
	pthread_mutex_unlock(&g_lock);
	if (!g_routes) {
		if (venc_httpd_route("GET", "/api/v1/pip", handle_pip, NULL) == 0)
			g_routes = 1;
		else
			fprintf(stderr, "[uh_pip] could not add /api/v1/pip\n");
	}
	if (g_worker_started)
		return;
	g_fw = frame_w;
	g_fh = frame_h;
	g_rgn_busy = rgn_busy;
	g_run = 1;
	if (pthread_create(&g_worker, NULL, worker, NULL) == 0)
		g_worker_started = 1;
	else
		g_run = 0;
}

void uh_pip_stop(void)
{
	if (!g_worker_started)
		return;
	g_run = 0;
	pthread_join(g_worker, NULL);
	g_worker_started = 0;
}
