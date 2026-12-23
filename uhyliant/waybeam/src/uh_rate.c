/* FPV Uhyliant on Star6E (SSC30KQ): see include/uh_rate.h. NOT verified on a real SSC30KQ yet. */
#include "uh_rate.h"
#include "uh_rate_core.h"

#include "star6e.h"

#include <stdio.h>

static UhRate g_rate; /* the encoder's thread only */

static void note(uint32_t qp)
{
	FILE *f = fopen(UH_RATE_STATUS, "w");
	if (!f)
		return;
	fprintf(f, "kbps=%u target=%u held=%d episodes=%u qp=%u\n", g_rate.kbps, g_rate.target, g_rate.held,
		g_rate.episodes, qp);
	fclose(f);
}

void uh_rate_watch(int chn, uint32_t frame_bytes, uint32_t target_kbps, uint32_t fps, int sent, uint64_t now_us)
{
	int act;

	if (!sent) {
		g_rate.from = 0; /* not judged; a new start when it is sent again */
		return;
	}
	act = uh_rate_frame(&g_rate, frame_bytes, target_kbps, fps, now_us);
	if (act == UH_RATE_HOLD) {
		int cap = uh_star6e_qp_cap(UH_RATE_HOLD_QP);
		int idr = MI_VENC_RequestIdr(chn, 1);
		fprintf(stderr, "[uh_rate] %u kbit/s of %u at full frames: quality held for %u s (cap %d, idr %d, time %u)\n",
			g_rate.kbps, g_rate.target, g_rate.hold_s, cap, idr, g_rate.episodes);
		note(UH_RATE_HOLD_QP);
	} else if (act == UH_RATE_RELEASE) {
		int cap = uh_star6e_qp_cap(0);
		fprintf(stderr, "[uh_rate] %u kbit/s of %u: let go (%d)\n", g_rate.kbps, g_rate.target, cap);
		note(0);
	}
}
