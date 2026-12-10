/*
 * FPV Uhyliant on Star6E (SSC30KQ): the sensor keeps its start rate, the intra-refresh wave follows the delivered
 * frames — see include/uh_fps.h. NOT verified on a real SSC30KQ yet.
 */
#include "uh_fps.h"
#include "uh_fps_core.h"

#include "intra_refresh.h"
#include "star6e.h"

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
		int pad, chn;
		uint32_t want, height, sensor = 0, raw = 0;
		const VencConfig *vcfg;
		double venc, t = now_s();
		char line[96];

		pthread_mutex_lock(&g_lock);
		pad = g_pad;
		chn = g_chn;
		want = g_want;
		height = g_height;
		vcfg = g_vcfg;
		pthread_mutex_unlock(&g_lock);

		/* 1. The sensor at the rate it was started at (the mode's most). */
		if (g_mi_snr.fnGetFps && MI_SNR_GetFps(pad, &raw) == 0)
			sensor = uh_fps_norm(raw);
		low = (sensor && want && sensor + 1 < want) ? low + 1 : 0;
		if (low >= 2 && t - started >= UH_FPS_SETTLE_S && t - last_kick >= UH_FPS_KICK_GAP_S && g_mi_snr.fnSetFps) {
			int ret = MI_SNR_SetFps(pad, want);
			last_kick = t;
			kicks++;
			fprintf(stderr, "[uh_fps] sensor at %u fps, started at %u: SetFps(%u) %s\n", sensor, want, want,
				ret == 0 ? "ok" : "failed");
		}

		/* 2. The intra-refresh wave sized to what the encoder really delivers (auto rows only). */
		venc = venc_fps();
		if (venc >= 0 && last_venc >= 0)
			ir_basis = uh_fps_ir_basis(ir_basis, last_venc, venc);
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

		uh_fps_status_line(line, sizeof(line), sensor, want, kicks, venc, ir_lines, ir_applied_fps);
		write_status(line);
		for (int i = 0; i < UH_FPS_CHECK_MS / 100 && g_run; i++)
			usleep(100000);
	}
	return NULL;
}

void uh_fps_start(int pad, uint32_t sensor_fps, int venc_chn, uint32_t height, const VencConfig *vcfg)
{
	pthread_mutex_lock(&g_lock);
	g_pad = pad;
	g_want = sensor_fps;
	g_chn = venc_chn;
	g_height = height;
	g_vcfg = vcfg;
	pthread_mutex_unlock(&g_lock);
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
