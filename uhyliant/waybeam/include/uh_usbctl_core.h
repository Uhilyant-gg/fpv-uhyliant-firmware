#ifndef UH_USBCTL_CORE_H
#define UH_USBCTL_CORE_H

#include <stddef.h>
#include <stdint.h>

/*
 * FPV Uhyliant: the picture settings of camera 2 (the USB video device), the part with no device in it (tested on the
 * build host). Owner 2026-12-17: camera 2's ⚙ gets picture rows like the main camera's, adapted to the device — a
 * capture card (E3822A's 534d:0021 «USB Video»: brightness, contrast, saturation, hue, backlight compensation) or a
 * UVC camera (more: white balance, exposure, focus, zoom…).
 *
 * Only the standard V4L2 controls below are reported, each under a short key (the agent's encoder bridge passes ≤1000
 * bytes); a maker's own controls are never shown. Format, size and frame rate are not here (the presets own them).
 * Power-line frequency is set to 50 Hz by the camera itself and never reported (as the main camera's anti-flicker).
 *
 * GET /api/v1/usbctl                 → {"ok":true,"id":"534d:0021","c":{"br":[v,min,max,step,def],…}}
 * GET /api/v1/usbctl?br=10&co=auto   → set (auto = the device's own default), then the same answer
 * "id" is "" and "c" {} with no device. Exposure «ea» is a switch here: 1 = the device's automatic mode (aperture
 * priority or full auto, whichever it has), 0 = manual (V4L2_EXPOSURE_MANUAL).
 *
 * The choices are kept per device (vendor:product) in /etc/uhusbctl.conf and put on the device every time it is
 * opened (plugged in, the camera restarted): auto switches before their values.
 */

/* V4L2 control ids (linux/v4l2-controls.h), here so the core builds without kernel headers. */
#define UH_CID_BRIGHTNESS 0x00980900u
#define UH_CID_CONTRAST 0x00980901u
#define UH_CID_SATURATION 0x00980902u
#define UH_CID_HUE 0x00980903u
#define UH_CID_AUTO_WHITE_BALANCE 0x0098090cu
#define UH_CID_GAMMA 0x00980910u
#define UH_CID_GAIN 0x00980913u
#define UH_CID_POWER_LINE_FREQUENCY 0x00980918u
#define UH_CID_WHITE_BALANCE_TEMPERATURE 0x0098091au
#define UH_CID_SHARPNESS 0x0098091bu
#define UH_CID_BACKLIGHT_COMPENSATION 0x0098091cu
#define UH_CID_EXPOSURE_AUTO 0x009a0901u
#define UH_CID_EXPOSURE_ABSOLUTE 0x009a0902u
#define UH_CID_FOCUS_ABSOLUTE 0x009a090au
#define UH_CID_FOCUS_AUTO 0x009a090cu
#define UH_CID_ZOOM_ABSOLUTE 0x009a090du

#define UH_PLF_50HZ 1      /* V4L2_CID_POWER_LINE_FREQUENCY_50HZ */
#define UH_EXP_AUTO 0      /* V4L2_EXPOSURE_AUTO */
#define UH_EXP_MANUAL 1    /* V4L2_EXPOSURE_MANUAL */
#define UH_EXP_APERTURE 3  /* V4L2_EXPOSURE_APERTURE_PRIORITY (what UVC cameras call auto) */

/* In the order they are put on the device: each auto switch before the value it frees. */
enum {
	UH_UC_BR, UH_UC_CO, UH_UC_SA, UH_UC_HU, UH_UC_SH, UH_UC_GA, UH_UC_GN, UH_UC_BL,
	UH_UC_WBA, UH_UC_WBT, UH_UC_EA, UH_UC_EX, UH_UC_FA, UH_UC_FO, UH_UC_ZO, UH_UC_COUNT
};

#define UH_UC_UNSET (INT32_MIN)      /* no choice kept: the device as it is */
#define UH_UC_AUTO (INT32_MIN + 1)   /* «Авто»: the device's own default */
#define UH_UC_DEVS 8                 /* devices remembered */

typedef struct {
	const char *key; /* query key and JSON name */
	uint32_t cid;
	int is_bool;     /* reported as 0/1 (a boolean, or exposure auto as a switch) */
} UhUcDesc;

extern const UhUcDesc uh_uc_desc[UH_UC_COUNT];

typedef struct {
	int have;
	int32_t v, min, max, step, def;
} UhUcCtl;

typedef struct {
	char id[10]; /* "vvvv:pppp", "" = no device */
	UhUcCtl c[UH_UC_COUNT];
} UhUcLive;

typedef struct {
	char id[10];
	int32_t want[UH_UC_COUNT]; /* UH_UC_UNSET or the value */
} UhUcSaved;

typedef struct {
	int n;
	UhUcSaved dev[UH_UC_DEVS];
} UhUcStore;

int uh_uc_find(const char *key);
int uh_uc_find_cid(uint32_t cid);

/* "auto" → UH_UC_AUTO; a whole number within the live control's range (bool: 0/1) → it; else -1 (bad). */
int uh_uc_parse_value(const UhUcCtl *c, int is_bool, const char *text, int32_t *out);

/* A query: want[] filled (UH_UC_UNSET for keys not in it); unknown keys ignored, a key the device lacks → error.
 * Returns the changed keys as a bit mask (0 = none), -1 = bad (err filled). */
int uh_uc_parse_query(const char *query, const UhUcLive *live, int32_t want[UH_UC_COUNT], char *err, size_t errlen);

/* The device's kept choices (created when missing; the oldest is dropped when full). NULL for an empty id. */
UhUcSaved *uh_uc_saved(UhUcStore *st, const char *id, int create);
/* A choice kept (UH_UC_AUTO drops it: the device's default needs no keeping). */
void uh_uc_keep(UhUcStore *st, const char *id, int idx, int32_t value);

/* The file: one device a line, "vvvv:pppp br=10 co=140". Load leaves *st empty when the file is missing. */
int uh_uc_load(const char *path, UhUcStore *st);
int uh_uc_save(const char *path, const UhUcStore *st);

/* The answer (≤ len, always closed JSON); -1 when it did not fit. */
int uh_uc_json(const UhUcLive *live, char *out, size_t len);

#endif
