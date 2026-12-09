#ifndef UH_PICTURE_CORE_H
#define UH_PICTURE_CORE_H

#include <stddef.h>

/*
 * FPV Uhyliant picture settings, the part with no camera in it (tested on the build host).
 *
 * The station's «Картинка» (owner, 2026-12-09): brightness, contrast, saturation, 3D noise reduction, WDR. Each is
 * either «auto» (the ISP bin's own per-ISO table, the camera as it came) or the operator's value. SigmaStar's IQ
 * structs (mi_isp_iq_datatype.h, offsets as in Waybeam's src/star6e_iq.c) start with bEnable (u32 @0) and, for the
 * auto/manual ones, enOpType (u32 @4: 0 auto, 1 manual); the manual value sits at a fixed offset after the 16-ISO auto
 * table. «auto» = enOpType 0 again and bEnable as the bin had it.
 *
 * «mono» (owner, 2026-12-10: «Ніч» left the picture in colour) is the ISP's colour-to-grey
 * (MI_ISP_IQ_COLORTOGRAY_TYPE_t: bEnable only): the station's night mode turns it on with the IR-cut filter out, day
 * turns it off. Kept in /etc/uhpicture.conf like the rest: the filter is latched too, so after a restart the picture
 * still matches it.
 */

enum { UH_PIC_BRIGHTNESS, UH_PIC_CONTRAST, UH_PIC_SATURATION, UH_PIC_NR3D, UH_PIC_WDR, UH_PIC_MONO, UH_PIC_COUNT };

#define UH_PIC_AUTO (-1)
#define UH_PIC_BAD (-2)

typedef struct {
	const char *name;    /* query key and JSON name */
	const char *get_sym; /* MI_ISP_IQ_Get* */
	const char *set_sym;
	int level;           /* 1 = a value (manual slot), 0 = on/off (bEnable only) */
	unsigned int offset; /* the manual value's offset in the struct (level only) */
	int bytes;           /* its size: 1 or 4 */
	int max;             /* the value's range is 0..max (on/off: 1) */
} UhPicDesc;

extern const UhPicDesc uh_pic_desc[UH_PIC_COUNT];

typedef struct {
	int v[UH_PIC_COUNT]; /* UH_PIC_AUTO or the wanted value */
} UhPicSettings;

void uh_pic_defaults(UhPicSettings *s);
/* "brightness" → index, -1 for an unknown name. */
int uh_pic_find(const char *name);
/* "auto" → UH_PIC_AUTO; a whole number within the control's range → it; anything else → UH_PIC_BAD. */
int uh_pic_parse_value(int idx, const char *text);
/* A query ("brightness=60&nr3d=auto"): the changed controls as a bit mask (0 = nothing changed; unknown keys are
 * ignored), -1 = a bad value (err filled, *s unchanged). */
int uh_pic_apply_query(const char *query, UhPicSettings *s, char *err, size_t errlen);
/* The settings file (one "name=value" a line, only the ones not auto); load leaves *s as it is when the file is
 * missing, a wrong line keeps that control as it was. */
int uh_pic_load(const char *path, UhPicSettings *s);
int uh_pic_save(const char *path, const UhPicSettings *s);

/* The SDK struct as Get filled it. */
unsigned int uh_pic_enabled(const unsigned char *buf);
int uh_pic_is_auto(int idx, const unsigned char *buf);
int uh_pic_value(int idx, const unsigned char *buf);
/* 1 = the struct already holds what is wanted (want ≥ 0); auto is never «enforced». */
int uh_pic_matches(int idx, const unsigned char *buf, int want);
/* Writes what is wanted into the struct before Set: a value (bEnable 1, manual, the value) or on/off, or auto
 * (enOpType 0, bEnable = orig_enable, the bin's own). */
void uh_pic_write(int idx, unsigned char *buf, int want, unsigned int orig_enable);

#endif /* UH_PICTURE_CORE_H */
