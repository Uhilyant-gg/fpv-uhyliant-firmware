#ifndef UH_RGN_H
#define UH_RGN_H

#include <stdint.h>

/*
 * FPV Uhyliant: MI_RGN overlays on VPE port0 for our windows in the one video stream (the zone uh_zone; the USB
 * camera is never composed, it goes as its own stream). MI_RGN is one device per process: initialised once, de-initialised when the last user goes.
 * Layouts as in Waybeam's debug_osd.c (the SigmaStar SDK's). Not used together with Waybeam's debug OSD.
 */

enum { UH_RGN_ARGB1555 = 0, UH_RGN_RGB565 = 5 };

/* 0 = MI_RGN is there and initialised (counted: every acquire needs a release). */
int uh_rgn_acquire(void);
void uh_rgn_release(void);

/* A region `handle` of w×h at x,y on VPE port0, shown, all of it opaque black (rgb565) / opaque black (argb1555).
 * 0 = shown. */
int uh_rgn_show(unsigned handle, uint32_t x, uint32_t y, uint32_t w, uint32_t h, int pixfmt);
/* Moves a shown region without making it again; -1 = this SDK cannot (then hide + show). */
int uh_rgn_move(unsigned handle, uint32_t x, uint32_t y);
/* Detached (a frame being composed may still read it: waits a moment) and destroyed. */
void uh_rgn_hide(unsigned handle);
/* The region's pixels (16-bit) and its line stride in bytes; 0 = there. The canvas is then LENT to us: every 0 must be
 * followed by uh_rgn_update(). libmi_rgn maps the canvas into the process at the take and unmaps it at the update
 * (as read on SigmaStar's library); a canvas never given back keeps that mapping, which a region made again with the
 * same handle may be handed — the most likely cause of the CPU-write MMU faults that took Waybeam down on the real
 * SSC30KQ (2026-12-10) right after the zone's window was resized. Take it only once the picture is ready to draw. */
int uh_rgn_canvas(unsigned handle, uint8_t **pixels, uint32_t *stride);
void uh_rgn_update(unsigned handle);

#endif /* UH_RGN_H */
