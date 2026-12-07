/*
 * FPV Uhyliant anti-flicker on Star6E (SSC30KQ) — see include/uh_flicker.h. NOT verified on a real SSC30KQ yet
 * (test day: bands under 50 Hz lamps gone, the picture outdoors not darker or blown out).
 */
#include "uh_flicker.h"
#include "uh_flicker_core.h"

#include "venc_httpd.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#define UH_FLICKER_CONF "/etc/uhflicker.conf"
#define UH_FLICKER_CHECK_MS 2000

typedef int (*flicker_fn)(unsigned int channel, void *data);

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_mode = UH_FLICKER_DEFAULT;
static int g_loaded, g_routes;
static unsigned int g_seen = 0xffffffffu; /* the ISP's value at the last look */
static flicker_fn g_get, g_set;
static void *g_isp;
static pthread_t g_worker;
static volatile int g_run;
static int g_started;

static int bind_isp(void)
{
	if (g_get && g_set)
		return 0;
	if (!g_isp)
		g_isp = dlopen("libmi_isp.so", RTLD_LAZY | RTLD_GLOBAL);
	if (!g_isp)
		return -1;
	g_get = (flicker_fn)dlsym(g_isp, "MI_ISP_AE_GetFlicker");
	g_set = (flicker_fn)dlsym(g_isp, "MI_ISP_AE_SetFlicker");
	return g_get && g_set ? 0 : -1;
}

/* Under g_lock: the ISP gets the wanted value when it holds another one. */
static void enforce(void)
{
	unsigned int now = 0xffffffffu, want;

	if (bind_isp() != 0)
		return;
	want = uh_flicker_to_sdk(g_mode);
	if (g_get(0, &now) != 0)
		return; /* the ISP is not up (pipeline starting or stopping) */
	if (now != want) {
		if (g_set(0, &want) == 0) {
			fprintf(stderr, "[uh_flicker] AE anti-flicker %s -> %s Hz\n", uh_flicker_sdk_name(now),
				uh_flicker_name(g_mode));
			now = want;
		} else {
			fprintf(stderr, "[uh_flicker] MI_ISP_AE_SetFlicker(%s) failed\n", uh_flicker_name(g_mode));
		}
	}
	g_seen = now;
}

static void *worker(void *arg)
{
	(void)arg;
	while (g_run) {
		pthread_mutex_lock(&g_lock);
		enforce();
		pthread_mutex_unlock(&g_lock);
		for (int i = 0; i < UH_FLICKER_CHECK_MS / 100 && g_run; i++)
			usleep(100000);
	}
	return NULL;
}

static int handle_flicker(int fd, const HttpRequest *req, void *ctx)
{
	char json[160], err[48];
	int changed;
	(void)ctx;

	pthread_mutex_lock(&g_lock);
	changed = uh_flicker_apply_query(req->query, &g_mode, err, sizeof(err));
	if (changed > 0 && uh_flicker_save(UH_FLICKER_CONF, g_mode) != 0)
		fprintf(stderr, "[uh_flicker] could not save %s\n", UH_FLICKER_CONF);
	if (changed >= 0)
		enforce();
	snprintf(json, sizeof(json), "{\"ok\":true,\"hz\":\"%s\",\"applied\":\"%s\"}", uh_flicker_name(g_mode),
		g_seen == 0xffffffffu ? "?" : uh_flicker_sdk_name(g_seen));
	pthread_mutex_unlock(&g_lock);
	if (changed < 0) {
		char body[96];
		snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", err);
		return httpd_send_json(fd, 400, body);
	}
	return httpd_send_json(fd, 200, json);
}

void uh_flicker_start(void)
{
	pthread_mutex_lock(&g_lock);
	if (!g_loaded) {
		(void)uh_flicker_load(UH_FLICKER_CONF, &g_mode);
		g_loaded = 1;
	}
	pthread_mutex_unlock(&g_lock);
	if (!g_routes) {
		if (venc_httpd_route("GET", "/api/v1/flicker", handle_flicker, NULL) == 0)
			g_routes = 1;
		else
			fprintf(stderr, "[uh_flicker] could not add /api/v1/flicker\n");
	}
	if (g_started)
		return;
	g_run = 1;
	if (pthread_create(&g_worker, NULL, worker, NULL) == 0)
		g_started = 1;
	else
		g_run = 0;
}

void uh_flicker_stop(void)
{
	if (!g_started)
		return;
	g_run = 0;
	pthread_join(g_worker, NULL);
	g_started = 0;
}
