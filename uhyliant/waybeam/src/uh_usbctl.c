/*
 * FPV Uhyliant: camera 2's picture settings on the device (V4L2 controls) — see include/uh_usbctl.h.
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

#define UH_USBCTL_CONF "/etc/uhusbctl.conf"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_changes; /* atomics: read by uh_pip's worker without g_lock */
static int g_fd = -1;
static UhUcLive g_live;
static UhUcStore g_store;
static int g_loaded, g_routes;
static int32_t g_ea_auto = UH_EXP_APERTURE; /* the device's own automatic exposure mode */

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;
	do
		r = ioctl(fd, req, arg);
	while (r < 0 && errno == EINTR);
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

/* Under g_lock: the values now. */
static void read_all(void)
{
	for (int i = 0; i < UH_UC_COUNT; i++) {
		struct v4l2_control c;
		if (!g_live.c[i].have)
			continue;
		memset(&c, 0, sizeof(c));
		c.id = uh_uc_desc[i].cid;
		if (xioctl(g_fd, VIDIOC_G_CTRL, &c) < 0)
			continue;
		g_live.c[i].v = i == UH_UC_EA ? c.value != UH_EXP_MANUAL : c.value;
	}
}

/* Under g_lock: one control put on the device (UH_UC_AUTO = its default). 0 = taken. */
static int put(int i, int32_t value)
{
	struct v4l2_control c;
	const UhUcCtl *ctl = &g_live.c[i];
	int32_t v = value == UH_UC_AUTO ? ctl->def : value;
	if (i == UH_UC_EA)
		v = v ? g_ea_auto : UH_EXP_MANUAL;
	memset(&c, 0, sizeof(c));
	c.id = uh_uc_desc[i].cid;
	c.value = v;
	if (xioctl(g_fd, VIDIOC_S_CTRL, &c) < 0) {
		fprintf(stderr, "[uh_usbctl] %s=%d refused: %s\n", uh_uc_desc[i].key, (int)v, strerror(errno));
		return -1;
	}
	return 0;
}

/* Under g_lock: 50 Hz mains and the kept choices, auto switches first (the enum's order). */
static void apply_kept(void)
{
	const UhUcSaved *d = uh_uc_saved(&g_store, g_live.id, 0);
	struct v4l2_control plf = {.id = UH_CID_POWER_LINE_FREQUENCY, .value = UH_PLF_50HZ};
	(void)xioctl(g_fd, VIDIOC_S_CTRL, &plf); /* no such control (a capture card): nothing to do */
	for (int i = 0; d && i < UH_UC_COUNT; i++)
		if (d->want[i] != UH_UC_UNSET && g_live.c[i].have)
			(void)put(i, d->want[i]);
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
			if (put(i, want[i]) != 0) {
				refused = 1;
				continue;
			}
			uh_uc_keep(&g_store, g_live.id, i, want[i]);
			__atomic_add_fetch(&g_changes, 1, __ATOMIC_RELEASE);
		}
		if (uh_uc_save(UH_USBCTL_CONF, &g_store) != 0)
			fprintf(stderr, "[uh_usbctl] could not save %s\n", UH_USBCTL_CONF);
	}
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

void uh_usbctl_attach(int fd, const char *id)
{
	pthread_mutex_lock(&g_lock);
	memset(&g_live, 0, sizeof(g_live));
	g_fd = fd;
	snprintf(g_live.id, sizeof(g_live.id), "%s", id ? id : "");
	query_all();
	apply_kept();
	read_all();
	pthread_mutex_unlock(&g_lock);
}

void uh_usbctl_reapply(void)
{
	pthread_mutex_lock(&g_lock);
	if (g_fd >= 0)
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
	memset(&g_live, 0, sizeof(g_live));
	pthread_mutex_unlock(&g_lock);
}
