#ifndef UH_ZONE_H
#define UH_ZONE_H

#include <stdint.h>

/*
 * FPV Uhyliant «Зона» on Star6E (SSC30KQ), inside our Waybeam copy (owner, 2026-12-10).
 *
 * ONE stream: VPE port1 (the second scaler output) crops the chosen ground from the sensor's whole picture at full
 * resolution and scales it to the window's size in hardware; our thread draws it into an MI_RGN overlay on port0
 * (the encoder's), so the window is in the stream, the recording and the broadcast. The encoder's ROI gives the
 * window more bits. Swapped: port0 itself crops the zone (the whole frame is the zone) and port1 gives the whole
 * field small into the window.
 *
 *   GET /api/v1/zone                         status (JSON)
 *   GET /api/v1/zone?enabled=1&zoom=40&size=30&place=br&swap=0&roi=-6   settings (saved in /etc/uhzone.conf)
 *   GET /api/v1/zone?x=5120&y=4300&vx=0&vy=0 the target (0..10000 of the main picture) and its speed; off=1 forgets it
 *   UDP 127.0.0.1:5771                       the same query text, one per datagram (the agent's fast path, every frame)
 *
 * The USB picture (uh_pip) comes first (owner: «Юсб в приорітеті»): when it wants port1 (swapped) or its overlay
 * cannot be made, the zone steps aside and says why (the station says it in the zone's ⚙; it shows no zone of its own).
 */

/* Pipeline bring-up (after uh_pip_start): frame = the encoded frame, in = the VPE input (the crop's coordinate
 * space, the main picture's whole field), venc_chn = the stream's encoder channel, fps = the stream's frame rate (read
 * live), rgn_busy = Waybeam's debug OSD holds MI_RGN. */
void uh_zone_start(uint32_t frame_w, uint32_t frame_h, uint32_t in_w, uint32_t in_h, int venc_chn,
	const volatile uint32_t *fps, int rgn_busy);
/* Teardown before the VPE ports are unbound: port1 closed and its crop reset, port0's crop back to the whole field,
 * overlay and ROI off. Idempotent. */
void uh_zone_stop(void);

/* 1 = the zone's window is in the stream now. */
int uh_zone_active(void);
/* The USB picture needs the room: 1 = the zone steps aside until it is told 0. */
void uh_zone_usb_yield(int yield);

#endif /* UH_ZONE_H */
