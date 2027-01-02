/*
 * FPV Uhyliant USB video on Star6E (SSC30KQ) — see include/uh_pip.h.
 *
 * Threads: one worker owns the USB camera (V4L2) and feeds the own stream's encoder (uh_thermal). HTTP handlers only
 * touch the settings/status under g_lock.
 *
 * Load on the camera's CPU: each USB picture goes as it is into the hardware encoder (DIVP, or one CPU move); the
 * grabber is asked for its own rate (usb_want_fps), uh_thermal_push takes only the pictures the preset and the link
 * want (uh_usb_stream_params). Nothing is composed into the main video (removed 2026-12-16).
 *
 * A device that gives only MJPG (owner 2026-12-22) is decoded here, in this thread, below the main video's priority
 * (nice) and only as often as the core has room for (uh_mjpeg_gov): a picture nobody wants is not decoded, a broken
 * one never reaches the encoder.
 *
 * A busy processor and a weak link slow camera 2 down, to 5 pictures a second at the least, and never stop it (owner
 * 2026-12-24: «замість паузи сповільнити»). The one stop left is an overheated chip (UH_MJPEG_STOP_C), for any device.
 *
 * Devices are swapped while the camera runs (owner 2026-12-22: a capture card, then a USB camera, then the card again,
 * «оприділяти автоматично»): the one pulled out is let go at once with everything known of it, the next one is found
 * within UH_PIP_SCAN_MS and starts from nothing. A device that is there and gives no picture (still starting, or stuck)
 * is «usb-stream» and is tried again by itself. tests/test_uh_pip_swap.c plays all of it.
 *
 * A started device is never stopped while it is plugged in (bench 2.1.49: the owner's thermal camera does not survive
 * a stop: after the window of camera 2 was closed, after any restart of the video service or of the camera, it
 * answered nothing until its power was cut). Nobody watching = its pictures are not copied (usb_idle) and it stays
 * started; this process ending = the stream stays with uhuvchold and the next process takes it as it is
 * (uh_usbkeep.h). The same for every device: none is stopped only because nobody looks.
 *
 * Nor because it is quiet (bench 2.1.50, fault A: the rule «started and no picture for 5 s: stop it and start it
 * again» was the last stop left, and it killed the thermal camera in 2 of 3 starts). A started device that gives no
 * picture stays started and is waited for, however long: the station is told «usb-stream», the buffers are looked
 * over (usb_requeue), and the device is asked one harmless question over the bus, «your status» (usb_ping). One that
 * answers is only quiet. One that answers nothing UH_PIP_DEAD_TIMES in a row is told to uhusb (UH_PIP_DEAD_NOTE),
 * whose few tries know «armed» from «on the ground»; this file never does anything stronger. The same watch goes on
 * while nobody looks, so a device that went deaf at rest is found then, not when the pilot asks for it.
 *
 * One exception, so that an ordinary webcam or capture card whose stream hangs is cured as 2.1.49 cured it (review
 * of #89): a device that ANSWERS «your status» and has given no picture for UH_PIP_RESTART_US has its stream stopped
 * and started again, at most UH_PIP_RESTARTS times with growing pauses, then it is only waited for (until a picture,
 * a replug or another choice). Only on the ground: uhusb, which knows the stations' «armed» notes (uh.sh), is asked
 * each time (UH_PIP_QUIET_NOTE → UH_PIP_GROUND); armed, not known, or no uhusb: never. And never for a device that
 * did not survive a stop once: its id is written to UH_PIP_FRAGILE (on the flash) BEFORE its first such restart and
 * taken out again only when it gives a picture or answers «your status» after it. One that went deaf or left the bus
 * after the stop stays there for good, whatever happened to this process meanwhile: the owner's thermal camera, which
 * answers nothing once it was stopped, would be stopped by this rule once and never again — and is not stopped even
 * once: what a bench proved is in the image itself (UH_PIP_NO_STOP).
 *
 * What still stops a started device here: the station chose another one; it left the bus; a real read error; a
 * stream kept from the last start that is another device's or in a format the own stream cannot take; and the
 * exception above.
 */
#include "uh_mjpeg_core.h"
#include "uh_pip.h"
#include "uh_pip_core.h"
#include "uh_thermal.h"
#include "uh_usbdev.h"
#include "uh_usbkeep.h"
#include "uh_usbctl.h"

#include "star6e.h"
#include "venc_httpd.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>

#ifndef UH_PIP_CONF /* (the host test keeps its own) */
#define UH_PIP_CONF "/etc/uhpip.conf"
#endif
#ifndef UH_PIP_RUN
#define UH_PIP_RUN "/tmp/uhpip.run" /* the station's unsaved wishes, for this service's own restart (uh_pip_run_load) */
#endif
#ifndef UH_PIP_USB_STATE
#define UH_PIP_USB_STATE "/tmp/uhusb" /* uhusb: a device is plugged in and the kernel cannot reach it */
#endif
#define UH_PIP_SCAN_MS 2000     /* look for a USB camera this often */
#define UH_PIP_BUFS 3
#define UH_PIP_QUIET_US 5000000u /* a started device without a picture for this long is «quiet»: told, looked at… */
#define UH_PIP_QUIET_MAX_US 40000000u /* …and again each time after twice as long, up to this (a card without a signal) */
#define UH_PIP_PING_US 2000000u /* it did not answer «your status»: asked again after this, UH_PIP_DEAD_TIMES in all */
#define UH_PIP_PING_MS 300 /* …and how long one such question may take (this thread only, never the main video's) */
#define UH_PIP_REFUSED_TIMES 8 /* a format not taken is asked for again every UH_PIP_SCAN_MS this many times… */
#define UH_PIP_REFUSED_US 10000000u /* …and then only this often: it is not starting, it does not answer */
#define UH_PIP_STREAM_RETRY_US 30000000u /* the own stream's encoder could not start: tried again after this */
#define UH_PIP_OUTPUT_US 500000u /* …but only this long when the main video has not opened its output yet */
#define UH_PIP_IDLE_LOOK_US 1000000u /* nobody watches: one picture of the started device is let through this often */
#define UH_PIP_GIVEN_UP_US 60000000ull /* uhusb gave up on a device: it is asked this seldom (no CPU spent on it) */
#define UH_PIP_DEAD_TIMES 3 /* answers that are no answers (-71 and the like, or none) in a row: told to uhusb… */
#ifndef UH_PIP_DEAD_NOTE
#define UH_PIP_DEAD_NOTE "/tmp/uhpip.dead" /* …here: «id=vvvv:pppp»; gone with the device or its first picture */
#endif
#define UH_PIP_RESTARTS 3 /* a device that answers and gives no picture: its stream started again this many times… */
#define UH_PIP_RESTART_US 30000000u /* …after this long without a picture, then after twice, then four times as long */
#define UH_PIP_ASK_US 15000000u /* uhusb is asked «on the ground?» for this long… */
#define UH_PIP_ASK_AGAIN_US 60000000u /* …and, with no «yes», again after this (armed: next to nothing is spent on it) */
#define UH_PIP_GROUND_S 10 /* uhusb's «not armed» is good for this long */
#ifndef UH_PIP_QUIET_NOTE
#define UH_PIP_QUIET_NOTE "/tmp/uhpip.quiet" /* «id=vvvv:pppp»: uhusb is asked whether a station says «not armed» now */
#endif
#ifndef UH_PIP_GROUND
#define UH_PIP_GROUND "/tmp/uhusb.ground" /* uhusb's answer: «at=<uptime, s>», written only while it is «not armed» */
#endif
#ifndef UH_PIP_FRAGILE
#define UH_PIP_FRAGILE "/etc/uhpip.fragile" /* ids, one a line: devices that did not survive a stop of their stream */
#endif
#define UH_PIP_FRAGILE_MAX 16

/* ── USB camera (V4L2) ──────────────────────────────────────────────────────────────────────────────────────── */
typedef struct {
	int fd;
	char path[16];
	uint32_t fourcc;      /* chosen format, 0 = none the own stream takes */
	uint32_t w, h, stride, fps;
	uint32_t ask_w, ask_h, ask_fps; /* the picture asked of the device (it may give another): usb_key */
	uint32_t image_h;     /* a thermal core's picture rows (its temperature rows under them are not sent) */
	int kind;             /* UH_USB_GRABBER / THERMAL / CAMERA */
	int crop_bands;       /* an analogue grabber: its black bands are cut off */
	int half;             /* MJPG too big for the CPU: decoded at half its size, always */
	char id[10];          /* "vvvv:pppp" */
	int bus, num;         /* its place on the USB bus (0 = not known): where it is asked «your status» */
	int refused;          /* it has a format we take and did not set it: still starting, tried again */
	int err;              /* …and how it refused (errno) */
	int streaming;
	int kept;             /* uhuvchold has a handle of this file: the stream outlives this process */
	int idle;             /* started, nobody watches: its buffers are held back, the driver copies nothing */
	unsigned held;        /* …a bit for each buffer held back */
	uint64_t idle_look;   /* …when one was last let through */
	void *mem[UH_PIP_BUFS];
	size_t len[UH_PIP_BUFS];
	int nbufs;
} Usb;

/* ── State ──────────────────────────────────────────────────────────────────────────────────────────────────── */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static UhPipStatus g_st;        /* settings + status, under g_lock */
static int g_loaded;
static uint64_t g_cap_at;       /* the agent's last word about camera 2's share (UH_PIP_CAP_US), under g_lock */
static uint32_t g_run_taken;    /* the uptime at which UH_PIP_RUN was taken, s (0 = it was not) */
static int g_routes;
static pthread_t g_worker;
static int g_worker_started;
static volatile int g_run;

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
	if (!on)
		g_st.src_fps = g_st.ms = 0;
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

/* ── MJPG: decoded on the CPU, as often as there is room ───────────────────────────────────────────────────────── */
#define UH_PIP_NICE 10 /* this thread's priority while it decodes: the main video, the agent and the sound go first */
#define UH_PIP_TEMP "/sys/class/mstar/msys/TEMP_R" /* «Temperature 71» */
#define UH_PIP_BAD_RUN 60 /* broken pictures in a row: told to the station («format» says what kind) */

typedef struct {
	UhMjpeg *dec;
	UhMjpegGov gov;
	uint64_t from, cpu_us;         /* the second being counted: since when, this thread's CPU time for pictures */
	uint32_t tried, bad, bad_run;  /* pictures in it; broken ones since the stream began; …in a row */
	unsigned long long total, idle; /* /proc/stat at the last look */
	int niced, told_paused;
} Mjpg;

/* The whole core's load since the last call, %; -1 = not known (the first call). */
static int cpu_busy(Mjpg *m)
{
	unsigned long long v[8] = {0}, total = 0, idle, was_total = m->total, was_idle = m->idle;
	FILE *f = fopen("/proc/stat", "r");
	int n = 0;
	if (f) {
		n = fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
		fclose(f);
	}
	if (n < 5)
		return -1;
	for (int i = 0; i < 8; i++)
		total += v[i];
	idle = v[3] + v[4];
	m->total = total;
	m->idle = idle;
	if (!was_total || total <= was_total || idle < was_idle)
		return -1;
	return (int)(100 - (idle - was_idle) * 100 / (total - was_total));
}

static int chip_temp(void)
{
	FILE *f = fopen(UH_PIP_TEMP, "r");
	int t = 0;
	if (f) {
		if (fscanf(f, "%*[^0-9]%d", &t) != 1)
			t = 0;
		fclose(f);
	}
	return t > 0 && t < 200 ? t : 0;
}

/* The device is being read: a decoder and a fresh budget. 0 = ready. */
static int mjpg_start(Mjpg *m)
{
	uh_mjpeg_free(m->dec);
	m->dec = uh_mjpeg_new();
	uh_mjpeg_gov_start(&m->gov);
	m->from = 0;
	m->bad = m->bad_run = 0;
	m->told_paused = 0;
	if (!m->niced && setpriority(PRIO_PROCESS, 0, UH_PIP_NICE) == 0) /* 0 = this thread only (Linux) */
		m->niced = 1;
	return m->dec ? 0 : -1;
}

static void mjpg_stop(Mjpg *m)
{
	uh_mjpeg_free(m->dec);
	m->dec = NULL;
	if (m->niced && setpriority(PRIO_PROCESS, 0, 0) == 0)
		m->niced = 0;
}

/* Once a second: what the core has room for. want = pictures a second the preset and the link want. */
static void mjpg_look(Mjpg *m, uint64_t now, uint32_t want)
{
	if (!m->from) {
		m->from = now;
		m->tried = 0;
		m->cpu_us = 0;
		m->total = 0;
		(void)cpu_busy(m);
		return;
	}
	if (now - m->from < 1000000u)
		return;
	UhMjpegLook l = {
		.want = want,
		.ms = (uint32_t)((now - m->from) / 1000u),
		.tried = m->tried,
		.cpu_ms = (uint32_t)(m->cpu_us / 1000u),
		.busy = cpu_busy(m),
		.temp = chip_temp(),
	};
	uh_mjpeg_gov_look(&m->gov, &l);
	m->from = now;
	m->tried = 0;
	m->cpu_us = 0;
	if ((m->gov.fps == 0) != m->told_paused) {
		m->told_paused = m->gov.fps == 0;
		fprintf(stderr, "[uh_pip] MJPG %s: %.1f ms a picture, the rest of the core %.0f %%, chip %d C\n",
			m->told_paused ? "stopped, the chip is overheated" : "again", m->gov.ms, m->gov.others, l.temp);
	}
	pthread_mutex_lock(&g_lock);
	g_st.mjpg.fps = m->gov.fps;
	g_st.mjpg.ms = m->gov.ms;
	g_st.mjpg.bad = m->bad;
	g_st.mjpg.why = m->gov.why == UH_MJPEG_CPU ? "cpu" : (m->gov.why == UH_MJPEG_HEAT ? "heat" : "");
	pthread_mutex_unlock(&g_lock);
}

/* One picture of the device: decoded at the encoder's size and into it. 0 = sent. */
static int mjpg_push(Mjpg *m, const uint8_t *jpg, size_t len, uint32_t w, uint32_t h, int half, uint64_t pts)
{
	uint64_t cpu = thread_cpu_us();
	UhMjpegPic pic;
	int r = uh_mjpeg_decode(m->dec, jpg, len, w, h, half, &pic);
	if (r == UH_MJPEG_OK) {
		m->bad_run = 0;
		r = uh_thermal_push_nv12(pic.y, pic.uv, pic.stride, pic.w, pic.h, pts);
	} else {
		m->bad++;
		m->bad_run++;
		if (m->bad == 1 || m->bad_run == UH_PIP_BAD_RUN)
			fprintf(stderr, "[uh_pip] MJPG picture not taken (%d, %u bytes, %u so far)\n", r, (unsigned)len, m->bad);
	}
	m->tried++;
	m->cpu_us += thread_cpu_us() - cpu;
	return r;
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

/* The buffers' memory given back, and forgotten: a device pulled out while the next stream's buffers are asked for left
 * the old addresses here, and unmapping them again could take the main video's memory (this is its process). */
static void usb_unmap(Usb *u)
{
	for (int i = 0; i < UH_PIP_BUFS; i++) {
		if (u->mem[i])
			munmap(u->mem[i], u->len[i]);
		u->mem[i] = NULL;
	}
	u->nbufs = 0;
}

/* keep: this process ends and the device is fine: its stream stays with uhuvchold, not a word goes to the device.
 * Else it is stopped for good (pulled out, not answering, swapped). */
static void usb_close(Usb *u, int keep)
{
	if (u->fd < 0)
		return;
	uh_usbctl_detach(); /* camera 2's picture settings: no more ioctls on this fd */
	if (!(keep && u->streaming && u->kept)) {
		if (u->streaming) {
			enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
			(void)xioctl(u->fd, VIDIOC_STREAMOFF, &t);
		}
		if (u->kept)
			uh_usbkeep_drop();
	}
	u->streaming = u->kept = u->idle = 0;
	u->held = 0;
	usb_unmap(u);
	close(u->fd);
	u->fd = -1;
	u->fourcc = 0;
	u->refused = 0;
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

/* The device's place on the bus, from sysfs (0 = not told: not a USB device). */
static int usb_place(int n, const char *name)
{
	char path[96];
	int v = 0;
	FILE *f;
	snprintf(path, sizeof(path), "/sys/class/video4linux/video%d/device/../%s", n, name);
	f = fopen(path, "r");
	if (!f)
		return 0;
	if (fscanf(f, "%d", &v) != 1)
		v = 0;
	fclose(f);
	return v > 0 && v < 1000 ? v : 0;
}

/* Something is plugged in and does not answer (no /dev/video, or -71 to all we ask): 1 = uhusb is at it or waits for
 * «not armed», 2 = uhusb tried all that reaches a device over the wires and gave up: only the device's own power, off
 * and on, helps (one with its own supply, like the owner's thermal camera on its BEC, is not restarted by our plug);
 * armed: 3 = uhusb resets the device's own port now and then, 4 = it did that a few times and goes on once a minute. */
static int usb_stuck(void)
{
	char line[32] = "";
	FILE *f = fopen(UH_PIP_USB_STATE, "r");
	if (!f)
		return 0;
	if (!fgets(line, sizeof(line), f))
		line[0] = '\0';
	fclose(f);
	if (!strncmp(line, "state=power", 11))
		return 2;
	if (!strncmp(line, "state=air", 9))
		return 3;
	if (!strncmp(line, "state=later", 11))
		return 4;
	return !strncmp(line, "state=stuck", 11) || !strncmp(line, "state=waiting", 13);
}

/* The device with this "vvvv:pppp" is plugged in (from sysfs: nothing is asked of any device). */
static int usb_there(const char *id)
{
	for (int n = 0; n < 8; n++) {
		char path[16], have[10];
		uint16_t vid, pid;
		snprintf(path, sizeof(path), "/dev/video%d", n);
		if (access(path, F_OK) != 0)
			continue;
		usb_ids(n, &vid, &pid);
		snprintf(have, sizeof(have), "%04x:%04x", vid, pid);
		if (!strcmp(have, id))
			return 1;
	}
	return 0;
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
	UhUsbSeen seen[UH_PIP_DEVS];
	int ndevs = 0, pick;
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
			if (!c->supported || c->fourcc == UH_FCC_MJPG)
				uh_usb_formats_text(&info[ndevs], d->offers, sizeof(d->offers));
			memcpy(seen[ndevs].id, d->id, sizeof(seen[ndevs].id));
			seen[ndevs].supported = c->supported;
		}
		node[ndevs] = n;
		ndevs++;
	}
	pick = uh_usb_pick(seen, ndevs, want_id);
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
		g_st.usb.supported = u->fourcc != 0 || u->refused;
		snprintf(g_st.usb.name, sizeof(g_st.usb.name), "%s", card ? card : "");
		fourcc_text(u->fourcc ? u->fourcc : any_fourcc, g_st.usb.format);
		g_st.usb.width = u->w;
		g_st.usb.height = u->image_h ? u->image_h : u->h;
		g_st.usb.fps = fps;
		g_st.usb.kind = u->kind;
		snprintf(g_st.usb.id, sizeof(g_st.usb.id), "%s", u->id);
		memset(&g_st.mjpg, 0, sizeof(g_st.mjpg));
		g_st.mjpg.on = u->fourcc == V4L2_PIX_FMT_MJPEG;
		g_st.mjpg.half = u->half;
		g_st.mjpg.fps = UH_MJPEG_FPS_START;
	} else {
		g_st.mjpg.on = 0;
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

/* The device's format as the driver has it now is one the own stream takes: noted in u. */
static int usb_format_taken(Usb *u, const UhUsbChoice *c, const struct v4l2_format *fmt)
{
	uint32_t bpp = c->fourcc == V4L2_PIX_FMT_NV12 || c->fourcc == V4L2_PIX_FMT_GREY ? 1 : 2;
	if (fmt->fmt.pix.pixelformat != c->fourcc || fmt->fmt.pix.width < 64 || fmt->fmt.pix.height < 48 ||
	    (c->fourcc == V4L2_PIX_FMT_MJPEG &&
	     (fmt->fmt.pix.width > UH_MJPEG_MAX_W || fmt->fmt.pix.height > UH_MJPEG_MAX_H)))
		return 0;
	u->fourcc = c->fourcc;
	u->refused = 0;
	u->w = fmt->fmt.pix.width;
	u->h = fmt->fmt.pix.height;
	/* (from the picture the driver really gives: a stream taken as it runs may be another size than the one chosen now,
	 * and the chosen one's rows would cut a strip off it or show a thermal core's data rows) */
	u->image_h = uh_usb_image_rows(c->kind, u->w, u->h);
	u->half = c->fourcc == V4L2_PIX_FMT_MJPEG && u->w * u->h > UH_USB_MJPG_FULL_PX;
	u->stride = fmt->fmt.pix.bytesperline ? fmt->fmt.pix.bytesperline : u->w * bpp;
	return 1;
}

static uint32_t usb_fps_now(int fd)
{
	struct v4l2_streamparm parm;
	memset(&parm, 0, sizeof(parm));
	parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (xioctl(fd, VIDIOC_G_PARM, &parm) == 0 && parm.parm.capture.timeperframe.numerator)
		return parm.parm.capture.timeperframe.denominator / parm.parm.capture.timeperframe.numerator;
	return 0;
}

/* What a kept stream is, for the process that takes it over: the device, the picture the driver gave, and the
 * picture that was asked for (the next process takes the stream only if it would ask for the same). */
static void usb_key(const Usb *u, int node, char *key, size_t size)
{
	snprintf(key, size, "id=%s node=%d fourcc=%u w=%u h=%u bufs=%d ask=%ux%u@%u", u->id[0] ? u->id : "-", node,
		(unsigned)u->fourcc, (unsigned)u->w, (unsigned)u->h, u->nbufs, (unsigned)u->ask_w, (unsigned)u->ask_h,
		(unsigned)u->ask_fps);
}

/* The stream the last video service left with uhuvchold (kfd, key): taken as it is when it is this device (node n,
 * id) in the format chosen for it (c): its buffers mapped, all of them given back to the driver. Nothing is asked
 * of the device itself. 1 = u streams. */
static int usb_adopt(Usb *u, int kfd, const char *key, int n, const UhUsbChoice *c)
{
	char id[sizeof(u->id)] = "";
	int node = -1, bufs = 0;
	unsigned fourcc = 0, w = 0, h = 0, aw = 0, ah = 0, afps = 0;
	struct v4l2_format fmt;

	if (sscanf(key, "id=%9s node=%d fourcc=%u w=%u h=%u bufs=%d ask=%ux%u@%u", id, &node, &fourcc, &w, &h, &bufs, &aw,
		    &ah, &afps) != 9)
		return 0;
	if (node != n || strcmp(id, u->id[0] ? u->id : "-") || !c->supported || fourcc != c->fourcc || bufs < 2 ||
	    bufs > UH_PIP_BUFS)
		return 0;
	/* (another size or rate may be wanted now than the one it was started for: it is taken as it runs all the same.
	 * Stopping it to ask for the other one is what a fragile device does not survive; the new wish is met when the
	 * device is plugged in anew) */
	if (aw != c->w || ah != c->h || afps != usb_want_fps(c->fps))
		fprintf(stderr, "[uh_pip] %s runs %ux%u@%u from the last start, %ux%u@%u is wanted now: kept as it runs\n", id,
			aw, ah, afps, (unsigned)c->w, (unsigned)c->h, (unsigned)usb_want_fps(c->fps));
	memset(&fmt, 0, sizeof(fmt));
	fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (xioctl(kfd, VIDIOC_G_FMT, &fmt) != 0 || fmt.fmt.pix.width != w || fmt.fmt.pix.height != h ||
	    !usb_format_taken(u, c, &fmt))
		return 0;
	for (int i = 0; i < bufs; i++) {
		struct v4l2_buffer b;
		void *mem;
		memset(&b, 0, sizeof(b));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = (uint32_t)i;
		if (xioctl(kfd, VIDIOC_QUERYBUF, &b) < 0 ||
		    (mem = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, kfd, b.m.offset)) == MAP_FAILED) {
			usb_unmap(u);
			u->fourcc = 0;
			return 0;
		}
		u->len[i] = b.length;
		u->mem[i] = mem;
	}
	u->nbufs = bufs;
	for (int i = 0; i < bufs; i++) { /* the ones the last process held, or took and never gave back */
		struct v4l2_buffer b;
		memset(&b, 0, sizeof(b));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = (uint32_t)i;
		(void)xioctl(kfd, VIDIOC_QBUF, &b); /* (one in the driver's hands already says so: fine) */
	}
	u->ask_w = aw;
	u->ask_h = ah;
	u->ask_fps = afps;
	u->fd = kfd;
	u->streaming = u->kept = 1;
	u->idle = 0;
	u->held = 0;
	return 1;
}

/* Look for the USB video devices; open the one used and set its format and size (not streaming yet). again: the device
 * used last gave nothing: if it is still that one, the log and its picture settings have it already. kfd, key: the
 * stream the last video service left started (-1 = none): taken over if it is this device, else stopped here. */
static int usb_find(Usb *u, const char *want_id, int again, int kfd, const char *key)
{
	UhUsbChoice c;
	UhUsbInfo in;
	struct v4l2_format fmt;
	struct v4l2_streamparm parm;
	uint32_t fps = 0;
	char was[sizeof(u->id)];
	int n = usb_scan(want_id, &c, &in);
	int adopted = 0;

	memcpy(was, u->id, sizeof(was));
	u->id[0] = '\0';
	if (n >= 0 && in.vid)
		snprintf(u->id, sizeof(u->id), "%04x:%04x", in.vid, in.pid);
	u->fourcc = 0;
	u->w = u->h = u->stride = u->image_h = 0;
	u->half = 0;
	u->err = 0;
	if (kfd >= 0) {
		adopted = n >= 0 && usb_adopt(u, kfd, key, n, &c);
		if (!adopted) { /* another device, a format the own stream cannot take, or gone: that stream is nobody's now */
			enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
			fprintf(stderr, "[uh_pip] the stream kept from the last start (%s) is not the device now: let go\n", key);
			(void)xioctl(kfd, VIDIOC_STREAMOFF, &t);
			close(kfd);
			uh_usbkeep_drop();
		}
	}
	if (n < 0) {
		usb_publish(NULL, NULL, 0, 0);
		return -1;
	}
	snprintf(u->path, sizeof(u->path), "/dev/video%d", n);
	u->bus = usb_place(n, "busnum");
	u->num = usb_place(n, "devnum");
	if (!adopted)
		u->fd = open(u->path, O_RDWR | O_NONBLOCK);
	if (u->fd < 0) {
		usb_publish(NULL, NULL, 0, 0);
		return -1;
	}
	u->kind = c.kind;
	u->crop_bands = c.crop_bands;
	again = again && !strcmp(was, u->id);
	if (adopted) {
		fps = usb_fps_now(u->fd);
		fprintf(stderr, "[uh_pip] %s kept started over the restart of the video: taken as it is\n", u->id);
	} else if (c.supported) {
		u->refused = 1; /* until its format is set */
		memset(&fmt, 0, sizeof(fmt));
		fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		fmt.fmt.pix.width = c.w;
		fmt.fmt.pix.height = c.h;
		fmt.fmt.pix.pixelformat = c.fourcc;
		fmt.fmt.pix.field = V4L2_FIELD_ANY;
		u->ask_w = c.w;
		u->ask_h = c.h;
		u->ask_fps = usb_want_fps(c.fps);
		if (xioctl(u->fd, VIDIOC_S_FMT, &fmt) != 0) {
			u->err = errno;
		} else if (usb_format_taken(u, &c, &fmt)) {
			memset(&parm, 0, sizeof(parm));
			parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
			parm.parm.capture.timeperframe.numerator = 1;
			parm.parm.capture.timeperframe.denominator = u->ask_fps;
			(void)xioctl(u->fd, VIDIOC_S_PARM, &parm);
			fps = usb_fps_now(u->fd);
		}
	} else {
		u->refused = 0;
	}
	u->fps = fps;
	if (u->fourcc || !again) /* (each reading of a device that does not answer holds the station's question about it) */
		uh_usbctl_attach(u->fd, u->id, adopted); /* its picture settings; a device taken as it runs is asked nothing */
	usb_publish(u, in.card, in.nformats ? in.formats[0].fourcc : 0, fps);
	if (!again) {
		char all[512]; /* a device not seen before: what it gives, from the camera's log */
		fprintf(stderr, "[uh_pip] USB video %s %s \"%s\" (%s): %s %ux%u (picture %u rows) %u fps%s%s\n", u->path,
			u->id, in.card, uh_usb_kind_name(c.kind),
			u->fourcc ? "using" : (u->refused ? "does not answer yet" : "not supported"), u->w, u->h, u->image_h,
			fps, c.supported ? "" : " - ", c.reason);
		uh_usb_formats_text(&in, all, sizeof(all));
		fprintf(stderr, "[uh_pip] %s gives %s\n", u->id, all);
	}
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
		void *mem = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, u->fd, b.m.offset);
		if (mem == MAP_FAILED)
			return -1;
		u->len[i] = b.length;
		u->mem[i] = mem;
		if (xioctl(u->fd, VIDIOC_QBUF, &b) < 0)
			return -1;
	}
	if (xioctl(u->fd, VIDIOC_STREAMON, &t) < 0)
		return -1;
	u->streaming = 1;
	u->idle = 0;
	u->held = 0;
	if (!u->kept) { /* from now on its stream outlives this process (uh_usbkeep.h) */
		char key[UH_USBKEEP_KEY_MAX];
		int node = -1;
		(void)sscanf(u->path, "/dev/video%d", &node);
		usb_key(u, node, key, sizeof(key));
		u->kept = uh_usbkeep_give(u->fd, key) == 0;
		if (!u->kept)
			fprintf(stderr, "[uh_pip] uhuvchold does not answer: %s will be stopped with the video service\n", u->id);
	}
	uh_usbctl_reapply(); /* some devices reset their controls with the stream */
	return 0;
}

/* Nobody watches (the window closed, the station holds it, the encoder cannot start): the device stays started. Its
 * buffers are taken and held back, so the driver has nowhere to copy the pictures to and drops them at no cost; one
 * buffer is let through every UH_PIP_IDLE_LOOK_US. */
static int usb_idle(Usb *u, uint64_t now)
{
	struct v4l2_buffer b;
	int came = 0; /* pictures the device gave since the last look: it is alive */
	for (;;) {
		memset(&b, 0, sizeof(b));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		b.memory = V4L2_MEMORY_MMAP;
		if (xioctl(u->fd, VIDIOC_DQBUF, &b) < 0)
			break;
		came++;
		if (b.index < (uint32_t)u->nbufs)
			u->held |= 1u << b.index;
	}
	if (!u->idle) {
		u->idle = 1;
		u->idle_look = now;
	} else if (u->held && now - u->idle_look >= UH_PIP_IDLE_LOOK_US) {
		memset(&b, 0, sizeof(b));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = (uint32_t)__builtin_ctz(u->held);
		if (xioctl(u->fd, VIDIOC_QBUF, &b) == 0)
			u->held &= ~(1u << b.index);
		u->idle_look = now;
	}
	return came;
}

/* Somebody watches again: every buffer back to the driver. */
static void usb_wake(Usb *u)
{
	for (int i = 0; i < u->nbufs; i++) {
		struct v4l2_buffer b;
		if (!(u->held & (1u << i)))
			continue;
		memset(&b, 0, sizeof(b));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = (uint32_t)i;
		(void)xioctl(u->fd, VIDIOC_QBUF, &b);
	}
	u->held = 0;
	u->idle = 0;
}

/* -71 and its kin: the device is on the bus and what it answers is no answer (errno of a V4L2 call). */
static int usb_no_answer(int e)
{
	return e == EPROTO || e == EIO || e == ETIMEDOUT || e == EPIPE || e == EILSEQ;
}

static void dead_note(const char *id)
{
	if (id) {
		FILE *f = fopen(UH_PIP_DEAD_NOTE, "w");
		if (f) {
			fprintf(f, "id=%s\n", id);
			fclose(f);
		}
	} else {
		(void)remove(UH_PIP_DEAD_NOTE);
	}
}

/* A quiet device is asked again without a word to it: a buffer that is neither with the driver nor waiting to be
 * taken (lost on this side) is given back, so a picture has somewhere to go. Returns how many the driver has now. */
static int usb_requeue(Usb *u)
{
	int with_driver = 0;
	for (int i = 0; i < u->nbufs; i++) {
		struct v4l2_buffer b;
		if (u->idle && (u->held & (1u << i)))
			continue; /* held back on purpose: nobody watches */
		memset(&b, 0, sizeof(b));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = (uint32_t)i;
		if (xioctl(u->fd, VIDIOC_QUERYBUF, &b) < 0)
			continue;
		if ((b.flags & (V4L2_BUF_FLAG_QUEUED | V4L2_BUF_FLAG_DONE)) || xioctl(u->fd, VIDIOC_QBUF, &b) == 0)
			with_driver++;
	}
	return with_driver;
}

/* «Your status»: the one question every USB device answers and that changes nothing in it (GET_STATUS of the device,
 * two bytes; not a word about video, the stream goes on). 1 = it answered, 0 = it is on the bus and answers nothing,
 * -1 = it cannot be asked here (no /dev/bus/usb, or it is leaving the bus): not known, nothing follows from it. */
static int usb_ping(const Usb *u)
{
	char path[40];
	uint8_t status[2] = {0, 0};
	struct usbdevfs_ctrltransfer t = {0x80, 0 /* GET_STATUS */, 0, 0, sizeof(status), UH_PIP_PING_MS, status};
	int fd, r, e;

	if (u->bus <= 0 || u->num <= 0)
		return -1;
	snprintf(path, sizeof(path), "/dev/bus/usb/%03d/%03d", u->bus, u->num);
	fd = open(path, O_RDWR);
	if (fd < 0)
		return -1;
	r = xioctl(fd, USBDEVFS_CONTROL, &t);
	e = errno;
	close(fd);
	if (r >= 0 || e == EPIPE)
		return 1; /* (a stall is an answer too: a device that refuses the question is alive) */
	return usb_no_answer(e) ? 0 : -1;
}

/* ── The one stop left: a device that answers and gives no picture, on the ground ───────────────────────────────── */
static void quiet_note(const char *id)
{
	if (id) {
		FILE *f = fopen(UH_PIP_QUIET_NOTE, "w");
		if (f) {
			fprintf(f, "id=%s\n", id);
			fclose(f);
		}
	} else {
		(void)remove(UH_PIP_QUIET_NOTE);
	}
}

/* uhusb said «not armed» within the last UH_PIP_GROUND_S (its clock is this one: the time since the start). */
static int ground_now(void)
{
	unsigned long long at = 0;
	uint64_t now = now_us() / 1000000u;
	FILE *f = fopen(UH_PIP_GROUND, "r");
	int n = 0;
	if (f) {
		n = fscanf(f, "at=%llu", &at);
		fclose(f);
	}
	return n == 1 && at <= now + 1 && now <= at + UH_PIP_GROUND_S;
}

/* The devices that did not survive a stop: read (n ids), and written whole. */
static int fragile_read(char ids[UH_PIP_FRAGILE_MAX][10])
{
	FILE *f = fopen(UH_PIP_FRAGILE, "r");
	int n = 0;
	if (!f)
		return 0;
	while (n < UH_PIP_FRAGILE_MAX && fscanf(f, "%9s", ids[n]) == 1)
		n++;
	fclose(f);
	return n;
}

/* Devices PROVEN not to survive a stop of their stream: a quirk table like the kernel's own, part of the image (an
 * update or a wiped /etc keeps it). One in it is treated as one in UH_PIP_FRAGILE, and nothing takes it off: the rule
 * above never stops it. Every other device keeps the general rule. Add one only with the bench that proved it. */
static const char *const UH_PIP_NO_STOP[] = {
	"32c9:2004", /* the owner's thermal camera («ircam-composite»), bench of 2026-12-23 (2.1.49, and fault A of 2.1.50):
	              * after one STREAMOFF it answers nothing (-71, -110) until its own power is cut */
};

static int fragile_known(const char *id)
{
	char ids[UH_PIP_FRAGILE_MAX][10];
	int n;
	for (unsigned i = 0; i < sizeof(UH_PIP_NO_STOP) / sizeof(UH_PIP_NO_STOP[0]); i++)
		if (!strcmp(UH_PIP_NO_STOP[i], id))
			return 1;
	n = fragile_read(ids);
	for (int i = 0; i < n; i++)
		if (!strcmp(ids[i], id))
			return 1;
	return 0;
}

/* 0 = it is in the file now (on) or out of it. A full file forgets its oldest. */
static int fragile_set(const char *id, int on)
{
	char ids[UH_PIP_FRAGILE_MAX][10];
	int n = fragile_read(ids), from = on && n == UH_PIP_FRAGILE_MAX;
	FILE *f = fopen(UH_PIP_FRAGILE, "w");
	if (!f)
		return -1;
	for (int i = from; i < n; i++)
		if (strcmp(ids[i], id))
			fprintf(f, "%s\n", ids[i]);
	if (on)
		fprintf(f, "%s\n", id);
	return fclose(f) == 0 ? 0 : -1;
}

/* The stream stopped and started again on the same open file, with the same buffers (uhuvchold's handle stays good).
 * 0 = started. Else it is left stopped, as one never started: the worker starts it when its picture is wanted and
 * tells what it answers. */
static int usb_restart(Usb *u)
{
	enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	int ok = 1;
	(void)xioctl(u->fd, VIDIOC_STREAMOFF, &t);
	u->idle = 0;
	u->held = 0;
	for (int i = 0; ok && i < u->nbufs; i++) {
		struct v4l2_buffer b;
		memset(&b, 0, sizeof(b));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = (uint32_t)i;
		ok = xioctl(u->fd, VIDIOC_QBUF, &b) == 0;
	}
	if (ok && xioctl(u->fd, VIDIOC_STREAMON, &t) == 0) {
		uh_usbctl_reapply();
		return 0;
	}
	{
		struct v4l2_requestbuffers req;
		int e = errno;
		(void)xioctl(u->fd, VIDIOC_STREAMOFF, &t);
		usb_unmap(u);
		memset(&req, 0, sizeof(req));
		req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		req.memory = V4L2_MEMORY_MMAP;
		(void)xioctl(u->fd, VIDIOC_REQBUFS, &req);
		u->streaming = 0;
		errno = e;
	}
	return -1;
}

/* What the worker knows of a started device's silence. */
typedef struct {
	int silent;          /* the device is there and gives no picture: «usb-stream» */
	uint64_t last_pic;   /* its last picture, or when it was started or asked for again */
	uint64_t looked;     /* the last look at its silence (or last_pic) */
	uint64_t patience;   /* the next look after this long */
	int dead;            /* answers that are no answers, in a row; UH_PIP_DEAD_TIMES = told to uhusb */
	unsigned pictures;   /* since it was started here (for the log) */
	/* the stream started again for a device that answers and gives no picture (on the ground, bounded) */
	int restarts;        /* …so many times since its last picture */
	uint64_t restart_at; /* …the last one */
	int trial;           /* …and nothing says yet that it survived: its id is in UH_PIP_FRAGILE */
	uint64_t asked_at;   /* uhusb is being asked «on the ground?» since then (0 = not) */
	uint64_t ask_next;   /* …and not again before */
	int told_fragile;    /* (the log) */
} Quiet;

/* The device is gone, another one is chosen, or its file ended: what was counted for the restarts is not the next
 * one's. A device on trial stays in UH_PIP_FRAGILE: nothing said that it survived. */
static void quiet_forget(Quiet *q)
{
	if (q->asked_at)
		quiet_note(NULL);
	q->restarts = q->trial = q->told_fragile = 0;
	q->restart_at = q->asked_at = q->ask_next = 0;
}

/* A picture came (or the device is a new one): nothing is the matter. */
static void quiet_over(Quiet *q, const Usb *u, uint64_t now)
{
	if (q->silent && u && u->streaming && q->last_pic)
		fprintf(stderr, "[uh_pip] %s gives pictures again after %.0f s without one (it was not stopped)\n", u->id,
			(now - q->last_pic) / 1e6);
	if (q->dead >= UH_PIP_DEAD_TIMES)
		dead_note(NULL);
	if (q->trial && u && u->streaming) {
		fprintf(stderr, "[uh_pip] %s gives pictures after its stream was started again: it survives a stop\n", u->id);
		(void)fragile_set(u->id, 0);
	}
	quiet_forget(q);
	q->silent = q->dead = 0;
	q->patience = UH_PIP_QUIET_US;
	q->last_pic = q->looked = now;
}

/* The stream of a device that answers «your status» and gives no picture may be started again now: it was quiet long
 * enough, tries are left, and it is not known as one that does not survive a stop. *due: when, if only time lacks. */
static int quiet_may_restart(Quiet *q, const Usb *u, uint64_t now, uint64_t *due)
{
	uint64_t from = q->restarts ? q->restart_at : q->last_pic;
	*due = 0;
	if (!u->id[0] || q->restarts >= UH_PIP_RESTARTS || q->dead)
		return 0;
	if (!q->trial && fragile_known(u->id)) {
		if (!q->told_fragile && now - q->last_pic >= UH_PIP_RESTART_US)
			fprintf(stderr, "[uh_pip] %s is known not to survive a stop of its stream (the built-in table, or %s): only waited for\n",
				u->id, UH_PIP_FRAGILE);
		q->told_fragile = q->told_fragile || now - q->last_pic >= UH_PIP_RESTART_US;
		return 0;
	}
	*due = from + ((uint64_t)UH_PIP_RESTART_US << q->restarts);
	return now >= *due;
}

/* A started device has given no picture for q->patience: it stays started. The station is told, the buffers are
 * looked over, the device is asked «your status»; one that does not answer UH_PIP_DEAD_TIMES in a row is uhusb's
 * (stuck: uhusb's word about it, usb_stuck). Nothing here says a word about video to the device — but for one that
 * answers, on the ground, a few times (the file's head). -1 = its stream was stopped and did not start again (errno):
 * it is not streaming now. */
static int quiet_look(Quiet *q, Usb *u, uint64_t now, int stuck)
{
	int have = usb_requeue(u), there = usb_ping(u), r = 0;
	uint64_t due = 0;
	if (!q->silent)
		fprintf(stderr,
			"[uh_pip] %s started and gives no picture for %.0f s (%u pictures before, %d of %d buffers with the driver, "
			"%s, «your status»: %s): kept started and waited for\n",
			u->id, (now - q->last_pic) / 1e6, q->pictures, have, u->nbufs, u->idle ? "nobody watches" : "watched",
			there > 0 ? "answered" : (there ? "cannot be asked" : "no answer"));
	q->silent = 1;
	q->looked = now;
	if (there == 0) {
		if (++q->dead == UH_PIP_DEAD_TIMES) {
			fprintf(stderr, "[uh_pip] %s is on the bus and does not answer (no answer to «your status» %d times)\n", u->id,
				q->dead);
			dead_note(u->id);
		}
	} else if (there > 0 && q->dead < UH_PIP_DEAD_TIMES) {
		q->dead = 0; /* (once told to uhusb, only a picture or a new device takes the word back) */
	}
	if (there > 0 && q->trial && now - q->restart_at >= UH_PIP_QUIET_US) {
		fprintf(stderr, "[uh_pip] %s answers after its stream was started again: it survives a stop\n", u->id);
		(void)fragile_set(u->id, 0);
		q->trial = 0;
	}
	if (there > 0 && quiet_may_restart(q, u, now, &due)) {
		if (!q->asked_at && now >= q->ask_next) {
			quiet_note(u->id); /* uhusb: «is it on the ground?» */
			q->asked_at = now;
		}
		if (q->asked_at && ground_now()) {
			quiet_note(NULL);
			q->asked_at = 0;
			if (fragile_set(u->id, 1) != 0) {
				/* (what cannot be remembered is not risked) */
				fprintf(stderr, "[uh_pip] %s cannot be written: the stream of %s is not started again\n", UH_PIP_FRAGILE, u->id);
				q->restarts = UH_PIP_RESTARTS;
			} else {
				q->restarts++;
				q->restart_at = now;
				q->trial = 1;
				fprintf(stderr,
					"[uh_pip] %s answers «your status» and gives no picture for %.0f s: on the ground, its stream is stopped "
					"and started again (%d of %d)\n",
					u->id, (now - q->last_pic) / 1e6, q->restarts, UH_PIP_RESTARTS);
				r = usb_restart(u);
				q->patience = UH_PIP_QUIET_US;
				return r;
			}
		} else if (q->asked_at && now - q->asked_at >= UH_PIP_ASK_US) {
			quiet_note(NULL); /* armed, not known, or no uhusb: nothing is done; asked again later */
			q->asked_at = 0;
			q->ask_next = now + UH_PIP_ASK_AGAIN_US;
		}
	} else if (q->asked_at) {
		quiet_note(NULL);
		q->asked_at = 0;
	}
	if (q->dead > 0 && q->dead < UH_PIP_DEAD_TIMES)
		q->patience = UH_PIP_PING_US;
	else if (q->asked_at)
		q->patience = UH_PIP_QUIET_US; /* uhusb looks every 5 s */
	else if (stuck == 2 || stuck == 4)
		q->patience = UH_PIP_GIVEN_UP_US; /* uhusb gave up, or tries once a minute: left in peace */
	else if (q->patience < UH_PIP_QUIET_US)
		q->patience = UH_PIP_QUIET_US;
	else
		q->patience = q->patience * 2 < UH_PIP_QUIET_MAX_US ? q->patience * 2 : UH_PIP_QUIET_MAX_US;
	if (due > now && due - now < q->patience && now >= q->ask_next)
		q->patience = due - now; /* (a restart is due before the next look) */
	return 0;
}

/* ── Worker ─────────────────────────────────────────────────────────────────────────────────────────────────── */
static const char *const DEAF[5] = {"", "usb-stuck", "usb-power", "usb-air", "usb-later"}; /* usb_stuck's words */

static void *worker(void *arg)
{
	Usb u = { .fd = -1 };
	uint64_t next_scan = 0, fps_from = now_us(), cpu_us = 0, stream_retry = 0;
	unsigned fps_count = 0, src_count = 0, since_crop = 0;
	UhRect crop = {0, 0, 0, 0};
	unsigned pic_changes = uh_usbctl_changes();
	int relearn = 0; /* a picture setting changed: the next look (about a second later, settled) is taken as it is */
	char used_for[10] = "";      /* the station's device choice the open device was found for */
	uint32_t enc_w = 0, enc_h = 0; /* the own stream's encoder picture as opened */
	Mjpg mj;
	int chosen_there = 0;        /* the station's choice was plugged in at the last look */
	int silent = 0;              /* the device is there and does not start or take its format: «usb-stream», tried again */
	Quiet quiet = {.patience = UH_PIP_QUIET_US}; /* a started device and its pictures: waited for, never stopped */
	uint64_t refused_at = 0;     /* a format not taken is asked for again then */
	int stuck = 0;               /* no device, and one that does not answer the kernel (usb_stuck) */
	int kept_asked = 0;          /* uhuvchold was asked for the stream the last video service left */
	int heat = 0;                /* the chip's heat level for a device with a raw picture (uh_heat_level)… */
	uint64_t heat_at = 0;        /* …looked at then */
	uint64_t given_up = 0;       /* uhusb gave up on the device (usb_stuck 2): not asked again before then */
	(void)arg;
	memset(&mj, 0, sizeof(mj));
	dead_note(NULL); /* the last video service's word about a device is not this one's */
	quiet_note(NULL);

	while (g_run) {
		UhPipSettings set;
		uint64_t now = now_us();
		int want;

		pthread_mutex_lock(&g_lock);
		if (g_st.set.cap && now - g_cap_at >= UH_PIP_CAP_US && now > g_cap_at) {
			fprintf(stderr, "[uh_pip] the agent says no share any more: camera 2 by its own limits\n");
			g_st.set.cap = 0;
		}
		set = g_st.set;
		pthread_mutex_unlock(&g_lock);

		int let_go = 0;
		if (u.fd >= 0 && strcmp(used_for, set.dev)) {
			let_go = 1; /* the station chose another device in «USB-пристрої» */
			silent = 0;
		} else if (u.fd >= 0 && now >= next_scan) {
			next_scan = now + (uint64_t)UH_PIP_SCAN_MS * 1000u;
			int there = set.dev[0] && strcmp(u.id, set.dev) && usb_there(set.dev);
			if ((!u.streaming || u.idle) && !usb_alive(&u)) {
				fprintf(stderr, "[uh_pip] USB camera gone\n");
				let_go = 1;
				silent = 0;
			} else if (there && !chosen_there) {
				fprintf(stderr, "[uh_pip] %s is plugged in: the one chosen at the station\n", set.dev);
				let_go = 1;
				silent = 0;
			} else if (u.refused && now >= refused_at) {
				let_go = 1; /* it did not take its format: asked again */
				if (++silent > UH_PIP_REFUSED_TIMES)
					refused_at = now + UH_PIP_REFUSED_US;
			}
			chosen_there = there;
			if (silent || quiet.silent || u.refused)
				stuck = usb_stuck(); /* uhusb is at it, or gave up on it meanwhile: only its power helps */
			else if (u.streaming)
				stuck = 0;
		}
		if (let_go) {
			if (uh_thermal_is_open())
				uh_thermal_close();
			if (!silent) { /* gone, or another one chosen: its silence is not the next one's */
				quiet.silent = 0;
				quiet.patience = UH_PIP_QUIET_US;
				quiet_forget(&quiet);
			}
			usb_close(&u, 0);
			next_scan = 0;
			stream_retry = 0; /* the encoder's refusal was of this device's picture */
			set_stream_error("");
			mjpg_stop(&mj); /* its broken pictures, its budget: not the next one's */
		}
		int word = u.fd < 0 && now >= next_scan && now < given_up && !strcmp(used_for, set.dev) ? usb_stuck() : 0;
		if (word == 2 || word == 4) {
			/* given up, or only once a minute by now: the device is left in peace (uhusb sees it come anew and takes
			 * its word back at once) */
			next_scan = now + (uint64_t)UH_PIP_SCAN_MS * 1000u;
			stuck = word;
		} else if (u.fd < 0 && now >= next_scan) {
			next_scan = now + (uint64_t)UH_PIP_SCAN_MS * 1000u;
			snprintf(used_for, sizeof(used_for), "%s", set.dev);
			char was[sizeof(u.id)], key[UH_USBKEEP_KEY_MAX] = "";
			int kfd = -1;
			if (!kept_asked) { /* once: what the last video service left started */
				kept_asked = 1;
				kfd = uh_usbkeep_take(key, sizeof(key));
			}
			memcpy(was, u.id, sizeof(was));
			if (usb_find(&u, set.dev, silent || quiet.silent, kfd, key) != 0 || strcmp(was, u.id)) {
				silent = 0; /* another device: nothing of the last one is told of it */
				refused_at = 0;
				quiet_over(&quiet, NULL, now);
			}
			quiet.last_pic = quiet.looked = now; /* (a stream taken as it runs is watched from here on) */
			quiet.pictures = 0;
			chosen_there = set.dev[0] && usb_there(set.dev);
			stuck = (u.fd < 0 || silent || quiet.silent || u.refused) ? usb_stuck() : 0;
			given_up = stuck == 2 || stuck == 4 ? now + UH_PIP_GIVEN_UP_US : 0;
			if (u.fd >= 0 && u.refused && usb_no_answer(u.err) && ++quiet.dead == UH_PIP_DEAD_TIMES) {
				fprintf(stderr, "[uh_pip] %s is on the bus and does not answer (%s)\n", u.id, strerror(u.err));
				dead_note(u.id);
			}
		}

		/* the own stream's quality: the station's preset, the agent's link level, the device's own size */
		UhUsbStream q;
		const char *slow;
		uint32_t src_h = u.image_h ? u.image_h : u.h;
		int raw_only = u.fourcc == V4L2_PIX_FMT_Y16 || u.fourcc == V4L2_PIX_FMT_GREY; /* no DIVP */
		int mjpg = u.fourcc == V4L2_PIX_FMT_MJPEG;
		if (mjpg) { /* the decoder itself gives the whole picture or half of it; too big ones always half */
			uh_usb_stream_params_lim(set.preset, set.kbps, set.level, set.amin, set.amax, u.half ? u.w / 2 : u.w,
				u.half ? src_h / 2 : src_h, u.fps, !u.half, &q);
			uh_usb_stream_cap(set.preset, set.cap, &q);
			slow = set.level == 0 || q.kbps <= UH_USB_CRAWL_KBPS ? "link" : "";
			if (mj.dec) {
				mjpg_look(&mj, now, q.fps);
				if (mj.gov.why != UH_MJPEG_FREE)
					slow = mj.gov.why == UH_MJPEG_HEAT ? "heat" : "cpu";
				if (!mj.gov.fps)
					q.paused = 1;
				else if (mj.gov.fps < q.fps)
					q.fps = uh_mjpeg_even_fps(u.fps, mj.gov.fps);
			}
		} else {
			if (mj.dec || mj.niced)
				mjpg_stop(&mj); /* another device, with a raw picture: as ever */
			uh_usb_stream_params_lim(set.preset, set.kbps, set.level, set.amin, set.amax, u.w, src_h, u.fps,
				!raw_only && uh_thermal_can_scale(), &q);
			if (u.fourcc == V4L2_PIX_FMT_NV12) {
				/* not scaled (uh_thermal gives only YUYV to DIVP): half a picture asked for would be the top
				 * left quarter. The whole one goes, at the low step's own bitrate: that step is for a weak link */
				q.w = u.w & ~15u;
				q.h = src_h & ~1u;
			}
			uh_usb_stream_cap(set.preset, set.cap, &q);
			slow = set.level == 0 || q.kbps <= UH_USB_CRAWL_KBPS ? "link" : "";
			if (now - heat_at >= 1000000u) {
				heat_at = now;
				heat = uh_heat_level(heat, chip_temp());
			}
			uint32_t may = uh_heat_raw_fps(heat, q.fps);
			if (may < q.fps) {
				slow = "heat";
				q.paused = !may;
				q.fps = may ? may : q.fps;
			}
		}
		uh_thermal_set_port_delta(set.pdelta);
		pthread_mutex_lock(&g_lock);
		g_st.slow = slow;
		g_st.full = u.fd >= 0 && u.w ? uh_usb_stream_full(set.preset, set.kbps, set.amin, set.amax,
			mjpg && u.half ? u.w / 2 : u.w, mjpg && u.half ? src_h / 2 : src_h, u.fps) : 0;
		pthread_mutex_unlock(&g_lock);
		/* only as its own stream, only while the station asks for it; held (the station is not flying): nothing
		 * read, encoded or sent, the device stays chosen */
		want = set.stream && !set.hold && u.fd >= 0 && u.fourcc;
		int started = want && (!u.streaming || u.idle);
		if (uh_thermal_is_open() && (q.w != enc_w || q.h != enc_h))
			uh_thermal_close(); /* another preset's picture size: the encoder opens again */
		if (!want || now < stream_retry) {
			if (uh_thermal_is_open())
				uh_thermal_close();
			if (!set.stream) {
				set_stream_error("");
				stream_retry = 0;
			}
		} else if (!u.streaming && usb_start(&u) != 0) {
			/* before the encoder: a device that does not start must not open and close it every 2 s. Found again in
			 * UH_PIP_SCAN_MS; until then the station keeps it as «there, no picture» */
			int e = errno;
			if (!silent)
				fprintf(stderr, "[uh_pip] USB camera does not stream: %s\n", strerror(e));
			silent = 1;
			if (usb_no_answer(e) && ++quiet.dead == UH_PIP_DEAD_TIMES) {
				fprintf(stderr, "[uh_pip] %s is on the bus and does not answer (%s)\n", u.id, strerror(e));
				dead_note(u.id);
			}
			uh_thermal_close();
			usb_close(&u, 0);
			mjpg_stop(&mj);
			next_scan = now + (uint64_t)UH_PIP_SCAN_MS * 1000u;
			want = 0;
		} else if (!uh_thermal_is_open()) {
			char e[24] = "";
			uh_thermal_quality(q.kbps, q.fps, q.paused);
			if (uh_thermal_open(mjpg ? 0 : u.w, src_h, q.w, q.h, u.fps ? u.fps : 25, e, sizeof(e)) != 0) {
				if (!strcmp(e, "no-output")) { /* camera 2 was quicker than the main video: it waits for it */
					stream_retry = now + UH_PIP_OUTPUT_US;
				} else {
					/* not composed instead (removed): the station shows «не надсилає» with this reason */
					fprintf(stderr, "[uh_pip] own stream not possible (%s): nothing sent, tried again in %u s\n",
						e, UH_PIP_STREAM_RETRY_US / 1000000u);
					set_stream_error(e[0] ? e : "encoder");
					stream_retry = now + UH_PIP_STREAM_RETRY_US;
				}
			} else {
				enc_w = q.w;
				enc_h = q.h;
				set_stream_error("");
			}
		}
		if (uh_thermal_is_open())
			uh_thermal_quality(q.kbps, q.fps, q.paused);
		int stream_on = want && uh_thermal_is_open();
		if ((!stream_on || started) && crop.w) {
			crop = (UhRect){0, 0, 0, 0}; /* a new stream (maybe another grabber): its bands are found again */
			set_crop(crop);
		}
		set_stream_on(stream_on);
		if (!stream_on) {
			/* nothing to send: no picture is copied or decoded (no CPU, no heat). A started device stays started, and
			 * whether it still gives pictures is watched all the same (the one let through every second) */
			if (u.fd >= 0 && u.streaming) {
				int came = usb_idle(&u, now);
				if (came) {
					quiet.pictures += (unsigned)came;
					quiet_over(&quiet, &u, now);
				} else if (now - quiet.looked >= quiet.patience) {
					(void)quiet_look(&quiet, &u, now, stuck); /* (one that did not start again: started when wanted) */
				}
			}
			if (mj.dec || mj.niced)
				mjpg_stop(&mj);
			const char *deaf = DEAF[stuck > 0 && stuck < 5 ? stuck : 1];
			set_error(silent || quiet.silent || u.refused ? (stuck ? deaf : "usb-stream")
				: (u.fd < 0 ? (stuck ? deaf : "no-usb") : (!u.fourcc ? "format" : (want ? "encoder" : ""))));
			usleep(200000);
			continue;
		}
		if (u.idle)
			usb_wake(&u);

		if (mjpg && !mj.dec && mjpg_start(&mj) != 0) {
			set_error("memory");
			usleep(1000000);
			continue;
		}
		if (started) { /* started, or asked for again: a picture is due from now */
			quiet.last_pic = quiet.looked = now_us();
			if (!quiet.silent)
				quiet.patience = UH_PIP_QUIET_US;
		}
		set_error(quiet.silent ? (stuck ? DEAF[stuck > 0 && stuck < 5 ? stuck : 1] : "usb-stream")
			: (mjpg && mj.bad_run >= UH_PIP_BAD_RUN ? "mjpeg-bad" : ""));
		if (uh_usbctl_changes() != pic_changes) {
			pic_changes = uh_usbctl_changes();
			relearn = 1;
			since_crop = 0;
		}
		if (!u.crop_bands) /* not a grabber: its picture as it is (a thermal core's without its data rows) */
			crop = (UhRect){0, 0, u.w, src_h};

		/* a picture from the USB camera */
		{
			fd_set rf;
			struct timeval tv = {0, 200000};
			struct v4l2_buffer b;
			FD_ZERO(&rf);
			FD_SET(u.fd, &rf);
			if (select(u.fd + 1, &rf, NULL, NULL, &tv) <= 0) {
				/* quiet: it stays started and is waited for (bench 2.1.50: stopping it here is what killed the
				 * thermal camera). The encoder stays too; the first picture goes on as if nothing had been */
				now = now_us();
				if (now - quiet.looked >= quiet.patience) {
					set_rates(0, 0);
					(void)quiet_look(&quiet, &u, now, stuck); /* (one that did not start again: the start above, next) */
				}
				continue;
			}
			memset(&b, 0, sizeof(b));
			b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
			b.memory = V4L2_MEMORY_MMAP;
			if (xioctl(u.fd, VIDIOC_DQBUF, &b) < 0) {
				if (errno == EAGAIN)
					continue;
				fprintf(stderr, "[uh_pip] USB camera: %s\n", strerror(errno));
				uh_thermal_close();
				usb_close(&u, 0);
				usb_publish(NULL, NULL, 0, 0);
				set_stream_on(0);
				mjpg_stop(&mj);
				silent = 0;
				quiet.silent = 0; /* (its word to uhusb stays until a picture or another device) */
				quiet.patience = UH_PIP_QUIET_US;
				quiet_forget(&quiet);
				next_scan = 0; /* the next one may be there already */
				continue;
			}
			now = now_us();
			silent = 0;
			quiet.pictures++;
			quiet_over(&quiet, &u, now);
			src_count++;
			/* decoding may take longer than a picture's time: always the newest one, the older go back unread */
			while (mjpg) {
				struct v4l2_buffer newer;
				memset(&newer, 0, sizeof(newer));
				newer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
				newer.memory = V4L2_MEMORY_MMAP;
				if (xioctl(u.fd, VIDIOC_DQBUF, &newer) < 0)
					break;
				(void)xioctl(u.fd, VIDIOC_QBUF, &b);
				b = newer;
				src_count++;
			}
			/* The picture's own moment for its stream: when the USB device began sending it (uvcvideo's
			 * monotonic time of its first packet), not when it was taken here (the whole frame's USB transfer
			 * later, ≈ one frame). The station shows camera 2 in step with the main video by these times. */
			uint64_t pts = now;
			if ((b.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) == V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC) {
				uint64_t t = (uint64_t)b.timestamp.tv_sec * 1000000u + (uint64_t)b.timestamp.tv_usec;
				if (t && t <= now && now - t < 500000u)
					pts = t;
			}
			/* the grabber's black bands: looked for at once and then about once a second; the own stream sends
			 * the picture part only */
			if (u.crop_bands && b.index < (uint32_t)u.nbufs && (!crop.w || ++since_crop >= 25)) {
				const uint8_t *f = (const uint8_t *)u.mem[b.index];
				UhRect seen = u.fourcc == V4L2_PIX_FMT_NV12 ? uh_pip_nv12_active(f, u.w, u.h, u.stride)
					: uh_pip_yuyv_active(f, u.w, u.h, u.stride, u.fourcc == V4L2_PIX_FMT_UYVY);
				UhRect was = crop;
				since_crop = 0;
				crop = uh_pip_crop_step(crop, seen, relearn);
				if (seen.w && seen.h)
					relearn = 0;
				if (crop.x != was.x || crop.y != was.y || crop.w != was.w || crop.h != was.h) {
					fprintf(stderr, "[uh_pip] USB picture %ux%u at %u,%u (black bands cut off)\n", crop.w,
						crop.h, crop.x, crop.y);
					set_crop(crop);
				}
			}
			if (mjpg) {
				/* one the USB driver itself says is damaged: refused like any broken one, not decoded */
				if (b.index < (uint32_t)u.nbufs && uh_thermal_take(pts)) {
					uint64_t cpu = thread_cpu_us();
					size_t len = (b.flags & V4L2_BUF_FLAG_ERROR) || b.bytesused > u.len[b.index] ? 0 : b.bytesused;
					if (mjpg_push(&mj, (const uint8_t *)u.mem[b.index], len, u.w, u.h,
						u.half || q.w < (u.w & ~15u), pts) == 0)
						fps_count++;
					cpu_us += thread_cpu_us() - cpu;
				}
			} else if (b.index < (uint32_t)u.nbufs) { /* crop w = 0 (not known yet): the whole picture */
				/* the pictures the preset and the link want into the encoder (DIVP, or one CPU move) */
				uint64_t cpu = thread_cpu_us();
				const uint8_t *f = (const uint8_t *)u.mem[b.index];
				if (u.fourcc == V4L2_PIX_FMT_NV12) { /* its colour lies under all the device's rows, sent or not */
					if (uh_thermal_take(pts) && uh_thermal_push_nv12(f, f + (size_t)u.stride * u.h, u.stride,
						u.w, u.h, pts) == 0)
						fps_count++;
				} else if (uh_thermal_push(f, u.stride, u.fourcc, pts, crop.x, crop.y, crop.w, crop.h) == 0)
					fps_count++;
				cpu_us += thread_cpu_us() - cpu;
			}
			(void)xioctl(u.fd, VIDIOC_QBUF, &b);
		}
		if (now - fps_from >= 2000000u) {
			set_rates(src_count * 1e6 / (double)(now - fps_from), fps_count ? cpu_us / 1000.0 / fps_count : 0);
			fps_from = now;
			fps_count = src_count = 0;
			cpu_us = 0;
			uh_usbctl_settle(); /* kept picture settings the device was too busy for when it was started */
		}
	}
	quiet_note(NULL);
	uh_thermal_close();
	usb_close(&u, 1); /* a started device stays started: the next video service takes it as it is */
	mjpg_stop(&mj);
	set_stream_on(0);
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
	if (changed >= 0 && strstr(req->query, "cap="))
		g_cap_at = now_us();
	if (changed == 1 && uh_pip_settings_save(UH_PIP_CONF, &g_st.set) != 0)
		fprintf(stderr, "[uh_pip] could not save %s\n", UH_PIP_CONF);
	if (changed > 0)
		(void)uh_pip_run_save(UH_PIP_RUN, &g_st.set, g_run_taken);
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

void uh_pip_start(void)
{
	pthread_mutex_lock(&g_lock);
	if (!g_loaded) {
		uh_pip_defaults(&g_st.set);
		(void)uh_pip_settings_load(UH_PIP_CONF, &g_st.set);
		uint32_t up = (uint32_t)(now_us() / 1000000u);
		if (uh_pip_run_load(UH_PIP_RUN, &g_st.set, up)) {
			g_cap_at = now_us();
			g_run_taken = up ? up : 1;
			(void)uh_pip_run_save(UH_PIP_RUN, &g_st.set, g_run_taken);
			fprintf(stderr, "[uh_pip] the video service started again: camera 2 goes on as the station asked before\n");
		}
		g_loaded = 1;
	}
	pthread_mutex_unlock(&g_lock);
	if (!g_routes) {
		if (venc_httpd_route("GET", "/api/v1/pip", handle_pip, NULL) == 0)
			g_routes = 1;
		else
			fprintf(stderr, "[uh_pip] could not add /api/v1/pip\n");
	}
	uh_usbctl_start();
	if (g_worker_started)
		return;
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
