/*
 * FPV Uhyliant: MI_RGN overlays shared by our windows — see include/uh_rgn.h.
 */
#include "uh_rgn.h"

#include "star6e.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define UH_RGN_SETTLE_US 50000

/* Layouts as in Waybeam's debug_osd.c (the SigmaStar SDK's). */
enum { RGN_TYPE_OSD = 0 };
typedef struct { unsigned int width, height; } RgnSize;
typedef struct { int type; int pix_fmt; RgnSize size; } RgnCnf;
typedef struct { int inv_col_on; int lower_than_thresh; unsigned int lum_thresh;
	unsigned short div_w, div_h; } RgnInv;
typedef struct { unsigned int layer; int const_alpha_on; unsigned char bg_fg_alpha[2]; RgnInv invert; } RgnOsd;
typedef struct { unsigned int x, y; } RgnPoint;
typedef struct { unsigned int layer; RgnSize size; unsigned int color; } RgnCover;
typedef struct { int show; RgnPoint point; union { RgnCover cover; RgnOsd osd; }; } RgnChn;
typedef struct { unsigned char alpha, red, green, blue; } RgnPale;
typedef struct { RgnPale element[256]; } RgnPal;
typedef struct {
	uint64_t phy;
	unsigned long virt;
	struct { uint32_t w, h; } size;
	uint32_t stride;
	int pix_fmt;
} RgnCanvas;
#define RGN_MODID_VPE 0

static struct {
	pthread_mutex_t lock;
	void *lib;
	int users;
	int inited;
	int (*init)(RgnPal *);
	int (*deinit)(void);
	int (*create)(unsigned int, RgnCnf *);
	int (*destroy)(unsigned int);
	int (*attach)(unsigned int, i6_sys_bind *, RgnChn *);
	int (*detach)(unsigned int, i6_sys_bind *);
	int (*display)(unsigned int, i6_sys_bind *, RgnChn *);  /* MI_RGN_SetDisplayAttr, optional */
	int (*canvas)(unsigned int, RgnCanvas *);
	int (*update)(unsigned int);
} g = { .lock = PTHREAD_MUTEX_INITIALIZER };

static i6_sys_bind port0(void)
{
	i6_sys_bind b;
	memset(&b, 0, sizeof(b));
	b.module = RGN_MODID_VPE;
	b.device = 0;
	b.channel = 0;
	b.port = 0;
	return b;
}

static void unload_locked(void)
{
	if (g.inited) {
		g.deinit();
		g.inited = 0;
	}
	if (g.lib) {
		dlclose(g.lib);
		g.lib = NULL;
	}
}

int uh_rgn_acquire(void)
{
	int rc = 0;

	pthread_mutex_lock(&g.lock);
	if (!g.lib) {
		g.lib = dlopen("libmi_rgn.so", RTLD_LAZY | RTLD_GLOBAL);
		if (g.lib) {
			g.init = (int (*)(RgnPal *))dlsym(g.lib, "MI_RGN_Init");
			g.deinit = (int (*)(void))dlsym(g.lib, "MI_RGN_DeInit");
			g.create = (int (*)(unsigned int, RgnCnf *))dlsym(g.lib, "MI_RGN_Create");
			g.destroy = (int (*)(unsigned int))dlsym(g.lib, "MI_RGN_Destroy");
			g.attach = (int (*)(unsigned int, i6_sys_bind *, RgnChn *))dlsym(g.lib, "MI_RGN_AttachToChn");
			g.detach = (int (*)(unsigned int, i6_sys_bind *))dlsym(g.lib, "MI_RGN_DetachFromChn");
			g.display = (int (*)(unsigned int, i6_sys_bind *, RgnChn *))dlsym(g.lib, "MI_RGN_SetDisplayAttr");
			g.canvas = (int (*)(unsigned int, RgnCanvas *))dlsym(g.lib, "MI_RGN_GetCanvasInfo");
			g.update = (int (*)(unsigned int))dlsym(g.lib, "MI_RGN_UpdateCanvas");
			if (!g.init || !g.deinit || !g.create || !g.destroy || !g.attach || !g.detach || !g.canvas ||
			    !g.update) {
				dlclose(g.lib);
				g.lib = NULL;
			}
		}
	}
	if (g.lib && !g.inited) {
		RgnPal pal;
		memset(&pal, 0, sizeof(pal));
		if (g.init(&pal) == 0)
			g.inited = 1;
	}
	if (g.inited)
		g.users++;
	else {
		if (!g.users)
			unload_locked();
		rc = -1;
	}
	pthread_mutex_unlock(&g.lock);
	return rc;
}

void uh_rgn_release(void)
{
	pthread_mutex_lock(&g.lock);
	if (g.users > 0 && --g.users == 0)
		unload_locked();
	pthread_mutex_unlock(&g.lock);
}

static RgnChn chn_at(uint32_t x, uint32_t y)
{
	RgnChn chn;
	memset(&chn, 0, sizeof(chn));
	chn.show = 1;
	chn.point.x = x;
	chn.point.y = y;
	chn.osd.layer = 0;
	chn.osd.const_alpha_on = 0;
	chn.osd.bg_fg_alpha[0] = 0x00;  /* ARGB1555 alpha bit 0: see-through */
	chn.osd.bg_fg_alpha[1] = 0xFF;  /* alpha bit 1: opaque */
	return chn;
}

int uh_rgn_show(unsigned handle, uint32_t x, uint32_t y, uint32_t w, uint32_t h, int pixfmt)
{
	RgnCnf cnf;
	RgnChn chn = chn_at(x, y);
	i6_sys_bind bind = port0();
	RgnCanvas cv;
	int rc = -1;

	pthread_mutex_lock(&g.lock);
	if (!g.inited)
		goto out;
	memset(&cnf, 0, sizeof(cnf));
	cnf.type = RGN_TYPE_OSD;
	cnf.pix_fmt = pixfmt;
	cnf.size.width = w;
	cnf.size.height = h;
	if (g.create(handle, &cnf) != 0)
		goto out;
	if (g.attach(handle, &bind, &chn) != 0) {
		g.destroy(handle);
		goto out;
	}
	if (g.canvas(handle, &cv) == 0) {
		if (cv.virt) {
			uint16_t black = pixfmt == UH_RGN_ARGB1555 ? 0x8000u : 0x0000u;
			for (uint32_t j = 0; j < h; j++) {
				uint16_t *row = (uint16_t *)(uintptr_t)(cv.virt + (unsigned long)j * cv.stride);
				if (!black) {
					memset(row, 0, (size_t)w * 2u);  /* RGB565 black: whole words, not one pixel at a time */
					continue;
				}
				for (uint32_t i = 0; i < w; i++)
					row[i] = black;
			}
		}
		g.update(handle);  /* always: a canvas taken and not given back stays lent (and mapped) */
	}
	rc = 0;
out:
	pthread_mutex_unlock(&g.lock);
	return rc;
}

int uh_rgn_move(unsigned handle, uint32_t x, uint32_t y)
{
	RgnChn chn = chn_at(x, y);
	i6_sys_bind bind = port0();
	int rc = -1;

	pthread_mutex_lock(&g.lock);
	if (g.inited && g.display)
		rc = g.display(handle, &bind, &chn) == 0 ? 0 : -1;
	pthread_mutex_unlock(&g.lock);
	return rc;
}

void uh_rgn_hide(unsigned handle)
{
	i6_sys_bind bind = port0();

	pthread_mutex_lock(&g.lock);
	if (g.inited) {
		g.detach(handle, &bind);
		pthread_mutex_unlock(&g.lock);
		/* a frame mid-composite may still read the canvas (Waybeam's debug OSD: MMU fault otherwise) */
		usleep(UH_RGN_SETTLE_US);
		pthread_mutex_lock(&g.lock);
		if (g.inited)
			g.destroy(handle);
	}
	pthread_mutex_unlock(&g.lock);
}

int uh_rgn_canvas(unsigned handle, uint8_t **pixels, uint32_t *stride)
{
	RgnCanvas cv;
	int rc = -1;

	pthread_mutex_lock(&g.lock);
	if (g.inited && g.canvas(handle, &cv) == 0) {
		if (cv.virt && cv.stride) {
			*pixels = (uint8_t *)(uintptr_t)cv.virt;
			*stride = cv.stride;
			rc = 0;
		} else {
			g.update(handle);  /* taken without pixels: give it back at once */
		}
	}
	pthread_mutex_unlock(&g.lock);
	return rc;
}

void uh_rgn_update(unsigned handle)
{
	pthread_mutex_lock(&g.lock);
	if (g.inited)
		g.update(handle);
	pthread_mutex_unlock(&g.lock);
}
