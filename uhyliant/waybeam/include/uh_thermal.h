/*
 * FPV Uhyliant: the USB (thermal) camera as its OWN video stream (owner 2026-12-16, «варіант 1»).
 *
 * The only way the USB picture leaves the camera (the old picture-in-picture, composed into the main video on the
 * CPU at ~10-15 ms a picture and the camera at 85-90 °C, was removed 2026-12-16): each USB picture goes as it is into a second hardware H.265 encoder channel (VENC chn
 * UH_THERMAL_CHN, fed through MI_SYS_ChnInputPortGetBuf/PutBuf, the way Waybeam's own stab-fill feeds ch0). The CPU
 * only moves the picture into the encoder's buffer (NEON, YUYV → NV12 at the grabber's own size: no scaling, no
 * compositing). The encoded pictures go as RTP payload type UH_THERMAL_PT on a socket of their own, to the video's
 * address at the video's port + 1 (the station's router may map it elsewhere: uh_thermal_set_port_delta): every path
 * the video takes (LAN, IPv6, WireGuard, the station's public address), switched together with it. NEVER the main
 * video's port: an older station would take the packets for its video (owner's black box 2026-12-16 15:12-15:20).
 *
 * Quality: the station's preset and the agent's link level (uh_usbdev.h, owner decision A: this stream gives way
 * first), given by uh_thermal_quality. GOP 1 s: a loss heals within a second with no key frame asked; with few pictures
 * a whole one is asked for every UH_USB_KEY_US.
 *
 * uh_pip decides when: only while the station asked for it (?stream=1) and is not holding it (hold=1); when the
 * encoder cannot come up nothing is sent and uh_pip reports why (stream.error).
 */
#ifndef UH_THERMAL_H
#define UH_THERMAL_H

#include <stdint.h>

#define UH_THERMAL_CHN 2          /* ch0 = main, ch1 = Waybeam's dual recorder, ch7 = JPEG snapshot */
#define UH_THERMAL_PT 99          /* RTP payload type: video 97, microphone Opus 98 */
#define UH_THERMAL_KBPS_DEFAULT 400 /* before the first uh_thermal_quality */
#define UH_THERMAL_KBPS_MIN 64    /* Waybeam's floor on our image (uh_venc_floor.h) */
#define UH_THERMAL_GOP_S 1
#define UH_THERMAL_RATE_GAP_S 5

/* The video's output (state->output) the stream rides on; NULL before the output goes (pipeline stop). */
void uh_thermal_set_output(const void *video_output, uint16_t max_payload);

/* The encoder for w x h pictures (from the device's src_w x src_h: DIVP scales) at fps: 0 = ready, else an error
 * code text in err. src_w 0: nothing for the scaler (pictures come by uh_thermal_push_nv12). */
int uh_thermal_open(uint32_t src_w, uint32_t src_h, uint32_t w, uint32_t h, uint32_t fps, char *err, int errlen);
/* The hardware scaler is there (the encoder may take a smaller picture than the device's). */
int uh_thermal_can_scale(void);
/* Bitrate and pictures a second (uh_usb_stream_params); paused: the chip is overheated. Changes take effect at once. */
void uh_thermal_quality(uint32_t kbps, uint32_t fps, int paused);
/* The stream's port = the video's + delta (default 1). */
void uh_thermal_set_port_delta(int delta);
/* One USB picture (YUYV / UYVY packed, Y16, GREY) into the encoder; cx,cy,cw,ch: the part with a picture (the
 * grabber's black bands cut off, a thermal core's picture without its temperature rows; cw 0 = all), scaled to the
 * whole encoder picture where DIVP does it (YUYV / UYVY), else taken from cx,cy at the encoder's size. 0 = taken,
 * 1 = not wanted now (fewer pictures, overheated), -1 = failed. */
int uh_thermal_push(const uint8_t *src, uint32_t stride, uint32_t fourcc, uint64_t pts_us, uint32_t cx, uint32_t cy,
	uint32_t cw, uint32_t ch);
/* The same for an NV12 picture (a USB camera's own, or its MJPG decoded on the CPU), in two steps: is one wanted now —
 * asked before it is decoded, 1 = yes, and counted as the last one taken — and then the NV12 picture itself (w x h at
 * least the encoder's; its top left part goes in, nothing is scaled). 0 = taken, -1 = failed. */
int uh_thermal_take(uint64_t pts_us);
int uh_thermal_push_nv12(const uint8_t *y, const uint8_t *uv, uint32_t stride, uint32_t w, uint32_t h, uint64_t pts_us);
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
	uint32_t w, h;    /* its picture */
	uint32_t fps_set; /* pictures a second wanted */
	int paused;
} UhThermalStats;
void uh_thermal_stats(UhThermalStats *out);

#endif /* UH_THERMAL_H */
