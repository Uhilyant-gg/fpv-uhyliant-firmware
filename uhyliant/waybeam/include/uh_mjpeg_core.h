#ifndef UH_MJPEG_CORE_H
#define UH_MJPEG_CORE_H

/*
 * FPV Uhyliant: a USB camera that gives only MJPG as the camera's second stream (owner 2026-12-22: «Так, додай»; his
 * thermal camera 32c9:2004 gives MJPG 640x512 at 50 fps and nothing else). The parts without hardware (host-tested):
 *
 *  - uh_mjpeg_decode: one JPEG picture into NV12, what the hardware H.265 encoder takes. The SSC30KQ has no JPEG
 *    decoder in hardware and one Cortex-A7 core at 800 MHz, so: baseline Huffman only (what USB cameras send), NEON,
 *    no RGB on the way, and the half-size picture straight from the coefficients (the low presets).
 *  - uh_mjpeg_gov: how many pictures a second the CPU can carry now. The main video, the controls and the chip's
 *    temperature come first: too heavy = fewer pictures, never none (owner 2026-12-24). Only an overheated chip stops it.
 *
 * It runs in the same process as the main video, so broken data must do nothing but lose the picture: every length
 * in the file is checked against what really came, the coded bits are read from our own copy with a margin after it
 * (checked after every 8x8 block), pictures are written only into our own block-aligned buffer, and a picture is
 * given out only when (nearly) all of it was read. tests/test_uh_mjpeg_core.c feeds it cut, bent and random data.
 */

#include <stddef.h>
#include <stdint.h>

enum {
	UH_MJPEG_OK = 0,
	UH_MJPEG_BAD = -1,         /* not a JPEG picture, a broken header, not the size agreed with the device */
	UH_MJPEG_CUT = -2,         /* the picture's data ended or broke too early */
	UH_MJPEG_UNSUPPORTED = -3, /* a kind USB cameras do not send (progressive, arithmetic, 12 bit) */
	UH_MJPEG_MEMORY = -4,
};

/* The biggest picture taken (a Full HD webcam). */
#define UH_MJPEG_MAX_W 1920
#define UH_MJPEG_MAX_H 1088

typedef struct UhMjpeg UhMjpeg;

typedef struct {
	const uint8_t *y, *uv; /* NV12, brightness 16…235, the decoder's own memory: good until the next picture */
	uint32_t stride;       /* of both planes */
	uint32_t w, h;         /* as asked (half: divided by two) */
	uint32_t patched;      /* 8x8…16x16 blocks at the end that did not come: the picture before shows there */
} UhMjpegPic;

UhMjpeg *uh_mjpeg_new(void);
void uh_mjpeg_free(UhMjpeg *m);
/* One picture of the size agreed with the device (w x h; the JPEG itself may be up to 15 pixels bigger: whole
 * blocks). half: a picture of half the width and height, for much less CPU. UH_MJPEG_OK or why not; *out is only
 * valid with UH_MJPEG_OK. */
int uh_mjpeg_decode(UhMjpeg *m, const uint8_t *jpg, size_t len, uint32_t w, uint32_t h, int half, UhMjpegPic *out);

/* ── What the CPU can carry ──────────────────────────────────────────────────────────────────────────────────── */
/* Measured 2026-12-22 (the camera's compiler, instructions counted under qemu, checked against the target tracker's
 * known cost on the camera, ±25 %; NOT yet on the camera): 640x512 4:2:0 = ~6 ms of the 800 MHz core at 37 KB a
 * picture, ~9 ms at 80 KB, ~3 ms more for the memory and the move into the encoder. The core is 53-70 % busy in
 * flight without a second camera, so 25 pictures a second fit only sometimes: decided every second from what is
 * really free. */
#define UH_MJPEG_BUSY_MAX 85  /* %: the whole core with camera 2 on it; the rest is the main video's peaks */
#define UH_MJPEG_FPS_START 10 /* the first second, before a picture's cost is known */
#define UH_MJPEG_FPS_MIN 5    /* never fewer for the processor's sake (owner 2026-12-24: «замість паузи сповільнити»): ~4 %
                               * of the core, and the decoding thread is niced: the main video has the core first */
/* Steady (bench 2.1.49: the rate moved every 3,5 s and the picture jerked): only a real step, and one that held. */
#define UH_MJPEG_BAND_MIN 3    /* pictures a second: less room missing than this (or an eighth) is no step down */
#define UH_MJPEG_DOWN_S 5      /* looks in a row a lower level must hold (a full core, the heat: at once) */
#define UH_MJPEG_UP_FIRST_S 2  /* looks with room before a step up, from the start or after somebody else's load, to
                                * twice the rate at most… */
#define UH_MJPEG_UP_S 5        /* …and after OUR pictures were too much: a small step */
#define UH_MJPEG_PEAK_MAX 95   /* %: a step up only while the busiest second of late would leave the core this full */
/* «Of late» = so many looks, and then it is forgotten (bench 2.1.50: it faded by 0,2 % a second, so the start-up's 90 %
 * kept camera 2 paused for 36-63 s with half of the core free): from the start or after somebody else's load… */
#define UH_MJPEG_PEAK_FIRST_S 4
#define UH_MJPEG_PEAK_S 30     /* …and once our own pictures were too much (the service programs' bursts) */
#define UH_MJPEG_GONE 15       /* % of the core the others must take less than when it fell: that load is gone */
#define UH_MJPEG_TOP_S 20      /* looks: a rate that filled the core is tried a step higher again this often */
/* The chip's temperature, °C: camera 2 gives way before the main video is eased (the agent: from 87 °C, half of it from
 * 100 °C). UH_MJPEG_STOP_C is the ONE real stop of camera 2, for any USB camera (uh_heat_*); it is back by itself
 * UH_MJPEG_BACK_C lower. */
#define UH_MJPEG_WARM_C 86
#define UH_MJPEG_WARM_FPS 15
#define UH_MJPEG_HOT_C 92
#define UH_MJPEG_HOT_FPS 8
#define UH_MJPEG_STOP_C 100
#define UH_MJPEG_BACK_C 4 /* a level is left only this much under its threshold */

enum { UH_MJPEG_FREE = 0, UH_MJPEG_CPU = 1, UH_MJPEG_HEAT = 2 };

typedef struct {
	uint32_t fps;  /* pictures a second allowed now; 0 = stopped, the chip is overheated */
	int why;       /* UH_MJPEG_CPU / UH_MJPEG_HEAT hold it under the wanted; UH_MJPEG_FREE = nothing does */
	double ms;     /* one picture's CPU time (decoded and moved into the encoder), 0 = not known yet */
	double others; /* % of the core taken by everything else, over the last seconds */
	double peak;   /* …in its busiest second of late */
	float late[UH_MJPEG_PEAK_S]; /* those seconds, the newest at late_at - 1 */
	int late_at, late_n;
	int heat;      /* 0…3 */
	int good;      /* seconds in a row with room for a step more */
	int low;       /* seconds in a row without room for what runs now */
	uint32_t top;  /* the rate under the one that filled the core last (0 = none): no step up past it… */
	int top_age;   /* …looks since it was set or raised */
	int wait;      /* …how many are needed before the next step up */
	double fell;   /* the others' load when the rate last fell, % */
	int full;      /* the core was full at the last look too */
	uint32_t kept; /* the rate before the preset or the link wanted fewer (0 = they do not): back to it at once */
} UhMjpegGov;

typedef struct {
	uint32_t want;   /* pictures a second the preset and the link want */
	uint32_t ms;     /* how long the time looked at was (about a second) */
	uint32_t tried;  /* pictures decoded in it, broken ones too: they cost the same */
	uint32_t cpu_ms; /* this thread's CPU time for them */
	int busy;        /* the whole core, %; < 0 = not known */
	int temp;        /* the chip, °C; <= 0 = not known */
} UhMjpegLook;

void uh_mjpeg_gov_start(UhMjpegGov *g);
/* About once a second. */
void uh_mjpeg_gov_look(UhMjpegGov *g, const UhMjpegLook *l);
/* The heat's level 0…3 after `was` at temp °C (<= 0 = not known: as it was). 3 = overheated. */
int uh_heat_level(int was, int temp);
/* Pictures a second a camera 2 with a raw picture (YUYV, NV12…: next to no CPU) may have at that level: warm changes
 * nothing for it, hot as for MJPG, overheated = 0. */
uint32_t uh_heat_raw_fps(int level, uint32_t want);
/* The rate to ask of a device giving src_fps so that the pictures come evenly: every one, every 2nd, every 3rd… */
uint32_t uh_mjpeg_even_fps(uint32_t src_fps, uint32_t fps);

#endif /* UH_MJPEG_CORE_H */
