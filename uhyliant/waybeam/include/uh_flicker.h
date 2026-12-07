#ifndef UH_FLICKER_H
#define UH_FLICKER_H

/*
 * FPV Uhyliant anti-flicker on Star6E (SSC30KQ), inside our Waybeam copy (owner's bench, 2026-12-07: bands and
 * pulsing under mains lamps; the IMX335 bin's AE was at 60 Hz, Ukraine's mains is 50 Hz).
 *
 *   GET /api/v1/flicker            status: {"ok":true,"hz":"50","applied":"50"}
 *   GET /api/v1/flicker?hz=off|50|60  change (saved in /etc/uhflicker.conf, applied at once) and status
 *
 * Default 50. A watcher sets MI_ISP_AE_SetFlicker again whenever the ISP holds another value (an ISP bin loaded
 * after start, the CUS3A handoff, a pipeline restart), every UH_FLICKER_CHECK_MS.
 */

/* Pipeline bring-up: adds the route once, starts the watcher. */
void uh_flicker_start(void);
/* Pipeline teardown: stops the watcher (the route stays). Idempotent. */
void uh_flicker_stop(void);

#endif /* UH_FLICKER_H */
