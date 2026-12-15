#ifndef UH_TRACK_CORE_H
#define UH_TRACK_CORE_H

/*
 * FPV Uhyliant target tracking ON THE CAMERA (owner 2026-12-15: «перенести стеження за ціллю на камеру»): the parts
 * without hardware, host-tested in our CI (and on ARM with NEON under qemu).
 *
 * The station's own tracker (fpv-uhyliant-updates src/app/zone_tracker.py) follows the target in the video it gets,
 * 100–400 ms late over Starlink and with its losses. The camera sees every frame of its own sensor at once: the same
 * rules here, on a small gray picture of the whole field (UH_TRACK_W working px across, like the station's 320):
 *   - the picture's texture without its light (band-pass: a dark room lit by one lamp, the owner's 2026-12-10 clip);
 *   - the target's surroundings (a bigger square) are found first, at a quarter of the size; the target's patch is
 *     then matched only close to where they put it; unsure = carried by them, nothing learnt;
 *   - the patch learns its new look only where its look at the click still matches («template drift» guard);
 *   - the shown point follows the match exactly and stands still within the match's own error (no shaking while
 *     hovering), and never slides along a plain edge;
 *   - lost INSIDE the frame = searched for as long as it takes (the whole frame every few frames); the target's
 *     ground left the frame = UH_TRACK_OUT (the caller releases it after UH_TRACK_OUT_MS unless it comes back).
 * The camera's picture for the tracker carries no overlay (VPE port1): no OSD, no zone window, no USB picture in it.
 *
 * Cost: fixed sizes, no allocation per frame; the matching loops are NEON on the camera. uh_track_step's own cost is
 * counted in `work` (multiply-adds) so the caller can keep a CPU budget (skip frames rather than starve the encoder).
 */

#include <stdint.h>

#define UH_TRACK_W 324          /* working width (the field's), ≈ the station tracker's 320 */
#define UH_TRACK_H_MAX 244      /* up to 4:3 */
#define UH_TRACK_PATCH 40       /* the target's patch, working px (zone_tracker.PATCH) */
#define UH_TRACK_CTX 96         /* its surroundings (zone_tracker.CTX), matched at 1/2 and 1/4 size */
#define UH_TRACK_OUT_MS 2000    /* out of the frame this long = released (owner 2026-12-11) */
#define UH_TRACK_HISTORY 16     /* frames kept for a capture on the frame the pilot saw (see uh_track_ring) */

enum { UH_TRACK_NONE = 0, UH_TRACK_HOLD = 1, UH_TRACK_SEARCH = 2, UH_TRACK_OUT = 3 };

typedef struct {
	float pos[2];   /* the shown point (working px) */
	int ridge;      /* along a plain edge: motion that way is not known */
	float error;    /* the match's error, smoothed (working px; < 0 = none yet) */
} UhTrackSteady;

typedef struct {
	int w, h;                       /* working frame */
	int hw, hh, qw, qh;             /* half and quarter sizes */
	/* this frame: band-passed texture at full, 1/2 (sums of 4) and 1/4 (sums of 16) */
	int16_t *band, *half, *quarter;
	int16_t *prev_half, *prev_quarter;
	int have_prev;
	unsigned frames;
	const uint8_t *gray;            /* this frame (the caller keeps it until the next) */
	int gstride;
	uint16_t *blur;                 /* scratch */
	int32_t *integ;                 /* scratch: integral images of a searched region */
	int64_t *integ2;
	float *score;                   /* scratch: score map */
	/* the target */
	int state;                      /* UH_TRACK_* */
	int outside;                    /* lost because its ground left the frame */
	float templ[UH_TRACK_PATCH * UH_TRACK_PATCH];   /* zero-mean look now */
	int16_t templ_i[UH_TRACK_PATCH * UH_TRACK_PATCH];
	int16_t first_i[UH_TRACK_PATCH * UH_TRACK_PATCH]; /* the look at the click */
	int64_t templ_n2, first_n2;
	float pos[2], found[2], vel[2], rel[2], offset[2];
	UhTrackSteady steady;
	int tied, ctx_slides, carried, weak, since_search;
	float score_now;                /* the last match's score (-1..1) */
	float x, y;                     /* the shown point, working px (with the click's offset at the edge) */
	uint64_t work;                  /* multiply-adds of the last step (the CPU budget's measure) */
} UhTrack;

/* Buffers for a w × h working frame (w ≤ UH_TRACK_W·2, h ≤ UH_TRACK_H_MAX·2). 0 = ready, -1 = no memory. */
int uh_track_init(UhTrack *t, int w, int h);
void uh_track_free(UhTrack *t);

/* A new frame (gray, w × h, its row stride): its texture is made, the last one kept for the surroundings. */
void uh_track_frame(UhTrack *t, const uint8_t *gray, int stride);
/* Capture the object at (x, y) working px of the CURRENT frame. 0 = held; -1 = nothing to follow there (plain
 * ground, sky: the state stays NONE). */
int uh_track_lock(UhTrack *t, float x, float y);
/* Follow the target into the current frame (after uh_track_frame). Returns the state. */
int uh_track_step(UhTrack *t);
void uh_track_release(UhTrack *t);

/* ── A short history of working frames (a capture on the frame the pilot clicked: the station sees it late) ───── */
typedef struct {
	int w, h, n, head, count;
	uint8_t *px;                     /* n frames of w × h */
	uint64_t at_us[UH_TRACK_HISTORY];
} UhTrackRing;
int uh_track_ring_init(UhTrackRing *r, int w, int h);
void uh_track_ring_free(UhTrackRing *r);
void uh_track_ring_clear(UhTrackRing *r);
/* A copy of the frame (w × h, stride) taken at at_us. */
void uh_track_ring_push(UhTrackRing *r, const uint8_t *gray, int stride, uint64_t at_us);
/* The index (0 = oldest .. count-1 = newest) of the frame closest to at_us; -1 = empty. */
int uh_track_ring_find(const UhTrackRing *r, uint64_t at_us);
const uint8_t *uh_track_ring_frame(const UhTrackRing *r, int index);
uint64_t uh_track_ring_time(const UhTrackRing *r, int index);

/* Capture at (x, y) on the ring's frame `from` and follow it through the newer ones up to the newest (the station's
 * click is `age` old). At most `max_steps` frames are tracked (older ones skipped evenly). Returns the state after
 * the newest frame; -1 = nothing to follow there. t then continues with live frames. */
int uh_track_lock_past(UhTrack *t, const UhTrackRing *r, int from, float x, float y, int max_steps);

/* ── Resampling the camera's luma to the working size (area average; NEON on the camera) ─────────────────────── */
/* src: sw × sh (stride), the part (cx, cy, cw, ch) of it scaled to dw × dh into dst (stride dw). */
void uh_track_resample(const uint8_t *src, int sstride, int cx, int cy, int cw, int ch, uint8_t *dst, int dw,
	int dh);

/* A tiny signature of a picture (8×8 block means of a dw × dh frame) and how alike two are (-1..1): the camera's
 * port1 alternates between the whole field (the tracker's) and the zone's crop; this tells them apart. */
#define UH_TRACK_SIG 64
void uh_track_signature(const uint8_t *gray, int w, int h, int stride, int16_t sig[UH_TRACK_SIG]);
float uh_track_signature_alike(const int16_t a[UH_TRACK_SIG], const int16_t b[UH_TRACK_SIG]);

#endif /* UH_TRACK_CORE_H */
