#ifndef UH_FPS_CORE_H
#define UH_FPS_CORE_H

#include <stddef.h>
#include <stdint.h>

/*
 * FPV Uhyliant: the frames the camera really gives, the part with no camera in it (tested on the build host).
 *
 * Real SSC30KQ, 2026-12-10 («Максимум» after a watchdog reboot): the sensor ran at 5 fps for minutes (kernel
 * «AeInit ==> Init Fps = 5», mi_sensor pad fps 5, mi_venc Fps_1s 4.99) while Waybeam's /api/v1/fps/live and isp_fps
 * said 30: they give the configured number, never the delivered one. Waybeam sets the sensor's rate once, at start,
 * from the saved video0.fps; a later live video0.fps only re-binds VPE→VENC (it thins the frames), the sensor keeps
 * what it started with. So a start at 5 or 10 stayed there whatever the station asked afterwards.
 *
 * Ours (uh_fps.c): the sensor always starts at the mode's most (sensor_select.c, apply.py) and a watcher puts it back
 * there should anything lower it; the frames per second come from VENC's thinning only. The watcher also sizes the
 * intra-refresh wave to the frames the encoder really delivers (Waybeam sized it once, from the start's video0.fps).
 */

/* The proc file of the encoder and of the sensor (SigmaStar MI): a header line of names, the values on the next line. */
#define UH_FPS_VENC_PROC "/proc/mi_modules/mi_venc/mi_venc0"
#define UH_FPS_SNR_PROC "/proc/mi_modules/mi_sensor/mi_sensor0"
/* The watcher's own report for the camera's agent: «sensor <now> <want> kicks <n> venc <fps×10> ir <lines> <fps>». */
#define UH_FPS_STATUS "/tmp/uhfps"

/* The fewest frames an intra-refresh wave is spread over (720p: at most 4 of its 23 rows a frame). Waybeam spreads
 * one over ~0.5 s of frames: at 5 fps that is 3 frames of 8 intra rows each, which a low bitrate can only pay for
 * with coarse blocks (seen on the owner's camera in a dark, noisy room). At 12 fps and more the wave stays 0.5 s. */
#define UH_FPS_IR_MIN_FRAMES 6

/* The value under `column` in a SigmaStar proc text (the first header line naming it as a whole word, the value at
 * the same place on the next line). 0 and the value in *out; -1 when not there or not a number. */
int uh_fps_column(const char *text, const char *column, double *out);

/* MI_SNR_GetFps may answer in thousandths (the IMX335 driver's ×1000 form): frames a second, rounded. */
uint32_t uh_fps_norm(uint32_t value);

/* Intra-refresh rows a frame for a wave of `target_ms` at `fps` frames a second, never over fewer than
 * UH_FPS_IR_MIN_FRAMES frames; `height` in pixels (H.265 rows of 32). 0 when any is 0. */
uint32_t uh_fps_ir_lines(uint32_t height, uint32_t fps, uint32_t target_ms);

/* Delivered frames a second worth sizing the wave on: `now` when it is within 1 of `last` (two seconds alike), else
 * `basis` unchanged. Rounded to whole frames; under 1 = unchanged. */
uint32_t uh_fps_ir_basis(uint32_t basis, double last, double now);

/* The status line (see UH_FPS_STATUS). */
int uh_fps_status_line(char *buf, size_t len, uint32_t sensor, uint32_t want, uint32_t kicks, double venc,
	uint32_t ir_lines, uint32_t ir_fps);

#endif /* UH_FPS_CORE_H */
