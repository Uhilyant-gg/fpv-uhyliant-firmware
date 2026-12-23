/* FPV Uhyliant: see include/uh_rate_core.h. */
#include "uh_rate_core.h"

#include <string.h>

void uh_rate_start(UhRate *r)
{
	memset(r, 0, sizeof(*r));
}

static void window(UhRate *r, uint64_t now)
{
	r->from = now;
	r->bytes = r->frames = 0;
}

int uh_rate_frame(UhRate *r, uint32_t bytes, uint32_t target_kbps, uint32_t fps, uint64_t now)
{
	uint64_t took;
	uint32_t frames;

	if (!target_kbps || !fps)
		return UH_RATE_NOTHING;
	if (!r->from || now < r->from || now - r->from > 3000000u) { /* the first frame, a pause, a clock set back */
		r->started = now;
		if (now < r->held_at)
			r->held_at = now;
		if (now < r->released_at)
			r->released_at = 0;
		r->low = r->good = 0;
		window(r, now);
	}
	if (now - r->from < 1000000u) {
		r->bytes += bytes;
		r->frames++;
		return UH_RATE_NOTHING;
	}
	took = now - r->from;
	r->kbps = (uint32_t)(r->bytes * 8000ull / took);
	frames = r->frames;
	if (target_kbps != r->target)
		r->low = 0; /* another bitrate was just set: judged from here */
	r->target = target_kbps;
	window(r, now);
	r->bytes = bytes;
	r->frames = 1;

	r->good = r->kbps * 100ull >= (uint64_t)target_kbps * UH_RATE_GOOD_PCT ? r->good + 1 : 0;
	if (r->held) {
		uint64_t held = now - r->held_at;
		r->over = r->kbps * 100ull > (uint64_t)target_kbps * UH_RATE_OVER_PCT ? r->over + 1 : 0;
		if (r->over >= UH_RATE_OVER_S || (held >= r->hold_s * 1000000ull && r->good >= UH_RATE_LOW_S)) {
			r->held = 0;
			r->released_at = now;
			r->low = 0;
			return UH_RATE_RELEASE;
		}
		return UH_RATE_NOTHING;
	}
	if (target_kbps < UH_RATE_MIN_TARGET || frames * 2u < fps || now - r->started < UH_RATE_START_S * 1000000ull ||
	    r->kbps * 100ull >= (uint64_t)target_kbps * UH_RATE_LOW_PCT) {
		r->low = 0;
		return UH_RATE_NOTHING;
	}
	if (++r->low < UH_RATE_LOW_S)
		return UH_RATE_NOTHING;
	r->hold_s = r->released_at && now - r->released_at < UH_RATE_SOON_S * 1000000ull ? r->hold_s * 2 : UH_RATE_HOLD_S;
	if (r->hold_s > UH_RATE_HOLD_MAX_S)
		r->hold_s = UH_RATE_HOLD_MAX_S;
	r->held = 1;
	r->held_at = now;
	r->low = r->good = r->over = 0;
	r->episodes++;
	return UH_RATE_HOLD;
}
