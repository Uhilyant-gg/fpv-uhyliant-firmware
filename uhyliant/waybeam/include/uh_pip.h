#ifndef UH_PIP_H
#define UH_PIP_H

#include <stdint.h>

/*
 * FPV Uhyliant picture-in-picture on Star6E (SSC30KQ), inside our Waybeam copy.
 *
 * ONE stream, composed on the camera: a USB (UVC) camera's picture is drawn into an MI_RGN overlay on VPE port0
 * (the port the encoder takes), small in a corner (top-right by default). Swap («тепловізор на весь екран»): the USB
 * picture big in the middle, 90 % of the frame's height (a whole-frame overlay is not shown on the SSC30KQ, and VPE
 * port1 under it blacked the stream out on E3822A: no main camera small then). The station drives it through our agent:
 *
 *   GET /api/v1/pip                           status (JSON)
 *   GET /api/v1/pip?enabled=1&swap=0&size=30&corner=tr  change (any subset; swap=toggle flips; corner tl/tr/bl/br)
 *
 * Settings live in /etc/uhpip.conf (default: on, not swapped, 30 %, top-right). Off = the USB camera is not read
 * at all (no capture, no composing: the CPU and the heat go down; the agent's 30-fps cap follows «active»). Nothing happens without a USB camera.
 * Mutually exclusive with Waybeam's debug OSD (one MI_RGN user per process).
 */

/* Pipeline bring-up (after the debug OSD block): frame = the encoded frame. rgn_busy = the debug OSD holds MI_RGN. */
void uh_pip_start(uint32_t frame_w, uint32_t frame_h, int rgn_busy);
/* Pipeline teardown, before the VPE ports are unbound (closes port1, detaches the overlay). Idempotent. */
void uh_pip_stop(void);

/* For the zone (uh_zone), which yields to the USB picture: 1 = the USB picture wants port1 (swapped). */
int uh_pip_port1_wanted(void);
/* 1 = the small USB picture is shown now at x,y w×h (frame px); the zone's window never covers it. */
int uh_pip_shown_rect(uint32_t *x, uint32_t *y, uint32_t *w, uint32_t *h);

#endif /* UH_PIP_H */
