/* FPV Uhyliant: Waybeam's lowest video bitrate on our image.
 *
 * Waybeam floors video0.bitrate at 1000 kbit/s (VENC_BITRATE_MIN_KBPS) because below that its SVC-T reference
 * pyramid (refPred) collapses. Our resilience preset «uhyliant» runs no SVC-T (intra refresh only), and a SIM or
 * Starlink link needs less, so our build lowers the floor to 256 (apply.py; the image publishes it in
 * /usr/share/uhyliant/venc-min-kbps for the camera's agent). Should the SigmaStar encoder itself refuse a rate
 * that low, the channel is set up again at Waybeam's old 1000 and /tmp/uhvenc-floor says so: the agent then
 * reports the real figure to the station. */
#ifndef UH_VENC_FLOOR_H
#define UH_VENC_FLOOR_H

#include <stdio.h>

#define UH_VENC_OLD_FLOOR_KBPS 1000

static inline void uh_venc_floor_note(unsigned kbps)
{
	FILE *f = fopen("/tmp/uhvenc-floor", "w");

	fprintf(stderr, "uhyliant: the encoder refused a lower bitrate, running at %u kbit/s\n", kbps);
	if (f) {
		fprintf(f, "%u\n", kbps);
		fclose(f);
	}
}

#endif
