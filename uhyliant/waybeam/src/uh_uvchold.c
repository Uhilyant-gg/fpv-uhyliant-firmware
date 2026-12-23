/*
 * FPV Uhyliant: uhuvchold — keeps a started USB video device started while the video service is away, and cuts a
 * USB port's power where the hub really can. A program of its own (built beside Waybeam, started by S60uhuvc); the
 * why is in include/uh_usbkeep.h.
 *
 *   uhuvchold [socket]                              keep (the default socket: UH_USBKEEP_SOCK)
 *   uhuvchold power <bus> <hub device> <port> [s]   the port's power off for s seconds (default 3) and on again
 *   uhuvchold reset <bus> <device>                  this device's port is reset (its data lines; its power is not touched)
 *
 * Keeping: one file at a time, handed over by the video service the moment it starts the device's stream («P<key>»
 * with the file), given back to the next one («G» → «k<key>» with the file, or «-»), let go when told («D») or when
 * the device is pulled out (looked at every UH_UVCHOLD_LOOK_MS: a pulled device answers ENODEV). It never reads a
 * picture and never asks the device anything: the device does not notice it.
 *
 * Power: exit 0 = the port's power was off and is on again; 3 = this hub has no power switch (said by its own
 * descriptor); 4 = the hub took the order and the port stayed powered; 2 = the hub could not be asked. A switch that
 * exists on paper only cannot be told from here: the caller (uhusb) looks whether the device came back. And a device
 * with its own power (the owner's thermal camera: its own BEC) does not go off with the port's: uhusb does not ask
 * for it then.
 *
 * Reset: exit 0 = the kernel reset the port and the device answered again as the same device; 2 = not.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "uh_usbkeep.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <syslog.h>
#include <unistd.h>

#define UH_UVCHOLD_LOOK_MS 2000

static int g_kept = -1;
static char g_key[UH_USBKEEP_KEY_MAX + 1];

static void let_go(const char *why)
{
	if (g_kept < 0)
		return;
	fprintf(stderr, "uhuvchold: %s let go (%s)\n", g_key, why);
	syslog(LOG_NOTICE, "%s let go (%s)", g_key, why); /* started in the background: logread is where it is read */
	close(g_kept);
	g_kept = -1;
	g_key[0] = '\0';
}

/* The kept device is still plugged in (anything but «no such device» counts as there). */
static int there(void)
{
	struct v4l2_capability cap;
	return ioctl(g_kept, VIDIOC_QUERYCAP, &cap) == 0 || errno != ENODEV;
}

static void answer(int c, const char *text, int fd)
{
	struct msghdr m;
	struct iovec io = {(void *)(size_t)text, strlen(text)};
	union {
		struct cmsghdr h;
		char room[CMSG_SPACE(sizeof(int))];
	} ctl;
	memset(&m, 0, sizeof(m));
	m.msg_iov = &io;
	m.msg_iovlen = 1;
	if (fd >= 0) {
		memset(&ctl, 0, sizeof(ctl));
		ctl.h.cmsg_level = SOL_SOCKET;
		ctl.h.cmsg_type = SCM_RIGHTS;
		ctl.h.cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(&ctl.h), &fd, sizeof(int));
		m.msg_control = ctl.room;
		m.msg_controllen = sizeof(ctl.room);
	}
	(void)sendmsg(c, &m, MSG_NOSIGNAL);
}

static void serve(int c)
{
	char text[UH_USBKEEP_KEY_MAX + 2];
	struct msghdr m;
	struct iovec io = {text, sizeof(text) - 1};
	union {
		struct cmsghdr h;
		char room[CMSG_SPACE(sizeof(int))];
	} ctl;
	struct timeval tv = {1, 0};
	ssize_t n;
	int fd = -1;

	(void)setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	memset(&m, 0, sizeof(m));
	memset(&ctl, 0, sizeof(ctl));
	m.msg_iov = &io;
	m.msg_iovlen = 1;
	m.msg_control = ctl.room;
	m.msg_controllen = sizeof(ctl.room);
	n = recvmsg(c, &m, MSG_CMSG_CLOEXEC);
	if (n <= 0)
		return;
	text[n] = '\0';
	for (struct cmsghdr *h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h))
		if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS && h->cmsg_len >= CMSG_LEN(sizeof(int)))
			memcpy(&fd, CMSG_DATA(h), sizeof(int));
	switch (text[0]) {
	case 'P':
		if (fd < 0 || n < 2) {
			answer(c, "-", -1);
			break;
		}
		let_go("another one comes");
		g_kept = fd;
		fd = -1;
		snprintf(g_key, sizeof(g_key), "%s", text + 1);
		fprintf(stderr, "uhuvchold: keeping %s\n", g_key);
		syslog(LOG_NOTICE, "keeping %s", g_key);
		answer(c, "k", -1);
		break;
	case 'G':
		if (g_kept >= 0 && !there())
			let_go("pulled out");
		if (g_kept >= 0) {
			char out[UH_USBKEEP_KEY_MAX + 2];
			snprintf(out, sizeof(out), "k%s", g_key);
			answer(c, out, g_kept);
		} else {
			answer(c, "-", -1);
		}
		break;
	case 'D':
		let_go("told to");
		answer(c, "k", -1);
		break;
	default:
		answer(c, "-", -1);
	}
	if (fd >= 0)
		close(fd);
}

static int keep(const char *path)
{
	struct sockaddr_un a;
	int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (s < 0)
		return 1;
	memset(&a, 0, sizeof(a));
	a.sun_family = AF_UNIX;
	if (strlen(path) >= sizeof(a.sun_path))
		return 1;
	strcpy(a.sun_path, path);
	(void)unlink(path);
	(void)umask(077);
	if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(s, 4) != 0) {
		perror("uhuvchold");
		return 1;
	}
	(void)signal(SIGPIPE, SIG_IGN);
	openlog("uhuvchold", 0, LOG_DAEMON);
	for (;;) {
		struct pollfd p = {s, POLLIN, 0};
		int r = poll(&p, 1, UH_UVCHOLD_LOOK_MS);
		if (r > 0) {
			int c = accept(s, NULL, NULL);
			if (c >= 0) {
				serve(c);
				close(c);
			}
		} else if (r < 0 && errno != EINTR) {
			return 1;
		}
		if (g_kept >= 0 && !there())
			let_go("pulled out");
	}
}

/* ── A USB port's power ─────────────────────────────────────────────────────────────────────────────────────── */
static int hub_ask(int fd, uint8_t type, uint8_t request, uint16_t value, uint16_t index, void *data, uint16_t len)
{
	struct usbdevfs_ctrltransfer t = {type, request, value, index, len, 1000, data};
	return ioctl(fd, USBDEVFS_CONTROL, &t);
}

static int power(int bus, int hub, int port, int seconds)
{
	char path[40];
	uint8_t desc[16], status[4];
	int fd, r;

	snprintf(path, sizeof(path), "/dev/bus/usb/%03d/%03d", bus, hub);
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "uhuvchold: %s: %s\n", path, strerror(errno));
		return 2;
	}
	/* the hub's own word: wHubCharacteristics bits 0-1 = 0 all ports together, 1 each port, 2/3 no power switch */
	memset(desc, 0, sizeof(desc));
	r = hub_ask(fd, 0xa0, 6 /* GET_DESCRIPTOR */, 0x2900, 0, desc, sizeof(desc));
	if (r < 7) {
		close(fd);
		fprintf(stderr, "uhuvchold: the hub does not describe itself\n");
		return 2;
	}
	if ((desc[3] & 3) >= 2 || port < 1 || port > desc[2]) {
		close(fd);
		fprintf(stderr, "uhuvchold: this hub has no power switch for port %d\n", port);
		return 3;
	}
	if (hub_ask(fd, 0x23, 1 /* CLEAR_FEATURE */, 8 /* PORT_POWER */, (uint16_t)port, NULL, 0) < 0) {
		close(fd);
		fprintf(stderr, "uhuvchold: power off refused: %s\n", strerror(errno));
		return 2;
	}
	sleep((unsigned)seconds);
	memset(status, 0xff, sizeof(status));
	r = hub_ask(fd, 0xa3, 0 /* GET_STATUS */, 0, (uint16_t)port, status, sizeof(status));
	(void)hub_ask(fd, 0x23, 3 /* SET_FEATURE */, 8, (uint16_t)port, NULL, 0); /* on again, whatever it said */
	close(fd);
	if (r < 4 || (status[1] & 1) /* PORT_POWER */ || (status[0] & 1) /* PORT_CONNECTION */) {
		fprintf(stderr, "uhuvchold: the port stayed powered\n");
		return 4;
	}
	return 0;
}

static int reset(int bus, int dev)
{
	char path[40];
	int fd, r;

	snprintf(path, sizeof(path), "/dev/bus/usb/%03d/%03d", bus, dev);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "uhuvchold: %s: %s\n", path, strerror(errno));
		return 2;
	}
	r = ioctl(fd, USBDEVFS_RESET, 0);
	if (r < 0)
		fprintf(stderr, "uhuvchold: reset: %s\n", strerror(errno));
	close(fd);
	return r < 0 ? 2 : 0;
}

#ifndef UH_UVCHOLD_NO_MAIN
int main(int argc, char **argv)
{
	if (argc >= 5 && !strcmp(argv[1], "power")) {
		int s = argc >= 6 ? atoi(argv[5]) : 3;
		return power(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]), s >= 1 && s <= 60 ? s : 3);
	}
	if (argc >= 4 && !strcmp(argv[1], "reset"))
		return reset(atoi(argv[2]), atoi(argv[3]));
	if (argc >= 2 && (argv[1][0] == '-' || !strcmp(argv[1], "power") || !strcmp(argv[1], "reset"))) {
		fprintf(stderr, "Usage: %s [socket] | power <bus> <hub device> <port> [seconds] | reset <bus> <device>\n", argv[0]);
		return 2;
	}
	return keep(argc >= 2 ? argv[1] : UH_USBKEEP_SOCK);
}
#endif
