/* FPV Uhyliant: the main video's bitrate far under the set one at full frames (bench 2.1.48 bug 1). SSC30KQ, H.265 CBR:
 * 13-17 kbit/s of the 1029 set for minutes, 58 bytes a frame, the picture in blocks, no loss, no setting changed. The
 * best-supported cause is the driver's rate window (mhal_vbv.py); it runs in the chip's closed firmware, so it is NOT
 * proven off the camera. This looks at what the encoder really gives and, when it collapses, does not let it go to its
 * coarsest quality for a while (uh_rate.c) and asks for one whole picture. No SDK here (host tests). */
#ifndef UH_RATE_CORE_H
#define UH_RATE_CORE_H

#include <stdint.h>

#define UH_RATE_LOW_PCT 25     /* under this % of the target… */
#define UH_RATE_LOW_S 3        /* …for so many seconds in a row = collapsed */
#define UH_RATE_GOOD_PCT 60    /* recovered */
#define UH_RATE_OVER_PCT 130   /* in a hold: more than the link was given… */
#define UH_RATE_OVER_S 2       /* …for so many seconds in a row (one is the whole picture just asked for): let go */
#define UH_RATE_START_S 5      /* the encoder's first seconds are not judged */
#define UH_RATE_HOLD_S 5       /* a hold's shortest time; doubled when it comes back soon */
#define UH_RATE_HOLD_MAX_S 60
#define UH_RATE_SOON_S 30
#define UH_RATE_MIN_TARGET 128 /* kbit/s: under this a quiet picture and a collapse look the same */

enum { UH_RATE_NOTHING = 0, UH_RATE_HOLD = 1, UH_RATE_RELEASE = 2 };

typedef struct {
	uint64_t from, started, held_at, released_at; /* us; 0 = never */
	uint32_t bytes, frames;                       /* in the second being counted */
	uint32_t kbps, target;                        /* the last whole second */
	uint32_t hold_s, episodes;
	int low, good, over;                          /* seconds in a row */
	int held;
} UhRate;

void uh_rate_start(UhRate *r);
/* Every frame sent. What to do now: UH_RATE_*. */
int uh_rate_frame(UhRate *r, uint32_t bytes, uint32_t target_kbps, uint32_t fps, uint64_t now_us);

#endif /* UH_RATE_CORE_H */
