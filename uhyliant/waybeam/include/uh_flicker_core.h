#ifndef UH_FLICKER_CORE_H
#define UH_FLICKER_CORE_H

#include <stddef.h>

/*
 * FPV Uhyliant anti-flicker, the part with no camera in it (tested on the build host).
 *
 * Mains lamps pulse at twice the mains frequency; with a rolling shutter an exposure that is not a whole number of
 * pulses shows as bands rolling through the picture and brightness pulsing from frame to frame. SigmaStar's AE avoids
 * it by keeping the exposure at whole pulses (10 ms steps at 50 Hz, 8.3 ms at 60 Hz) whenever it needs that long.
 * The IMX335 ISP bin ships 60 Hz; Ukraine's mains is 50 Hz, so ours defaults to 50.
 */

/* MI_ISP_AE_FLICKER_TYPE_e (SigmaStar mi_isp_3a_datatype.h / mi_isp_ae_datatype.h, all generations alike). */
enum { UH_FLICKER_SDK_OFF = 0, UH_FLICKER_SDK_60HZ = 1, UH_FLICKER_SDK_50HZ = 2, UH_FLICKER_SDK_AUTO = 3 };

typedef enum { UH_FLICKER_OFF = 0, UH_FLICKER_50 = 50, UH_FLICKER_60 = 60 } UhFlickerMode;

#define UH_FLICKER_DEFAULT UH_FLICKER_50

/* "off" / "0", "50", "60" → mode; -1 for anything else. */
int uh_flicker_parse(const char *text);
/* mode → "off" / "50" / "60". */
const char *uh_flicker_name(int mode);
/* mode → the SDK's value; SDK value → a name ("off", "50", "60", "auto", "?"). */
unsigned int uh_flicker_to_sdk(int mode);
const char *uh_flicker_sdk_name(unsigned int sdk);
/* A query ("hz=50"): 1 = changed *mode, 0 = no hz in it, -1 = bad (err filled). */
int uh_flicker_apply_query(const char *query, int *mode, char *err, size_t errlen);
/* The settings file ("hz=50"); load leaves *mode as it is when the file is missing or wrong. */
int uh_flicker_load(const char *path, int *mode);
int uh_flicker_save(const char *path, int mode);

#endif /* UH_FLICKER_CORE_H */
