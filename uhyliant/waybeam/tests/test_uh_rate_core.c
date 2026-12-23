/* The main video's bitrate guard (uh_rate_core): bench 2.1.48 bug 1, the owner's camera: 13-17 kbit/s of the 1029 set at
 * the full 30 frames a second, for minutes. */
#include "uh_rate_core.h"

#include <stdio.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)

static UhRate r;
static uint64_t now;
static int holds, releases;

/* s seconds of video of `kbps` at `fps`; what the guard asked for last */
static int video(int s, uint32_t kbps, uint32_t fps, uint32_t target, uint32_t want_fps)
{
	int last = UH_RATE_NOTHING;
	for (uint32_t i = 0; i < (uint32_t)s * fps; i++) {
		int a = uh_rate_frame(&r, kbps * 125u / fps, target, want_fps, now);
		now += 1000000u / fps;
		holds += a == UH_RATE_HOLD;
		releases += a == UH_RATE_RELEASE;
		if (a)
			last = a;
	}
	return last;
}

static void fresh(void)
{
	uh_rate_start(&r);
	now = 5000000;
	holds = releases = 0;
}

int main(void)
{
	/* the bench: healthy, then 15 kbit/s of 1029 */
	fresh();
	video(60, 1064, 30, 1029, 30);
	CHECK(!holds && !r.held, "a healthy stream is left alone");
	video(5, 15, 30, 1029, 30);
	CHECK(holds == 1 && r.held && r.episodes == 1, "noticed within 5 s: %d", holds);
	video(1, 1500, 30, 1029, 30);
	CHECK(r.held, "the whole picture asked for costs more at first");
	video(10, 1000, 30, 1029, 30);
	CHECK(releases == 1 && !r.held, "back to normal: let go");
	/* …and again soon: held longer */
	video(5, 15, 30, 1029, 30);
	CHECK(holds == 2 && r.hold_s == 2 * UH_RATE_HOLD_S, "held longer: %u", r.hold_s);
	video(UH_RATE_HOLD_S, 1000, 30, 1029, 30);
	CHECK(r.held, "still held");
	video(UH_RATE_HOLD_S + 3, 1000, 30, 1029, 30);
	CHECK(!r.held, "then let go");
	video(200, 1000, 30, 1029, 30);
	video(5, 15, 30, 1029, 30);
	CHECK(r.held && r.hold_s == UH_RATE_HOLD_S, "a long good while: from the start again");

	/* 72 of 466 kbit/s (2026-12-21), 60 frames a second */
	fresh();
	video(20, 480, 60, 466, 60);
	video(5, 72, 60, 466, 60);
	CHECK(holds == 1, "72 of 466");

	/* in the hold the picture gets busy: more than the link was given = let go at once */
	fresh();
	video(20, 1000, 30, 1029, 30);
	video(5, 15, 30, 1029, 30);
	video(3, 1000, 30, 1029, 30);
	video(3, 1800, 30, 1029, 30);
	CHECK(!r.held && releases == 1, "never over the link for long");

	/* a dark or covered camera costs little by itself: one try, then peace */
	fresh();
	video(20, 1000, 30, 1029, 30);
	video(300, 40, 30, 1029, 30);
	CHECK(holds == 1 && releases == 0, "one try for a quiet picture: %d", holds);

	/* not the encoder's fault: the camera rests (few frames), the start, a low bitrate asked for */
	fresh();
	video(60, 15, 10, 1029, 30);
	CHECK(!holds, "a resting camera");
	fresh();
	video(4, 15, 30, 1029, 30);
	CHECK(!holds, "the first seconds");
	fresh();
	video(60, 40, 30, 64, 30);
	CHECK(!holds, "the lowest bitrate");
	/* short dips, as between two scenes */
	for (int i = 0; i < 20; i++) {
		video(2, 100, 30, 1029, 30);
		video(3, 1000, 30, 1029, 30);
	}
	CHECK(!holds, "short dips");
	/* a pause of the output or a clock going back: a new window, never a wild number */
	fresh();
	video(20, 1000, 30, 1029, 30);
	now += 60000000;
	video(2, 1000, 30, 1029, 30);
	CHECK(!holds, "after a pause");
	now = 1000;
	video(5, 1000, 30, 1029, 30);
	CHECK(!holds, "the clock went back");
	CHECK(uh_rate_frame(&r, 100, 0, 30, now) == UH_RATE_NOTHING, "no target");
	CHECK(uh_rate_frame(&r, 100, 1000, 0, now) == UH_RATE_NOTHING, "no rate");
	puts(fails ? "uh_rate_core: FAILED" : "uh_rate_core: all passed");
	return fails != 0;
}
