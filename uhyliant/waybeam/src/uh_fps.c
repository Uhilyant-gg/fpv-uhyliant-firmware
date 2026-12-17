/*
 * FPV Uhyliant on Star6E (SSC30KQ): the sensor keeps its start rate, the intra-refresh wave follows the delivered
 * frames — see include/uh_fps.h. NOT verified on a real SSC30KQ yet.
 */
#include "uh_fps.h"
#include "uh_fps_core.h"

#include "intra_refresh.h"
#include "star6e.h"
#include "venc_httpd.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define UH_FPS_CHECK_MS 1000
#define UH_FPS_SETTLE_S 3    /* after start: Waybeam's own cold-boot kick comes at 1.5 s */
#define UH_FPS_KICK_GAP_S 5  /* at most one MI_SNR_SetFps in this many seconds */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_pad, g_chn;
static uint32_t g_want, g_height;
static const VencConfig *g_vcfg;
static pthread_t g_worker;
static volatile int g_run;
static int g_started;
static int g_routes;
/* The rest (uh_fps_core.h, UH_FPS_REST_*): asked by the agent, under g_lock. g_applied = the rate last set for it. */
static uint32_t g_rest_fps, g_applied;
static double g_rest_until;

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/* Fps_1s of the stream's channel (the first channel in the file is ch0); -1 unknown. */
static double venc_fps(void)
{
	static char text[16384];
	double v = -1;
	FILE *f = fopen(UH_FPS_VENC_PROC, "r");
	size_t n;

	if (!f)
		return -1;
	n = fread(text, 1, sizeof(text) - 1, f);
	fclose(f);
	text[n] = 0;
	if (uh_fps_column(text, "Fps_1s", &v) != 0 || v < 0 || v > 240)
		return -1;
	return v;
}

static void write_status(const char *line)
{
	FILE *f = fopen(UH_FPS_STATUS ".tmp", "w");

	if (!f)
		return;
	fputs(line, f);
	if (fclose(f) == 0)
		rename(UH_FPS_STATUS ".tmp", UH_FPS_STATUS);
}

static void *worker(void *arg)
{
	double started = now_s(), last_kick = 0, last_venc = -1;
	uint32_t kicks = 0, low = 0, ir_basis = 0, ir_applied_fps = 0, ir_lines = 0;
	(void)arg;

	while (g_run) {
		int pad, chn, resting, reset;
		uint32_t want, target, height, sensor = 0, raw = 0;
		const VencConfig *vcfg;
		double venc, t = now_s();
		char line[112];

		pthread_mutex_lock(&g_lock);
		pad = g_pad;
		chn = g_chn;
		want = g_want;
		height = g_height;
		vcfg = g_vcfg;
		pthread_mutex_unlock(&g_lock);

		/* 0. The rest's lease ran out (nobody renewed it): the full rate at once. */
		pthread_mutex_lock(&g_lock);
		target = uh_fps_target(want, g_rest_fps, g_rest_until, t);
		resting = target != want;
		if (!resting && g_rest_fps)
			g_rest_fps = 0;
		reset = g_applied != target && g_mi_snr.fnSetFps;
		if (reset)
			g_applied = target;
		pthread_mutex_unlock(&g_lock);
		if (reset) {
			int ret = MI_SNR_SetFps(pad, target);
			fprintf(stderr, "[uh_fps] rest over (lease): SetFps(%u) %s\n", target, ret == 0 ? "ok" : "failed");
		}

		/* 1. The sensor at the rate it was started at (the mode's most), or the rest's. */
		if (g_mi_snr.fnGetFps && MI_SNR_GetFps(pad, &raw) == 0)
			sensor = uh_fps_norm(raw);
		low = (sensor && target && (sensor + 1 < target || sensor > target + 1)) ? low + 1 : 0;
		if (low >= 2 && t - started >= UH_FPS_SETTLE_S && t - last_kick >= UH_FPS_KICK_GAP_S && g_mi_snr.fnSetFps) {
			int ret = MI_SNR_SetFps(pad, target);
			last_kick = t;
			kicks++;
			fprintf(stderr, "[uh_fps] sensor at %u fps, wanted %u: SetFps(%u) %s\n", sensor, target, target,
				ret == 0 ? "ok" : "failed");
		}

		/* 2. The intra-refresh wave sized to what the encoder really delivers (auto rows only). Not while resting:
		 * nothing is sent then, and the full rate comes back at once. */
		venc = venc_fps();
		if (resting)
			last_venc = -1;
		else if (venc >= 0 && last_venc >= 0)
			ir_basis = uh_fps_ir_basis(ir_basis, last_venc, venc);
		if (!resting)
			last_venc = venc;
		if (vcfg && vcfg->video0.intra_refresh_lines == 0 && ir_basis && ir_basis != ir_applied_fps) {
			IntraRefreshDerived ir;
			IntraRefreshMode mode = intra_refresh_parse_mode(vcfg->video0.intra_refresh_mode);
			intra_refresh_compute(mode, height, ir_basis, 0, vcfg->video0.intra_refresh_qp, 0.0, &ir);
			if (mode != INTRA_MODE_OFF && ir.target_ms) {
				uint32_t lines = uh_fps_ir_lines(height, ir_basis, ir.target_ms);
				MI_VENC_IntraRefresh_t cfg;
				memset(&cfg, 0, sizeof(cfg));
				cfg.bEnable = 1;
				cfg.u32RefreshLineNum = lines;
				cfg.u32ReqIQp = ir.req_iqp;
				if (lines && MI_VENC_SetIntraRefresh(chn, &cfg) == 0) {
					fprintf(stderr, "[uh_fps] intra refresh: %u of %u rows a frame at %u fps\n", lines,
						ir.total_rows, ir_basis);
					ir_lines = lines;
				}
			}
			ir_applied_fps = ir_basis; /* tried once per rate, even when refused */
		}

		uh_fps_status_line(line, sizeof(line), sensor, want, kicks, venc, ir_lines, ir_applied_fps,
			resting ? target : 0);
		write_status(line);
		for (int i = 0; i < UH_FPS_CHECK_MS / 100 && g_run; i++)
			usleep(100000);
	}
	return NULL;
}

/* GET /api/v1/rest?on=0|1[&fps=N] (uh_fps_core.h): the sensor's rate changes in this very call, so the agent's next
 * step (the video out again, a full frame) already gets frames at the full rate. */
static int handle_rest(int fd, const HttpRequest *req, void *ctx)
{
	char json[96];
	int on = 0, pad;
	uint32_t fps = 0, target = 0, want;
	int set;
	double t = now_s();
	(void)ctx;

	if (uh_fps_rest_query(req->query, &on, &fps) != 0)
		return httpd_send_json(fd, 400, "{\"ok\":false,\"error\":\"on=0|1[&fps=N]\"}");
	pthread_mutex_lock(&g_lock);
	pad = g_pad;
	want = g_want;
	g_rest_fps = on ? fps : 0;
	g_rest_until = on ? t + UH_FPS_REST_LEASE_S : 0;
	target = uh_fps_target(want, g_rest_fps, g_rest_until, t);
	set = g_started && target && target != g_applied && g_mi_snr.fnSetFps;
	if (set)
		g_applied = target;
	pthread_mutex_unlock(&g_lock);
	if (set) {
		int ret = MI_SNR_SetFps(pad, target);
		fprintf(stderr, "[uh_fps] %s: SetFps(%u) %s\n", on ? "rest" : "rest over", target, ret == 0 ? "ok" : "failed");
	}
	snprintf(json, sizeof(json), "{\"ok\":true,\"rest\":%s,\"fps\":%u}", target != want ? "true" : "false",
		target);
	return httpd_send_json(fd, 200, json);
}

void uh_fps_start(int pad, uint32_t sensor_fps, int venc_chn, uint32_t height, const VencConfig *vcfg)
{
	pthread_mutex_lock(&g_lock);
	g_pad = pad;
	g_want = sensor_fps;
	g_applied = sensor_fps; /* Waybeam started the sensor at it; a rest from before a restart is gone */
	g_rest_fps = 0;
	g_rest_until = 0;
	g_chn = venc_chn;
	g_height = height;
	g_vcfg = vcfg;
	pthread_mutex_unlock(&g_lock);
	if (!g_routes) {
		if (venc_httpd_route("GET", "/api/v1/rest", handle_rest, NULL) == 0)
			g_routes = 1;
		else
			fprintf(stderr, "[uh_fps] could not add /api/v1/rest\n");
	}
	if (g_started)
		return;
	g_run = 1;
	if (pthread_create(&g_worker, NULL, worker, NULL) == 0)
		g_started = 1;
	else
		g_run = 0;
}

void uh_fps_stop(void)
{
	if (!g_started)
		return;
	g_run = 0;
	pthread_join(g_worker, NULL);
	g_started = 0;
	unlink(UH_FPS_STATUS);
}
