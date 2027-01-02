/* FPV Uhyliant: the main video's RTP time follows the camera's real clock.
 *
 * Waybeam adds 90000 / (the sensor's frames a second) to the RTP time at every frame it sends. Our sensor always runs at
 * the mode's most and the frames are thinned after it (uh_fps_core.h), so at 10 frames a second out of 30 each of them
 * added 33 ms while 100 ms had passed: the stream's clock ran three times too slow. Here the time comes from the moment
 * the picture was taken (the encoder's own time stamp, µs), as camera 2's stream always did (uh_thermal.c). Waybeam's
 * step stays for a frame with no such time and after a break in it. Pure, tested on a PC (tests/test_uh_rtp_clock.c). */
#ifndef UH_RTP_CLOCK_H
#define UH_RTP_CLOCK_H

#include <stdint.h>

#define UH_RTP_CLOCK_GAP_US 10000000u /* a longer hole = a new start of the camera's clock, not a wait */

typedef struct {
	uint64_t from_us, last_us; /* the picture counted from, and the last one; 0 = none yet */
	uint32_t from_ts;
} UhRtpClock;

/* This frame's RTP time. next_ts: what Waybeam would give it (the last frame's + one step; at first its random start). */
static inline uint32_t uh_rtp_clock(UhRtpClock *c, uint32_t next_ts, uint64_t pts_us)
{
	if (!pts_us) {
		c->last_us = 0;
		return next_ts;
	}
	if (!c->last_us || pts_us <= c->last_us || pts_us - c->last_us > UH_RTP_CLOCK_GAP_US) {
		c->from_us = pts_us;
		c->from_ts = next_ts;
	}
	c->last_us = pts_us;
	return c->from_ts + (uint32_t)((pts_us - c->from_us) * 9u / 100u); /* counted from one picture: no rounding adds up */
}

#endif
