/* Host test of uh_usbctl.c itself: how much it asks of a USB device (bench 2.1.50: the owner's thermal camera had
 * «zoom 10» kept for it, never answered that request, and was sent it again at every opening and every start). The
 * device's controls and the clock are played here. */
#include <errno.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>

static int fake_ioctl(int fd, unsigned long req, void *arg);
static int fake_clock(clockid_t id, struct timespec *ts);
#define ioctl(fd, req, arg) fake_ioctl(fd, req, arg)
#define clock_gettime(id, ts) fake_clock(id, ts)
#define UH_USBCTL_CONF "/tmp/uhusbctl-test.conf"
#include "../src/uh_usbctl.c"
#undef ioctl
#undef clock_gettime

static int g_failed;
#define CHECK(c, ...) \
	do { \
		if (!(c)) { \
			g_failed++; \
			printf("FAILED line %d: ", __LINE__); \
			printf(__VA_ARGS__); \
			puts(""); \
		} \
	} while (0)

/* ── The device ─────────────────────────────────────────────────────────────────────────────────────────────── */
static uint64_t T_MS = 1000000; /* the clock, ms */
#define REST_MS ((UH_USBCTL_REST_S + 1) * 1000u)
static struct {
	int have[UH_UC_COUNT];
	int32_t v[UH_UC_COUNT];
	int deaf_set[UH_UC_COUNT]; /* a put of this one gets no answer (-110 after 0.3 s, the kernel says EIO) */
	int deaf_get[UH_UC_COUNT]; /* …a reading of this one */
	int stall_get[UH_UC_COUNT]; /* a reading of this one is refused at once (a stall: the kernel says EIO too) */
	int stall_set[UH_UC_COUNT];
	int deaf;                  /* nothing gets an answer */
	int plf, have_plf;
	unsigned gets, sets, set_of[UH_UC_COUNT], get_of[UH_UC_COUNT];
} D;

static int fake_clock(clockid_t id, struct timespec *ts)
{
	(void)id;
	ts->tv_sec = (time_t)(T_MS / 1000u);
	ts->tv_nsec = (long)(T_MS % 1000u) * 1000000L;
	return 0;
}

static int fail(int e)
{
	errno = e;
	return -1;
}

/* Nobody answers: uvcvideo waits its 0.3 s and says EIO. */
static int ran_out(void)
{
	T_MS += 300;
	return fail(EIO);
}

static int fake_ioctl(int fd, unsigned long req, void *arg)
{
	CHECK(fd == 7, "a call on a file that is not the device's (%d)", fd);
	switch (req) {
	case VIDIOC_QUERYCTRL: { /* (from what the kernel read when the device was plugged in: nothing over the wire) */
		struct v4l2_queryctrl *q = arg;
		int i = uh_uc_find_cid(q->id);
		if (i < 0 || !D.have[i])
			return fail(EINVAL);
		q->type = V4L2_CTRL_TYPE_INTEGER;
		q->minimum = 0;
		q->maximum = 100;
		q->step = 1;
		q->default_value = 50;
		q->flags = 0;
		return 0;
	}
	case VIDIOC_QUERYMENU:
		return fail(EINVAL);
	case VIDIOC_G_CTRL: {
		struct v4l2_control *c = arg;
		int i = uh_uc_find_cid(c->id);
		if (c->id == UH_CID_POWER_LINE_FREQUENCY) {
			if (!D.have_plf)
				return fail(EINVAL);
			D.gets++;
			if (D.deaf)
				return ran_out();
			c->value = D.plf;
			return 0;
		}
		if (i < 0 || !D.have[i])
			return fail(EINVAL);
		D.gets++;
		D.get_of[i]++;
		if (D.deaf || D.deaf_get[i])
			return ran_out();
		if (D.stall_get[i])
			return fail(EIO);
		c->value = D.v[i];
		return 0;
	}
	case VIDIOC_S_CTRL: {
		struct v4l2_control *c = arg;
		int i = uh_uc_find_cid(c->id);
		if (c->id == UH_CID_POWER_LINE_FREQUENCY) {
			if (!D.have_plf)
				return fail(EINVAL);
			D.sets++;
			if (D.deaf)
				return ran_out();
			D.plf = c->value;
			return 0;
		}
		if (i < 0 || !D.have[i])
			return fail(EINVAL);
		D.sets++;
		D.set_of[i]++;
		if (D.deaf || D.deaf_set[i])
			return ran_out();
		if (D.stall_set[i])
			return fail(EIO);
		D.v[i] = c->value;
		return 0;
	}
	}
	CHECK(0, "an ioctl the test does not know: %lx", req);
	return fail(EINVAL);
}

/* ── HTTP ───────────────────────────────────────────────────────────────────────────────────────────────────── */
static char g_json[1200];
static httpd_handler_fn g_handler;
int venc_httpd_route(const char *m, const char *p, httpd_handler_fn h, void *ctx)
{
	(void)m, (void)p, (void)ctx;
	g_handler = h;
	return 0;
}

int httpd_send_json(int fd, int code, const char *json)
{
	(void)fd;
	snprintf(g_json, sizeof(g_json), "%s", json);
	return code;
}

static int ask(const char *query)
{
	HttpRequest r;
	memset(&r, 0, sizeof(r));
	snprintf(r.query, sizeof(r.query), "%s", query);
	return g_handler(0, &r, NULL);
}

static void counted(void)
{
	D.gets = D.sets = 0;
	memset(D.set_of, 0, sizeof(D.set_of));
	memset(D.get_of, 0, sizeof(D.get_of));
}

int main(void)
{
	FILE *f = fopen(UH_USBCTL_CONF, "w");
	if (!f)
		return 1;
	fputs("32c9:2004 br=60 co=50 zo=10\n", f);
	fclose(f);
	uh_usbctl_start();

	/* the thermal camera of the bench: brightness, contrast and a zoom that never answers a put */
	D.have[UH_UC_BR] = D.have[UH_UC_CO] = D.have[UH_UC_ZO] = 1;
	D.v[UH_UC_BR] = 50;
	D.v[UH_UC_CO] = 50;
	D.v[UH_UC_ZO] = 0;
	D.deaf_set[UH_UC_ZO] = 1;
	D.have_plf = 1;
	D.plf = 2;

	uh_usbctl_attach(7, "32c9:2004", 0); /* opened */
	CHECK(D.plf == UH_PLF_50HZ, "mains not set to 50 Hz");
	CHECK(D.v[UH_UC_BR] == 60 && D.set_of[UH_UC_BR] == 1, "the kept brightness was put %u times", D.set_of[UH_UC_BR]);
	CHECK(D.set_of[UH_UC_CO] == 0, "a value the device has already was put on it %u times", D.set_of[UH_UC_CO]);
	CHECK(D.set_of[UH_UC_ZO] == 1, "the zoom was put %u times", D.set_of[UH_UC_ZO]);

	counted();
	uh_usbctl_reapply(); /* started, right after: the device has just answered nothing */
	CHECK(!D.gets && !D.sets, "asked %u, put %u right after a request without an answer", D.gets, D.sets);
	CHECK(ask("") == 200 && !D.gets && !D.sets && strstr(g_json, "\"br\":[60,"), "the station's question went to the device (%u): %s",
		D.gets, g_json);
	CHECK(ask("br=70") == 400 && !D.sets, "a put went to a device that rests (%u)", D.sets);

	T_MS += REST_MS;
	counted();
	uh_usbctl_reapply(); /* started again later */
	CHECK(!D.sets, "put %u times though nothing differs and the zoom never answers (zoom %u)", D.sets, D.set_of[UH_UC_ZO]);
	uh_usbctl_detach();
	uh_usbctl_attach(7, "32c9:2004", 0); /* found again (the same device): the zoom is not put by itself again */
	uh_usbctl_reapply();
	CHECK(!D.sets, "put %u times at the next opening (zoom %u)", D.sets, D.set_of[UH_UC_ZO]);

	counted();
	CHECK(ask("zo=10") == 400 && D.set_of[UH_UC_ZO] == 1, "the pilot's own wish was put %u times", D.set_of[UH_UC_ZO]);
	T_MS += REST_MS;
	D.deaf_set[UH_UC_ZO] = 0; /* a device that takes it */
	counted();
	CHECK(ask("zo=10") == 200 && D.v[UH_UC_ZO] == 10, "a put the device takes: %s", g_json);

	/* its stream was kept over a restart of the video service: taken as it runs, asked nothing */
	uh_usbctl_detach();
	counted();
	D.v[UH_UC_BR] = 50; /* (even if it differs) */
	uh_usbctl_attach(7, "32c9:2004", 1);
	CHECK(!D.gets && !D.sets, "a device taken as it runs was asked %u times, put %u", D.gets, D.sets);
	CHECK(ask("") == 200 && strstr(g_json, "\"br\":[50,"), "its values are read when the station asks: %s", g_json);

	/* deaf: the first question without an answer is the last for a while */
	uh_usbctl_detach();
	D.deaf = 1;
	T_MS += REST_MS;
	counted();
	uh_usbctl_attach(7, "32c9:2004", 0);
	uh_usbctl_reapply();
	(void)ask("");
	(void)ask("");
	CHECK(D.gets == 1 && !D.sets, "a deaf device was asked %u times, put %u", D.gets, D.sets);
	/* …and it ends: each round of asking costs the device one question, and none is asked twice by itself */
	for (int i = 0; i < 20; i++) {
		T_MS += REST_MS;
		uh_usbctl_settle();
		(void)ask("");
	}
	CHECK(D.gets + D.sets <= 8, "a deaf device was asked %u times and put %u times in 20 rounds", D.gets, D.sets);
	counted();
	T_MS += REST_MS;
	uh_usbctl_settle();
	(void)ask("");
	CHECK(!D.gets && !D.sets, "…and still asked (%u, %u)", D.gets, D.sets);

	/* another device: what the last one did not answer is not its matter */
	uh_usbctl_detach();
	memset(&D, 0, sizeof(D));
	D.have[UH_UC_BR] = 1;
	uh_usbctl_attach(7, "534d:0021", 0);
	CHECK(ask("br=10") == 200 && D.v[UH_UC_BR] == 10, "the next device pays for the last one: %s", g_json);

	/* Review of #89, S3: no worse for a healthy device than 2.1.49. A webcam that REFUSES to tell one value (a stall,
	 * answered at once): that one is skipped, the others are read, the kept choices and 50 Hz are put, the pilot's
	 * change goes through. */
	uh_usbctl_detach();
	memset(&D, 0, sizeof(D));
	T_MS += REST_MS;
	D.have[UH_UC_BR] = D.have[UH_UC_CO] = D.have[UH_UC_SA] = D.have[UH_UC_ZO] = 1;
	D.v[UH_UC_BR] = 50;
	D.v[UH_UC_CO] = 40;
	D.v[UH_UC_SA] = 33;
	D.stall_get[UH_UC_BR] = 1;
	D.have_plf = 1;
	D.plf = 2;
	f = fopen(UH_USBCTL_CONF, "w");
	if (!f)
		return 1;
	fputs("046d:0825 br=60 co=55\n", f);
	fclose(f);
	g_loaded = 0;
	uh_usbctl_start();
	uh_usbctl_attach(7, "046d:0825", 0);
	CHECK(D.plf == UH_PLF_50HZ, "a refused reading: mains not set to 50 Hz");
	CHECK(D.v[UH_UC_BR] == 60 && D.v[UH_UC_CO] == 55, "a refused reading: the kept choices were not put (br %d, co %d)",
		(int)D.v[UH_UC_BR], (int)D.v[UH_UC_CO]);
	CHECK(ask("") == 200 && strstr(g_json, "\"sa\":[33,") && strstr(g_json, "\"co\":[55,"),
		"a refused reading: the controls after it were not read: %s", g_json);
	for (int i = 0; i < 5; i++)
		(void)ask("");
	CHECK(ask("sa=44") == 200 && D.v[UH_UC_SA] == 44, "a refused reading: the pilot's own change was refused: %s", g_json);
	counted();
	uh_usbctl_reapply(); /* the stream started */
	CHECK(D.gets > 0, "a refused reading: the device was left alone after the start as if it were deaf");

	/* …and one whose reading of one value RUNS OUT every time (the others answer): the device is left alone for a
	 * while, then the kept choices are put all the same; that one value is not read again by itself; the pilot's own
	 * change is never held back because a reading ran out. */
	uh_usbctl_detach();
	memset(&D, 0, sizeof(D));
	T_MS += REST_MS;
	D.have[UH_UC_BR] = D.have[UH_UC_CO] = D.have[UH_UC_SA] = 1;
	D.v[UH_UC_BR] = 50;
	D.v[UH_UC_CO] = 40;
	D.v[UH_UC_SA] = 33;
	D.deaf_get[UH_UC_BR] = 1;
	D.have_plf = 1;
	D.plf = 2;
	f = fopen(UH_USBCTL_CONF, "w");
	if (!f)
		return 1;
	fputs("1d6c:0103 br=60 co=55\n", f);
	fclose(f);
	g_loaded = 0;
	uh_usbctl_start();
	uh_usbctl_attach(7, "1d6c:0103", 0);
	uh_usbctl_reapply();
	CHECK(D.get_of[UH_UC_BR] == 1 && !D.sets, "a reading ran out: asked on at once (%u readings of it, %u puts)",
		D.get_of[UH_UC_BR], D.sets);
	CHECK(ask("sa=44") == 200 && D.v[UH_UC_SA] == 44, "a reading ran out: the pilot's own change was held back: %s", g_json);
	uh_usbctl_settle();
	CHECK(D.v[UH_UC_CO] == 40, "the kept choices were put while the device rests");
	T_MS += REST_MS;
	uh_usbctl_settle(); /* (uh_pip, now and then while pictures come) */
	CHECK(D.plf == UH_PLF_50HZ && D.v[UH_UC_BR] == 60 && D.v[UH_UC_CO] == 55,
		"a reading ran out: the kept choices were never put (50 Hz %d, br %d, co %d)", D.plf == UH_PLF_50HZ, (int)D.v[UH_UC_BR],
		(int)D.v[UH_UC_CO]);
	counted();
	for (int i = 0; i < 5; i++) {
		CHECK(ask("") == 200 && strstr(g_json, "\"co\":[55,") && strstr(g_json, "\"br\":[60,"), "the station reads %s", g_json);
		uh_usbctl_settle();
	}
	CHECK(!D.get_of[UH_UC_BR] && D.get_of[UH_UC_CO] == 5 && !D.sets,
		"the value that never answers was read %u times more, the next one %u of 5 times, %u puts", D.get_of[UH_UC_BR],
		D.get_of[UH_UC_CO], D.sets);
	CHECK(ask("co=70") == 200 && D.v[UH_UC_CO] == 70, "the pilot's change after it: %s", g_json);

	/* a SETTING that is refused at once is not put again by itself, and the pilot's next change is not held back */
	D.stall_set[UH_UC_SA] = 1;
	CHECK(ask("sa=50") == 400, "a refused setting was told as taken");
	CHECK(ask("co=71") == 200 && D.v[UH_UC_CO] == 71, "a refused setting held back the pilot's next change: %s", g_json);
	/* …one that ran out does hold it back, for a while (the thermal camera of the bench) */
	D.deaf_set[UH_UC_SA] = 1;
	CHECK(ask("sa=51") == 400 && ask("co=72") == 400 && D.v[UH_UC_CO] == 71, "a change went to a device that had just let a setting run out");
	T_MS += REST_MS;
	CHECK(ask("co=72") == 200, "…and it is not held back for good: %s", g_json);

	(void)remove(UH_USBCTL_CONF);
	if (g_failed) {
		printf("uh_usbctl: %d failed\n", g_failed);
		return 1;
	}
	puts("uh_usbctl: all passed");
	return 0;
}
