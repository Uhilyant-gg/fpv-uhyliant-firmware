#ifndef UH_FPS_H
#define UH_FPS_H

#include <stdint.h>

#include "venc_config.h"

/*
 * FPV Uhyliant on Star6E (SSC30KQ): the sensor keeps the rate it started at, the intra-refresh wave follows the frames
 * the encoder really delivers (include/uh_fps_core.h has the why). NOT verified on a real SSC30KQ yet (test day: after
 * a watchdog reboot «Максимум» gives 30 fps, /tmp/uhfps «sensor 30 30», no hang from MI_SNR_SetFps or a live
 * MI_VENC_SetIntraRefresh).
 *
 * Every second: MI_SNR_GetFps; lower than the start's rate two seconds running → MI_SNR_SetFps back to it (the same
 * call Waybeam makes itself at a cold boot and on a live ISP-bin reload: a sensor register write, no restart; at most
 * once in 5 s). The encoder's Fps_1s from /proc; two alike seconds at another rate → MI_VENC_SetIntraRefresh with the
 * rows for that rate (uh_fps_ir_lines), only in the auto mode (no intraRefreshLines set). /tmp/uhfps for the agent.
 *
 * The rest (owner 2026-12-17): GET /api/v1/rest?on=1[&fps=N] while the station's home screen pauses the video puts the
 * sensor at UH_FPS_REST_FPS (less heat: the ISP works on a third of the frames), on=0 back at once; a lease nobody
 * renews ends it by itself (uh_fps_core.h).
 */

/* Pipeline bring-up (after the encoder and the bind): the sensor's pad and the rate it was started at, the stream's
 * encoder channel and picture height. Starts the watcher once; later calls only update these. */
void uh_fps_start(int pad, uint32_t sensor_fps, int venc_chn, uint32_t height, const VencConfig *vcfg);
/* Pipeline teardown: stops the watcher. Idempotent. */
void uh_fps_stop(void);

#endif /* UH_FPS_H */
