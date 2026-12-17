/* Host test of the delivered-frames watcher's logic (gcc, no camera). */
#include "uh_fps_core.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* The layout of SigmaStar's proc files (Waybeam's documentation/PROC_MI_MODULES_REFERENCE.md): names, then values. */
static const char VENC[] =
	"-------------------------- start dump chn info --------------------------\n"
	"  ChnId  Width Height  CODEC  Profile\n"
	"      0   1280    720   H265        0\n"
	"  ChnId  State  Fps_1s  kbps  Fps10s  kbps  Gardient  FrameIdx\n"
	"      0      1    4.99  1065    5.01  1070        12     39211\n";

static const char SNR[] =
	"  PadId  bEnable  fps  ResCnt  intfmode  planecnt\n"
	"      0        1    5       5      MIPI         1\n"
	"  strResDesc         CropX  CropY  CropW  CropH  OutW  OutH  MaxFps  MinFps\n"
	"  2560x1920@30fps        0      0   2560   1920  2560  1920      30       3\n";

int main(void)
{
	double v = -1;
	char line[96];

	assert(uh_fps_column(VENC, "Fps_1s", &v) == 0 && v > 4.98 && v < 5.0);
	assert(uh_fps_column(VENC, "Fps10s", &v) == 0 && v > 5.0 && v < 5.02);
	assert(uh_fps_column(SNR, "fps", &v) == 0 && v == 5); /* «fps», not «MaxFps» */
	assert(uh_fps_column(SNR, "MaxFps", &v) == 0 && v == 30);
	assert(uh_fps_column(SNR, "Fps_1s", &v) == -1);
	assert(uh_fps_column("  State  Fps_1s\n      1    abc\n", "Fps_1s", &v) == -1); /* not a number */
	assert(uh_fps_column("  State  Fps_1s\n", "Fps_1s", &v) == -1);                  /* no values line */
	assert(uh_fps_column("", "Fps_1s", &v) == -1 && uh_fps_column(NULL, "x", &v) == -1);

	assert(uh_fps_norm(30) == 30 && uh_fps_norm(30000) == 30 && uh_fps_norm(29970) == 30 && uh_fps_norm(5) == 5);

	/* 720p = 23 rows of 32. Waybeam's own sizing at 30 fps (15 frames of 0.5 s): 2 rows; ours the same. */
	assert(uh_fps_ir_lines(720, 30, 500) == 2);
	assert(uh_fps_ir_lines(720, 60, 500) == 1);
	/* At low frame rates at least UH_FPS_IR_MIN_FRAMES frames: 10 fps → 4 rows (Waybeam 5), 5 fps → 4 (Waybeam 8). */
	assert(uh_fps_ir_lines(720, 10, 500) == 4);
	assert(uh_fps_ir_lines(720, 5, 500) == 4);
	assert(uh_fps_ir_lines(720, 15, 500) == 3);
	assert(uh_fps_ir_lines(1080, 30, 500) == 3);
	assert(uh_fps_ir_lines(720, 30, 0) == 0 && uh_fps_ir_lines(0, 30, 500) == 0 && uh_fps_ir_lines(720, 0, 500) == 0);
	assert(uh_fps_ir_lines(64, 1, 1000) == 1);

	/* The basis moves only on two alike seconds. */
	assert(uh_fps_ir_basis(30, 29.9, 30.1) == 30);
	assert(uh_fps_ir_basis(30, 30.0, 10.0) == 30);  /* a jump: wait for the next second */
	assert(uh_fps_ir_basis(30, 10.2, 9.9) == 10);   /* settled */
	assert(uh_fps_ir_basis(30, 0.0, 0.4) == 30);    /* nothing encoded */
	assert(uh_fps_ir_basis(0, 4.9, 5.0) == 5);

	assert(uh_fps_status_line(line, sizeof(line), 5, 30, 1, 4.99, 4, 5, 0) > 0);
	assert(!strcmp(line, "sensor 5 30 kicks 1 venc 50 ir 4 5 rest 0\n"));
	assert(uh_fps_status_line(line, sizeof(line), 0, 0, 0, -1, 0, 0, 10) > 0);
	assert(!strcmp(line, "sensor 0 0 kicks 0 venc 0 ir 0 0 rest 10\n"));

	/* The rest: its rate while the lease runs, never above the start's rate nor under the mode's slowest. */
	assert(uh_fps_target(30, 10, 115.0, 100.0) == 10);
	assert(uh_fps_target(30, 10, 115.0, 115.0) == 30); /* the lease ran out: the full rate */
	assert(uh_fps_target(30, 0, 115.0, 100.0) == 30);  /* not resting */
	assert(uh_fps_target(30, 1, 115.0, 100.0) == UH_FPS_REST_MIN_FPS);
	assert(uh_fps_target(8, 10, 115.0, 100.0) == 8);   /* a slower start rate than the rest's stays */
	assert(uh_fps_target(0, 10, 115.0, 100.0) == 0);   /* the start rate not known: never touched */

	{
		int on = -1;
		uint32_t fps = 0;
		assert(uh_fps_rest_query("on=1", &on, &fps) == 0 && on == 1 && fps == UH_FPS_REST_FPS);
		assert(uh_fps_rest_query("fps=5&on=1", &on, &fps) == 0 && on == 1 && fps == 5);
		assert(uh_fps_rest_query("on=0", &on, &fps) == 0 && on == 0);
		assert(uh_fps_rest_query("", &on, &fps) == -1);
		assert(uh_fps_rest_query("on=2", &on, &fps) == -1);
		assert(uh_fps_rest_query("on=1&fps=0", &on, &fps) == -1);
		assert(uh_fps_rest_query("on=1&x=1", &on, &fps) == -1);
		assert(uh_fps_rest_query("on=1x", &on, &fps) == -1);
		assert(uh_fps_rest_query(NULL, &on, &fps) == -1);
	}
	puts("uh_fps_core: ok");
	return 0;
}
