/*
 * FPV Uhyliant: any USB video device as the camera's second stream — see include/uh_usbdev.h.
 */
#include "uh_usbdev.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── What the device is ──────────────────────────────────────────────────────────────────────────────────── */
typedef struct {
	uint16_t vid, pid; /* pid 0 = any of this maker */
	int kind;
} KnownUsb;

static const KnownUsb KNOWN[] = {
	{0x534d, 0x0000, UH_USB_GRABBER}, /* MacroSilicon: MS210x (0021, the owner's card, only «USB Video»), 2109, 2130 */
	{0x345f, 0x0000, UH_USB_GRABBER}, /* MacroSilicon's other id: their video devices are all capture chips */
	{0x1b71, 0x3002, UH_USB_GRABBER}, /* Fushicai UTV007 «EasyCap» */
	{0x05e1, 0x0408, UH_USB_GRABBER}, /* Syntek STK1160 «EasyCap» */
	{0xeb1a, 0x0000, UH_USB_GRABBER}, /* Empia em28xx capture sticks */
	{0x0bda, 0x5830, UH_USB_THERMAL}, /* InfiRay P2 / Topdon TC001 (Realtek bridge) */
	{0x0bda, 0x5840, UH_USB_THERMAL}, /* InfiRay P2 Pro */
	{0x2bdf, 0x0000, UH_USB_THERMAL}, /* HIKMICRO */
	{0x1e4e, 0x0100, UH_USB_THERMAL}, /* GroupGets PureThermal (FLIR Lepton) */
	{0x09cb, 0x0000, UH_USB_THERMAL}, /* FLIR */
	{0x3474, 0x0000, UH_USB_THERMAL}, /* Raptor / InfiRay modules */
	{0x32c9, 0x2004, UH_USB_THERMAL}, /* «ircam-composite»: the owner's core, MJPG 640x512 at 50 fps only */
};

/* Full analogue pictures (PAL / NTSC). */
static int analog_size(uint32_t w, uint32_t h)
{
	return (w == 720 || w == 704) && (h == 576 || h == 480);
}

/* Sizes thermal cores have (and the same with their temperature rows stacked under the picture). */
static int thermal_size(uint32_t w, uint32_t h)
{
	static const uint32_t S[][2] = {{160, 120}, {256, 192}, {256, 384}, {256, 392}, {384, 288}, {384, 576},
		{640, 512}, {640, 1024}, {80, 60}, {160, 240}};
	for (size_t i = 0; i < sizeof(S) / sizeof(S[0]); i++)
		if (S[i][0] == w && S[i][1] == h)
			return 1;
	return 0;
}

static int raw_rank(uint32_t f)
{
	switch (f) {
	case UH_FCC_YUYV: return 5;
	case UH_FCC_NV12: return 4;
	case UH_FCC_UYVY: return 3;
	case UH_FCC_Y16: return 2;
	case UH_FCC_GREY: return 1;
	default: return 0;
	}
}

static int known_kind(uint16_t vid, uint16_t pid)
{
	for (size_t i = 0; i < sizeof(KNOWN) / sizeof(KNOWN[0]); i++)
		if (KNOWN[i].vid == vid && (!KNOWN[i].pid || KNOWN[i].pid == pid))
			return KNOWN[i].kind;
	return 0;
}

static int name_has(const char *card, const char *what)
{
	char low[sizeof(((UhUsbInfo *)0)->card)];
	size_t i;
	for (i = 0; card[i] && i + 1 < sizeof(low); i++)
		low[i] = (char)(card[i] >= 'A' && card[i] <= 'Z' ? card[i] + 32 : card[i]);
	low[i] = 0;
	return strstr(low, what) != NULL;
}

/* The biggest picture of the raw formats (raw 1) or of MJPG (raw 0); w = 0: none. */
static UhUsbSize biggest(const UhUsbInfo *in, int raw)
{
	UhUsbSize z = {0, 0, 0};
	for (int f = 0; f < in->nformats; f++) {
		const UhUsbFormat *fm = &in->formats[f];
		if (raw ? !raw_rank(fm->fourcc) : fm->fourcc != UH_FCC_MJPG)
			continue;
		for (int s = 0; s < fm->nsizes; s++)
			if ((uint64_t)fm->sizes[s].w * fm->sizes[s].h > (uint64_t)z.w * z.h)
				z = fm->sizes[s];
	}
	return z;
}

static int guess_kind(const UhUsbInfo *in)
{
	int kind = known_kind(in->vid, in->pid);
	UhUsbSize big;
	if (kind)
		return kind;
	if (name_has(in->card, "thermal") || name_has(in->card, "infiray") || name_has(in->card, "topdon") ||
	    name_has(in->card, "hikmicro") || name_has(in->card, "purethermal") || name_has(in->card, "lepton") ||
	    name_has(in->card, "ircam"))
		return UH_USB_THERMAL;
	if (name_has(in->card, "macrosilicon") || name_has(in->card, "easycap") || name_has(in->card, "av to usb") ||
	    name_has(in->card, "usb2.0 pc camera"))
		return UH_USB_GRABBER;
	for (int f = 0; f < in->nformats; f++)
		if (in->formats[f].fourcc == UH_FCC_Y16)
			return UH_USB_THERMAL;
	big = biggest(in, 1);
	if (!big.w) { /* no raw picture: by the biggest MJPG one alone (a webcam has the small ones too) */
		big = biggest(in, 0);
		return thermal_size(big.w, big.h) ? UH_USB_THERMAL
			: (analog_size(big.w, big.h) ? UH_USB_GRABBER : UH_USB_CAMERA);
	}
	/* a card first: its smaller sizes (384x288, 160x120) are also thermal cores' */
	if (analog_size(big.w, big.h))
		return UH_USB_GRABBER;
	for (int f = 0; f < in->nformats; f++)
		for (int s = 0; raw_rank(in->formats[f].fourcc) && s < in->formats[f].nsizes; s++) {
			const UhUsbSize *z = &in->formats[f].sizes[s];
			/* 160x120 is every webcam's smallest: it tells something only as the biggest */
			if (thermal_size(z->w, z->h) && ((z->w != 160 || z->h != 120) || (big.w == 160 && big.h == 120)))
				return UH_USB_THERMAL;
		}
	return UH_USB_CAMERA;
}

int uh_usb_pick(const UhUsbSeen *d, int n, const char *want)
{
	int chosen = -1, first_ok = -1;
	for (int i = 0; i < n; i++) {
		if (d[i].supported && first_ok < 0)
			first_ok = i;
		if (want && want[0] && !strcmp(want, d[i].id) && (chosen < 0 || (d[i].supported && !d[chosen].supported)))
			chosen = i;
	}
	return chosen >= 0 ? chosen : (first_ok >= 0 ? first_ok : (n > 0 ? 0 : -1));
}

/* A thermal core's frame may be its picture with its temperature rows under it (InfiRay P2: 256x384 = 256x192
 * picture + 192 rows of data; some add 4 header rows: 256x392). The picture's own rows, else h. */
static uint32_t picture_rows(uint32_t w, uint32_t h)
{
	const uint32_t cand[2] = {w * 3 / 4, w * 4 / 5};
	for (int i = 0; i < 2; i++)
		if (cand[i] && h >= 2 * cand[i] && h <= 2 * cand[i] + 8)
			return cand[i];
	return h;
}

uint32_t uh_usb_image_rows(int kind, uint32_t w, uint32_t h)
{
	return kind == UH_USB_THERMAL ? picture_rows(w, h) : h;
}

/* No raw format we take: the MJPG size the CPU carries best. The biggest one up to UH_USB_MJPG_FULL_PX; only bigger
 * ones = the smallest of them, decoded at half its size. Slow sizes (under 10 pictures a second) only when there is
 * nothing faster. */
static void choose_mjpg(const UhUsbInfo *in, UhUsbChoice *out)
{
	for (int slow = 0; slow < 2 && !out->fourcc; slow++)
		for (int f = 0; f < in->nformats; f++)
			for (int s = 0; in->formats[f].fourcc == UH_FCC_MJPG && s < in->formats[f].nsizes; s++) {
				const UhUsbSize *z = &in->formats[f].sizes[s];
				uint32_t px = z->w * z->h, best = out->w * out->h;
				int full = px <= UH_USB_MJPG_FULL_PX;
				if (z->w < 64 || z->h < 48 || z->w > 1920 || z->h > 1088 || (!slow && z->fps && z->fps < 10))
					continue;
				if (out->fourcc && (full ? !out->half && px <= best : !out->half || px >= best))
					continue;
				out->fourcc = UH_FCC_MJPG;
				out->w = z->w;
				out->h = z->h;
				out->fps = z->fps;
				out->half = !full;
			}
}

void uh_usb_formats_text(const UhUsbInfo *in, char *buf, size_t n)
{
	size_t len = 0;
	if (!n)
		return;
	buf[0] = 0;
	for (int f = 0; f < in->nformats; f++) {
		const UhUsbFormat *fm = &in->formats[f];
		for (int s = -1; s < fm->nsizes; s++) {
			char word[32];
			size_t add;
			if (s < 0)
				snprintf(word, sizeof(word), "%s%c%c%c%c", f ? "; " : "", (char)(fm->fourcc & 255u),
					(char)((fm->fourcc >> 8) & 255u), (char)((fm->fourcc >> 16) & 255u),
					(char)((fm->fourcc >> 24) & 255u));
			else
				snprintf(word, sizeof(word), " %ux%u@%u", (unsigned)fm->sizes[s].w % 100000u,
					(unsigned)fm->sizes[s].h % 100000u, (unsigned)fm->sizes[s].fps % 1000u);
			add = strlen(word);
			if (len + add >= n)
				return;
			memcpy(buf + len, word, add + 1);
			len += add;
		}
	}
}

void uh_usb_classify(const UhUsbInfo *in, UhUsbChoice *out)
{
	uint32_t max_w, max_h;
	int best_rank = 0;
	int any_mjpg = 0, any_h264 = 0;
	memset(out, 0, sizeof(*out));
	out->kind = guess_kind(in);
	if (out->kind == UH_USB_GRABBER) {
		max_w = 720;
		max_h = 576;
	} else if (out->kind == UH_USB_THERMAL) {
		max_w = 1280;
		max_h = 1024;
	} else {
		max_w = 1280;
		max_h = 720;
	}
	for (int f = 0; f < in->nformats; f++) {
		const UhUsbFormat *fm = &in->formats[f];
		int rank = raw_rank(fm->fourcc);
		any_mjpg |= fm->fourcc == UH_FCC_MJPG;
		any_h264 |= fm->fourcc == UH_FCC_H264;
		if (!rank)
			continue;
		/* A digital thermal camera's own picture (its palette, its contrast) before its raw Y16. */
		for (int pass = 0; pass < 2; pass++) {
			for (int s = 0; s < fm->nsizes; s++) {
				const UhUsbSize *z = &fm->sizes[s];
				uint32_t px = z->w * z->h, best_px = out->w * out->h;
				int fast = !z->fps || z->fps >= 20 || out->kind != UH_USB_CAMERA;
				if (z->w > max_w || z->h > max_h || z->w < 64 || z->h < 48)
					continue;
				if (pass == 0 && !fast)
					continue; /* a webcam's big size at 5 fps: only when nothing faster */
				if (rank > best_rank || (rank == best_rank && px > best_px)) {
					best_rank = rank;
					out->fourcc = fm->fourcc;
					out->w = z->w;
					out->h = z->h;
					out->fps = z->fps;
				}
			}
			if (out->fourcc == fm->fourcc)
				break;
		}
	}
	if (!out->fourcc)
		choose_mjpg(in, out);
	if (!out->fourcc) {
		snprintf(out->reason, sizeof(out->reason), "%s", any_mjpg ? "mjpeg" : (any_h264 ? "h264" : "format"));
		return;
	}
	out->supported = 1;
	if (!out->fps || out->fps > 30)
		out->fps = 30;
	out->image_h = uh_usb_image_rows(out->kind, out->w, out->h);
	/* (the bands are cut by the hardware scaler, which takes YUYV: a grabber's MJPG goes whole) */
	out->crop_bands = out->kind == UH_USB_GRABBER && out->fourcc != UH_FCC_MJPG;
}

const char *uh_usb_kind_name(int kind)
{
	switch (kind) {
	case UH_USB_GRABBER: return "grabber";
	case UH_USB_THERMAL: return "thermal";
	default: return "camera";
	}
}

/* ── The second stream's quality ─────────────────────────────────────────────────────────────────────────── */
/* «Мінімум / Баланс / Максимум» for an analogue 720x576 picture (owner's numbers); other sizes scaled by pixels. */
static const uint32_t PRESET_KBPS[4] = {400, 150, 400, 1000};
static const uint32_t PRESET_FPS[4] = {25, 10, 25, 25};
#define REF_PX (720u * 576u)

static uint32_t scaled(uint32_t kbps, uint32_t px)
{
	uint64_t pct = (uint64_t)px * 100u / REF_PX;
	if (pct < 35)
		pct = 35;
	if (pct > 160)
		pct = 160;
	kbps = (uint32_t)(kbps * pct / 100u);
	return kbps < 64 ? 64 : kbps;
}

#define LADDER_HALF_BELOW 600 /* a step under this: a big picture (≥640 wide) halved, the frames kept */
#define LADDER_FEW_FPS_BELOW 200 /* …and under this at most LADDER_FEW_FPS frames */
#define LADDER_FEW_FPS 15

/* A very bad link, or no station: the main video keeps (nearly) all of it, camera 2 still moves. The picture's size stays
 * the one of the step above, so the encoder is not opened anew on the way out of it. */
static void crawl(UhUsbStream *out)
{
	if (out->fps > UH_USB_CRAWL_FPS)
		out->fps = UH_USB_CRAWL_FPS;
	if (out->kbps > UH_USB_CRAWL_KBPS)
		out->kbps = UH_USB_CRAWL_KBPS;
}

static void halve(uint32_t src_w, uint32_t src_h, UhUsbStream *out)
{
	out->w = (src_w / 2) & ~15u;
	out->h = (src_h / 2) & ~1u;
}

void uh_usb_stream_params(int preset, int level, uint32_t src_w, uint32_t src_h, uint32_t src_fps, int can_scale,
	UhUsbStream *out)
{
	uint32_t fps, kbps;
	int big = can_scale && src_w >= 640;
	if (preset == UH_USB_PRESET_STEP) {
		/* a step with no bitrate given: uh_usb_stream_params_lim gives it */
		uh_usb_stream_params_lim(preset, UH_USB_STEP_KBPS_DEFAULT, level, 0, 0, src_w, src_h, src_fps, can_scale, out);
		return;
	}
	if (preset < UH_USB_PRESET_AUTO || preset > UH_USB_PRESET_LAST)
		preset = UH_USB_PRESET_AUTO;
	if (level < 0)
		level = 0;
	if (level > UH_USB_LEVEL_TOP)
		level = UH_USB_LEVEL_TOP;
	if (!src_fps || src_fps > 30)
		src_fps = 25;
	memset(out, 0, sizeof(*out));
	out->w = src_w & ~15u;
	out->h = src_h & ~1u;
	if (preset == UH_USB_PRESET_MIN && big)
		halve(src_w, src_h, out);
	kbps = scaled(PRESET_KBPS[preset], out->w * out->h);
	fps = PRESET_FPS[preset];
	if (preset == UH_USB_PRESET_AUTO)
		fps = src_fps; /* «Авто» of the second camera (owner 2026-12-16): smooth frames first, often a thermal */
	if (preset == UH_USB_PRESET_AUTO && level == 2) {
		kbps /= 2; /* first the bitrate… */
	} else if (preset == UH_USB_PRESET_AUTO && level < 2) {
		kbps /= 4; /* …then a smaller picture, the frames kept (owner: smooth over sharp) */
		if (big)
			halve(src_w, src_h, out);
	}
	out->fps = fps < src_fps ? fps : src_fps;
	out->kbps = kbps < 64 ? 64 : kbps;
	if (level == 0)
		crawl(out);
}

static uint32_t clamp_kbps(uint32_t k)
{
	return k < UH_USB_AUTO_KBPS_MIN ? UH_USB_AUTO_KBPS_MIN : (k > UH_USB_AUTO_KBPS_MAX ? UH_USB_AUTO_KBPS_MAX : k);
}

void uh_usb_stream_params_lim(int preset, uint32_t step_kbps, int level, uint32_t amin, uint32_t amax, uint32_t src_w,
	uint32_t src_h, uint32_t src_fps, int can_scale, UhUsbStream *out)
{
	uint32_t kbps;
	int big = can_scale && src_w >= 640;
	int step = preset == UH_USB_PRESET_STEP;
	if (!step && (preset != UH_USB_PRESET_AUTO || !amax)) {
		uh_usb_stream_params(preset, level, src_w, src_h, src_fps, can_scale, out);
		return;
	}
	if (level < 0)
		level = 0;
	if (level > UH_USB_LEVEL_TOP)
		level = UH_USB_LEVEL_TOP;
	if (!src_fps || src_fps > 30)
		src_fps = 25;
	memset(out, 0, sizeof(*out));
	out->w = src_w & ~15u;
	out->h = src_h & ~1u;
	if (step) {
		/* a step: its bitrate as it is, this device's own frames (a thermal core's 9 or 25), the picture halved only
		 * on the low steps; the link level touches it only at 0 */
		kbps = clamp_kbps(step_kbps ? step_kbps : UH_USB_STEP_KBPS_DEFAULT);
		if (kbps < LADDER_HALF_BELOW && big)
			halve(src_w, src_h, out);
	} else {
		amax = clamp_kbps(amax);
		if (amin > amax)
			amin = amax;
		kbps = level >= UH_USB_LEVEL_TOP ? amax : (level == 2 ? amax / 2 : amax / 4); /* first the bitrate… */
		kbps = clamp_kbps(kbps < amin ? amin : kbps);
		if (big && (level < 2 || kbps < LADDER_HALF_BELOW))
			halve(src_w, src_h, out); /* …then a smaller picture, the frames kept (owner: smooth over sharp) */
	}
	out->fps = kbps < LADDER_FEW_FPS_BELOW && src_fps > LADDER_FEW_FPS ? LADDER_FEW_FPS : src_fps;
	out->kbps = kbps;
	if (level == 0)
		crawl(out);
}

void uh_usb_stream_cap(int preset, uint32_t cap, UhUsbStream *s)
{
	if (!cap || preset != UH_USB_PRESET_AUTO || cap >= s->kbps)
		return;
	s->kbps = clamp_kbps(cap);
	if (s->kbps <= UH_USB_CRAWL_KBPS && s->fps > UH_USB_CRAWL_FPS)
		s->fps = UH_USB_CRAWL_FPS;
	else if (s->kbps < LADDER_FEW_FPS_BELOW && s->fps > LADDER_FEW_FPS)
		s->fps = LADDER_FEW_FPS;
}

#define NEED_KBPS_LEAST 350 /* the smallest thermal picture has its details too */
uint32_t uh_usb_stream_full(int preset, uint32_t step_kbps, uint32_t amin, uint32_t amax, uint32_t src_w, uint32_t src_h,
	uint32_t src_fps)
{
	UhUsbStream q;
	uint32_t need;
	uh_usb_stream_params_lim(preset, step_kbps, UH_USB_LEVEL_TOP, amin, amax, src_w, src_h, src_fps, 0, &q);
	if (preset != UH_USB_PRESET_AUTO || !src_w || !src_h)
		return q.kbps;
	if (!src_fps || src_fps > 30)
		src_fps = 25;
	need = (uint32_t)((uint64_t)src_w * src_h * src_fps * 3 / 10 / 1024); /* 0.3 bit a pixel: H.265 gains little over it */
	if (need < NEED_KBPS_LEAST)
		need = NEED_KBPS_LEAST;
	if (need < amin)
		need = amin;
	return q.kbps < need ? q.kbps : need;
}

int uh_usb_preset_parse(const char *v, uint32_t *kbps)
{
	static const char *N[] = {"auto", "min", "bal", "max"};
	char *end = NULL;
	unsigned long k;
	for (int i = 0; i < 4; i++)
		if (v && !strcmp(v, N[i]))
			return i;
	if (!v || v[0] != 'k' || v[1] < '1' || v[1] > '9')
		return -1;
	k = strtoul(v + 1, &end, 10);
	if (*end || k < UH_USB_AUTO_KBPS_MIN || k > UH_USB_AUTO_KBPS_MAX)
		return -1;
	if (kbps)
		*kbps = (uint32_t)k;
	return UH_USB_PRESET_STEP;
}

const char *uh_usb_preset_name(int preset, uint32_t kbps, char *buf, size_t n)
{
	static const char *N[] = {"auto", "min", "bal", "max"};
	if (preset == UH_USB_PRESET_STEP && buf && n) {
		snprintf(buf, n, "k%u", (unsigned)clamp_kbps(kbps ? kbps : UH_USB_STEP_KBPS_DEFAULT));
		return buf;
	}
	return preset >= 0 && preset < UH_USB_PRESET_STEP ? N[preset] : "auto";
}

/* ── Y16 → 8 bit ─────────────────────────────────────────────────────────────────────────────────────────── */
void uh_usb_y16_to_y8(const uint16_t *src, uint32_t w, uint32_t h, uint32_t stride_px, uint8_t *dst,
	uint32_t dstride, uint32_t *lo, uint32_t *hi)
{
	uint32_t mn = 0xFFFF, mx = 0, hist[256], n = 0, a = 0, b = 0, want_lo, want_hi, span;
	if (!w || !h)
		return;
	for (uint32_t y = 0; y < h; y += 4)
		for (uint32_t x = 0; x < w; x += 4) {
			uint32_t v = src[(size_t)y * stride_px + x];
			if (v < mn)
				mn = v;
			if (v > mx)
				mx = v;
		}
	memset(hist, 0, sizeof(hist));
	span = mx > mn ? mx - mn : 1;
	for (uint32_t y = 0; y < h; y += 4)
		for (uint32_t x = 0; x < w; x += 4) {
			hist[(uint64_t)(src[(size_t)y * stride_px + x] - mn) * 255u / span]++;
			n++;
		}
	for (uint32_t i = 0, acc = 0; i < 256; i++) {
		acc += hist[i];
		if (acc * 50u <= n) /* 2 % */
			a = i;
		if (acc * 50u < n * 49u) /* 98 % */
			b = i + 1;
	}
	want_lo = mn + a * span / 255u;
	want_hi = mn + (b > 255 ? 255 : b) * span / 255u;
	if (want_hi <= want_lo)
		want_hi = want_lo + 1;
	if (*hi == 0 || *hi <= *lo) {
		*lo = want_lo;
		*hi = want_hi;
	} else { /* smoothly: a hot object coming in does not make the picture jump */
		*lo = (*lo * 7u + want_lo) / 8u;
		*hi = (*hi * 7u + want_hi + 7u) / 8u;
		if (*hi <= *lo)
			*hi = *lo + 1;
	}
	for (uint32_t y = 0; y < h; y++) {
		const uint16_t *s = src + (size_t)y * stride_px;
		uint8_t *d = dst + (size_t)y * dstride;
		uint32_t l = *lo, r = *hi - *lo;
		for (uint32_t x = 0; x < w; x++) {
			uint32_t v = s[x];
			uint32_t o = v <= l ? 0 : (v - l >= r ? 219u : (v - l) * 219u / r);
			d[x] = (uint8_t)(16u + o);
		}
	}
}

int uh_usb_key_due(uint32_t open_fps, uint32_t want_fps, uint64_t since_us)
{
	return want_fps && open_fps > want_fps * (UH_USB_KEY_US / 1000000u) && since_us >= UH_USB_KEY_US;
}

uint32_t uh_usb_enc_kbps(uint32_t want_kbps, uint32_t open_fps, uint32_t want_fps)
{
	uint64_t period = UH_USB_KEY_US / 1000000u, pictures;

	if (!want_fps || open_fps <= want_fps)
		return want_kbps;
	if (want_kbps > UH_USB_CRAWL_KBPS || !uh_usb_key_due(open_fps, want_fps, UH_USB_KEY_US))
		return (uint32_t)((uint64_t)want_kbps * open_fps / want_fps);
	/* what goes out in one period, in ordinary pictures: one whole and the rest */
	pictures = (uint64_t)want_fps * period + UH_USB_KEY_WEIGHT - 1;
	return (uint32_t)((uint64_t)want_kbps * (open_fps + UH_USB_KEY_WEIGHT - 1) * period / pictures);
}

int uh_usb_rate_step(uint32_t have, uint32_t need, uint64_t since_us, uint64_t gap_us)
{
	if (!have)
		return need != 0;
	if (need < have)
		return (uint64_t)(have - need) * 100 >= (uint64_t)have * UH_USB_RATE_DOWN_PCT;
	return since_us >= gap_us && (uint64_t)(need - have) * 100 >= (uint64_t)have * UH_USB_RATE_UP_PCT;
}

int uh_usb_pace(UhUsbPace *p, uint64_t pts, uint32_t want_fps)
{
	uint32_t period, slack;

	if (!p->last || pts < p->last || pts - p->last > 1000000u) { /* the first one, a silence, a clock set back */
		p->due = pts;
	} else {
		uint32_t gap = (uint32_t)(pts - p->last);
		p->gap = p->gap ? (p->gap * 7u + gap) / 8u : gap;
	}
	p->last = pts;
	if (!want_fps)
		return 1;
	period = 1000000u / want_fps;
	slack = p->gap / 2u < period / 2u ? p->gap / 2u : period / 2u;
	if (pts + slack < p->due)
		return 0;
	/* on the schedule; behind it by more than one (the device gives fewer than wanted): from this picture on */
	p->due = pts > p->due + period ? pts + period : p->due + period;
	return 1;
}
