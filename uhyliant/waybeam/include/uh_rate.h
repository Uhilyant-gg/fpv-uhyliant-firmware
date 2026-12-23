/* FPV Uhyliant: the main video's bitrate guard on the camera (uh_rate_core.h says when and why). */
#ifndef UH_RATE_H
#define UH_RATE_H

#include <stdint.h>

/* The coarsest quality (QP) allowed while the encoder is held out of a collapse; the driver's own is 48. */
#define UH_RATE_HOLD_QP 38
/* «kbps=15 target=1029 held=1 episodes=3 qp=38», written when something changes (the bench, the camera's log). */
#define UH_RATE_STATUS "/tmp/uhrate"

/* Every main frame, from the encoder's thread. sent = the output is on. chn = the main encoder's channel. */
void uh_rate_watch(int chn, uint32_t frame_bytes, uint32_t target_kbps, uint32_t fps, int sent, uint64_t now_us);

/* star6e_controls.c (apply.py): the QP ceiling on top of whatever is set, 0 = none. 0 = done. */
int uh_star6e_qp_cap(uint32_t max_qp);

#endif /* UH_RATE_H */
