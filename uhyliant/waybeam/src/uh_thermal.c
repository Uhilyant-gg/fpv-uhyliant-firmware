/*
 * FPV Uhyliant: the USB (thermal) camera as its own H.265 stream — see include/uh_thermal.h.
 *
 * Threads: uh_pip's worker opens/feeds/closes the encoder (uh_thermal_open/push/close); one sender thread takes the
 * encoded pictures (MI_VENC_GetStream on UH_THERMAL_CHN) and sends them as RTP on the video's socket. The video
 * output pointer is swapped under g_out_lock (pipeline stop takes it away before the socket goes).
 */
#include "uh_thermal.h"

#include "h26x_util.h"
#include "hevc_rtp.h"
#include "output_socket.h"
#include "rtp_packetizer.h"
#include "star6e.h"
#include "star6e_output.h"
#include "uh_usbdev.h"

#include <arm_neon.h>
#include <dlfcn.h>
#include <errno.h>
#include <linux/videodev2.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>

/* Waybeam's static channel helpers, exported for us by apply.py (star6e_pipeline.c). */
int uh_star6e_venc_start(uint32_t w, uint32_t h, uint32_t kbps, uint32_t fps, uint32_t gop, MI_VENC_CHN *chn);
void uh_star6e_venc_stop(MI_VENC_CHN chn);


/* ── MI_SYS input buffers (layout as Waybeam's star6e_framing_stab.c, verified on Star6E) ─────────────────── */
typedef struct {
	MI_U16 x, y, w, h;
} ThRect;
typedef struct {
	int eTileMode, ePixelFormat, eCompressMode, eFrameScanMode, eFieldType, ePhylayoutType;
	MI_U16 u16Width, u16Height;
	void *pVirAddr[3];
	MI_U64 phyAddr[3];
	MI_U32 u32Stride[3];
	MI_U32 u32BufSize;
	MI_U16 u16RingBufStartLine, u16RingBufRealTotalHeight;
	struct { int eType; union { MI_U32 u32GlobalGradient; } uIspInfo; } stFrameIspInfo;
	ThRect stContentCropWindow;
} ThFrameData;
typedef struct {
	MI_U64 u64Pts, u64SidebandMsg;
	int eBufType;
	MI_BOOL bEndOfStream, bUsrBuf;
	MI_U32 u32SequenceNumber;
	MI_BOOL bDrop;
	union { ThFrameData stFrameData; MI_U8 reserved_union[512]; };
	MI_U8 u8CusFlag;
} ThBufInfo;
typedef struct {
	MI_U16 u16BufHAlignment, u16BufVAlignment, u16BufChromaAlignment;
	MI_BOOL bClearPadding;
} ThFrameExtra;
typedef struct {
	int eBufType;
	MI_U32 u32Flags;
	MI_U64 u64TargetPts;
	union {
		struct {
			MI_U16 u16Width, u16Height;
			int eFrameScanMode, eFormat;
			ThFrameExtra stFrameBufExtraConf;
			int eCompressMode;
		} stFrameCfg;
		struct { MI_U32 u32Size; } stRawCfg;
	};
	MI_U8 u8CusFlag;
} ThBufConf;
#define TH_BUFDATA_FRAME 1

typedef MI_S32 (*in_get_fn)(MI_SYS_ChnPort_t *, ThBufConf *, ThBufInfo *, MI_S32 *, MI_S32);
typedef MI_S32 (*in_put_fn)(MI_S32, ThBufInfo *, MI_BOOL);
typedef MI_S32 (*flush_fn)(void *, MI_U32);

static in_get_fn g_in_get;
static in_put_fn g_in_put;
static flush_fn g_flush;

/* ── DIVP: the SoC's memory-to-memory scaler (crop + YUYV → NV12 in hardware, straight into the encoder's buffer) ── */
typedef struct { /* MI_DIVP_DirectBuf_t (the pixel format first: real SSC30KQ 2026-12-16) */
	int ePixelFormat;
	MI_U32 u32Width, u32Height;
	MI_U32 u32Stride[3];
	MI_U64 phyAddr[3];
} ThDirectBuf;
typedef MI_S32 (*stretch_fn)(ThDirectBuf *, ThRect *, ThDirectBuf *);
typedef MI_S32 (*mma_alloc_fn)(MI_U8 *, MI_U32, MI_U64 *);
typedef MI_S32 (*mma_free_fn)(MI_U64);
typedef MI_S32 (*mmap_fn)(MI_U64, MI_U32, void **, MI_BOOL);
typedef MI_S32 (*munmap_fn)(void *, MI_U32);
static stretch_fn g_stretch;
static mma_alloc_fn g_mma_alloc;
static mma_free_fn g_mma_free;
static mmap_fn g_mmap;
static munmap_fn g_munmap;
/* Test day: the CPU's own NEON move (no DIVP) when this file exists. */
#define UH_THERMAL_NO_DIVP_FLAG "/etc/uhthermal-nodivp"
static int g_divp;            /* 1 = DIVP path, 0 = NEON */
static MI_U64 g_src_phy;      /* the grabber picture's copy, in MMA (DIVP reads physical memory) */
static void *g_src_va;
static uint32_t g_src_size, g_src_stride;
static uint32_t g_src_w, g_src_h;

/* ── State ──────────────────────────────────────────────────────────────────────────────────────────────────── */
static pthread_mutex_t g_out_lock = PTHREAD_MUTEX_INITIALIZER;
static const Star6eOutput *g_out;     /* under g_out_lock */
static uint16_t g_max_payload = 1200;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER; /* stats */
static int g_open;
static MI_VENC_CHN g_chn = UH_THERMAL_CHN;
static MI_SYS_ChnPort_t g_port;
static uint32_t g_w, g_h, g_fps, g_kbps;   /* the encoder's picture, frames and bitrate as opened/set */
/* What the station's preset and the link want now (uh_thermal_quality): pictures a second, bitrate, a pause. */
static uint32_t g_want_fps, g_want_kbps;
static int g_paused, g_was_paused;
static uint64_t g_key_at;           /* when a whole picture last went out or was asked for (sender and worker: atomic) */
static UhUsbPace g_pace;            /* which of the device's pictures go on */
static uint64_t g_rate_at;          /* the encoder's bitrate was last raised only because fewer pictures come */
static uint32_t g_rate_want;        /* …and the wanted bitrate it was set for */
static uint32_t g_y16_lo, g_y16_hi;          /* Y16 auto contrast, carried between pictures */
/* Its own socket and port (never the main video's: an older station would take its packets for the video). */
static int g_sock4 = -1, g_sock6 = -1;
static volatile int g_pdelta = 1;
static pthread_t g_sender;
static volatile int g_send_run;
static RtpPacketizerState g_rtp;
static UhThermalStats g_stats;
static uint64_t g_cnt_from, g_cnt_bytes, g_cnt_cpu_us;
static uint32_t g_cnt_frames, g_cnt_pushed;

static uint64_t now_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static uint64_t thread_cpu_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

void uh_thermal_set_output(const void *video_output, uint16_t max_payload)
{
	pthread_mutex_lock(&g_out_lock);
	g_out = (const Star6eOutput *)video_output;
	if (max_payload >= 400 && max_payload <= RTP_BUFFER_MAX)
		g_max_payload = max_payload;
	pthread_mutex_unlock(&g_out_lock);
}

void uh_thermal_set_port_delta(int delta)
{
	g_pdelta = delta ? delta : 1;
}

/* ── RTP out: its own socket, to the video's address at the video's port + g_pdelta ──────────────────────────── */
typedef struct {
	int fd;
	struct sockaddr_storage dst;
	socklen_t dst_len;
	size_t bytes;
} Target;

static int send_parts(const uint8_t *header, size_t header_len, const uint8_t *p1, size_t p1_len, const uint8_t *p2,
	size_t p2_len, void *opaque)
{
	Target *t = opaque;
	t->bytes += header_len + p1_len + p2_len;
	return output_socket_send_parts(t->fd, &t->dst, t->dst_len, 0, header, header_len, p1, p1_len, p2, p2_len);
}

/* The second stream gives way on the camera's own network queue (owner 2026-12-16: the telemetry and the controls
 * first, the main video next, this stream last): pfifo_fast band 2 (priority 1, «filler»), DSCP 8 «CS1» on the wire.
 * The agent's socket is band 0 (EF), the main video band 1. A refused option changes nothing else. */
#ifndef IPV6_TCLASS
#define IPV6_TCLASS 67 /* Linux's value: some libc headers name it only with _GNU_SOURCE */
#endif
static int low_priority(int fd)
{
	int tos = 0x20, prio = 1;
	if (fd < 0)
		return fd;
	setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
	setsockopt(fd, IPPROTO_IPV6, IPV6_TCLASS, &tos, sizeof(tos));
	setsockopt(fd, SOL_SOCKET, SO_PRIORITY, &prio, sizeof(prio));
	return fd;
}

/* Where the video goes now: 0 = known (no shared-memory output, a destination set). */
static int target_now(Target *t, size_t *max_payload)
{
	int ok = -1;
	pthread_mutex_lock(&g_out_lock);
	if (g_out) {
		for (int tries = 0; tries < 4 && ok; tries++) {
			uint32_t gen = __atomic_load_n(&g_out->transport_gen, __ATOMIC_ACQUIRE);
			if (gen & 1)
				continue;
			if (g_out->socket_handle < 0 || g_out->ring || g_out->frame_ring || g_out->dst_len == 0)
				break;
			memcpy(&t->dst, &g_out->dst, sizeof(t->dst));
			t->dst_len = g_out->dst_len;
			if (__atomic_load_n(&g_out->transport_gen, __ATOMIC_ACQUIRE) == gen)
				ok = 0;
		}
	}
	*max_payload = g_max_payload;
	pthread_mutex_unlock(&g_out_lock);
	if (ok)
		return ok;
	/* the same address (LAN, IPv6, WireGuard, the station's public address: every path the video takes, switched
	 * together with it), the next port: the station listens there for this stream only */
	if (t->dst.ss_family == AF_INET) {
		struct sockaddr_in *a = (struct sockaddr_in *)&t->dst;
		a->sin_port = htons((uint16_t)(ntohs(a->sin_port) + g_pdelta));
		if (g_sock4 < 0)
			g_sock4 = low_priority(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
		t->fd = g_sock4;
	} else if (t->dst.ss_family == AF_INET6) {
		struct sockaddr_in6 a6;
		memcpy(&a6, &t->dst, sizeof(a6));
		a6.sin6_port = htons((uint16_t)(ntohs(a6.sin6_port) + g_pdelta));
		memcpy(&t->dst, &a6, sizeof(a6));
		if (g_sock6 < 0)
			g_sock6 = low_priority(socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0));
		t->fd = g_sock6;
	} else {
		return -1;
	}
	return t->fd >= 0 ? 0 : -1;
}

/* Test day: the stream as it is encoded into /tmp/uhthermal.h265 (Annex B, ≤ 2 MB) while /tmp/uhthermal-dump exists. */
static void dump_nal(const uint8_t *nal, size_t len)
{
	static FILE *f;
	static size_t written;
	static uint64_t checked;
	uint64_t now = now_us();
	if (now - checked > 1000000u) {
		checked = now;
		if (access("/tmp/uhthermal-dump", F_OK) != 0) {
			if (f)
				fclose(f);
			f = NULL;
			written = 0;
		} else if (!f && !written) {
			f = fopen("/tmp/uhthermal.h265", "wb");
		}
	}
	if (!f)
		return;
	if (written + len + 4 > 2u << 20) {
		fclose(f);
		f = NULL;
		written = 1;
		return;
	}
	fwrite("\0\0\0\1", 1, 4, f);
	fwrite(nal, 1, len, f);
	written += len + 4;
}

static void send_stream(const MI_VENC_Stream_t *stream, Target *t, size_t max_payload)
{
	for (unsigned int i = 0; i < stream->count; ++i) {
		const MI_VENC_Pack_t *pack = &stream->packet[i];
		unsigned int nal_count = pack->packNum > 0 ? (unsigned int)pack->packNum : 1;
		if (!pack->data)
			continue;
		for (unsigned int k = 0; k < nal_count; ++k) {
			const uint8_t *data, *nal;
			size_t length, nal_len;
			if (pack->packNum > 0) {
				MI_U32 off = pack->packetInfo[k].offset, len = pack->packetInfo[k].length;
				if (len == 0 || off >= pack->length || len > pack->length - off)
					continue;
				data = pack->data + off;
				length = len;
			} else {
				if (pack->length <= pack->offset)
					continue;
				data = pack->data + pack->offset;
				length = pack->length - pack->offset;
			}
			nal = data;
			nal_len = length;
			h26x_util_strip_start_code(&nal, &nal_len);
			if (!nal_len)
				continue;
			int last = i == stream->count - 1 && (pack->packNum == 0 || k == nal_count - 1);
			dump_nal(nal, nal_len);
			if (((nal[0] >> 1) & 0x3F) >= 16 && ((nal[0] >> 1) & 0x3F) <= 21) /* IRAP: a whole picture */
				__atomic_store_n(&g_key_at, now_us(), __ATOMIC_RELAXED);
			(void)hevc_rtp_send_nal(nal, nal_len, &g_rtp, send_parts, t, last, max_payload, NULL);
		}
	}
}

static void *sender(void *arg)
{
	(void)arg;
	int fd = MI_VENC_GetFd(g_chn);
	while (g_send_run) {
		MI_VENC_Stat_t stat;
		MI_VENC_Stream_t stream;
		Target t;
		size_t max_payload;

		if (fd >= 0) {
			fd_set rf;
			struct timeval tv = {0, 100000};
			FD_ZERO(&rf);
			FD_SET(fd, &rf);
			if (select(fd + 1, &rf, NULL, NULL, &tv) <= 0)
				continue;
		} else {
			usleep(5000);
		}
		memset(&stat, 0, sizeof(stat));
		if (MI_VENC_Query(g_chn, &stat) != 0 || stat.curPacks == 0) {
			usleep(2000); /* ready and refused: never a full core on asking again */
			continue;
		}
		memset(&stream, 0, sizeof(stream));
		stream.count = stat.curPacks;
		stream.packet = calloc(stat.curPacks, sizeof(MI_VENC_Pack_t));
		if (!stream.packet) {
			usleep(2000);
			continue;
		}
		memset(&t, 0, sizeof(t));
		if (MI_VENC_GetStream(g_chn, &stream, 0) == 0) {
			if (target_now(&t, &max_payload) == 0) {
				uint64_t pts = stream.count ? stream.packet[0].timestamp : now_us();
				/* the picture's own capture time on the 90-kHz video clock (latency and order at the station) */
				g_rtp.timestamp = (uint32_t)(pts * 9u / 100u);
				send_stream(&stream, &t, max_payload);
			}
			MI_VENC_ReleaseStream(g_chn, &stream);
			pthread_mutex_lock(&g_lock);
			g_cnt_frames++;
			g_cnt_bytes += t.bytes;
			pthread_mutex_unlock(&g_lock);
		}
		free(stream.packet);
	}
	if (fd >= 0)
		MI_VENC_CloseFd(g_chn);
	return NULL;
}

/* ── The encoder ────────────────────────────────────────────────────────────────────────────────────────────── */
static int syms(void)
{
	void *h;
	if (g_in_get && g_in_put)
		return 0;
	h = dlopen("libmi_sys.so", RTLD_LAZY | RTLD_GLOBAL);
	if (!h)
		return -1;
	g_in_get = (in_get_fn)dlsym(h, "MI_SYS_ChnInputPortGetBuf");
	g_in_put = (in_put_fn)dlsym(h, "MI_SYS_ChnInputPortPutBuf");
	g_flush = (flush_fn)dlsym(h, "MI_SYS_FlushInvCache");
	g_mma_alloc = (mma_alloc_fn)dlsym(h, "MI_SYS_MMA_Alloc");
	g_mma_free = (mma_free_fn)dlsym(h, "MI_SYS_MMA_Free");
	g_mmap = (mmap_fn)dlsym(h, "MI_SYS_Mmap");
	g_munmap = (munmap_fn)dlsym(h, "MI_SYS_Munmap");
	{
		void *d = dlopen("libmi_divp.so", RTLD_LAZY | RTLD_GLOBAL);
		g_stretch = d ? (stretch_fn)dlsym(d, "MI_DIVP_StretchBuf") : NULL;
	}
	return g_in_get && g_in_put ? 0 : -1;
}

/* The bitrate the encoder is given: the wanted one, more when fewer pictures than it was opened for come (CBR
 * spreads its bits over the pictures it expects). */
static uint32_t enc_kbps(void)
{
	uint32_t k = g_want_kbps ? g_want_kbps : UH_THERMAL_KBPS_DEFAULT;
	if (g_want_fps && g_fps > g_want_fps)
		k = k * g_fps / g_want_fps;
	return k < UH_THERMAL_KBPS_MIN ? UH_THERMAL_KBPS_MIN : k;
}

static void apply_rate(void)
{
	MI_VENC_ChnAttr_t attr;
	uint32_t k = enc_kbps();
	uint64_t now = now_us();
	if (k == g_kbps)
		return;
	/* only the number of pictures changed: a real step only, and up at most every UH_THERMAL_RATE_GAP_S (uh_usbdev.h:
	 * every new bitrate makes the encoder begin with a whole picture; bench 2.1.49 saw one every 3,5 s). A bitrate the
	 * station or the link asks for is set at once, as ever */
	if (g_rate_want == g_want_kbps &&
	    !uh_usb_rate_step(g_kbps, k, now - g_rate_at, UH_THERMAL_RATE_GAP_S * 1000000ull))
		return;
	if (MI_VENC_GetChnAttr(g_chn, &attr) != 0 || attr.rate.mode != I6_VENC_RATEMODE_H265CBR)
		return;
	attr.rate.h265Cbr.bitrate = k * 1024u;
	if (MI_VENC_SetChnAttr(g_chn, &attr) == 0) {
		fprintf(stderr, "[uh_thermal] bitrate %u -> %u kbit/s (%u fps wanted)\n", g_kbps, k, g_want_fps);
		g_kbps = k;
		g_rate_want = g_want_kbps;
		g_rate_at = now;
	}
}

void uh_thermal_quality(uint32_t kbps, uint32_t fps, int paused)
{
	pthread_mutex_lock(&g_lock);
	g_want_kbps = kbps;
	g_want_fps = fps;
	g_paused = paused;
	pthread_mutex_unlock(&g_lock);
	if (g_open)
		apply_rate();
}

int uh_thermal_can_scale(void)
{
	return syms() == 0 && g_stretch && g_mma_alloc && g_mmap && g_flush && access(UH_THERMAL_NO_DIVP_FLAG, F_OK) != 0;
}

static void divp_close(void)
{
	if (g_src_va && g_munmap)
		g_munmap(g_src_va, g_src_size);
	if (g_src_phy && g_mma_free)
		g_mma_free(g_src_phy);
	g_src_va = NULL;
	g_src_phy = 0;
	g_divp = 0;
}

/* A physically contiguous buffer for one grabber picture (YUYV w x h), mapped cached: the CPU copies the picture in,
 * DIVP reads it. Any refusal: the NEON path. */
static void divp_open(uint32_t w, uint32_t h)
{
	g_divp = 0;
	if (!w || !h || !g_stretch || !g_mma_alloc || !g_mmap || !g_flush || access(UH_THERMAL_NO_DIVP_FLAG, F_OK) == 0)
		return;
	g_src_stride = (w * 2 + 15u) & ~15u;
	g_src_size = (g_src_stride * h + 4095u) & ~4095u;
	if (g_mma_alloc(NULL, g_src_size, &g_src_phy) != 0) {
		g_src_phy = 0;
		fprintf(stderr, "[uh_thermal] no MMA for the DIVP buffer: NEON path\n");
		return;
	}
	if (g_mmap(g_src_phy, g_src_size, &g_src_va, 1) != 0) {
		g_src_va = NULL;
		divp_close();
		return;
	}
	g_src_w = w;
	g_src_h = h;
	g_divp = 1;
}

int uh_thermal_open(uint32_t src_w, uint32_t src_h, uint32_t w, uint32_t h, uint32_t fps, char *err, int errlen)
{
	MI_U32 dev = 0;
	int ret;

	if (g_open)
		return 0;
	if (syms() != 0) {
		snprintf(err, (size_t)errlen, "mi-sys");
		return -1;
	}
	pthread_mutex_lock(&g_out_lock);
	ret = g_out == NULL;
	pthread_mutex_unlock(&g_out_lock);
	if (ret) {
		snprintf(err, (size_t)errlen, "no-output");
		return -1;
	}
	if (fps < 5 || fps > 30)
		fps = 25;
	w &= ~15u;   /* the encoder's own steps */
	h &= ~1u;
	g_fps = fps;
	g_kbps = enc_kbps();
	g_chn = UH_THERMAL_CHN;
	ret = uh_star6e_venc_start(w, h, g_kbps, fps, fps * UH_THERMAL_GOP_S, &g_chn);
	if (ret != 0) {
		fprintf(stderr, "[uh_thermal] encoder channel %d: %d\n", UH_THERMAL_CHN, ret);
		snprintf(err, (size_t)errlen, "venc");
		return -1;
	}
	(void)MI_VENC_GetChnDevid(g_chn, &dev);
	g_port = (MI_SYS_ChnPort_t){ .module = I6_SYS_MOD_VENC, .device = dev, .channel = g_chn, .port = 0 };
	g_w = w;
	g_h = h;
	g_y16_lo = g_y16_hi = 0;
	memset(&g_pace, 0, sizeof(g_pace));
	g_rate_at = now_us();
	g_rate_want = g_want_kbps;
	g_was_paused = 0;
	g_key_at = now_us(); /* an encoder begins with a whole picture */
	divp_open(src_w, src_h);
	memset(&g_rtp, 0, sizeof(g_rtp));
	g_rtp.payload_type = UH_THERMAL_PT;
	g_rtp.seq = (uint16_t)(rand() & 0xFFFF);
	g_rtp.ssrc = ((uint32_t)rand() << 16) ^ (uint32_t)rand() ^ 0x7E3A1C99u;
	pthread_mutex_lock(&g_lock);
	memset(&g_stats, 0, sizeof(g_stats));
	g_cnt_from = now_us();
	g_cnt_frames = g_cnt_pushed = 0;
	g_cnt_bytes = g_cnt_cpu_us = 0;
	pthread_mutex_unlock(&g_lock);
	g_send_run = 1;
	if (pthread_create(&g_sender, NULL, sender, NULL) != 0) {
		g_send_run = 0;
		uh_star6e_venc_stop(g_chn);
		divp_close();
		snprintf(err, (size_t)errlen, "thread");
		return -1;
	}
	g_open = 1;
	fprintf(stderr, "[uh_thermal] own stream: %ux%u (from %ux%u) %u fps %u kbit/s, RTP type %d, port +%d, %s\n", w,
		h, src_w, src_h, fps, g_kbps, UH_THERMAL_PT, g_pdelta, g_divp ? "DIVP crop + NV12" : "CPU NV12");
	return 0;
}

void uh_thermal_close(void)
{
	if (!g_open)
		return;
	MI_VENC_StopRecvPic(g_chn);
	g_send_run = 0;
	pthread_join(g_sender, NULL);
	uh_star6e_venc_stop(g_chn);
	divp_close();
	g_open = 0;
	pthread_mutex_lock(&g_lock);
	memset(&g_stats, 0, sizeof(g_stats));
	pthread_mutex_unlock(&g_lock);
	fprintf(stderr, "[uh_thermal] own stream off\n");
}

int uh_thermal_is_open(void)
{
	return g_open;
}

/* Packed 4:2:2 → NV12, no scaling: Y as it is, the chroma of the even rows (the encoder halves it vertically
 * anyway). NEON, 16 pixels a step; memory-bound (~1 MB a picture). */
static void yuyv_to_nv12(const uint8_t *src, uint32_t sstride, int uyvy, uint8_t *y, uint32_t ystride, uint8_t *uv,
	uint32_t uvstride, uint32_t w, uint32_t h)
{
	for (uint32_t row = 0; row < h; row++) {
		const uint8_t *s = src + (size_t)row * sstride;
		uint8_t *dy = y + (size_t)row * ystride;
		uint8_t *duv = (row & 1) ? NULL : uv + (size_t)(row / 2) * uvstride;
		uint32_t x = 0;
		for (; x + 16 <= w; x += 16) {
			uint8x16x2_t p = vld2q_u8(s + x * 2);
			vst1q_u8(dy + x, uyvy ? p.val[1] : p.val[0]);
			if (duv)
				vst1q_u8(duv + x, uyvy ? p.val[0] : p.val[1]);
		}
		for (; x < w; x += 2) {
			const uint8_t *q = s + x * 2;
			dy[x] = uyvy ? q[1] : q[0];
			dy[x + 1] = uyvy ? q[3] : q[2];
			if (duv) {
				duv[x] = uyvy ? q[0] : q[1];
				duv[x + 1] = uyvy ? q[2] : q[3];
			}
		}
	}
}

/* DIVP: the grabber picture's crop scaled into the whole encoder picture, YUYV → NV12, by the hardware. 0 = done. */
static int divp_push(const uint8_t *src, uint32_t stride, uint32_t fourcc, uint32_t cx, uint32_t cy, uint32_t cw,
	uint32_t ch, ThFrameData *d)
{
	ThDirectBuf in, out;
	ThRect crop;
	uint32_t rows = g_src_h, bytes = g_src_w * 2;

	if (!g_divp || (fourcc != V4L2_PIX_FMT_YUYV && fourcc != V4L2_PIX_FMT_UYVY) || !d->phyAddr[0] || !d->phyAddr[1])
		return -1;
	/* only the rows DIVP reads */
	if (cw && ch && cy + ch <= g_src_h && cx + cw <= g_src_w) {
		for (uint32_t r = cy; r < cy + ch; r++)
			memcpy((uint8_t *)g_src_va + (size_t)r * g_src_stride, src + (size_t)r * stride, bytes);
	} else {
		cx = cy = 0;
		cw = g_src_w;
		ch = g_src_h;
		for (uint32_t r = 0; r < rows; r++)
			memcpy((uint8_t *)g_src_va + (size_t)r * g_src_stride, src + (size_t)r * stride, bytes);
	}
	(void)g_flush(g_src_va, g_src_size);
	memset(&in, 0, sizeof(in));
	in.u32Width = g_src_w;
	in.u32Height = g_src_h;
	in.ePixelFormat = fourcc == V4L2_PIX_FMT_UYVY ? I6_PIXFMT_YUV422_UYVY : I6_PIXFMT_YUV422_YUYV;
	in.u32Stride[0] = g_src_stride;
	in.phyAddr[0] = g_src_phy;
	memset(&out, 0, sizeof(out));
	out.u32Width = g_w;
	out.u32Height = g_h;
	out.ePixelFormat = I6_PIXFMT_YUV420SP;
	out.u32Stride[0] = d->u32Stride[0];
	out.u32Stride[1] = d->u32Stride[1];
	out.phyAddr[0] = d->phyAddr[0];
	out.phyAddr[1] = d->phyAddr[1];
	crop.x = (MI_U16)(cx & ~1u);
	crop.y = (MI_U16)(cy & ~1u);
	crop.w = (MI_U16)(cw & ~1u);
	crop.h = (MI_U16)(ch & ~1u);
	{
		MI_S32 r = g_stretch(&in, &crop, &out);
		if (r != 0)
			fprintf(stderr, "[uh_thermal] MI_DIVP_StretchBuf: 0x%x\n", (unsigned)r);
		return r == 0 ? 0 : -1;
	}
}

int uh_thermal_take(uint64_t pts_us)
{
	int paused;
	uint32_t want_fps;

	if (!g_open)
		return 0;
	pthread_mutex_lock(&g_lock);
	paused = g_paused;
	want_fps = g_want_fps ? g_want_fps : g_fps;
	pthread_mutex_unlock(&g_lock);
	/* the chip is overheated: no pictures at all */
	if (paused) {
		g_was_paused = 1;
		return 0;
	}
	/* fewer pictures than the device gives (the preset, the link, the CPU) */
	return uh_usb_pace(&g_pace, pts_us, want_fps);
}

/* An empty picture of the encoder's own. 0 = got it. */
static MI_S32 enc_get(ThBufInfo *buf, MI_S32 *handle, uint64_t pts_us)
{
	ThBufConf conf;
	MI_S32 ret;

	if (g_was_paused) {
		g_was_paused = 0;
		(void)MI_VENC_RequestIdr(g_chn, 1); /* back after a stop: a whole picture at once */
		__atomic_store_n(&g_key_at, now_us(), __ATOMIC_RELAXED);
	} else {
		/* few pictures (the crawl): whole ones by time, or a player that starts, or lost one, waits for 5 s */
		uint64_t now = now_us(), at = __atomic_load_n(&g_key_at, __ATOMIC_RELAXED);
		uint32_t want;
		pthread_mutex_lock(&g_lock);
		want = g_want_fps ? g_want_fps : g_fps;
		pthread_mutex_unlock(&g_lock);
		if (now > at && uh_usb_key_due(g_fps, want, now - at)) {
			(void)MI_VENC_RequestIdr(g_chn, 1);
			__atomic_store_n(&g_key_at, now, __ATOMIC_RELAXED);
		}
	}
	memset(&conf, 0, sizeof(conf));
	conf.eBufType = TH_BUFDATA_FRAME;
	conf.u64TargetPts = pts_us;
	conf.stFrameCfg.eFormat = I6_PIXFMT_YUV420SP;
	conf.stFrameCfg.eFrameScanMode = 0;
	conf.stFrameCfg.u16Width = (MI_U16)g_w;
	conf.stFrameCfg.u16Height = (MI_U16)g_h;
	memset(buf, 0, sizeof(*buf));
	*handle = 0;
	ret = g_in_get(&g_port, &conf, buf, handle, 20);
	if (ret != 0) {
		pthread_mutex_lock(&g_lock);
		g_stats.errors++;
		pthread_mutex_unlock(&g_lock);
	}
	return ret;
}

/* The filled picture into the encoder, and the stream's figures. cpu: this thread's CPU time when it began. */
static int enc_put(ThBufInfo *buf, MI_S32 handle, uint64_t pts_us, uint64_t cpu)
{
	uint64_t now;
	MI_S32 ret;

	buf->u64Pts = pts_us;
	ret = g_in_put(handle, buf, 0);
	now = now_us();
	pthread_mutex_lock(&g_lock);
	if (ret != 0)
		g_stats.errors++;
	else
		g_cnt_pushed++;
	g_cnt_cpu_us += thread_cpu_us() - cpu;
	if (now - g_cnt_from >= 2000000u) {
		double s = (now - g_cnt_from) / 1e6;
		g_stats.fps = g_cnt_frames / s;
		g_stats.kbps_real = g_cnt_bytes * 8.0 / 1000.0 / s;
		g_stats.ms = g_cnt_pushed ? g_cnt_cpu_us / 1000.0 / g_cnt_pushed : 0;
		g_cnt_from = now;
		g_cnt_frames = g_cnt_pushed = 0;
		g_cnt_bytes = g_cnt_cpu_us = 0;
	}
	pthread_mutex_unlock(&g_lock);
	return ret == 0 ? 0 : -1;
}

/* An NV12 picture (its top left part) into the encoder's own. */
static void copy_nv12(ThFrameData *d, const uint8_t *y, const uint8_t *uv, uint32_t stride)
{
	for (uint32_t row = 0; row < g_h; row++)
		memcpy((uint8_t *)d->pVirAddr[0] + (size_t)row * d->u32Stride[0], y + (size_t)row * stride, g_w);
	for (uint32_t row = 0; row < g_h / 2; row++)
		memcpy((uint8_t *)d->pVirAddr[1] + (size_t)row * d->u32Stride[1], uv + (size_t)row * stride, g_w);
}

int uh_thermal_push_nv12(const uint8_t *y, const uint8_t *uv, uint32_t stride, uint32_t w, uint32_t h, uint64_t pts_us)
{
	ThBufInfo buf;
	MI_S32 handle;
	uint64_t cpu = thread_cpu_us();

	if (!g_open || w < g_w || h < g_h || enc_get(&buf, &handle, pts_us) != 0)
		return -1;
	copy_nv12(&buf.stFrameData, y, uv, stride);
	if (g_flush && buf.stFrameData.u32BufSize && buf.stFrameData.pVirAddr[0])
		(void)g_flush(buf.stFrameData.pVirAddr[0], buf.stFrameData.u32BufSize);
	return enc_put(&buf, handle, pts_us, cpu);
}

int uh_thermal_push(const uint8_t *src, uint32_t stride, uint32_t fourcc, uint64_t pts_us, uint32_t cx, uint32_t cy,
	uint32_t cw, uint32_t ch)
{
	ThBufInfo buf;
	MI_S32 handle;
	uint64_t cpu = thread_cpu_us();

	if (!g_open)
		return -1;
	if (!uh_thermal_take(pts_us))
		return 1;
	if (enc_get(&buf, &handle, pts_us) != 0)
		return -1;
	{
		ThFrameData *d = &buf.stFrameData;
		if (g_divp && (fourcc == V4L2_PIX_FMT_YUYV || fourcc == V4L2_PIX_FMT_UYVY)) {
			if (divp_push(src, stride, fourcc, cx, cy, cw, ch, d) != 0) {
				fprintf(stderr, "[uh_thermal] DIVP refused the picture: NEON path from now\n");
				divp_close();
			} else {
				goto filled;
			}
		}
		if (fourcc == V4L2_PIX_FMT_Y16 || fourcc == V4L2_PIX_FMT_GREY) {
			/* a digital thermal core's raw picture: 8-bit luma (Y16: auto contrast), no colour */
			if (fourcc == V4L2_PIX_FMT_Y16)
				uh_usb_y16_to_y8((const uint16_t *)(const void *)src + (size_t)cy * (stride / 2) + cx, g_w, g_h,
					stride / 2, d->pVirAddr[0], d->u32Stride[0], &g_y16_lo, &g_y16_hi);
			else
				for (uint32_t row = 0; row < g_h; row++)
					memcpy((uint8_t *)d->pVirAddr[0] + (size_t)row * d->u32Stride[0],
						src + (size_t)(cy + row) * stride + cx, g_w);
			for (uint32_t row = 0; row < g_h / 2; row++)
				memset((uint8_t *)d->pVirAddr[1] + (size_t)row * d->u32Stride[1], 0x80, g_w);
		} else if (fourcc == V4L2_PIX_FMT_NV12) {
			copy_nv12(d, src, src + (size_t)stride * g_h, stride);
		} else {
			yuyv_to_nv12(src, stride, fourcc == V4L2_PIX_FMT_UYVY, d->pVirAddr[0], d->u32Stride[0], d->pVirAddr[1],
				d->u32Stride[1], g_w, g_h);
		}
		if (g_flush && d->u32BufSize && d->pVirAddr[0])
			(void)g_flush(d->pVirAddr[0], d->u32BufSize);
	}
filled:
	return enc_put(&buf, handle, pts_us, cpu);
}

void uh_thermal_stats(UhThermalStats *out)
{
	pthread_mutex_lock(&g_lock);
	*out = g_stats;
	out->on = g_open;
	out->kbps = g_open ? (g_want_kbps ? g_want_kbps : g_kbps) : 0;
	out->w = g_open ? g_w : 0;
	out->h = g_open ? g_h : 0;
	out->fps_set = g_open ? (g_want_fps ? g_want_fps : g_fps) : 0;
	out->paused = g_open && g_paused;
	pthread_mutex_unlock(&g_lock);
}
