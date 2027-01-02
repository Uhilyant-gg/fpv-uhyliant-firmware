/* Host test: the main video's RTP time (include/uh_rtp_clock.h), frame by frame as star6e_video_send_frame gives it. */
#include <stdio.h>

#include "uh_rtp_clock.h"

static int g_failed;
#define CHECK(c, ...) \
	do { \
		if (!(c)) { \
			g_failed++; \
			printf("FAILED line %d: ", __LINE__); \
			printf(__VA_ARGS__); \
			printf("\n"); \
		} \
	} while (0)

#define STEP 3000u /* Waybeam's own, for a 30 fps sensor */

/* Sends frames `gap` µs apart for `us` µs; the RTP ticks between the first and the last of them. */
static uint32_t run(UhRtpClock *c, uint32_t *next, uint64_t *pts, uint64_t gap, uint64_t us)
{
	uint32_t first = uh_rtp_clock(c, *next, *pts), ts = first;
	for (uint64_t gone = gap; gone <= us; gone += gap) {
		uint32_t was = ts;
		*next = ts + STEP; /* what Waybeam leaves behind after each frame */
		*pts += gap;
		ts = uh_rtp_clock(c, *next, *pts);
		CHECK((int32_t)(ts - was) > 0, "the time went back");
	}
	*next = ts + STEP;
	return ts - first;
}

int main(void)
{
	UhRtpClock c = {0};
	uint32_t next = 0xfffff000u, ts; /* it wraps within the first second */
	uint64_t pts = 123456789;

	CHECK(uh_rtp_clock(&c, next, pts) == next, "the random start is not kept");
	ts = run(&c, &next, &pts, 100000, 10000000);
	CHECK(ts == 900000, "10 fps of a 30 fps sensor: 10 s are %u ticks, need 900000", ts);
	pts += 33333;
	ts = run(&c, &next, &pts, 33333, 9999900);
	CHECK(ts >= 899989 && ts <= 899992, "30 fps: %u ticks", ts);
	pts += 16667;
	ts = run(&c, &next, &pts, 16667, 60 * 16667 * 60);
	CHECK(ts >= 5400107 && ts <= 5400109, "60 fps for a minute: %u ticks (rounding adds up)", ts);

	/* no time on the picture: Waybeam's step, and on from there */
	CHECK(uh_rtp_clock(&c, next, 0) == next, "a frame without a time");
	next += STEP;
	pts += 100000;
	CHECK(uh_rtp_clock(&c, next, pts) == next, "the first one after it");
	next += STEP;
	CHECK(uh_rtp_clock(&c, next, pts) == next, "the same time twice");
	next += STEP;
	CHECK(uh_rtp_clock(&c, next, 5000) == next, "the camera's clock went back");
	next += STEP;
	CHECK(uh_rtp_clock(&c, next, 5000 + 20000000ull) == next, "the camera's clock jumped 20 s");

	if (g_failed) {
		printf("uh_rtp_clock: %d failed\n", g_failed);
		return 1;
	}
	printf("uh_rtp_clock: all passed\n");
	return 0;
}
