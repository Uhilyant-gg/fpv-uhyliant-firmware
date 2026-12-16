/*
 * FPV Uhyliant: the USB (thermal) camera as its OWN video stream (owner 2026-12-16, «варіант 1»).
 *
 * Instead of composing the USB picture into the main video on the CPU (uh_pip's overlay, ~10-15 ms a picture and
 * the camera at 85-90 °C), each USB picture goes as it is into a second hardware H.265 encoder channel (VENC chn
 * UH_THERMAL_CHN, fed through MI_SYS_ChnInputPortGetBuf/PutBuf, the way Waybeam's own stab-fill feeds ch0). The CPU
 * only moves the picture into the encoder's buffer (NEON, YUYV → NV12 at the grabber's own size: no scaling, no
 * compositing). The encoded pictures go as RTP payload type UH_THERMAL_PT on the video's own socket, to the video's
 * own address and port (like the microphone's Opus): LAN, IPv6, WireGuard, NAT and the station's relay as the video.
 *
 * Bitrate: a share of the main video's (UH_THERMAL_SHARE_PCT), UH_THERMAL_KBPS_MIN..MAX, followed every 2 s, so
 * the station's «Авто» drives both. GOP 1 s: a loss heals within a second with no key frame asked.
 *
 * uh_pip decides when: only while the station asked for it (?stream=1: an older station never does and keeps the
 * picture-in-picture) and the encoder came up; else it composes as before.
 */
#ifndef UH_THERMAL_H
#define UH_THERMAL_H

#include <stdint.h>

#define UH_THERMAL_CHN 2          /* ch0 = main, ch1 = Waybeam's dual recorder, ch7 = JPEG snapshot */
#define UH_THERMAL_PT 99          /* RTP payload type: video 97, microphone Opus 98 */
#define UH_THERMAL_SHARE_PCT 12   /* of the main video's bitrate */
#define UH_THERMAL_KBPS_MIN 64    /* Waybeam's floor on our image (uh_venc_floor.h) */
#define UH_THERMAL_KBPS_MAX 500
#define UH_THERMAL_GOP_S 1

/* The video's output (state->output) the stream rides on; NULL before the output goes (pipeline stop). */
void uh_thermal_set_output(const void *video_output, uint16_t max_payload);

/* The encoder for w x h pictures at fps: 0 = ready, else an error code text in err. */
int uh_thermal_open(uint32_t w, uint32_t h, uint32_t fps, char *err, int errlen);
/* One USB picture (YUYV / UYVY packed, or NV12) into the encoder; cx,cy,cw,ch: the part with a picture (the
 * grabber's black bands cut off, cw 0 = all), scaled to the whole encoder picture where DIVP does it. 0 = taken. */
int uh_thermal_push(const uint8_t *src, uint32_t stride, uint32_t fourcc, uint64_t pts_us, uint32_t cx, uint32_t cy,
	uint32_t cw, uint32_t ch);
void uh_thermal_close(void);
int uh_thermal_is_open(void);

/* For /api/v1/pip: what the stream does now. */
typedef struct {
	int on;           /* the encoder runs */
	uint32_t kbps;    /* its bitrate now */
	double fps;       /* pictures sent a second */
	double kbps_real; /* what really went out, kbit/s */
	double ms;        /* CPU per picture (moving it into the encoder), ms */
	uint32_t errors;  /* pictures the encoder did not take */
} UhThermalStats;
void uh_thermal_stats(UhThermalStats *out);

#endif /* UH_THERMAL_H */
