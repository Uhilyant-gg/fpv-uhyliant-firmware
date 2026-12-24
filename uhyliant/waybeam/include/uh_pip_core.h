#ifndef UH_PIP_CORE_H
#define UH_PIP_CORE_H

/*
 * FPV Uhyliant USB video (the module keeps its old name «pip» and its endpoint /api/v1/pip: older stations call it):
 * the parts without hardware (host-tested in our CI).
 *
 * A USB (UVC) camera on the drone camera goes ONLY as its own second H.265 stream (uh_thermal.h) to the video's port
 * + 1. Nothing is composed into the main video any more (owner 2026-12-16: «видали з прошивки камери накладення
 * відео юсб камери одним потоком»).
 */

#include <stddef.h>
#include <stdint.h>

typedef struct {
	int stream;  /* the station takes the USB picture as its own stream (uh_thermal.h); not saved: 0 at start, the
	              * USB camera is not read until the station asks (an older station never does) */
	int preset;  /* the own stream's quality: UH_USB_PRESET_AUTO / MIN / BAL / MAX / STEP (uh_usbdev.h); saved */
	char dev[10];/* the USB video device the station chose ("vvvv:pppp"; "" = the first one that works); saved */
	int level;   /* the agent's link level 0..3 (owner decision A: the own stream gives way first); not saved */
	int pdelta;  /* the own stream's port = the video's port + pdelta (1; the station's router may map it
	              * elsewhere); not saved */
	int hold;    /* the station is not flying (owner 2026-12-16, «Автоперевірка 2.1.31»): the USB picture is not
	              * read, encoded or sent; the device and every setting stay. Not saved: 0 at start */
	uint32_t amin, amax; /* «Авто»'s bitrate limits from the station, kbit/s (owner 2026-12-17: «Авто 1» / «Авто 2»);
	                      * amax 0 = the firmware's own tuning; saved */
	uint32_t cap;        /* the agent's share of the channel for «Авто», kbit/s (0 = none): under the station's limits,
	                      * never written into them; gone UH_PIP_CAP_US after the agent's last word. Not saved */
	uint32_t kbps;       /* UH_USB_PRESET_STEP's bitrate, kbit/s (the station's step, editable there); saved */
} UhPipSettings;

typedef struct {
	uint32_t x, y, w, h;
} UhRect;

/* One USB video device the camera sees (the station lists them in «USB-пристрої»). */
#define UH_PIP_DEVS 4
typedef struct {
	char id[10];     /* "vvvv:pppp" (USB vendor:product), "" = not known */
	char name[25];
	int kind;        /* UH_USB_GRABBER / THERMAL / CAMERA */
	int supported;
	char reason[8];  /* why not: "mjpeg", "h264", "format" */
	char format[5];
	uint32_t width, height, fps;
	char offers[72]; /* what it gives (uh_usb_formats_text): only for a device we take no raw picture from */
} UhPipDev;

/* A device that gives only MJPG, decoded on the camera's CPU (uh_mjpeg_core.h). */
typedef struct {
	int on;          /* the used device is such a one */
	int half;        /* its pictures are too big: decoded at half the size */
	uint32_t fps;    /* pictures a second the CPU has room for now; 0 = the chip is overheated */
	double ms;       /* one picture's CPU time */
	uint32_t bad;    /* broken or cut pictures, not sent */
	const char *why; /* what holds the frames under the wanted: "cpu", "heat", "" */
} UhPipMjpg;

typedef struct {
	int present;     /* a V4L2 capture device is there */
	int supported;   /* it gives a format the own stream takes */
	char name[33];   /* the device's own name (VIDIOC_QUERYCAP card) */
	char format[5];  /* "YUYV", "UYVY", "NV12", "MJPG", ... */
	uint32_t width, height, fps;
	int kind;        /* UH_USB_GRABBER / THERMAL / CAMERA */
	char id[10];     /* "vvvv:pppp" */
} UhPipUsb;

typedef struct {
	UhPipSettings set;
	UhPipUsb usb;
	double src_fps;  /* pictures per second the USB camera really delivers */
	double ms;       /* one picture's CPU time into the encoder, ms (average) */
	UhRect crop;     /* the part of the USB picture sent (analogue black bands cut off); w = 0: not known yet */
	char error[64];  /* why the USB picture is not sent, "" = no problem */
	int stream_on;            /* the USB picture goes as its own stream now */
	char stream_error[24];    /* why the own stream's encoder could not start ("" = none): nothing is sent then */
	uint32_t stream_kbps;     /* its encoder's bitrate */
	double stream_fps, stream_kbps_real, stream_ms;
	uint32_t stream_errors;   /* pictures the encoder did not take */
	uint32_t stream_w, stream_h, stream_fps_set; /* the own stream's picture and frames (its preset, the link) */
	uint32_t full;            /* what camera 2 can use with no share and a good link, kbit/s (uh_usb_stream_full) */
	int stream_paused;        /* no pictures now: the chip is overheated (the only reason, owner 2026-12-24) */
	const char *slow;         /* why it is slowed (or, paused, stopped): "link", "cpu", "heat", "" / NULL = it is not */
	int ndevs;
	UhPipDev devs[UH_PIP_DEVS];
	UhPipMjpg mjpg;
} UhPipStatus;

/* The agent says camera 2's share (cap) every 5 s. An agent that died, or an older one that knows no cap, must not leave
 * camera 2 on an old share: it is dropped this long after the last «cap=», and at once by a «level=» without it. */
#define UH_PIP_CAP_US 15000000u

void uh_pip_defaults(UhPipSettings *s);
/* Clamp to the allowed values. */
void uh_pip_sanitize(UhPipSettings *s);

/* "stream=1&preset=k1946&amin=100&amax=1229&dev=534d:2109&hold=0" (any subset, any order) onto *s. Returns 1 when a saved setting changed,
 * 2 when only an unsaved one did, 0 when nothing, -1 on a bad key or value (err says which; *s unchanged then).
 * The old picture-in-picture keys (enabled, swap, size, corner) are accepted and ignored: older stations still send
 * them. */
int uh_pip_apply_query(const char *query, UhPipSettings *s, char *err, size_t errlen);

/* /etc/uhpip.conf: "preset=auto\ndev=\n". load: 0 when read (missing keys keep defaults; unknown keys, such as an older
 * file's enabled/swap/size/corner, are ignored), -1 none. */
int uh_pip_settings_load(const char *path, UhPipSettings *s);
int uh_pip_settings_save(const char *path, const UhPipSettings *s);

/* What the station asked for and is kept nowhere (stream, hold, pdelta, level, cap), for the video service's own restart in
 * the same run of the camera (path in /tmp: gone at a reboot): camera 2 starts with camera 1 instead of waiting for the
 * station to find out and ask again (bench 2.1.50: 16 s and 32 s). now_s = the camera's uptime. load: 1 = taken; 0 =
 * nothing kept, or it was taken less than UH_PIP_RUN_S ago: a video service that keeps dying waits for the station, as
 * ever, so camera 2 can never be what keeps the main video from starting. */
#define UH_PIP_RUN_S 60
int uh_pip_run_save(const char *path, const UhPipSettings *s, uint32_t taken_s);
int uh_pip_run_load(const char *path, UhPipSettings *s, uint32_t now_s);

/* The status answer (compact JSON, under the agent's 1400-byte bridge limit). Returns the length or -1. */
#define UH_PIP_JSON_MAX 1390 /* the devices' «offers» are left out rather than go over it */
int uh_pip_status_json(char *buf, size_t n, const UhPipStatus *st);

/* Analogue grabbers (a thermal camera over PAL/NTSC) put black bands around the picture; the own stream sends the
 * picture part only. The picture part of one YUYV/UYVY frame: from each edge, rows/columns that are black (nearly
 * every sampled luma at most UH_PIP_BAND_Y) are cut off, at most 1/8 of the size per side; x and w even (a YUYV
 * pair). A frame black all over (a grabber's first frames, no signal) tells nothing: w = h = 0. Black is luma 16; the
 * dark of a scene stays above 28. */
#define UH_PIP_BAND_Y 28
UhRect uh_pip_yuyv_active(const uint8_t *src, uint32_t w, uint32_t h, uint32_t stride, int uyvy);
/* The same for NV12 (luma plane only). */
UhRect uh_pip_nv12_active(const uint8_t *y, uint32_t w, uint32_t h, uint32_t stride);
/* Bands are the grabber's own and do not move: the crop kept is the smallest seen (a dark edge of the scene may
 * look like a band for a while). `kept` w = 0 = nothing seen yet. */
UhRect uh_pip_crop_merge(UhRect kept, UhRect seen);
/* One look at the bands: merged into what is kept, or — `relearn`, a picture setting of the device changed
 * (brightness at max greys the bands; back to «Авто» they are black again) — taken as it is. A frame black all over
 * tells nothing either way. */
UhRect uh_pip_crop_step(UhRect kept, UhRect seen, int relearn);

#endif /* UH_PIP_CORE_H */
