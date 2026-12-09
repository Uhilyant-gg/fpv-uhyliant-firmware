/*
 * FPV Uhyliant picture settings on Star6E (SSC30KQ) — see include/uh_picture.h. NOT verified on a real SSC30KQ yet
 * (test day: each control changes the picture, «auto» brings the camera's own look back, 3DNR off = less ghosting).
 */
#include "uh_picture.h"
#include "uh_picture_core.h"

#include "venc_httpd.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define UH_PICTURE_CONF "/etc/uhpicture.conf"
#define UH_PICTURE_CHECK_MS 2000
#define UH_PICTURE_BUF 32768 /* fits the largest of these SDK structs (as Waybeam's star6e_iq.c) */

typedef int (*iq_fn)(unsigned int channel, void *data);

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static UhPicSettings g_want;
static int g_loaded, g_routes, g_bound;
static iq_fn g_get[UH_PIC_COUNT], g_set[UH_PIC_COUNT];
static int g_have[UH_PIC_COUNT];       /* the ISP answered Get */
static int g_orig_known[UH_PIC_COUNT]; /* the bin's own bEnable seen since the pipeline started */
static unsigned int g_orig[UH_PIC_COUNT];
static int g_to_auto;                  /* controls to put back to the bin's own, a bit each */
static unsigned char g_buf[UH_PICTURE_BUF];
static void *g_isp;
static pthread_t g_worker;
static volatile int g_run;
static int g_started;

static void bind_isp(void)
{
	if (g_bound)
		return;
	if (!g_isp)
		g_isp = dlopen("libmi_isp.so", RTLD_LAZY | RTLD_GLOBAL);
	if (!g_isp)
		return;
	for (int i = 0; i < UH_PIC_COUNT; i++) {
		g_get[i] = (iq_fn)dlsym(g_isp, uh_pic_desc[i].get_sym);
		g_set[i] = (iq_fn)dlsym(g_isp, uh_pic_desc[i].set_sym);
	}
	g_bound = 1;
}

/* Under g_lock: reads control i into g_buf; 0 = read. */
static int read_one(int i)
{
	if (!g_get[i] || !g_set[i])
		return -1;
	memset(g_buf, 0, sizeof(g_buf));
	if (g_get[i](0, g_buf) != 0) {
		g_have[i] = 0;
		return -1; /* the ISP is not up (pipeline starting or stopping) or has no such block */
	}
	g_have[i] = 1;
	if (!g_orig_known[i]) {
		/* The first read since the pipeline started comes before any Set of ours: the bin's own bEnable. */
		g_orig[i] = uh_pic_enabled(g_buf);
		g_orig_known[i] = 1;
	}
	return 0;
}

/* Under g_lock: the ISP gets what is wanted when it holds something else. */
static void enforce(void)
{
	bind_isp();
	for (int i = 0; i < UH_PIC_COUNT; i++) {
		int back = g_to_auto & (1 << i);
		if (g_want.v[i] == UH_PIC_AUTO && !back) {
			(void)read_one(i); /* availability for the status */
			continue;
		}
		if (read_one(i) != 0)
			continue;
		if (back) {
			uh_pic_write(i, g_buf, UH_PIC_AUTO, g_orig_known[i] ? g_orig[i] : 1u);
		} else if (!uh_pic_matches(i, g_buf, g_want.v[i])) {
			uh_pic_write(i, g_buf, g_want.v[i], 0);
		} else {
			continue;
		}
		if (g_set[i](0, g_buf) == 0) {
			fprintf(stderr, "[uh_picture] %s -> %s%d\n", uh_pic_desc[i].name, back ? "auto, enable " : "",
				back ? (int)g_orig[i] : g_want.v[i]);
			g_to_auto &= ~(1 << i);
		} else {
			fprintf(stderr, "[uh_picture] MI_ISP_IQ_Set %s failed\n", uh_pic_desc[i].name);
		}
	}
}

static void *worker(void *arg)
{
	(void)arg;
	while (g_run) {
		pthread_mutex_lock(&g_lock);
		enforce();
		pthread_mutex_unlock(&g_lock);
		for (int i = 0; i < UH_PICTURE_CHECK_MS / 100 && g_run; i++)
			usleep(100000);
	}
	return NULL;
}

/* Under g_lock: the status (each control the ISP has, as it is now). */
static void status_json(char *out, size_t len)
{
	size_t pos = 0;
	pos += (size_t)snprintf(out + pos, len - pos, "{\"ok\":true");
	for (int i = 0; i < UH_PIC_COUNT && pos < len; i++) {
		if (read_one(i) != 0)
			continue;
		if (uh_pic_desc[i].level)
			pos += (size_t)snprintf(out + pos, len - pos, ",\"%s\":{\"v\":%d,\"max\":%d,\"auto\":%s}",
				uh_pic_desc[i].name, uh_pic_value(i, g_buf), uh_pic_desc[i].max,
				g_want.v[i] == UH_PIC_AUTO ? "true" : "false");
		else
			pos += (size_t)snprintf(out + pos, len - pos, ",\"%s\":{\"on\":%s,\"auto\":%s}",
				uh_pic_desc[i].name, uh_pic_enabled(g_buf) ? "true" : "false",
				g_want.v[i] == UH_PIC_AUTO ? "true" : "false");
	}
	if (pos < len)
		snprintf(out + pos, len - pos, "}");
}

static int handle_picture(int fd, const HttpRequest *req, void *ctx)
{
	char json[512], err[64];
	int changed;
	(void)ctx;

	pthread_mutex_lock(&g_lock);
	changed = uh_pic_apply_query(req->query, &g_want, err, sizeof(err));
	if (changed > 0) {
		for (int i = 0; i < UH_PIC_COUNT; i++)
			if ((changed & (1 << i)) && g_want.v[i] == UH_PIC_AUTO)
				g_to_auto |= 1 << i;
		if (uh_pic_save(UH_PICTURE_CONF, &g_want) != 0)
			fprintf(stderr, "[uh_picture] could not save %s\n", UH_PICTURE_CONF);
		enforce();
	}
	if (changed >= 0)
		status_json(json, sizeof(json));
	pthread_mutex_unlock(&g_lock);
	if (changed < 0) {
		char body[128];
		snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", err);
		return httpd_send_json(fd, 400, body);
	}
	return httpd_send_json(fd, 200, json);
}

void uh_picture_start(void)
{
	pthread_mutex_lock(&g_lock);
	if (!g_loaded) {
		uh_pic_defaults(&g_want);
		(void)uh_pic_load(UH_PICTURE_CONF, &g_want);
		g_loaded = 1;
	}
	memset(g_orig_known, 0, sizeof(g_orig_known)); /* a new pipeline: the bin's own values again */
	pthread_mutex_unlock(&g_lock);
	if (!g_routes) {
		if (venc_httpd_route("GET", "/api/v1/picture", handle_picture, NULL) == 0)
			g_routes = 1;
		else
			fprintf(stderr, "[uh_picture] could not add /api/v1/picture\n");
	}
	if (g_started)
		return;
	g_run = 1;
	if (pthread_create(&g_worker, NULL, worker, NULL) == 0)
		g_started = 1;
	else
		g_run = 0;
}

void uh_picture_stop(void)
{
	if (!g_started)
		return;
	g_run = 0;
	pthread_join(g_worker, NULL);
	g_started = 0;
}
