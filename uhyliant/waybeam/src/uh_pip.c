/*
 * FPV Uhyliant picture-in-picture on Star6E (SSC30KQ) — see include/uh_pip.h.
 *
 * Threads: one worker owns the USB camera (V4L2) and the MI_RGN overlay. HTTP handlers only touch the settings/status
 * under g_lock.
 *
 * Load on the camera's CPU: the small picture is composed at most UH_PIP_FPS times a second (nearest-neighbour,
 * YUV → ARGB1555 into the overlay canvas); when swapped the big picture is drawn at UH_PIP_FPS_SWAP. Verified on
 * E3822A (2026-12-16: an analogue thermal core through a MacroSilicon grabber, 720x576 YUYV).
 */
#include "uh_pip.h"
#include "uh_pip_core.h"
#include "uh_rgn.h"
#include "uh_thermal.h"
#include "uh_usbdev.h"
#include "uh_zone.h"

#include "star6e.h"
#include "venc_httpd.h"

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
/* The small picture: every picture the USB camera gives, at most this many a second (E3822A, 2026-12-16: the analog
 * thermal core's grabber gives 25; at the old 15 a 40-ms source was drawn every other frame or less, ~10 fps). */
#define UH_PIP_FPS 30
/* «Тепловізор на весь екран» (swapped): the USB picture big in the middle (uh_pip_full_rect), at most this many a
 * second. E3822A, 2026-12-16: a whole-frame overlay (1280x720, also 960x720) was not shown or showed black, and VPE
 * port1 open under it blacked the stream out; 864x648 and smaller show every time. So: no main camera small then
 * (the pilot swaps back with one key), and the zone gives port1 up meanwhile. */
#define UH_PIP_FPS_SWAP 15
#define UH_PIP_SCAN_MS 2000     /* look for a USB camera this often */
#define UH_PIP_MAX_W 720        /* biggest USB picture taken (analog capture cards: 720x576) */
#define UH_PIP_MAX_H 576
#define UH_PIP_BUFS 3
#define UH_PIP_RGN_HANDLE 7     /* ours; the debug OSD uses 0 */
#define UH_PIP_RGN_SETTLE_US 50000
#define UH_PIP_STREAM_RETRY_US 30000000u /* the own stream could not start: composed meanwhile, tried again then */

/* ── The overlay (MI_RGN through uh_rgn, shared with the zone) ────────────────────────────────────────────── */
typedef struct {
	int acquired;
	int attached;
	UhRect rect;  /* where the region sits in the frame, and its size */
} Rgn;

/* ── USB camera (V4L2) ──────────────────────────────────────────────────────────────────────────────────────── */
typedef struct {
	int fd;
	char path[16];
	uint32_t fourcc;      /* chosen format, 0 = none we compose */
	uint32_t w, h, stride, fps;
	uint32_t image_h;     /* a thermal core's picture rows (its temperature rows under them are not shown) */
	int kind;             /* UH_USB_GRABBER / THERMAL / CAMERA */
	int crop_bands;       /* an analogue grabber: its black bands are cut off */
	char id[10];          /* "vvvv:pppp" */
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
/* For the zone (uh_zone): the USB picture is wanted swapped (the zone gives port1 up then: port1 open under a
 * whole-frame overlay blacks the stream out; owner 2026-12-10 «Юсб в приорітеті»), and where the small USB picture is
 * shown (the zone never covers it). */
static int g_port1_wanted;
static int g_shown;
static UhRect g_shown_rect;

int uh_pip_port1_wanted(void)
{
	return __atomic_load_n(&g_port1_wanted, __ATOMIC_RELAXED);
}

int uh_pip_shown_rect(uint32_t *x, uint32_t *y, uint32_t *w, uint32_t *h)
{
	int shown;
	pthread_mutex_lock(&g_lock);
	shown = g_shown;
	*x = g_shown_rect.x;
	*y = g_shown_rect.y;
	*w = g_shown_rect.w;
	*h = g_shown_rect.h;
	pthread_mutex_unlock(&g_lock);
	return shown;
}

static void set_shown(int shown, UhRect r)
{
	pthread_mutex_lock(&g_lock);
	g_shown = shown;
	g_shown_rect = r;
	pthread_mutex_unlock(&g_lock);
}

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
	if (!active && !g_st.stream_on)
		g_st.src_fps = g_st.ms = 0;
	pthread_mutex_unlock(&g_lock);
}

static void set_rates(double src_fps, double ms)
{
	pthread_mutex_lock(&g_lock);
	g_st.src_fps = src_fps;
	g_st.ms = ms;
	pthread_mutex_unlock(&g_lock);
}

static void set_stream_on(int on)
{
	pthread_mutex_lock(&g_lock);
	g_st.stream_on = on;
	pthread_mutex_unlock(&g_lock);
}

static void set_stream_error(const char *code)
{
	pthread_mutex_lock(&g_lock);
	snprintf(g_st.stream_error, sizeof(g_st.stream_error), "%s", code ? code : "");
	pthread_mutex_unlock(&g_lock);
}

static void set_crop(UhRect crop)
{
	pthread_mutex_lock(&g_lock);
	g_st.crop = crop;
	pthread_mutex_unlock(&g_lock);
}

static uint64_t thread_cpu_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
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

/* The device's USB vendor:product from sysfs ("" when not a USB device). */
static void usb_ids(int n, uint16_t *vid, uint16_t *pid)
{
	static const char *names[2] = {"idVendor", "idProduct"};
	uint16_t *out[2] = {vid, pid};
	*vid = *pid = 0;
	for (int i = 0; i < 2; i++) {
		char path[96];
		unsigned v = 0;
		FILE *f;
		snprintf(path, sizeof(path), "/sys/class/video4linux/video%d/device/../%s", n, names[i]);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (fscanf(f, "%x", &v) == 1)
			*out[i] = (uint16_t)v;
		fclose(f);
	}
}

/* The most pictures a second the device gives at w x h in fourcc (0 = not told). */
static uint32_t max_fps(int fd, uint32_t fourcc, uint32_t w, uint32_t h)
{
	struct v4l2_frmivalenum fi;
	uint32_t best = 0;
	memset(&fi, 0, sizeof(fi));
	fi.pixel_format = fourcc;
	fi.width = w;
	fi.height = h;
	for (fi.index = 0; fi.index < 16 && xioctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &fi) == 0; fi.index++) {
		if (fi.type == V4L2_FRMIVAL_TYPE_DISCRETE) {
			if (fi.discrete.numerator && fi.discrete.denominator / fi.discrete.numerator > best)
				best = fi.discrete.denominator / fi.discrete.numerator;
		} else {
			if (fi.stepwise.min.numerator)
				best = fi.stepwise.min.denominator / fi.stepwise.min.numerator;
			break;
		}
	}
	return best;
}

/* What a capture device offers (formats, sizes, frames) and what it is. */
static void describe(int fd, int n, const struct v4l2_capability *cap, UhUsbInfo *in, UhUsbChoice *c)
{
	struct v4l2_fmtdesc fdsc;
	memset(in, 0, sizeof(*in));
	usb_ids(n, &in->vid, &in->pid);
	snprintf(in->card, sizeof(in->card), "%s", (const char *)cap->card);
	memset(&fdsc, 0, sizeof(fdsc));
	fdsc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	for (fdsc.index = 0; in->nformats < UH_USB_FMT_MAX && xioctl(fd, VIDIOC_ENUM_FMT, &fdsc) == 0; fdsc.index++) {
		UhUsbFormat *f = &in->formats[in->nformats++];
		struct v4l2_frmsizeenum fs;
		f->fourcc = fdsc.pixelformat;
		memset(&fs, 0, sizeof(fs));
		fs.pixel_format = fdsc.pixelformat;
		for (fs.index = 0; f->nsizes < UH_USB_SIZE_MAX && xioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fs) == 0;
		     fs.index++) {
			UhUsbSize *z = &f->sizes[f->nsizes++];
			if (fs.type == V4L2_FRMSIZE_TYPE_DISCRETE) {
				z->w = fs.discrete.width;
				z->h = fs.discrete.height;
			} else { /* a stepwise camera: its biggest up to 1280x720 */
				z->w = fs.stepwise.max_width < 1280 ? fs.stepwise.max_width : 1280;
				z->h = fs.stepwise.max_height < 720 ? fs.stepwise.max_height : 720;
			}
			z->fps = max_fps(fd, f->fourcc, z->w, z->h);
			if (fs.type != V4L2_FRMSIZE_TYPE_DISCRETE)
				break;
		}
	}
	uh_usb_classify(in, c);
}

/* Every USB video device for the station's list; and which one is used (the station's choice, else the first one we
 * take). Returns the /dev/videoN number to open, -1 = none. */
static int usb_scan(const char *want_id, UhUsbChoice *chosen, UhUsbInfo *chosen_in)
{
	UhPipDev devs[UH_PIP_DEVS];
	int ndevs = 0, pick = -1, first_ok = -1, first_any = -1;
	UhUsbChoice choice[UH_PIP_DEVS];
	UhUsbInfo info[UH_PIP_DEVS];
	int node[UH_PIP_DEVS];
	memset(devs, 0, sizeof(devs));
	for (int n = 0; n < 8 && ndevs < UH_PIP_DEVS; n++) {
		char path[16];
		struct v4l2_capability cap;
		int fd;
		snprintf(path, sizeof(path), "/dev/video%d", n);
		fd = open(path, O_RDWR | O_NONBLOCK);
		if (fd < 0)
			continue;
		memset(&cap, 0, sizeof(cap));
		if (xioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
			close(fd);
			continue;
		}
		{
			uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
			if (!(caps & V4L2_CAP_VIDEO_CAPTURE) || !(caps & V4L2_CAP_STREAMING)) {
				close(fd);
				continue;
			}
		}
		describe(fd, n, &cap, &info[ndevs], &choice[ndevs]);
		close(fd);
		{
			UhPipDev *d = &devs[ndevs];
			const UhUsbChoice *c = &choice[ndevs];
			if (info[ndevs].vid)
				snprintf(d->id, sizeof(d->id), "%04x:%04x", info[ndevs].vid, info[ndevs].pid);
			snprintf(d->name, sizeof(d->name), "%s", (const char *)cap.card);
			d->kind = c->kind;
			d->supported = c->supported;
			snprintf(d->reason, sizeof(d->reason), "%s", c->reason);
			fourcc_text(c->supported ? c->fourcc : (info[ndevs].nformats ? info[ndevs].formats[0].fourcc : 0),
				d->format);
			d->width = c->w;
			d->height = c->image_h ? c->image_h : c->h;
			d->fps = c->fps;
			if (want_id[0] && !strcmp(want_id, d->id))
				pick = ndevs;
			if (first_ok < 0 && c->supported)
				first_ok = ndevs;
			if (first_any < 0)
				first_any = ndevs;
		}
		node[ndevs] = n;
		ndevs++;
	}
	if (pick < 0)
		pick = first_ok >= 0 ? first_ok : first_any;
	pthread_mutex_lock(&g_lock);
	g_st.ndevs = ndevs;
	memcpy(g_st.devs, devs, sizeof(devs));
	pthread_mutex_unlock(&g_lock);
	if (pick < 0)
		return -1;
	*chosen = choice[pick];
	*chosen_in = info[pick];
	return node[pick];
}

static void usb_publish(const Usb *u, const char *card, uint32_t any_fourcc, uint32_t fps)
{
	pthread_mutex_lock(&g_lock);
	memset(&g_st.usb, 0, sizeof(g_st.usb));
	if (u && u->fd >= 0) {
		g_st.usb.present = 1;
		g_st.usb.supported = u->fourcc != 0;
		snprintf(g_st.usb.name, sizeof(g_st.usb.name), "%s", card ? card : "");
		fourcc_text(u->fourcc ? u->fourcc : any_fourcc, g_st.usb.format);
		g_st.usb.width = u->w;
		g_st.usb.height = u->image_h ? u->image_h : u->h;
		g_st.usb.fps = fps;
		g_st.usb.kind = u->kind;
		snprintf(g_st.usb.id, sizeof(g_st.usb.id), "%s", u->id);
	} else {
		g_st.ndevs = 0;
	}
	pthread_mutex_unlock(&g_lock);
}

/* The grabber's frame rate asked for: what the chosen size gives (30 → the analog card's 25), or a test day's
 * /tmp/uhpip-fps. */
static uint32_t usb_want_fps(uint32_t chosen)
{
	FILE *f = fopen("/tmp/uhpip-fps", "r");
	unsigned v = 0;
	if (f) {
		if (fscanf(f, "%u", &v) != 1)
			v = 0;
		fclose(f);
	}
	return v >= 1 && v <= 60 ? v : (chosen ? chosen : 30);
}

/* Look for the USB video devices; open the one used and set its format and size (not streaming yet). */
static int usb_find(Usb *u, const char *want_id)
{
	UhUsbChoice c;
	UhUsbInfo in;
	struct v4l2_format fmt;
	struct v4l2_streamparm parm;
	uint32_t fps = 0;
	int n = usb_scan(want_id, &c, &in);

	if (n < 0) {
		usb_publish(NULL, NULL, 0, 0);
		return -1;
	}
	snprintf(u->path, sizeof(u->path), "/dev/video%d", n);
	u->fd = open(u->path, O_RDWR | O_NONBLOCK);
	if (u->fd < 0) {
		usb_publish(NULL, NULL, 0, 0);
		return -1;
	}
	u->fourcc = 0;
	u->w = u->h = u->stride = u->image_h = 0;
	u->kind = c.kind;
	u->crop_bands = c.crop_bands;
	u->id[0] = '\0';
	if (in.vid)
		snprintf(u->id, sizeof(u->id), "%04x:%04x", in.vid, in.pid);
	if (c.supported) {
		memset(&fmt, 0, sizeof(fmt));
		fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		fmt.fmt.pix.width = c.w;
		fmt.fmt.pix.height = c.h;
		fmt.fmt.pix.pixelformat = c.fourcc;
		fmt.fmt.pix.field = V4L2_FIELD_ANY;
		if (xioctl(u->fd, VIDIOC_S_FMT, &fmt) == 0 && fmt.fmt.pix.pixelformat == c.fourcc &&
		    fmt.fmt.pix.width >= 64 && fmt.fmt.pix.height >= 48) {
			uint32_t bpp = c.fourcc == V4L2_PIX_FMT_NV12 || c.fourcc == V4L2_PIX_FMT_GREY ? 1 : 2;
			u->fourcc = c.fourcc;
			u->w = fmt.fmt.pix.width;
			u->h = fmt.fmt.pix.height;
			u->image_h = c.image_h && c.image_h <= u->h ? c.image_h : u->h;
			u->stride = fmt.fmt.pix.bytesperline ? fmt.fmt.pix.bytesperline : u->w * bpp;
			memset(&parm, 0, sizeof(parm));
			parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
			parm.parm.capture.timeperframe.numerator = 1;
			parm.parm.capture.timeperframe.denominator = usb_want_fps(c.fps);
			(void)xioctl(u->fd, VIDIOC_S_PARM, &parm);
			if (xioctl(u->fd, VIDIOC_G_PARM, &parm) == 0 && parm.parm.capture.timeperframe.numerator)
				fps = parm.parm.capture.timeperframe.denominator / parm.parm.capture.timeperframe.numerator;
		}
	}
	u->fps = fps;
	usb_publish(u, in.card, in.nformats ? in.formats[0].fourcc : 0, fps);
	fprintf(stderr, "[uh_pip] USB video %s %s \"%s\" (%s): %s %ux%u (picture %u rows) %u fps%s%s\n", u->path, u->id,
		in.card, uh_usb_kind_name(c.kind), u->fourcc ? "using" : "not supported", u->w, u->h, u->image_h, fps,
		c.supported ? "" : " - ", c.reason);
	return 0;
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
static void rgn_off(Rgn *r)
{
	if (r->attached) {
		uh_rgn_hide(UH_PIP_RGN_HANDLE);
		r->attached = 0;
	}
	memset(&r->rect, 0, sizeof(r->rect));
}

static void rgn_deinit(Rgn *r)
{
	rgn_off(r);
	if (r->acquired) {
		uh_rgn_release();
		r->acquired = 0;
	}
}

/* The overlay at rect (created again only when it moved or changed size). */
static int rgn_set(Rgn *r, UhRect rect)
{
	if (r->attached && !memcmp(&r->rect, &rect, sizeof(rect)))
		return 0;
	rgn_off(r);
	if (!r->acquired) {
		if (uh_rgn_acquire() != 0)
			return -1;
		r->acquired = 1;
	}
	if (uh_rgn_show(UH_PIP_RGN_HANDLE, rect.x, rect.y, rect.w, rect.h, UH_RGN_ARGB1555) != 0)
		return -1;
	r->attached = 1;
	r->rect = rect;
	fprintf(stderr, "[uh_pip] overlay %ux%u at %u,%u\n", rect.w, rect.h, rect.x, rect.y);
	return 0;
}

/* ── Composition ────────────────────────────────────────────────────────────────────────────────────────────── */
/* The USB picture's `crop` (its black bands cut off) scaled into r. */
static void draw_usb(const Usb *u, const uint8_t *src, UhRect crop, uint8_t *dst, uint32_t dstride, UhRect r)
{
	uint8_t *at = dst + (size_t)r.y * dstride + (size_t)r.x * 2;
	if (u->fourcc == V4L2_PIX_FMT_NV12) {
		const uint8_t *uv = src + (size_t)u->stride * u->h;
		uh_pip_nv12_to_argb1555(src + (size_t)crop.y * u->stride + crop.x,
			uv + (size_t)(crop.y / 2) * u->stride + crop.x, crop.w, crop.h, u->stride, u->stride, at, dstride,
			r.w, r.h);
	} else {
		uh_pip_yuyv_to_argb1555(src + (size_t)crop.y * u->stride + (size_t)crop.x * 2, crop.w, crop.h, u->stride,
			u->fourcc == V4L2_PIX_FMT_UYVY, at, dstride, r.w, r.h);
	}
}

static UhRect inner(UhRect r)
{
	UhRect i = {r.x + UH_PIP_BORDER, r.y + UH_PIP_BORDER, r.w - 2 * UH_PIP_BORDER, r.h - 2 * UH_PIP_BORDER};
	return i;
}

/* One composed picture into the overlay: the region is the picture itself, a light frame around it. */
static void compose(Rgn *r, const Usb *u, const uint8_t *src, UhRect crop)
{
	struct { uint32_t stride; } cv;
	UhRect all = {0, 0, r->rect.w, r->rect.h};
	uint8_t *px;

	if (uh_rgn_canvas(UH_PIP_RGN_HANDLE, &px, &cv.stride) != 0)
		return;
	draw_usb(u, src, crop, px, cv.stride, inner(all));
	uh_pip_frame_argb1555(px, cv.stride, all, UH_PIP_BORDER, UH_PIP_FRAME);
	uh_rgn_update(UH_PIP_RGN_HANDLE);
}

/* ── Worker ─────────────────────────────────────────────────────────────────────────────────────────────────── */
static void *worker(void *arg)
{
	Usb u = { .fd = -1 };
	Rgn rgn;
	uint64_t next_scan = 0, last_compose = 0, fps_from = now_us(), cpu_us = 0, stream_retry = 0;
	unsigned fps_count = 0, src_count = 0, since_crop = 0;
	double fps = 0;
	UhRect crop = {0, 0, 0, 0};
	char used_for[10] = "";      /* the station's device choice the open device was found for */
	uint32_t enc_w = 0, enc_h = 0; /* the own stream's encoder picture as opened */
	(void)arg;

	memset(&rgn, 0, sizeof(rgn));
	while (g_run) {
		UhPipSettings set;
		uint64_t now = now_us();
		int want;

		pthread_mutex_lock(&g_lock);
		set = g_st.set;
		pthread_mutex_unlock(&g_lock);

		if (u.fd >= 0 && strcmp(used_for, set.dev)) {
			/* the station chose another device in «USB-пристрої» */
			if (uh_thermal_is_open())
				uh_thermal_close();
			usb_close(&u);
			next_scan = 0;
		}
		if (u.fd < 0) {
			if (now >= next_scan) {
				next_scan = now + (uint64_t)UH_PIP_SCAN_MS * 1000u;
				snprintf(used_for, sizeof(used_for), "%s", set.dev);
				(void)usb_find(&u, set.dev);
			}
		} else if (!u.streaming && now >= next_scan) {
			next_scan = now + (uint64_t)UH_PIP_SCAN_MS * 1000u;
			if (!usb_alive(&u)) {
				fprintf(stderr, "[uh_pip] USB camera gone\n");
				usb_close(&u);
				usb_publish(NULL, NULL, 0, 0);
			}
		}

		/* the own stream's quality: the station's preset, the agent's link level, the device's own size */
		UhUsbStream q;
		uint32_t src_h = u.image_h ? u.image_h : u.h;
		int raw_only = u.fourcc == V4L2_PIX_FMT_Y16 || u.fourcc == V4L2_PIX_FMT_GREY; /* no DIVP, no overlay */
		uh_usb_stream_params(set.preset, set.level, u.w, src_h, u.fps, !raw_only && uh_thermal_can_scale(), &q);
		uh_thermal_set_port_delta(set.pdelta);
		/* held (the station is not flying): nothing read, encoded, sent or composed; the device stays chosen */
		want = set.enabled && !set.hold && u.fd >= 0 && u.fourcc && !g_rgn_busy && (set.stream || !raw_only);
		if (uh_thermal_is_open() && (q.w != enc_w || q.h != enc_h))
			uh_thermal_close(); /* another preset's picture size: the encoder opens again */
		/* The USB picture as its own stream (uh_thermal.h) while the station asks for it and the encoder is up;
		 * else (an older station, the encoder refused) it is composed as before, by itself. */
		if (!want || !set.stream || now < stream_retry) {
			if (uh_thermal_is_open())
				uh_thermal_close();
			if (!set.stream)
				set_stream_error("");
		} else if (!uh_thermal_is_open()) {
			char e[24] = "";
			uh_thermal_quality(q.kbps, q.fps, q.paused);
			if (uh_thermal_open(u.w, src_h, q.w, q.h, u.fps ? u.fps : 25, e, sizeof(e)) != 0) {
				fprintf(stderr, "[uh_pip] own stream not possible (%s): composed into the video\n", e);
				set_stream_error(e);
				stream_retry = now + UH_PIP_STREAM_RETRY_US;
			} else {
				enc_w = q.w;
				enc_h = q.h;
				set_stream_error("");
			}
		}
		if (uh_thermal_is_open())
			uh_thermal_quality(q.kbps, q.fps, q.paused);
		int stream_on = want && uh_thermal_is_open();
		__atomic_store_n(&g_port1_wanted, want && set.swap && !stream_on, __ATOMIC_RELAXED);
		if ((!want || !u.streaming) && crop.w) {
			crop = (UhRect){0, 0, 0, 0}; /* a new stream (maybe another grabber): its bands are found again */
			set_crop(crop);
		}
		set_stream_on(stream_on);
		if (!want) {
			set_shown(0, (UhRect){0, 0, 0, 0});
			uh_zone_usb_yield(0);
			rgn_off(&rgn);
			usb_stop(&u);
			set_active(0, 0);
			set_error(g_rgn_busy ? "debug-osd"
				: (u.fd < 0 ? "no-usb" : (!u.fourcc ? "format"
				: (raw_only && !set.stream && !set.hold ? "pip-format" : ""))));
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
		if (!u.crop_bands) /* not a grabber: its picture as it is (a thermal core's without its data rows) */
			crop = (UhRect){0, 0, u.w, src_h};

		if (stream_on) {
			/* nothing drawn into the main video: no overlay, port1 free for the zone */
			set_shown(0, (UhRect){0, 0, 0, 0});
			uh_zone_usb_yield(0);
			rgn_off(&rgn);
			set_error("");
		}
		/* where things go: the small picture has the USB picture's own aspect, black bands cut off */
		uint32_t aw, ah;
		uh_pip_display_aspect(u.w, u.h, crop, &aw, &ah);
		UhRect small = uh_pip_small_rect(g_fw, g_fh, (uint32_t)set.size, aw, ah, set.corner);
		UhRect region = set.swap ? uh_pip_full_rect(g_fw, g_fh, aw, ah) : small;
		const char *err = NULL;
		if (!stream_on && rgn_set(&rgn, region) != 0) {
			/* the USB picture first: the zone gives its overlay up and this is tried again */
			if (uh_zone_active())
				uh_zone_usb_yield(1);
			err = "overlay";
			set_error(err);
			set_active(0, 0);
			usleep(500000);
			continue;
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
				usb_close(&u);
				usb_publish(NULL, NULL, 0, 0);
				set_active(0, 0);
				continue;
			}
			now = now_us();
			src_count++;
			/* the grabber's black bands: looked for at once and then about once a second */
			if (u.crop_bands && b.index < (uint32_t)u.nbufs && (!crop.w || ++since_crop >= 25)) {
				const uint8_t *f = (const uint8_t *)u.mem[b.index];
				UhRect seen = u.fourcc == V4L2_PIX_FMT_NV12 ? uh_pip_nv12_active(f, u.w, u.h, u.stride)
					: uh_pip_yuyv_active(f, u.w, u.h, u.stride, u.fourcc == V4L2_PIX_FMT_UYVY);
				UhRect was = crop;
				since_crop = 0;
				crop = uh_pip_crop_merge(crop, seen);
				if (crop.x != was.x || crop.y != was.y || crop.w != was.w || crop.h != was.h) {
					fprintf(stderr, "[uh_pip] USB picture %ux%u at %u,%u (black bands cut off)\n", crop.w,
						crop.h, crop.x, crop.y);
					set_crop(crop);
				}
			}
			if (stream_on && b.index < (uint32_t)u.nbufs) {
				/* the pictures the preset and the link want into the encoder (DIVP, or one CPU move) */
				uint64_t cpu = thread_cpu_us();
				if (uh_thermal_push((const uint8_t *)u.mem[b.index], u.stride, u.fourcc, now, crop.x,
					crop.y, crop.w, crop.h) == 0)
					fps_count++;
				cpu_us += thread_cpu_us() - cpu;
			} else
			/* a 2-ms slack: a 25-fps source jitters around its 40 ms and must never skip a picture for it */
			if (!stream_on && b.index < (uint32_t)u.nbufs &&
			    now - last_compose + 2000u >= 1000000u / (set.swap ? UH_PIP_FPS_SWAP : UH_PIP_FPS)) {
				uint64_t cpu = thread_cpu_us();
				last_compose = now;
				compose(&rgn, &u, (const uint8_t *)u.mem[b.index], crop.w ? crop
					: (UhRect){0, 0, u.w, u.h});
				cpu_us += thread_cpu_us() - cpu;
				set_shown(!set.swap, small);
				fps_count++;
			}
			(void)xioctl(u.fd, VIDIOC_QBUF, &b);
		}
		if (now - fps_from >= 2000000u) {
			fps = fps_count * 1e6 / (double)(now - fps_from);
			set_rates(src_count * 1e6 / (double)(now - fps_from), fps_count ? cpu_us / 1000.0 / fps_count : 0);
			fps_from = now;
			fps_count = src_count = 0;
			cpu_us = 0;
		}
		/* «active» = composed into the main video (the agent holds the main video at 30 fps only then) */
		set_active(!stream_on, fps);
	}
	uh_thermal_close();
	rgn_deinit(&rgn);
	usb_close(&u);
	set_active(0, 0);
	set_shown(0, (UhRect){0, 0, 0, 0});
	__atomic_store_n(&g_port1_wanted, 0, __ATOMIC_RELAXED);
	return NULL;
}

/* ── HTTP ───────────────────────────────────────────────────────────────────────────────────────────────────── */
static int handle_pip(int fd, const HttpRequest *req, void *ctx)
{
	char json[1600], err[64];
	int changed;
	(void)ctx;

	UhThermalStats th;
	uh_thermal_stats(&th);
	pthread_mutex_lock(&g_lock);
	g_st.stream_w = th.w;
	g_st.stream_h = th.h;
	g_st.stream_fps_set = th.fps_set;
	g_st.stream_paused = th.paused;
	g_st.stream_kbps = th.kbps;
	g_st.stream_fps = th.fps;
	g_st.stream_kbps_real = th.kbps_real;
	g_st.stream_ms = th.ms;
	g_st.stream_errors = th.errors;
	changed = uh_pip_apply_query(req->query, &g_st.set, err, sizeof(err));
	if (changed == 1 && uh_pip_settings_save(UH_PIP_CONF, &g_st.set) != 0)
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
