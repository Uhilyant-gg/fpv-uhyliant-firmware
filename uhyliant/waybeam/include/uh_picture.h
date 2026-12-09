#ifndef UH_PICTURE_H
#define UH_PICTURE_H

/*
 * FPV Uhyliant picture settings on Star6E (SSC30KQ), inside our Waybeam copy (owner, 2026-12-09: the station's
 * «Картинка» for Uhiles cameras: brightness, contrast, saturation, 3D noise reduction, WDR; never mirror/flip) and the
 * black and white of the station's night mode («mono», the ISP's colour-to-grey; owner, 2026-12-10).
 *
 *   GET /api/v1/picture        status, only the controls this ISP has:
 *       {"ok":true,"brightness":{"v":50,"auto":true},...,"nr3d":{"on":true,"auto":true},"wdr":{...},"mono":{...}}
 *   GET /api/v1/picture?brightness=60&nr3d=auto   change (0..max or auto; nr3d/wdr/mono: 0|1|on|off|auto), saved in
 *       /etc/uhpicture.conf, applied at once; answers the status. 400 on a bad value, nothing changed then.
 *
 * Ranges: brightness, contrast 0..100 (50 neutral), saturation 0..127 (32 = as shot). Default: everything auto (the
 * ISP bin's own tables). A watcher sets a wanted value again whenever the ISP holds another one (an ISP bin loaded
 * after start, a pipeline restart), every UH_PICTURE_CHECK_MS. The answer stays under the agent's 600 bytes.
 */

/* Pipeline bring-up: adds the route once, starts the watcher. */
void uh_picture_start(void);
/* Pipeline teardown: stops the watcher (the route stays). Idempotent. */
void uh_picture_stop(void);

#endif /* UH_PICTURE_H */
