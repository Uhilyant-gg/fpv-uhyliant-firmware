/*
 * FPV Uhyliant: camera 2's picture settings on the device (V4L2 controls) — see include/uh_usbctl.h.
 *
 * Gentle with the device (bench 2.1.50): the owner's thermal camera had «zoom 10» kept for it, never answered that
 * request (uvcvideo: «Failed to query (SET_CUR) UVC control 11 on unit 1: -110»), and was sent it again at every
 * opening and every start; right after one such start it answered no control request at all, and minutes later it
 * was found deaf. So: a kept choice is put on a device only where the device has another value now; a request that
 * got no answer is not repeated by itself (only when the pilot sets it again, or the device is another one); and a
 * device whose stream was kept over a restart of the video service is asked nothing at all.
 *
 * And no worse for any other device than 2.1.49 was (review of #89). Two kinds of «no»: a device that REFUSES a
 * request answers at once (a stall: it is alive, it only has no such value to give), and a device that is silent
 * lets the request run out (uvcvideo waits 0.3-0.5 s; this kernel says EIO for both, so the time it took tells them
 * apart). Only the second one is a reason to leave the device alone: after it nothing is asked for UH_USBCTL_REST_S.
 * A reading that was refused is skipped and the others go on; one that ran out is not read again by itself. Kept
 * choices that could not be put because the device rested are owed and put when it has rested (uh_usbctl_settle).
 * The pilot's own change is held back only after a SETTING ran out, never because a reading did.
 */
#include "uh_usbctl.h"
#include "uh_usbctl_core.h"

#include "venc_httpd.h"

#include <errno.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>

#ifndef UH_USBCTL_CONF /* (the host test keeps its own) */
#define UH_USBCTL_CONF "/etc/uhusbctl.conf"
#endif
#define UH_USBCTL_REST_S 10 /* a control request ran out with no answer: nothing more is asked of the device for this long */
#define UH_USBCTL_SLOW_MS 200 /* a request that failed after this long was not refused: it ran out */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_changes; /* atomics: read by uh_pip's worker without g_lock */
static int g_fd = -1;
static UhUcLive g_live;
static UhUcStore g_store;
static int g_loaded, g_routes;
static int32_t g_ea_auto = UH_EXP_APERTURE; /* the device's own automatic exposure mode */
static char g_last_id[10];  /* the device the two below are about */
static unsigned g_mute;     /* a bit for each control whose put got no answer: not put again by itself */
static unsigned g_blind;    /* a bit for each control whose reading ran out: not read again by itself */
static int g_plf_mute;      /* the same for the mains frequency (not one of uh_uc_desc) */
static time_t g_rest_until; /* nothing is asked of the device before then */
static int g_rest_set;      /* …and it was a setting that ran out (else a reading): the pilot's change waits too */
static int g_owed;          /* the kept choices are not all on the device yet: put when it has rested */

static time_t now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* -71, -110 and their kin: the device is there and what it answers is no answer. */
static int no_answer(int e)
{
	return e == EIO || e == ETIMEDOUT || e == EPROTO || e == EPIPE || e == EILSEQ;
}

static int resting(void)
{
	return g_rest_until && now_s() < g_rest_until;
}

static void rest(int by_set)
{
	g_rest_until = now_s() + UH_USBCTL_REST_S;
	g_rest_set = by_set;
}

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;
	do
		r = ioctl(fd, req, arg);
	while (r < 0 && errno == EINTR);
	return r;
}

/* A request that may go over the wire. *ran_out: it failed and nobody answered (not a refusal). errno is kept. */
static int asked(unsigned long req, void *arg, int *ran_out)
{
	uint64_t from = now_ms();
	int r = xioctl(g_fd, req, arg), e = errno;
	*ran_out = r < 0 && (e == ETIMEDOUT || (no_answer(e) && now_ms() - from >= UH_USBCTL_SLOW_MS));
	errno = e;
	return r;
}

static int has_menu(uint32_t cid, int32_t index)
{
	struct v4l2_querymenu m;
	memset(&m, 0, sizeof(m));
	m.id = cid;
	m.index = (uint32_t)index;
	return xioctl(g_fd, VIDIOC_QUERYMENU, &m) == 0;
}

/* Under g_lock: what the device has (only the controls of uh_uc_desc; a maker's own are left out). */
static void query_all(void)
{
	for (int i = 0; i < UH_UC_COUNT; i++) {
		struct v4l2_queryctrl q;
		UhUcCtl *c = &g_live.c[i];
		memset(c, 0, sizeof(*c));
		memset(&q, 0, sizeof(q));
		q.id = uh_uc_desc[i].cid;
		if (xioctl(g_fd, VIDIOC_QUERYCTRL, &q) < 0 || (q.flags & (V4L2_CTRL_FLAG_DISABLED | V4L2_CTRL_FLAG_READ_ONLY)))
			continue;
		if (i == UH_UC_EA) {
			/* a switch: manual, or the device's own automatic mode (UVC cameras: aperture priority) */
			if (q.type != V4L2_CTRL_TYPE_MENU || !has_menu(q.id, UH_EXP_MANUAL))
				continue;
			if (has_menu(q.id, UH_EXP_APERTURE))
				g_ea_auto = UH_EXP_APERTURE;
			else if (has_menu(q.id, UH_EXP_AUTO))
				g_ea_auto = UH_EXP_AUTO;
			else
				continue;
			c->min = 0;
			c->max = 1;
			c->step = 1;
			c->def = q.default_value != UH_EXP_MANUAL;
		} else {
			if (q.type != V4L2_CTRL_TYPE_INTEGER && q.type != V4L2_CTRL_TYPE_BOOLEAN)
				continue;
			c->min = q.minimum;
			c->max = q.maximum;
			c->step = q.step > 0 ? q.step : 1;
			c->def = q.default_value;
		}
		c->have = 1;
	}
}

/* Under g_lock: the values now. One the device refuses to tell is skipped (as ever), the others are read. One whose
 * reading ran out ends this reading (the rest stay as they were) and is not read again by itself. */
static void read_all(void)
{
	for (int i = 0; i < UH_UC_COUNT && !resting(); i++) {
		struct v4l2_control c;
		int ran_out;
		if (!g_live.c[i].have || (g_blind & (1u << i)))
			continue;
		memset(&c, 0, sizeof(c));
		c.id = uh_uc_desc[i].cid;
		if (asked(VIDIOC_G_CTRL, &c, &ran_out) < 0) {
			if (ran_out) {
				g_blind |= 1u << i;
				rest(0);
			}
			continue;
		}
		g_live.c[i].v = i == UH_UC_EA ? c.value != UH_EXP_MANUAL : c.value;
	}
}

/* What the device is given for a choice (UH_UC_AUTO = its default). */
static int32_t device_value(int i, int32_t value)
{
	int32_t v = value == UH_UC_AUTO ? g_live.c[i].def : value;
	return i == UH_UC_EA ? (v ? g_ea_auto : UH_EXP_MANUAL) : v;
}

/* Under g_lock: one control put on the device. pilot: the pilot's own change now (held back only while the device
 * rests from a setting that ran out). 0 = taken. */
static int put(int i, int32_t value, int pilot)
{
	struct v4l2_control c;
	int32_t v = device_value(i, value);
	int ran_out;
	if (resting() && (!pilot || g_rest_set)) {
		fprintf(stderr, "[uh_usbctl] %s=%d not asked: the device answered nothing a moment ago\n", uh_uc_desc[i].key, (int)v);
		return -1;
	}
	memset(&c, 0, sizeof(c));
	c.id = uh_uc_desc[i].cid;
	c.value = v;
	if (asked(VIDIOC_S_CTRL, &c, &ran_out) < 0) {
		int e = errno;
		fprintf(stderr, "[uh_usbctl] %s=%d %s: %s%s\n", uh_uc_desc[i].key, (int)v, ran_out ? "got no answer" : "refused",
			strerror(e), no_answer(e) ? " (not asked again by itself)" : "");
		if (no_answer(e))
			g_mute |= 1u << i;
		if (ran_out)
			rest(1);
		return -1;
	}
	g_mute &= ~(1u << i);
	g_live.c[i].v = i == UH_UC_EA ? v != UH_EXP_MANUAL : v; /* (told to the station even if the next reading rests) */
	return 0;
}

/* Under g_lock: the device's value of a control now (the kernel remembers most: nothing goes over the wire then).
 * 1 = *v filled; 0 = the device refuses to tell (or has no such control: errno EINVAL); -1 = the question ran out, the
 * device rests now. */
static int value_now(uint32_t cid, int32_t *v)
{
	struct v4l2_control c;
	int ran_out;
	memset(&c, 0, sizeof(c));
	c.id = cid;
	if (asked(VIDIOC_G_CTRL, &c, &ran_out) < 0) {
		if (ran_out)
			rest(0);
		return ran_out ? -1 : 0;
	}
	*v = c.value;
	return 1;
}

/* Under g_lock: 50 Hz mains and the kept choices, auto switches first (the enum's order): only where the device has
 * another value now (one it refuses to tell is put as 2.1.49 put it), and never one it gave no answer to before.
 * Broken off when a request runs out: the rest is owed (g_owed) and put when the device has rested. Each breaking off
 * takes one control out of the round (g_blind, g_mute), so it ends. */
static void apply_kept(void)
{
	const UhUcSaved *d = uh_uc_saved(&g_store, g_live.id, 0);
	struct v4l2_control plf = {.id = UH_CID_POWER_LINE_FREQUENCY, .value = UH_PLF_50HZ};
	int32_t have = 0;
	int r, ran_out;
	g_owed = 1;
	if (resting())
		return;
	if (!g_plf_mute) {
		r = value_now(plf.id, &have);
		if (r < 0) {
			g_plf_mute = 1;
			return;
		}
		/* (no such control, a capture card: nothing to do) */
		if ((r ? have != plf.value : no_answer(errno)) && asked(VIDIOC_S_CTRL, &plf, &ran_out) < 0 && no_answer(errno)) {
			g_plf_mute = 1;
			if (ran_out) {
				rest(1);
				return;
			}
		}
	}
	for (int i = 0; d && i < UH_UC_COUNT; i++) {
		if (d->want[i] == UH_UC_UNSET || !g_live.c[i].have || (g_mute & (1u << i)))
			continue;
		if (!(g_blind & (1u << i))) {
			r = value_now(uh_uc_desc[i].cid, &have);
			if (r < 0) {
				g_blind |= 1u << i;
				return;
			}
			if (r && have == device_value(i, d->want[i]))
				continue;
		}
		if (put(i, d->want[i], 0) != 0 && resting())
			return;
	}
	g_owed = 0;
}

static int handle(int fd, const HttpRequest *req, void *ctx)
{
	char json[1000], err[64];
	int32_t want[UH_UC_COUNT];
	int changed, refused = 0;
	(void)ctx;

	pthread_mutex_lock(&g_lock);
	changed = uh_uc_parse_query(req->query, g_fd >= 0 ? &g_live : NULL, want, err, sizeof(err));
	if (changed > 0) {
		for (int i = 0; i < UH_UC_COUNT; i++) {
			if (want[i] == UH_UC_UNSET)
				continue;
			g_mute &= ~(1u << i); /* the pilot asks for it: tried once more */
			if (put(i, want[i], 1) != 0) {
				refused = 1;
				continue;
			}
			uh_uc_keep(&g_store, g_live.id, i, want[i]);
			__atomic_add_fetch(&g_changes, 1, __ATOMIC_RELEASE);
		}
		if (uh_uc_save(UH_USBCTL_CONF, &g_store) != 0)
			fprintf(stderr, "[uh_usbctl] could not save %s\n", UH_USBCTL_CONF);
	}
	if (g_fd >= 0 && g_owed && !resting())
		apply_kept();
	if (g_fd >= 0)
		read_all();
	if (changed >= 0 && !refused)
		(void)uh_uc_json(g_fd >= 0 ? &g_live : NULL, json, sizeof(json));
	pthread_mutex_unlock(&g_lock);
	if (changed < 0 || refused) {
		char body[128];
		snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", refused ? "refused" : err);
		return httpd_send_json(fd, 400, body);
	}
	return httpd_send_json(fd, 200, json);
}

void uh_usbctl_start(void)
{
	pthread_mutex_lock(&g_lock);
	if (!g_loaded) {
		(void)uh_uc_load(UH_USBCTL_CONF, &g_store);
		g_loaded = 1;
	}
	pthread_mutex_unlock(&g_lock);
	if (!g_routes) {
		if (venc_httpd_route("GET", "/api/v1/usbctl", handle, NULL) == 0)
			g_routes = 1;
		else
			fprintf(stderr, "[uh_usbctl] could not add /api/v1/usbctl\n");
	}
}

void uh_usbctl_attach(int fd, const char *id, int as_it_runs)
{
	pthread_mutex_lock(&g_lock);
	memset(&g_live, 0, sizeof(g_live));
	g_fd = fd;
	snprintf(g_live.id, sizeof(g_live.id), "%s", id ? id : "");
	if (strcmp(g_last_id, g_live.id)) { /* another device: what the last one did not answer is not its matter */
		snprintf(g_last_id, sizeof(g_last_id), "%s", g_live.id);
		g_mute = g_blind = 0;
		g_plf_mute = 0;
		g_rest_until = 0;
	}
	g_owed = 0;
	query_all();
	if (!as_it_runs) { /* (one taken as it runs is asked nothing: its values are read when the station asks) */
		read_all();
		apply_kept();
		read_all();
	}
	pthread_mutex_unlock(&g_lock);
}

void uh_usbctl_reapply(void)
{
	pthread_mutex_lock(&g_lock);
	if (g_fd >= 0)
		apply_kept();
	pthread_mutex_unlock(&g_lock);
}

void uh_usbctl_settle(void)
{
	pthread_mutex_lock(&g_lock);
	if (g_fd >= 0 && g_owed && !resting())
		apply_kept();
	pthread_mutex_unlock(&g_lock);
}

unsigned uh_usbctl_changes(void)
{
	return __atomic_load_n(&g_changes, __ATOMIC_ACQUIRE);
}

void uh_usbctl_detach(void)
{
	pthread_mutex_lock(&g_lock);
	g_fd = -1;
	g_owed = 0;
	memset(&g_live, 0, sizeof(g_live));
	pthread_mutex_unlock(&g_lock);
}
