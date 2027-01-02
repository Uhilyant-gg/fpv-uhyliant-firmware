/* Host test of uh_pip.c's worker itself: camera 2's USB devices plugged in, pulled out and swapped (owner 2026-12-22:
 * «камера має працювати і з uvc і з картою захоплення, оприділяти автоматично»). The V4L2 devices, the clock and the
 * second stream's encoder are played here; the time is a number, so minutes of swapping take a moment. */
#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>

#include "uh_jpeg_enc.h"

static int fake_open(const char *path, int flags);
static int fake_close(int fd);
static int fake_ioctl(int fd, unsigned long req, void *arg);
static void *fake_mmap(size_t len, int fd, long off);
static int fake_munmap(void *p, size_t len);
static int fake_select(int nfds, fd_set *rf, struct timeval *tv);
static int fake_clock(clockid_t id, struct timespec *ts);
static int fake_usleep(unsigned us);
static FILE *fake_fopen(const char *path, const char *mode);
static int fake_access(const char *path, int mode);

#define open(p, f) fake_open(p, f)
#define close(fd) fake_close(fd)
#define ioctl(fd, req, arg) fake_ioctl(fd, req, arg)
#define mmap(a, len, prot, flags, fd, off) fake_mmap(len, fd, (long)(off))
#define munmap(p, len) fake_munmap(p, len)
#define select(n, r, w, e, tv) fake_select(n, r, tv)
#define clock_gettime(id, ts) fake_clock(id, ts)
#define usleep(us) fake_usleep(us)
#define fopen(p, m) fake_fopen(p, m)
#define access(p, m) fake_access(p, m)
#define setpriority(a, b, c) 0
/* The scenarios may run in parts side by side (-DPART=0 -DPARTS=6 …): each part its own share and its own files. */
#ifndef PARTS
#define PART 0
#define PARTS 1
#endif
#define TEST_STR_(x) #x
#define TEST_STR(x) TEST_STR_(x)
#define TEST_TMP "/tmp/uhpip-swap-test" TEST_STR(PART)
#define UH_PIP_CONF TEST_TMP ".conf"
#define UH_PIP_USB_STATE TEST_TMP ".usb"
#define UH_PIP_DEAD_NOTE TEST_TMP ".dead"
#define UH_PIP_QUIET_NOTE TEST_TMP ".quiet"
#define UH_PIP_GROUND TEST_TMP ".ground"
#define UH_PIP_FRAGILE TEST_TMP ".fragile"
#define UH_PIP_RUN TEST_TMP ".run"
#include "../src/uh_pip.c"
#undef open
#undef close
#undef ioctl
#undef mmap
#undef munmap
#undef select
#undef clock_gettime
#undef usleep
#undef fopen
#undef access

#define MS 1000u
#define SEC 1000000u

static int g_failed;
static const char *g_name = "";
#define CHECK(c, ...) \
	do { \
		if (!(c)) { \
			g_failed++; \
			printf("FAILED %s, line %d, at %.1f s: ", g_name, __LINE__, T / 1e6); \
			printf(__VA_ARGS__); \
			puts(""); \
		} \
	} while (0)

/* ── The clock, and what happens when ───────────────────────────────────────────────────────────────────────── */
static uint64_t T, g_cpu;
static unsigned g_calls; /* calls since the clock moved: a loop that never waits would starve the main video */
typedef struct {
	uint64_t at;
	void (*fn)(void);
} Event;
static const Event *g_events;
static int g_nevents, g_next;

static void move_clock(uint64_t to)
{
	while (g_next < g_nevents && g_events[g_next].at <= to) {
		if (g_events[g_next].at > T)
			T = g_events[g_next].at;
		g_events[g_next++].fn();
	}
	if (to > T) {
		T = to;
		g_calls = 0;
	}
}

static void called(void)
{
	if (++g_calls > 3000) {
		printf("FAILED %s at %.1f s: the worker spins\n", g_name, T / 1e6);
		exit(1);
	}
}

static int fake_clock(clockid_t id, struct timespec *ts)
{
	uint64_t v = T;
	called();
	if (id == CLOCK_THREAD_CPUTIME_ID)
		v = g_cpu += 4500; /* two looks around each picture: 4.5 ms and more */
	ts->tv_sec = (time_t)(v / SEC);
	ts->tv_nsec = (long)(v % SEC) * 1000;
	return 0;
}

static int fake_usleep(unsigned us)
{
	move_clock(T + us);
	return 0;
}

/* ── The USB devices ────────────────────────────────────────────────────────────────────────────────────────── */
typedef struct {
	uint16_t vid, pid;
	const char *card;
	uint32_t fourcc;
	uint32_t size[4][3]; /* w, h, fps */
	/* its troubles, counted from the moment it is plugged in */
	uint64_t fmt_after, start_after, pictures_after; /* format refused / no start / silent until then */
	int quiet_first;     /* the first start gives nothing for good: only a new start helps */
	int gone_at_buffers; /* pulled out while its buffers are asked for */
	int broken;          /* its pictures are no pictures */
	int fragile;         /* bench 2.1.49, the owner's thermal camera: once its stream is stopped it answers nothing… */
	int dead;            /* …like this, until its power is cut (pulled and plugged) */
	uint64_t pause_at, pause_for; /* bench 2.1.50: started, its pictures come, then none for a while, then again */
	int paused_once;
	unsigned pings;      /* «are you there» asked over the bus (a status question: nothing of the stream is touched) */
	int stalls_status;   /* it refuses that question at once (a stall): alive all the same */
	int hangs;           /* an ordinary webcam whose stream hangs: no picture until it is stopped and started again */
	int hung;
	unsigned stops, taken; /* streams stopped; pictures handed out */
	int owner;           /* the open file that started the stream (g_fd[].same): its last handle closed = stopped */
	unsigned asked;      /* how many times its format was asked for */
	/* now */
	int node;            /* /dev/videoN, -1 = not plugged in */
	unsigned gen, starts;
	uint64_t since, next;
	uint32_t w, h, fps;
	int streaming;
	unsigned queued;     /* a bit for each buffer */
} Dev;

static Dev *g_node[8];
static struct {
	Dev *dev;
	unsigned gen;
	int used;
	int same; /* handles of one open file share this number */
	int usbfs; /* /dev/bus/usb/…: the device itself, not its video */
} g_fd[64];
static int g_opens;
static struct {
	void *p;
	size_t len;
} g_map[32];
static uint8_t *g_jpg;
static size_t g_jpg_len;

static void plug(Dev *d, int node)
{
	d->node = node;
	d->gen++;
	d->since = T;
	d->streaming = 0;
	d->queued = 0;
	d->starts = 0;
	d->dead = 0;
	d->stops = d->taken = 0;
	d->paused_once = 0;
	d->pings = 0;
	d->hung = 0;
	g_node[node] = d;
}

static void pull(Dev *d)
{
	if (d->node >= 0)
		g_node[d->node] = NULL;
	d->node = -1;
}

static int node_of(const char *path)
{
	int n = -1;
	return sscanf(path, "/dev/video%d", &n) == 1 && n >= 0 && n < 8 ? n : -1;
}

/* The device's number on the bus: a new one each time it is plugged in. */
static int devnum(const Dev *d)
{
	return 2 + d->node * 16 + (int)(d->gen & 15);
}

static int fake_open(const char *path, int flags)
{
	int n = node_of(path), bus = 0, num = 0, usbfs = sscanf(path, "/dev/bus/usb/%d/%d", &bus, &num) == 2;
	(void)flags;
	called();
	for (int i = 0; usbfs && i < 8; i++)
		if (g_node[i] && bus == 1 && devnum(g_node[i]) == num) {
			n = i;
			break;
		}
	if (n < 0 || !g_node[n]) {
		errno = ENOENT;
		return -1;
	}
	for (int i = 3; i < 64; i++)
		if (!g_fd[i].used) {
			g_fd[i].used = 1;
			g_fd[i].dev = g_node[n];
			g_fd[i].gen = g_node[n]->gen;
			g_fd[i].same = ++g_opens;
			g_fd[i].usbfs = usbfs;
			return i;
		}
	CHECK(0, "files left open");
	exit(1);
}

static int fake_access(const char *path, int mode)
{
	int n = node_of(path);
	(void)mode;
	return n >= 0 && g_node[n] ? 0 : -1;
}

static Dev *dev_of(int fd)
{
	if (fd < 3 || fd >= 64 || !g_fd[fd].used) {
		CHECK(0, "a call on a closed file %d", fd);
		exit(1);
	}
	return g_fd[fd].dev->node >= 0 && g_fd[fd].dev->gen == g_fd[fd].gen ? g_fd[fd].dev : NULL;
}

static void stopped(Dev *d)
{
	if (!d->streaming)
		return;
	d->streaming = 0;
	d->stops++;
	if (d->fragile)
		d->dead = 1;
}

/* Other handles of the same open file (the keeper's, the worker's): the stream lives while one is left. */
static int others_of(int fd)
{
	int n = 0;
	for (int i = 3; i < 64; i++)
		n += i != fd && g_fd[i].used && g_fd[i].same == g_fd[fd].same;
	return n;
}

static int fake_close(int fd)
{
	Dev *d = dev_of(fd);
	if (d && d->streaming && g_fd[fd].same == d->owner && !others_of(fd)) {
		CHECK(0, "closed while it streams");
		stopped(d);
	}
	g_fd[fd].used = 0;
	return 0;
}

/* ── uhuvchold: a second handle of the started device's file, outside the worker ───────────────────────────── */
static struct {
	int fd;
	char key[UH_USBKEEP_KEY_MAX];
} K = {.fd = -1};
static int g_no_keeper;

static int fake_dup(int fd)
{
	for (int i = 3; i < 64; i++)
		if (!g_fd[i].used) {
			g_fd[i] = g_fd[fd];
			return i;
		}
	return -1;
}

static void keeper_lets_go(void)
{
	if (K.fd >= 0) {
		Dev *d = dev_of(K.fd);
		if (d && g_fd[K.fd].same == d->owner && !others_of(K.fd))
			stopped(d);
		g_fd[K.fd].used = 0;
	}
	K.fd = -1;
}

int uh_usbkeep_give(int fd, const char *key)
{
	if (g_no_keeper)
		return -1;
	keeper_lets_go();
	K.fd = fake_dup(fd);
	snprintf(K.key, sizeof(K.key), "%s", key);
	return 0;
}

int uh_usbkeep_take(char *key, size_t size)
{
	if (K.fd < 0)
		return -1;
	if (!dev_of(K.fd)) { /* pulled out meanwhile: the keeper let it go by itself */
		keeper_lets_go();
		return -1;
	}
	snprintf(key, size, "%s", K.key);
	return fake_dup(K.fd);
}

void uh_usbkeep_drop(void)
{
	keeper_lets_go();
}

static FILE *text(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static FILE *text(const char *fmt, ...)
{
	static char buf[4][256];
	static int at;
	va_list a;
	char *b = buf[at++ & 3];
	va_start(a, fmt);
	vsnprintf(b, 256, fmt, a);
	va_end(a);
	return fmemopen(b, strlen(b), "r");
}

static int g_on_ground;       /* uhusb is there and a station says «not armed» */
static unsigned g_ground_asked;

/* The camera's processor and chip: % of the core the rest takes, °C (0 = no sensor). */
static int g_others = 40, g_temp;
static unsigned long long g_busy_ms, g_idle_ms;
static uint64_t g_stat_at;

static FILE *fake_fopen(const char *path, const char *mode)
{
	int n;
	char what[16] = "";
	if (sscanf(path, "/sys/class/video4linux/video%d/device/../%15s", &n, what) == 2) {
		if (n < 0 || n >= 8 || !g_node[n])
			return NULL;
		if (!strcmp(what, "busnum") || !strcmp(what, "devnum"))
			return text("%d\n", what[0] == 'b' ? 1 : devnum(g_node[n]));
		return text("%04x\n", !strcmp(what, "idVendor") ? g_node[n]->vid : g_node[n]->pid);
	}
	if (!strcmp(path, "/proc/stat")) {
		uint64_t ms = (T - (T > g_stat_at ? g_stat_at : T)) / MS;
		g_stat_at = T;
		g_busy_ms += ms * (uint64_t)g_others / 100;
		g_idle_ms += ms - ms * (uint64_t)g_others / 100;
		return text("cpu  %llu 0 0 %llu 0 0 0 0\n", g_busy_ms, g_idle_ms);
	}
	if (!strcmp(path, UH_PIP_TEMP))
		return g_temp ? text("Temperature %d\n", g_temp) : NULL;
	if (!strcmp(path, UH_PIP_RUN))
		return (fopen)(path, mode);
	if (!strcmp(path, UH_PIP_GROUND)) { /* uhusb: asked by the note, it answers while a station says «not armed» */
		FILE *note = g_on_ground ? (fopen)(UH_PIP_QUIET_NOTE, "r") : NULL;
		if (!note)
			return NULL;
		fclose(note);
		g_ground_asked++;
		return text("at=%llu\n", (unsigned long long)(T / SEC));
	}
	if (!strcmp(path, UH_PIP_USB_STATE) || !strcmp(path, UH_PIP_DEAD_NOTE) || !strcmp(path, UH_PIP_QUIET_NOTE) ||
	    !strcmp(path, UH_PIP_FRAGILE))
		return (fopen)(path, mode);
	return strstr(path, "TEMP_R") ? text("Temperature 60\n") : NULL;
}

static size_t buf_size(const Dev *d)
{
	return (size_t)d->w * d->h * 2;
}

static void fill(const Dev *d, uint8_t *p)
{
	if (d->fourcc == V4L2_PIX_FMT_MJPEG) {
		memset(p, 0x55, buf_size(d));
		if (!d->broken)
			memcpy(p, g_jpg, g_jpg_len);
		return;
	}
	for (uint32_t y = 0; y < d->h; y++) /* an analogue picture with 8 black rows over and under it */
		for (uint32_t x = 0; x < d->w * 2; x += 2) {
			p[(size_t)y * d->w * 2 + x] = y < 8 || y >= d->h - 8 ? 16 : 120;
			p[(size_t)y * d->w * 2 + x + 1] = 128;
		}
}

static int fail(int e)
{
	errno = e;
	return -1;
}

static int fake_ioctl(int fd, unsigned long req, void *arg)
{
	Dev *d = dev_of(fd);
	called();
	if (!d)
		return fail(ENODEV);
	if (g_fd[fd].usbfs) { /* the one thing asked there: its status, two bytes */
		CHECK(req == USBDEVFS_CONTROL && ((struct usbdevfs_ctrltransfer *)arg)->bRequestType == 0x80 &&
			((struct usbdevfs_ctrltransfer *)arg)->bRequest == 0, "something else than its status was asked of the device");
		d->pings++;
		return d->dead ? fail(ETIMEDOUT) : (d->stalls_status ? fail(EPIPE) : 2);
	}
	switch (req) {
	case VIDIOC_QUERYCAP: {
		struct v4l2_capability *c = arg;
		c->capabilities = V4L2_CAP_DEVICE_CAPS;
		c->device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
		snprintf((char *)c->card, sizeof(c->card), "%s", d->card);
		return 0;
	}
	case VIDIOC_ENUM_FMT: {
		struct v4l2_fmtdesc *f = arg;
		if (f->index)
			return fail(EINVAL);
		f->pixelformat = d->fourcc;
		return 0;
	}
	case VIDIOC_ENUM_FRAMESIZES: {
		struct v4l2_frmsizeenum *f = arg;
		if (f->index >= 4 || !d->size[f->index][0])
			return fail(EINVAL);
		f->type = V4L2_FRMSIZE_TYPE_DISCRETE;
		f->discrete.width = d->size[f->index][0];
		f->discrete.height = d->size[f->index][1];
		return 0;
	}
	case VIDIOC_ENUM_FRAMEINTERVALS: {
		struct v4l2_frmivalenum *f = arg;
		for (int i = 0; i < 4 && !f->index; i++)
			if (d->size[i][0] == f->width && d->size[i][1] == f->height) {
				f->type = V4L2_FRMIVAL_TYPE_DISCRETE;
				f->discrete.numerator = 1;
				f->discrete.denominator = d->size[i][2];
				return 0;
			}
		return fail(EINVAL);
	}
	case VIDIOC_G_FMT: {
		struct v4l2_format *f = arg;
		f->fmt.pix.width = d->w;
		f->fmt.pix.height = d->h;
		f->fmt.pix.pixelformat = d->fourcc;
		f->fmt.pix.bytesperline = d->fourcc == V4L2_PIX_FMT_MJPEG ? 0 : d->fourcc == V4L2_PIX_FMT_NV12 ? d->w : d->w * 2;
		return 0;
	}
	case VIDIOC_S_FMT: {
		struct v4l2_format *f = arg;
		d->asked++;
		if (d->streaming)
			return fail(EBUSY);
		if (d->dead)
			return fail(EPROTO); /* -71 */
		if (T - d->since < d->fmt_after)
			return fail(EIO); /* it is still starting: its answers do not come */
		d->w = f->fmt.pix.width;
		d->h = f->fmt.pix.height;
		f->fmt.pix.bytesperline = d->fourcc == V4L2_PIX_FMT_MJPEG ? 0 : d->fourcc == V4L2_PIX_FMT_NV12 ? d->w : d->w * 2;
		return 0;
	}
	case VIDIOC_S_PARM:
	case VIDIOC_G_PARM: {
		struct v4l2_streamparm *p = arg;
		if (req == VIDIOC_S_PARM)
			d->fps = p->parm.capture.timeperframe.denominator;
		p->parm.capture.timeperframe.numerator = 1;
		p->parm.capture.timeperframe.denominator = d->fps;
		return 0;
	}
	case VIDIOC_REQBUFS:
		if (d->streaming)
			return fail(EBUSY);
		d->owner = g_fd[fd].same;
		d->queued = 0;
		return 0;
	case VIDIOC_QUERYBUF: {
		struct v4l2_buffer *b = arg;
		if (d->gone_at_buffers) {
			d->gone_at_buffers = 0;
			pull(d);
			return fail(ENODEV);
		}
		b->length = (uint32_t)buf_size(d);
		b->m.offset = b->index * 0x100000u;
		b->flags = d->queued & (1u << b->index) ? V4L2_BUF_FLAG_QUEUED : 0;
		return 0;
	}
	case VIDIOC_QBUF:
		if (g_fd[fd].same != d->owner)
			return fail(EBUSY); /* another open file has the stream */
		if (!d->queued && d->streaming && d->next < T)
			d->next = T + SEC / d->fps; /* with no buffer its pictures went nowhere: the next one is a new one */
		d->queued |= 1u << ((struct v4l2_buffer *)arg)->index;
		return 0;
	case VIDIOC_STREAMON:
		if (d->dead || T - d->since < d->start_after)
			return fail(EIO);
		d->streaming = 1;
		d->starts++;
		d->next = T + SEC / d->fps;
		if (d->next < d->since + d->pictures_after)
			d->next = d->since + d->pictures_after;
		if (d->quiet_first && d->starts == 1)
			d->next = UINT64_MAX;
		d->hung = 0;
		return 0;
	case VIDIOC_STREAMOFF:
		if (g_fd[fd].same != d->owner)
			return fail(EBUSY);
		stopped(d);
		return 0;
	case VIDIOC_DQBUF: {
		struct v4l2_buffer *b = arg;
		if (g_fd[fd].same != d->owner)
			return fail(EBUSY);
		if (d->hangs && d->streaming && !d->hung && d->starts == 1 && T - d->since >= 6 * SEC)
			d->hung = 1; /* 6 s after it was plugged in, until its stream is started anew */
		if (!d->streaming || T < d->next || !d->queued || d->hung)
			return fail(EAGAIN);
		b->index = (uint32_t)__builtin_ctz(d->queued);
		d->queued &= ~(1u << b->index);
		d->taken++;
		b->bytesused = d->fourcc == V4L2_PIX_FMT_MJPEG && !d->broken ? (uint32_t)g_jpg_len : (uint32_t)buf_size(d);
		b->flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
		b->timestamp.tv_sec = (time_t)(T / SEC);
		b->timestamp.tv_usec = (suseconds_t)(T % SEC);
		d->next += SEC / d->fps;
		if (d->pause_for && !d->paused_once && d->next >= d->since + d->pause_at) {
			d->next = d->since + d->pause_at + d->pause_for;
			d->paused_once = 1;
		}
		return 0;
	}
	}
	CHECK(0, "an ioctl the test does not know: %lx", req);
	exit(1);
}

static void *fake_mmap(size_t len, int fd, long off)
{
	Dev *d = dev_of(fd);
	(void)off;
	for (int i = 0; d && i < 32; i++)
		if (!g_map[i].p) {
			g_map[i].p = malloc(len);
			g_map[i].len = len;
			fill(d, g_map[i].p);
			return g_map[i].p;
		}
	return MAP_FAILED;
}

static int fake_munmap(void *p, size_t len)
{
	for (int i = 0; i < 32; i++)
		if (g_map[i].p == p) {
			CHECK(g_map[i].len == len, "unmapped with another length");
			free(p);
			g_map[i].p = NULL;
			return 0;
		}
	/* on the camera this address may belong to the main video's encoder by now */
	CHECK(0, "memory unmapped that is not the worker's any more");
	return -1;
}

static int fake_select(int nfds, fd_set *rf, struct timeval *tv)
{
	Dev *d = dev_of(nfds - 1);
	uint64_t end = T + (uint64_t)tv->tv_sec * SEC + (uint64_t)tv->tv_usec;
	(void)rf;
	called();
	if (!d)
		return 1; /* pulled out: the file says so at once (POLLERR) */
	if (d->hangs && d->streaming && !d->hung && d->starts == 1 && d->next - d->since >= 6 * SEC)
		d->hung = 1;
	if (d->streaming && d->queued && d->next <= end && !d->hung) {
		move_clock(d->next);
		return 1;
	}
	move_clock(end);
	return dev_of(nfds - 1) ? 0 : 1;
}

static Dev card, core, other;

/* ── The second stream's encoder, the picture settings, HTTP ────────────────────────────────────────────────── */
static struct {
	int open, paused, opens;
	uint32_t fps, kbps; /* wanted of it now */
	int no_output; /* the main video has not opened its output yet */
	uint32_t src_w, src_h, w, h;
	uint32_t refuse_w; /* cannot start for this width */
	/* the last picture taken */
	uint32_t fourcc, pw, ph;
	uint64_t at, first; /* first: since the last look() */
	unsigned pictures;
} E;

int uh_thermal_open(uint32_t src_w, uint32_t src_h, uint32_t w, uint32_t h, uint32_t fps, char *err, int errlen)
{
	(void)fps;
	CHECK(!E.open, "the encoder opened twice");
	if (E.no_output) {
		snprintf(err, (size_t)errlen, "no-output");
		return -1;
	}
	if (w == E.refuse_w) {
		snprintf(err, (size_t)errlen, "venc");
		return -1;
	}
	E.open = 1;
	E.opens++;
	E.src_w = src_w;
	E.src_h = src_h;
	E.w = w;
	E.h = h;
	return 0;
}

static int taken(uint32_t fourcc, uint32_t w, uint32_t h)
{
	CHECK(E.open, "a picture for a closed encoder");
	E.fourcc = fourcc;
	E.pw = w;
	E.ph = h;
	E.at = T;
	if (!E.pictures++)
		E.first = T;
	return 0;
}

int uh_thermal_push(const uint8_t *src, uint32_t stride, uint32_t fourcc, uint64_t pts, uint32_t cx, uint32_t cy,
	uint32_t cw, uint32_t ch)
{
	(void)src, (void)pts, (void)cx, (void)cy, (void)ch;
	CHECK(E.src_w * (fourcc == V4L2_PIX_FMT_NV12 ? 1 : 2) == stride, "the encoder is set for another device's picture");
	return E.paused ? 1 : taken(fourcc, cw, ch);
}

int uh_thermal_push_nv12(const uint8_t *y, const uint8_t *uv, uint32_t stride, uint32_t w, uint32_t h, uint64_t pts)
{
	(void)pts;
	if (uv == y + (size_t)stride * other.h && other.fourcc == V4L2_PIX_FMT_NV12 && other.streaming)
		return taken(V4L2_PIX_FMT_NV12, E.w, E.h); /* the device's own buffer, its colour rows where they are */
	return taken(V4L2_PIX_FMT_MJPEG, w, h);
}

int uh_thermal_take(uint64_t pts)
{
	(void)pts;
	return E.open && !E.paused;
}

void uh_thermal_quality(uint32_t kbps, uint32_t fps, int paused)
{
	E.kbps = kbps;
	E.fps = fps;
	E.paused = paused;
}

void uh_thermal_close(void) { E.open = 0; }
int uh_thermal_is_open(void) { return E.open; }
int uh_thermal_can_scale(void) { return 1; }
void uh_thermal_set_port_delta(int delta) { (void)delta; }
void uh_thermal_stats(UhThermalStats *out) { memset(out, 0, sizeof(*out)); }
void uh_usbctl_start(void) {}
static unsigned g_attached;
static unsigned g_put; /* a device's kept picture settings put on it: only one that was started here, never one taken as it runs */
void uh_usbctl_attach(int fd, const char *id, int as_it_runs)
{
	(void)fd, (void)id;
	g_attached++;
	g_put += !as_it_runs;
}
void uh_usbctl_reapply(void) {}
void uh_usbctl_settle(void) {}
void uh_usbctl_detach(void) {}
unsigned uh_usbctl_changes(void) { return 0; }

static char g_json[2048];
int venc_httpd_route(const char *m, const char *p, httpd_handler_fn h, void *ctx)
{
	(void)m, (void)p, (void)h, (void)ctx;
	return 0;
}

int httpd_send_json(int fd, int code, const char *json)
{
	(void)fd;
	snprintf(g_json, sizeof(g_json), "%s", json);
	return code;
}

static void ask(const char *query)
{
	HttpRequest r;
	memset(&r, 0, sizeof(r));
	snprintf(r.query, sizeof(r.query), "%s", query);
	CHECK(handle_pip(0, &r, NULL) == 200, "%s refused: %s", query, g_json);
}

static int says(const char *part)
{
	ask("");
	return strstr(g_json, part) != NULL;
}

/* ── The devices of the owner's drone, and others ───────────────────────────────────────────────────────────── */
static const Dev CARD = {.vid = 0x534d, .pid = 0x0021, .card = "USB Video", .fourcc = V4L2_PIX_FMT_YUYV,
	.size = {{720, 576, 25}, {720, 480, 30}, {640, 480, 30}}, .node = -1};
static const Dev CORE = {.vid = 0x32c9, .pid = 0x2004, .card = "ircam-composite", .fourcc = V4L2_PIX_FMT_MJPEG,
	.size = {{640, 512, 50}}, .node = -1};
static const Dev WEBCAM = {.vid = 0x046d, .pid = 0x0825, .card = "HD Webcam", .fourcc = V4L2_PIX_FMT_MJPEG,
	.size = {{640, 512, 30}, {320, 240, 30}}, .node = -1};

static const Dev NV12CAM = {.vid = 0x1e4e, .pid = 0x0109, .card = "NV12 Camera", .fourcc = V4L2_PIX_FMT_NV12,
	.size = {{640, 480, 30}}, .node = -1};

/* «Мінімум» is for a weak link: 64 kbit/s as with the halved 320x240 before (the whole picture's own would be 111) */
static void nv12_least_kbps(void) { CHECK(E.kbps == 64 && E.fps == 10, "NV12 on «Мінімум»: more bits than the step has"); }

static void look(void) { E.pictures = 0; }

static void card_in(void) { plug(&card, 0); look(); }
static void card_out(void) { pull(&card); }
static void core_in(void) { plug(&core, 0); look(); }
static void core_out(void) { pull(&core); }
static void other_in(void) { plug(&other, 1); look(); }
static void other_in_0(void) { plug(&other, 0); look(); }
static void stream_on(void) { ask("stream=1"); look(); }
static void hold(void) { ask("hold=1"); }
static void let_go(void) { ask("hold=0"); look(); }
static void end(void) { g_run = 0; }

/* The device's picture came by itself within s seconds of the last look(), still comes, and the station reads it. */
static void shows(const Dev *d, double s)
{
	double took = E.pictures ? (E.first - d->since) / 1e6 : -1;
	char id[24];
	snprintf(id, sizeof(id), "\"id\":\"%04x:%04x\"}", d->vid, d->pid);
	CHECK(E.pictures && E.fourcc == d->fourcc && T - E.at < SEC / 2, "no picture of %s now (%u, format %08x)", d->card,
		E.pictures, E.fourcc);
	CHECK(took <= s, "%s: the first picture after %.1f s", d->card, took);
	CHECK(says(id) && says("\"supported\":true") && says("\"error\":\"\",\"stream\""), "%s: the station reads %s", d->card,
		g_json);
	printf("  %-40s %-16s %4.1f s\n", g_name, d->card, took);
}

static void card_shows(void)
{
	shows(&card, 3);
	CHECK(E.src_w == 720 && E.src_h == 576 && E.ph == 560, "bands: %ux%u", E.pw, E.ph);
	CHECK(says("\"kind\":\"grabber\"") && !strstr(g_json, "\"mjpg\"") && (other.node >= 0 || !strstr(g_json, "MJPG")),
		"still the other: %s", g_json);
}

static void core_shows(void)
{
	shows(&core, 3);
	CHECK(E.pw == 640 && E.ph == 512, "%ux%u", E.pw, E.ph);
	CHECK(says("\"kind\":\"thermal\"") && strstr(g_json, "\"mjpg\":{") && strstr(g_json, "MJPG 640x512@50"), "%s", g_json);
}

static void none_there(void)
{
	CHECK(!E.open && says("\"present\":false") && says("\"error\":\"no-usb\"") && says("\"devices\":[]"), "%s", g_json);
	CHECK(!strstr(g_json, "mjpg"), "%s", g_json);
}

static void port_says(const char *text)
{
	FILE *f = (fopen)(UH_PIP_USB_STATE, "w");
	if (f) {
		(void)fputs(text, f);
		(void)fclose(f);
	}
}
static void port_stuck(void) { port_says("state=stuck\ntries=1\n"); }
static void port_ok(void) { port_says("state=ok\ntries=1\n"); }
static void stuck_told(void) { CHECK(!E.open && says("\"error\":\"usb-stuck\""), "%s", g_json); }

static int g_goes_on; /* the video service only restarts after this run: the devices, the keeper and the clock stay */
static int g_went_on;
static int g_scenarios, g_ran;

/* This scenario belongs to another part; one that goes on after another stays with it. */
static void goes_on(void);
static int not_ours(const Event *ev, int n)
{
	static int skip, chained;
	if (!chained)
		skip = g_scenarios++ % PARTS != PART;
	chained = 0;
	for (int i = 0; i < n; i++)
		chained |= ev[i].fn == goes_on;
	if (!skip) {
		g_ran++;
		return 0;
	}
	card = CARD;
	core = CORE;
	other = WEBCAM;
	return 1;
}

static void run(const char *name, const Event *ev, int n)
{
	if (not_ours(ev, n))
		return;
	g_name = name;
	g_events = ev;
	g_nevents = n;
	g_next = 0;
	if (!g_went_on) {
		T = 100 * (uint64_t)SEC;
		memset(g_node, 0, sizeof(g_node));
	}
	g_calls = 0;
	memset(&E, 0, sizeof(E));
	memset(&g_st, 0, sizeof(g_st));
	g_attached = 0;
	g_put = 0;
	uh_pip_defaults(&g_st.set);
	g_run = 1;
	(void)worker(NULL);
	for (int i = 0; i < 32; i++)
		CHECK(!g_map[i].p, "memory left mapped");
	g_went_on = g_goes_on;
	g_goes_on = 0;
	if (g_went_on) {
		for (int i = 0; i < 64; i++)
			CHECK(!g_fd[i].used || i == K.fd, "a file left open");
		return;
	}
	if (K.fd >= 0) { /* the keeper's own handle: the camera goes off with it */
		g_fd[K.fd].used = 0;
		K.fd = -1;
	}
	for (int i = 0; i < 64; i++)
		CHECK(!g_fd[i].used, "a file left open");
	memset(g_map, 0, sizeof(g_map));
	memset(g_fd, 0, sizeof(g_fd));
	g_no_keeper = 0;
	card = CARD;
	core = CORE;
	other = WEBCAM;
	(void)remove(UH_PIP_DEAD_NOTE);
	CHECK(!(fopen)(UH_PIP_QUIET_NOTE, "r"), "the question to uhusb outlived the video service");
	(void)remove(UH_PIP_QUIET_NOTE);
	(void)remove(UH_PIP_FRAGILE);
	g_on_ground = 0;
	g_ground_asked = 0;
	g_others = 40;
	g_temp = 0;
}

#define AT(s) (100 * (uint64_t)SEC + (uint64_t)((s) * SEC))
#define RUN(name, ...) \
	do { \
		const Event ev[] = {__VA_ARGS__}; \
		run(name, ev, (int)(sizeof(ev) / sizeof(ev[0]))); \
	} while (0)

/* Owner 2026-12-24: camera 2 is slowed, never paused; only an overheated chip stops it. */
static void link_dead(void) { ask("level=0"); look(); }
static void link_step_1(void) { ask("level=1"); }
static void link_good(void) { ask("level=3"); look(); }
static void crawls(void)
{
	CHECK(E.open && !E.paused && E.fps == 5 && E.kbps == 64, "%d fps %u kbit/s, paused %d", (int)E.fps, E.kbps, E.paused);
	CHECK(E.pictures, "no pictures on a bad link");
	CHECK(says("\"slow\":\"link\"") && says("\"paused\":false"), "%s", g_json);
}
static int g_opens_then;
static void opens_noted(void) { g_opens_then = E.opens; }
static void same_encoder(void) { CHECK(E.opens == g_opens_then, "the encoder opened anew on the way out"); }
static void full_rate(void)
{
	CHECK(E.open && !E.paused && E.fps >= 25, "%u fps, paused %d, open %d: %s", E.fps, E.paused, E.open, g_json);
	CHECK(says("\"slow\":\"\""), "%s", g_json);
}
static void core_full(void) { g_others = 100; look(); }
static void core_free(void) { g_others = 40; }
static void least(void)
{
	CHECK(E.open && !E.paused && E.fps >= 5 && E.fps <= 6 && E.pictures, "%u fps, paused %d, %u pictures", E.fps, E.paused,
		E.pictures);
	CHECK(says("\"slow\":\"cpu\""), "%s", g_json);
}
static void hot_91(void) { g_temp = 91; }
static void hot_93(void) { g_temp = 93; }
static void hot_101(void) { g_temp = 101; }
static void cool_97(void) { g_temp = 97; }
static void cool_80(void) { g_temp = 80; }
static void slow_for_heat(void)
{
	CHECK(E.open && !E.paused && E.fps <= 9 && says("\"slow\":\"heat\""), "%u fps, paused %d: %s", E.fps, E.paused, g_json);
}
static void stopped_for_heat(void) { CHECK(E.paused && says("\"slow\":\"heat\""), "%u fps: %s", E.fps, g_json); }
/* The agent's share of the channel (owner 2026-12-24: the camera on the full screen first, the small one gives way). */
static void share_small(void) { ask("level=3&cap=400"); look(); }
static void share_least(void) { ask("level=3&cap=64"); look(); }
static void share_big(void) { ask("level=3&cap=1500"); look(); }
static void an_older_agent(void) { ask("level=3"); }
static void auto_6(void) { ask("preset=auto&amin=100&amax=6144"); look(); }
static void at_400(void) { CHECK(E.kbps == 400 && E.fps == 25 && E.pictures && says("\"cap\":400,\"full\":3037"), "%s", g_json); }
static void at_64(void)
{
	CHECK(E.kbps == 64 && E.fps == 5 && E.pictures && says("\"slow\":\"link\"") && says("\"paused\":false"), "%s", g_json);
}
static void at_1500(void) { CHECK(E.kbps == 1500 && E.fps == 25 && says("\"slow\":\"\""), "%s", g_json); }
static void unshared(void) { CHECK(E.kbps == 6144 && says("\"cap\":0,"), "%u kbit/s: %s", E.kbps, g_json); }
static void preset_min(void) { ask("preset=min"); look(); }
static void nv12_whole(void)
{
	CHECK(E.pictures && E.fourcc == V4L2_PIX_FMT_NV12 && E.w == 640 && E.h == 480,
		"NV12 640x480: encoder %ux%u, format %08x (only YUYV has the scaler: a smaller encoder takes the top left part)",
		E.w, E.h, E.fourcc);
}
static void output_late(void) { E.no_output = 1; }
static void output_there(void) { E.no_output = 0; look(); }
static void encoder_quietly_waits(void) { CHECK(!E.open && says("\"error\":\"\",\"w\""), "%s", g_json); }
static void pictures_now(void) { CHECK(E.pictures && E.open, "no picture of camera 2 yet"); }

static void choose_card(void) { ask("dev=534d:0021"); }
static void no_card_picture(void) { CHECK(!E.pictures, "sent while the station holds it"); }
static void encoder_refuses_card(void) { E.refuse_w = 720; }
static void encoder_said_no(void) { CHECK(!E.open && says("\"error\":\"venc\""), "%s", g_json); }
static void broken_told(void) { CHECK(says("\"error\":\"mjpeg-bad\"") && !E.pictures, "%s", g_json); }
static void other_shows(void) { shows(&other, 3); }
static void not_answering(void)
{
	/* it is there, it is one we take, and it is told that it gives nothing yet: not «not supported», not «no USB» */
	CHECK(says("\"present\":true,\"supported\":true") && says("\"error\":\"usb-stream\""), "%s", g_json);
}
/* …and asking it again is not paid for by the main video: neither its encoder opened over and over, nor the device
 * started more often than now and then. */
static void asked_calmly(void)
{
	not_answering();
	CHECK(E.opens <= 1 && core.starts <= 6, "the encoder opened %d times, the device started %u times", E.opens,
		core.starts);
}
static void refused_calmly(void)
{
	not_answering();
	CHECK(core.asked >= 8 && core.asked <= 20 && g_attached <= 2, "asked %u times, its settings read %u times", core.asked,
		g_attached);
}
/* Held: nobody asks for its picture, so nothing but the new device's own state may be told. */
static void card_at_rest(void)
{
	CHECK(!E.pictures && says("\"id\":\"534d:0021\"}") && says("\"error\":\"\",\"stream\""), "%s", g_json);
}
static void card_again(void) { shows(&card, 100); }
static void core_again(void) { shows(&core, 100); }

/* ── A started device is never stopped (bench 2.1.49) ───────────────────────────────────────────────────────── */
static unsigned g_taken_then;
static uint64_t g_asked_at;
static void stream_off(void) { ask("stream=0"); g_taken_then = core.taken + card.taken; look(); }
static void asked_again(void) { g_asked_at = T; stream_on(); }
static void let_go_again(void) { g_asked_at = T; let_go(); }
static void hold_it(void) { hold(); g_taken_then = core.taken + card.taken; look(); }
static void goes_on(void) { g_goes_on = 1; g_run = 0; }
/* Nobody watched for s seconds: the device stayed started and next to none of its pictures were copied. */
static void rested(const Dev *d, double s)
{
	unsigned copied = d->taken - g_taken_then;
	CHECK(d->streaming && !d->stops && !d->dead, "%s: stopped %u times while nobody watched", d->card, d->stops);
	CHECK(!E.open && E.pictures <= 1, "sent while nobody watches (%u)", E.pictures);
	CHECK(copied <= (unsigned)s + 4 && copied >= (unsigned)s / 2, "%s: %u pictures copied in %.0f s of rest", d->card,
		copied, s);
	printf("  %-40s %-16s %u of %.0f pictures copied at rest\n", g_name, d->card, copied, s * d->fps);
}
static void core_rested(void) { rested(&core, 120); }
static void card_rested(void) { rested(&card, 120); }
/* …and its picture is back within a second of being asked for, with no new start. */
static void back_at_once(const Dev *d)
{
	CHECK(E.pictures && E.first - g_asked_at <= SEC, "%s: back after %.1f s", d->card,
		E.pictures ? (E.first - g_asked_at) / 1e6 : -1.0);
	CHECK(d->starts == 1 && !d->stops && !d->dead, "%s: started %u times, stopped %u", d->card, d->starts, d->stops);
	shows(d, 1000);
}
static void core_back(void) { back_at_once(&core); }
static void card_back(void) { back_at_once(&card); }
static void core_kept(void)
{
	CHECK(core.streaming && !core.stops && K.fd >= 0, "the video service went and the stream with it");
	CHECK(!g_put, "picture settings were put on a device that was taken as it runs");
}
/* the stream was kept for a picture that is not the one wanted now: it is taken as it runs all the same (bench 2.1.50:
 * no stop by the camera's own decision; the new wish is met when the device is plugged in anew) */
static void card_kept_as_it_runs(void)
{
	CHECK(!card.stops && card.starts == 1, "stopped %u times, started %u", card.stops, card.starts);
	shows(&card, 1000);
}
static void no_keeper(void) { g_no_keeper = 1; }
static void core_as_before(void)
{
	/* no keeper: nobody watching still stops nothing; only the end of the video service does, as it always did */
	CHECK(core.streaming && !core.stops, "stopped %u times", core.stops);
	shows(&core, 1000);
}
static int note_says(const char *text)
{
	char line[40] = "";
	FILE *f = (fopen)(UH_PIP_DEAD_NOTE, "r");
	if (f) {
		if (!fgets(line, sizeof(line), f))
			line[0] = '\0';
		fclose(f);
	}
	return text ? !strcmp(line, text) : !f;
}
static void core_dies(void) { core.dead = 1; core.streaming = 0; }
static void dead_told(void)
{
	CHECK(note_says("id=32c9:2004\n"), "uhusb is not told");
	not_answering();
	CHECK(E.opens <= 2, "the encoder opened %d times for a dead device", E.opens);
}
static void dead_stuck_told(void) { CHECK(says("\"present\":true") && says("\"error\":\"usb-stuck\""), "%s", g_json); }
/* uhusb tried all that reaches a device over the wires (bench 2.1.49: the thermal camera has its own power, our plug
 * cannot restart it) and gave up: the station is told the true remedy, and the device is left in peace. */
static unsigned g_asked_then, g_pings_then;
static void port_gave_up(void) { port_says("state=power\ntries=3\n"); }
static void power_told(void)
{
	CHECK(says("\"error\":\"usb-power\""), "%s", g_json);
	g_asked_then = core.asked;
	g_pings_then = core.pings;
}
static void left_in_peace(void)
{
	CHECK(says("\"error\":\"usb-power\""), "%s", g_json);
	CHECK(core.asked - g_asked_then <= 4 && core.pings - g_pings_then <= 4 && !core.stops,
		"a given-up device was asked %u times in 3 minutes, «are you there» %u times, stopped %u", core.asked - g_asked_then,
		core.pings - g_pings_then, core.stops);
	CHECK(E.opens <= 2, "the encoder opened %d times for a dead device", E.opens);
}
/* in flight (owner 2026-12-23): uhusb resets the device's own port; the station is told calmly, and after the first
 * tries the device is asked once a minute only */
static void port_air(void) { port_says("state=air\natries=1\n"); }
static void port_later(void) { port_says("state=later\natries=3\n"); }
static void air_told(void) { CHECK(says("\"error\":\"usb-air\""), "%s", g_json); }
static void later_told(void)
{
	CHECK(says("\"error\":\"usb-later\""), "%s", g_json);
	g_asked_then = core.asked;
	g_pings_then = core.pings;
}
static void later_in_peace(void)
{
	CHECK(says("\"error\":\"usb-later\""), "%s", g_json);
	CHECK(core.asked - g_asked_then <= 4 && core.pings - g_pings_then <= 4 && !core.stops,
		"asked %u times in 3 minutes of flight, «are you there» %u times, stopped %u", core.asked - g_asked_then,
		core.pings - g_pings_then, core.stops);
	CHECK(E.opens <= 2, "the encoder opened %d times for a dead device", E.opens);
}
/* a reset of its port woke it: the driver lets the device go and takes it anew (uvcvideo has no pre/post_reset), so
 * the open file ends and the device is a new one on the bus */
static void core_wakes(void) { pull(&core); plug(&core, 0); look(); }
/* ── A started device that goes quiet is waited for, never stopped (bench 2.1.50, fault A) ─────────────────── */
static void quiet_told(void)
{
	CHECK(core.streaming && !core.stops && !core.dead, "a quiet device was stopped (%u times)", core.stops);
	not_answering();
	CHECK(note_says(NULL), "uhusb was told of a device that is only quiet");
}
static void quiet_at_rest(void)
{
	CHECK(core.streaming && !core.stops && !core.dead, "a quiet device was stopped at rest (%u times)", core.stops);
	CHECK(note_says(NULL), "uhusb was told of a device that is only quiet");
}
static void core_never_stopped(void)
{
	CHECK(core.starts == 1 && !core.stops && !core.dead, "started %u times, stopped %u", core.starts, core.stops);
	shows(&core, 1000);
	CHECK(note_says(NULL), "the note outlived the quiet");
}
static void quiet_calmly(void)
{
	quiet_told();
	/* (no station says «not armed»: uhusb is asked for a quarter of a minute now and then, and nothing more is done) */
	CHECK(core.starts == 1 && E.opens <= 1 && core.pings >= 2 && core.pings <= 12,
		"started %u times, the encoder opened %d times, asked «are you there» %u times", core.starts, E.opens, core.pings);
}
static void dead_at_rest_told(void)
{
	CHECK(!core.stops, "stopped %u times", core.stops);
	CHECK(note_says("id=32c9:2004\n"), "nobody watched, and uhusb was not told that it went deaf");
}
static void note_gone(void) { CHECK(note_says(NULL), "the note outlived the trouble"); }
static void core_power(void) { pull(&core); plug(&core, 0); look(); }
/* ── Review of #89 ──────────────────────────────────────────────────────────────────────────────────────────── */
static int fragile_says(const Dev *d)
{
	char id[10], line[16];
	FILE *f = (fopen)(UH_PIP_FRAGILE, "r");
	int found = 0;
	snprintf(id, sizeof(id), "%04x:%04x", d->vid, d->pid);
	while (f && fscanf(f, "%15s", line) == 1)
		found |= !strcmp(line, id);
	if (f)
		fclose(f);
	return found;
}
static void on_ground(void) { g_on_ground = 1; }
static void armed(void) { g_on_ground = 0; }
/* S2: a quiet device that refuses «your status» at once is alive: uhusb is not told (its tries are resets, a power cut
 * and restarts of the USB port, and «only its power helps» for a healthy capture card without a signal) */
static void stall_is_alive(void)
{
	CHECK(other.pings >= 3, "it was asked %u times", other.pings);
	CHECK(note_says(NULL), "a device that refuses the status question was told to uhusb as deaf");
	CHECK(says("\"error\":\"usb-stream\""), "%s", g_json);
	CHECK(!other.stops, "stopped %u times", other.stops);
}
/* S1: an ordinary webcam whose stream hangs is cured by a new start, on the ground */
static void other_cured(void)
{
	CHECK(other.stops == 1 && other.starts == 2, "stopped %u times, started %u", other.stops, other.starts);
	shows(&other, 1000);
	CHECK(!fragile_says(&other), "a device that survived a stop is noted as one that does not");
}
static void other_cured_watched(void)
{
	other_cured();
	CHECK(E.opens == 1, "the encoder opened %d times", E.opens); /* (it stays open over the new start) */
}
static void other_waited_for(void)
{
	CHECK(!other.stops && other.starts == 1, "its stream was stopped before half a minute (%u)", other.stops);
	CHECK(says("\"error\":\"usb-stream\""), "%s", g_json);
}
static void other_not_stopped(void)
{
	CHECK(!other.stops && other.starts == 1, "stopped %u times, started %u", other.stops, other.starts);
	CHECK(says("\"error\":\"usb-stream\""), "%s", g_json);
	CHECK(!fragile_says(&other), "noted as fragile without a stop");
}
static void other_asked_seldom(void)
{
	other_not_stopped();
	CHECK(other.pings <= 60, "asked «your status» %u times in 10 minutes", other.pings); /* (once in 14 s or so) */
}
/* …at most three times, with growing pauses (after 30, 60, 120 s), then only waited for */
static void other_three_tries(void)
{
	CHECK(other.stops == 3 && other.starts == 4, "stopped %u times, started %u in 10 minutes", other.stops, other.starts);
	CHECK(says("\"error\":\"usb-stream\""), "%s", g_json);
	CHECK(E.opens <= 1, "the encoder opened %d times", E.opens);
	CHECK(!fragile_says(&other), "it answered after each stop and is noted as one that does not survive it");
}
static void other_one_try(void) { CHECK(other.stops == 1, "stopped %u times by 45 s", other.stops); }
static void other_two_tries(void) { CHECK(other.stops == 2, "stopped %u times by 110 s", other.stops); }
static void other_replug(void) { pull(&other); plug(&other, 0); look(); }
static void other_tried_anew(void) { CHECK(other.stops >= 1, "a replugged device got no new try"); }
/* the owner's thermal camera: answers «your status», its picture hangs; the one stop kills it (fragile). It is noted
 * before the stop, and after its power was cut and given back it is never stopped by this rule again */
static void core_killed_once(void)
{
	CHECK(core.stops == 1 && core.dead, "stopped %u times", core.stops);
	CHECK(fragile_says(&core), "a device that went deaf after the stop is not noted");
	CHECK(note_says("id=32c9:2005\n"), "uhusb is not told of it");
}
/* a thermal core that is NOT in the built-in table: the general rule, with the file's memory */
static void unknown_core(void) { core.pid = 0x2005; }
/* the owner's thermal camera is in the built-in table (bench 2026-12-23): never stopped, with an empty /etc too */
static void table_device_never_stopped(void)
{
	CHECK(!core.stops && core.starts == 1 && core.streaming && !core.dead, "a device of the built-in table was stopped (%u times)",
		core.stops);
	CHECK(!fragile_says(&core), "the file was written for a device the image knows already");
	CHECK(says("\"error\":\"usb-stream\""), "%s", g_json);
	CHECK(note_says(NULL), "uhusb was told of a device that answers");
	CHECK(core.pings >= 5, "it was not even asked «your status» (%u)", core.pings);
}
static void core_marked_never_again(void)
{
	CHECK(!core.stops && core.streaming && !core.dead, "a device noted as fragile was stopped again (%u)", core.stops);
	CHECK(fragile_says(&core), "the note was lost");
	CHECK(says("\"error\":\"usb-stream\""), "%s", g_json);
}
static void core_noted_before(void)
{
	FILE *f = (fopen)(UH_PIP_FRAGILE, "w");
	if (f) {
		fputs("1234:5678\n32c9:2005\n", f);
		fclose(f);
	}
}
static void rows_from_the_real_picture(void)
{
	Usb u;
	UhUsbChoice c;
	struct v4l2_format fmt;
	g_name = "a stream taken as it runs at another size than the one chosen now";
	memset(&u, 0, sizeof(u));
	memset(&c, 0, sizeof(c));
	memset(&fmt, 0, sizeof(fmt));
	c.kind = UH_USB_THERMAL;
	c.supported = 1;
	c.fourcc = V4L2_PIX_FMT_YUYV;
	/* 640x512 would be chosen now; the kept stream runs the stacked 256x384 (192 rows of picture, 192 of data) */
	c.w = 640, c.h = 512, c.image_h = 512;
	fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
	fmt.fmt.pix.width = 256, fmt.fmt.pix.height = 384;
	CHECK(usb_format_taken(&u, &c, &fmt) && u.image_h == 192, "the data rows of a stream taken as it runs are shown (%u rows)",
		(unsigned)u.image_h);
	/* the stacked one would be chosen now; the kept stream runs the plain 640x512 */
	c.w = 256, c.h = 384, c.image_h = 192;
	fmt.fmt.pix.width = 640, fmt.fmt.pix.height = 512;
	CHECK(usb_format_taken(&u, &c, &fmt) && u.image_h == 512, "only the top strip of a stream taken as it runs is shown (%u rows)",
		(unsigned)u.image_h);
}

int main(void)
{
	JpegOpt o = {.w = 640, .h = 512, .quality = 60, .hs = 2, .vs = 1, .chs = 1, .cvs = 1};
	uint8_t *ycc[3];
	for (int i = 0; i < 3; i++)
		ycc[i] = malloc(640 * 512);
	scene(ycc, 640, 512, 0, 1);
	g_jpg = jpeg_write((const uint8_t *const *)ycc, &o, &g_jpg_len);
	if (!getenv("UH_LOG") && !freopen("/dev/null", "w", stderr))
		return 1;
	card = CARD;
	core = CORE;
	other = WEBCAM;

	RUN("on with the card, swapped, back", {AT(0), card_in}, {AT(0), stream_on}, {AT(4), card_shows}, {AT(5), card_out},
		{AT(8), none_there}, {AT(9), core_in}, {AT(13), core_shows}, {AT(15), core_out}, {AT(15.1), card_in},
		{AT(19), card_shows}, {AT(20), end});
	RUN("on with the USB camera, swapped, back", {AT(0), core_in}, {AT(0), stream_on}, {AT(4), core_shows},
		{AT(5), core_out}, {AT(6), card_in}, {AT(10), card_shows}, {AT(11), card_out}, {AT(11.5), core_in},
		{AT(16), core_shows}, {AT(17), end});
	RUN("nothing in at the start", {AT(0), stream_on}, {AT(30), none_there}, {AT(31), card_in}, {AT(35), card_shows},
		{AT(36), end});
	RUN("swapped before the station asks", {AT(0), card_in}, {AT(5), card_out}, {AT(5.3), core_in},
		{AT(9.5), no_card_picture}, {AT(9.6), stream_on}, {AT(12), core_again}, {AT(13), end});
	RUN("swapped while the station holds it", {AT(0), card_in}, {AT(0), stream_on}, {AT(4), hold}, {AT(5), card_out},
		{AT(5.2), core_in}, {AT(11), no_card_picture}, {AT(11), let_go}, {AT(12), core_again}, {AT(13), core_out},
		{AT(13), hold}, {AT(13.5), card_in}, {AT(20), let_go}, {AT(21), card_again}, {AT(22), end});
	RUN("the one chosen earlier is not there", {AT(0), choose_card}, {AT(0), core_in}, {AT(0), stream_on},
		{AT(4), core_shows}, {AT(5), core_out}, {AT(6), card_in}, {AT(10), card_shows}, {AT(11), end});
	RUN("the chosen one comes beside the other", {AT(0), choose_card}, {AT(0), other_in}, {AT(0), stream_on},
		{AT(4), other_shows}, {AT(5), card_in}, {AT(9), card_shows}, {AT(40), card_again}, {AT(41), end});
	core.fmt_after = 7 * SEC;
	RUN("a device that answers late", {AT(0), card_in}, {AT(0), stream_on}, {AT(4), card_out}, {AT(5), core_in},
		{AT(10), not_answering}, {AT(16), core_again}, {AT(17), end});
	core.start_after = 7 * SEC;
	RUN("a device that starts late", {AT(0), core_in}, {AT(0), stream_on}, {AT(5), asked_calmly}, {AT(11), core_again},
		{AT(12), core_out}, {AT(12.5), card_in}, {AT(16), card_shows}, {AT(17), end});
	core.quiet_first = 1;
	RUN("a device that started without a picture: waited for, not stopped", {AT(0), core_in}, {AT(0), stream_on},
		{AT(9), quiet_told}, {AT(100), quiet_calmly}, {AT(101), core_out}, {AT(102), card_in}, {AT(106), card_shows},
		{AT(107), end});
	core.pictures_after = 1000 * (uint64_t)SEC;
	RUN("a silent device, swapped", {AT(0), core_in}, {AT(0), stream_on}, {AT(100), asked_calmly}, {AT(101), core_out},
		{AT(102), card_in}, {AT(106), card_shows}, {AT(107), end});
	core.fmt_after = 1000 * (uint64_t)SEC;
	RUN("a device that refuses for good, swapped", {AT(0), core_in}, {AT(0), stream_on}, {AT(60), refused_calmly},
		{AT(61), core_out}, {AT(61.5), card_in}, {AT(65), card_shows}, {AT(66), end});
	core.start_after = 1000 * (uint64_t)SEC;
	RUN("a device that never starts, swapped while held", {AT(0), core_in}, {AT(0), stream_on}, {AT(7), not_answering},
		{AT(8.1), core_out}, {AT(8.2), card_in}, {AT(8.3), hold}, {AT(14), card_at_rest}, {AT(15), let_go},
		{AT(16), card_again}, {AT(17), end});
	core.gone_at_buffers = 1;
	RUN("pulled out as it starts", {AT(0), card_in}, {AT(0), stream_on}, {AT(3), card_out}, {AT(3.5), core_in},
		{AT(8), none_there}, {AT(9), card_in}, {AT(13), card_shows}, {AT(14), end});
	card.pictures_after = 60 * (uint64_t)SEC;
	RUN("a card without a signal at first", {AT(0), card_in}, {AT(0), stream_on}, {AT(59), not_answering},
		{AT(61), card_again}, {AT(62), end});
	RUN("the encoder refused the other device", {AT(0), encoder_refuses_card}, {AT(0), card_in}, {AT(0), stream_on},
		{AT(4), encoder_said_no}, {AT(5), card_out}, {AT(6), core_in}, {AT(10), core_shows}, {AT(11), end});
	RUN("a camera that does not answer after a restart", {AT(0), port_stuck}, {AT(0), stream_on}, {AT(5), stuck_told},
		{AT(6), port_ok}, {AT(6), core_in}, {AT(10), core_shows}, {AT(11), core_out}, {AT(16), none_there}, {AT(17), end});
	/* bench 2.1.49: the thermal camera that never wakes from a stop */
	core.fragile = 1;
	RUN("the window closed and opened", {AT(0), core_in}, {AT(0), stream_on}, {AT(4), core_shows}, {AT(5), stream_off},
		{AT(125), core_rested}, {AT(125), asked_again}, {AT(127), core_back}, {AT(128), end});
	core.fragile = 1;
	RUN("held by the station and let go", {AT(0), core_in}, {AT(0), stream_on}, {AT(4), core_shows}, {AT(5), hold_it},
		{AT(125), core_rested}, {AT(125), let_go_again}, {AT(127), core_back}, {AT(128), end});
	RUN("a card at rest too", {AT(0), card_in}, {AT(0), stream_on}, {AT(4), card_shows}, {AT(5), stream_off},
		{AT(125), card_rested}, {AT(125), asked_again}, {AT(127), card_back}, {AT(128), card_out}, {AT(131), none_there},
		{AT(132), end});
	RUN("pulled out at rest", {AT(0), card_in}, {AT(0), stream_on}, {AT(4), card_shows}, {AT(5), stream_off},
		{AT(20), card_out}, {AT(23), none_there}, {AT(24), core_in}, {AT(24), stream_on}, {AT(28), core_shows}, {AT(29), end});
	core.fragile = 1;
	RUN("the video service restarts: before", {AT(0), core_in}, {AT(0), stream_on}, {AT(4), core_shows}, {AT(5), goes_on});
	RUN("the video service restarts: after", {AT(5), core_kept}, {AT(6), asked_again}, {AT(8), core_back}, {AT(9), goes_on});
	RUN("…and again, with nobody watching", {AT(9), core_kept}, {AT(60), core_kept}, {AT(61), asked_again},
		{AT(63), core_back}, {AT(64), end});
	RUN("swapped while the video service was away: before", {AT(0), core_in}, {AT(0), stream_on}, {AT(4), core_shows},
		{AT(5), goes_on});
	pull(&core);
	plug(&card, 0);
	RUN("swapped while the video service was away: after", {AT(6), stream_on}, {AT(10), card_shows}, {AT(11), end});
	RUN("another rate is wanted after the restart: before", {AT(0), card_in}, {AT(0), stream_on}, {AT(4), card_shows},
		{AT(5), goes_on});
	for (int i = 0; i < 4; i++)
		if (card.size[i][2])
			card.size[i][2] = card.size[i][2] == 25 ? 30 : 25;
	RUN("another rate is wanted after the restart: the kept stream is taken as it runs, the device is not stopped",
		{AT(6), stream_on}, {AT(12), card_kept_as_it_runs}, {AT(13), end});
	RUN("no keeper: as before", {AT(0), no_keeper}, {AT(0), core_in}, {AT(0), stream_on}, {AT(4), core_shows},
		{AT(5), stream_off}, {AT(60), asked_again}, {AT(62), core_as_before}, {AT(63), end});
	core.fragile = 1;
	RUN("it died all the same: told, and back after its power was cut", {AT(0), core_in}, {AT(0), stream_on},
		{AT(4), core_shows}, {AT(5), core_dies}, {AT(40), dead_told}, {AT(41), port_stuck}, {AT(46), dead_stuck_told},
		{AT(50), port_ok}, {AT(50), core_power}, {AT(54), core_shows}, {AT(54), note_gone}, {AT(55), end});
	core.fragile = 1;
	RUN("nothing woke it: «only its own power helps», asked no more; back when it was powered anew",
		{AT(0), core_in}, {AT(0), stream_on}, {AT(4), core_shows}, {AT(5), core_dies}, {AT(40), dead_told},
		{AT(41), port_stuck}, {AT(46), dead_stuck_told}, {AT(50), port_gave_up}, {AT(60), power_told},
		{AT(240), left_in_peace}, {AT(241), port_ok}, {AT(241), core_power}, {AT(246), core_shows},
		{AT(246), note_gone}, {AT(247), end});
	core.fragile = 1;
	RUN("deaf in flight: told calmly, asked seldom, back by itself when a reset of its port woke it",
		{AT(0), core_in}, {AT(0), stream_on}, {AT(4), core_shows}, {AT(5), core_dies}, {AT(40), dead_told},
		{AT(41), port_air}, {AT(46), air_told}, {AT(50), port_later}, {AT(60), later_told},
		{AT(240), later_in_peace}, {AT(241), core_wakes}, {AT(310), core_shows}, {AT(310), note_gone},
		{AT(310), port_ok}, {AT(311), end});
	/* bench 2.1.50, fault A: the rule «started and no picture for 5 s: stop it and start it again» killed the thermal
	 * camera in 2 of 3 starts. A quiet device is waited for; nothing but its being gone or a real read error ends it */
	core.fragile = 1;
	core.pause_at = 3 * SEC;
	core.pause_for = 8 * SEC;
	RUN("its picture stops for 8 s right after the start: waited for, not stopped", {AT(0), core_in}, {AT(0), stream_on},
		{AT(2.5), core_shows}, {AT(9.5), quiet_told}, {AT(13), core_never_stopped}, {AT(14), end});
	core.fragile = 1;
	core.pause_at = 20 * SEC;
	core.pause_for = 8 * SEC;
	RUN("kept over a restart and quiet as it is asked again: before", {AT(0), core_in}, {AT(0), stream_on},
		{AT(4), core_shows}, {AT(5), goes_on});
	RUN("kept over a restart and quiet as it is asked again: waited for, not stopped", {AT(5), core_kept},
		{AT(19), asked_again}, {AT(26.5), quiet_told}, {AT(30), core_never_stopped}, {AT(31), end});
	core.fragile = 1;
	core.pause_at = 10 * SEC;
	core.pause_for = 10 * SEC;
	RUN("quiet for 10 s while nobody watches: not stopped, uhusb not told, back at once when asked", {AT(0), core_in},
		{AT(0), stream_on}, {AT(4), core_shows}, {AT(5), stream_off}, {AT(19), quiet_at_rest}, {AT(30), asked_again},
		{AT(32), core_back}, {AT(32), note_gone}, {AT(33), end});
	core.fragile = 1;
	RUN("deaf at the hand-over with nobody watching: before", {AT(0), core_in}, {AT(0), stream_on}, {AT(4), core_shows},
		{AT(5), goes_on});
	RUN("deaf at the hand-over with nobody watching: uhusb is told all the same, nothing is stopped; back after its power",
		{AT(5), core_kept}, {AT(6), core_dies}, {AT(30), dead_at_rest_told}, {AT(31), asked_again}, {AT(33), dead_told},
		{AT(34), core_power}, {AT(38), core_shows}, {AT(38), note_gone}, {AT(39), end});
	/* Owner 2026-12-24: slowed, never paused */
	RUN("a very bad link: an MJPG camera crawls, and is back at once", {AT(0), core_in}, {AT(0), stream_on}, {AT(20), full_rate},
		{AT(20), link_dead}, {AT(22), crawls}, {AT(60), crawls}, {AT(60), opens_noted}, {AT(60), link_step_1},
		{AT(62), same_encoder}, {AT(62), link_good}, {AT(64), full_rate}, {AT(65), end});
	RUN("a very bad link: a capture card crawls too", {AT(0), card_in}, {AT(0), stream_on}, {AT(5), full_rate},
		{AT(5), link_dead}, {AT(7), crawls}, {AT(100), crawls}, {AT(100), link_good}, {AT(102), full_rate}, {AT(103), end});
	RUN("the agent's share: only the bitrate moves, the encoder is never opened anew", {AT(0), card_in}, {AT(0), auto_6},
		{AT(0), stream_on}, {AT(5), share_big}, {AT(6), at_1500}, {AT(6), opens_noted}, {AT(6), share_small}, {AT(7), at_400},
		{AT(7), share_least}, {AT(9), at_64}, {AT(9), share_big}, {AT(10), at_1500}, {AT(10), same_encoder},
		{AT(10), share_small}, {AT(12), an_older_agent}, {AT(13), unshared}, {AT(14), end});
	RUN("the agent died: its last share is gone 15 s later", {AT(0), card_in}, {AT(0), auto_6}, {AT(0), stream_on},
		{AT(5), share_small}, {AT(10), share_small}, {AT(24), at_400}, {AT(26), unshared}, {AT(27), end});
	RUN("a full processor for two minutes: 5 pictures a second all the time, all of them soon after", {AT(0), core_in},
		{AT(0), stream_on}, {AT(20), full_rate}, {AT(20), core_full}, {AT(28), least}, {AT(140), least},
		{AT(140), core_free}, {AT(160), full_rate}, {AT(161), end});
	RUN("overheated: an MJPG camera is slowed, stopped at 100, back at 96", {AT(0), core_in}, {AT(0), stream_on},
		{AT(20), full_rate}, {AT(20), hot_93}, {AT(23), slow_for_heat}, {AT(24), hot_101}, {AT(27), stopped_for_heat},
		{AT(28), cool_97}, {AT(60), stopped_for_heat}, {AT(60), cool_80}, {AT(80), full_rate}, {AT(81), end});
	RUN("overheated: the same stop for a capture card", {AT(0), card_in}, {AT(0), stream_on}, {AT(5), hot_91},
		{AT(8), full_rate}, {AT(8), hot_93}, {AT(11), slow_for_heat}, {AT(11), hot_101}, {AT(14), stopped_for_heat},
		{AT(15), cool_97}, {AT(60), stopped_for_heat}, {AT(60), cool_80}, {AT(63), full_rate}, {AT(64), end});
	RUN("camera 2 quicker than the main video's output: waits for it, not 30 s", {AT(0), output_late}, {AT(0), card_in},
		{AT(0), stream_on}, {AT(3), encoder_quietly_waits}, {AT(4), output_there}, {AT(5.5), pictures_now}, {AT(6), end});
	other = NV12CAM;
	RUN("a raw NV12 camera on «Мінімум» and on a bad link: the whole picture, never its quarter", {AT(0), other_in_0},
		{AT(0), stream_on}, {AT(3), nv12_whole}, {AT(3), preset_min}, {AT(6), nv12_whole}, {AT(6), nv12_least_kbps}, {AT(6), link_dead},
		{AT(8), nv12_whole}, {AT(9), end});
	/* Review of #89 */
	rows_from_the_real_picture();
	other.pictures_after = 1000 * (uint64_t)SEC;
	other.stalls_status = 1;
	RUN("S2: a quiet device that refuses the status question is alive", {AT(0), other_in_0}, {AT(0), stream_on},
		{AT(100), stall_is_alive}, {AT(101), end});
	other.hangs = 1;
	RUN("S1: a webcam whose stream hangs, on the ground: started again after half a minute, cured", {AT(0), on_ground},
		{AT(0), other_in_0}, {AT(0), stream_on}, {AT(4), other_shows}, {AT(30), other_waited_for}, {AT(45), other_cured_watched},
		{AT(200), other_cured_watched}, {AT(201), end});
	other.hangs = 1;
	RUN("S1: the same with nobody watching: cured at rest, there at once when asked for", {AT(0), on_ground},
		{AT(0), other_in_0}, {AT(0), stream_on}, {AT(4), other_shows}, {AT(5), stream_off}, {AT(60), asked_again},
		{AT(62), other_cured}, {AT(63), end});
	other.hangs = 1;
	RUN("S1: armed (uhusb gives no «not armed»): never stopped", {AT(0), armed}, {AT(0), other_in_0}, {AT(0), stream_on},
		{AT(4), other_shows}, {AT(600), other_asked_seldom}, {AT(601), end});
	other.hangs = 1;
	RUN("S1: armed, then landed: cured within a minute and a half of the landing", {AT(0), armed}, {AT(0), other_in_0},
		{AT(0), stream_on}, {AT(4), other_shows}, {AT(300), other_not_stopped}, {AT(300), on_ground}, {AT(395), other_cured},
		{AT(396), end});
	other.pictures_after = 100000 * (uint64_t)SEC;
	RUN("S1: answers and never gives a picture: three tries with growing pauses, then waited for; a replug = anew",
		{AT(0), on_ground}, {AT(0), other_in_0}, {AT(0), stream_on}, {AT(29), other_not_stopped}, {AT(45), other_one_try},
		{AT(110), other_two_tries}, {AT(600), other_three_tries}, {AT(601), other_replug}, {AT(700), other_tried_anew},
		{AT(701), end});
	core.fragile = 1;
	core.pause_at = 3 * SEC;
	core.pause_for = 100000 * (uint64_t)SEC;
	RUN("S1: a restart followed by deafness: noted, told to uhusb; after its power never stopped by this rule again",
		{AT(0), unknown_core}, {AT(0), on_ground}, {AT(0), core_in}, {AT(0), stream_on}, {AT(2.5), core_shows}, {AT(80), core_killed_once},
		{AT(81), core_power}, {AT(83.5), core_shows}, {AT(700), core_marked_never_again}, {AT(701), end});
	core.fragile = 1;
	core.pause_at = 3 * SEC;
	core.pause_for = 100000 * (uint64_t)SEC;
	RUN("S1: noted as fragile before (the note survives restarts): never stopped", {AT(0), unknown_core}, {AT(0), core_noted_before},
		{AT(0), on_ground}, {AT(0), core_in}, {AT(0), stream_on}, {AT(2.5), core_shows}, {AT(600), core_marked_never_again},
		{AT(601), end});
	core.fragile = 1;
	core.pause_at = 3 * SEC;
	core.pause_for = 100000 * (uint64_t)SEC;
	RUN("S1: a device of the built-in table (32c9:2004) answers and stays quiet on the ground for 10 minutes: never stopped",
		{AT(0), on_ground}, {AT(0), core_in}, {AT(0), stream_on}, {AT(2.5), core_shows}, {AT(600), table_device_never_stopped},
		{AT(601), end});
	core.broken = 1;
	RUN("broken pictures, another MJPG camera", {AT(0), core_in}, {AT(0), stream_on}, {AT(12), broken_told},
		{AT(13), core_out}, {AT(13), other_in_0}, {AT(17), other_shows}, {AT(18), end});

	for (int i = 0; i < 3; i++)
		free(ycc[i]);
	free(g_jpg);
	(void)remove(UH_PIP_CONF);
	(void)remove(UH_PIP_RUN);
	(void)remove(UH_PIP_USB_STATE);
	if (g_failed) {
		printf("uh_pip swap: %d failed\n", g_failed);
		return 1;
	}
	printf("uh_pip swap: all passed (%d runs, part %d of %d)\n", g_ran, PART + 1, PARTS);
	return 0;
}
