#ifndef UH_PIP_H
#define UH_PIP_H

/*
 * FPV Uhyliant USB video on Star6E (SSC30KQ), inside our Waybeam copy.
 *
 * A USB (UVC) camera's picture goes ONLY as its own second H.265 stream (uh_thermal.h) to the video's port + 1.
 * It is never composed into the main video (owner 2026-12-16: the picture-in-picture is removed from the camera).
 * The module keeps its old name and endpoint (older stations call it). The station drives it through our agent:
 *
 *   GET /api/v1/pip                                     status (JSON)
 *   GET /api/v1/pip?stream=1&preset=auto&dev=vvvv:pppp&hold=0   change (any subset)
 *
 * preset and dev live in /etc/uhpip.conf. The USB camera is read only while the station asks for the stream
 * (stream=1) and is not holding it (hold=0): else no capture, no encoding, nothing sent. Nothing happens without a
 * USB camera.
 */

/* Pipeline bring-up (after the video output is up). */
void uh_pip_start(void);
/* Pipeline teardown (the own stream's encoder closed, the USB camera released). Idempotent. */
void uh_pip_stop(void);

#endif /* UH_PIP_H */
