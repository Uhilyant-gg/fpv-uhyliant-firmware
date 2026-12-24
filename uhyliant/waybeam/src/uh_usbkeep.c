/* FPV Uhyliant: the video service's side of uhuvchold — see include/uh_usbkeep.h. One short question per call, never
 * longer than UH_USBKEEP_WAIT_MS: the keeper not answering only means «nothing kept». */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "uh_usbkeep.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define UH_USBKEEP_WAIT_MS 300

static int ask(void)
{
	struct sockaddr_un a;
	struct timeval tv = {0, UH_USBKEEP_WAIT_MS * 1000};
	int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (s < 0)
		return -1;
	memset(&a, 0, sizeof(a));
	a.sun_family = AF_UNIX;
	strncpy(a.sun_path, UH_USBKEEP_SOCK, sizeof(a.sun_path) - 1);
	(void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	if (connect(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
		close(s);
		return -1;
	}
	return s;
}

/* One message with (fd >= 0) or without a file. */
static int put(int s, const char *text, size_t len, int fd)
{
	struct msghdr m;
	struct iovec io = {(void *)(size_t)text, len};
	union {
		struct cmsghdr h;
		char room[CMSG_SPACE(sizeof(int))];
	} c;
	ssize_t r;
	memset(&m, 0, sizeof(m));
	m.msg_iov = &io;
	m.msg_iovlen = 1;
	if (fd >= 0) {
		memset(&c, 0, sizeof(c));
		c.h.cmsg_level = SOL_SOCKET;
		c.h.cmsg_type = SCM_RIGHTS;
		c.h.cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(&c.h), &fd, sizeof(int));
		m.msg_control = c.room;
		m.msg_controllen = sizeof(c.room);
	}
	do
		r = sendmsg(s, &m, MSG_NOSIGNAL);
	while (r < 0 && errno == EINTR);
	return r == (ssize_t)len ? 0 : -1;
}

/* The answer's text (ended with 0) and the file that came with it (-1 = none). Returns the text's length, -1 = none. */
static int get(int s, char *text, size_t size, int *fd)
{
	struct msghdr m;
	struct iovec io = {text, size - 1};
	union {
		struct cmsghdr h;
		char room[CMSG_SPACE(sizeof(int))];
	} c;
	ssize_t r;
	*fd = -1;
	memset(&m, 0, sizeof(m));
	memset(&c, 0, sizeof(c));
	m.msg_iov = &io;
	m.msg_iovlen = 1;
	m.msg_control = c.room;
	m.msg_controllen = sizeof(c.room);
	do
		r = recvmsg(s, &m, MSG_CMSG_CLOEXEC);
	while (r < 0 && errno == EINTR);
	if (r <= 0)
		return -1;
	text[r] = '\0';
	for (struct cmsghdr *h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h))
		if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS && h->cmsg_len >= CMSG_LEN(sizeof(int)))
			memcpy(fd, CMSG_DATA(h), sizeof(int));
	return (int)r;
}

int uh_usbkeep_give(int fd, const char *key)
{
	char text[UH_USBKEEP_KEY_MAX + 2], answer[8];
	size_t n = strlen(key);
	int s, got = -1, ok;
	if (fd < 0 || !n || n >= UH_USBKEEP_KEY_MAX)
		return -1;
	s = ask();
	if (s < 0)
		return -1;
	text[0] = 'P';
	memcpy(text + 1, key, n);
	ok = put(s, text, n + 1, fd) == 0 && get(s, answer, sizeof(answer), &got) > 0 && answer[0] == 'k';
	if (got >= 0)
		close(got);
	close(s);
	return ok ? 0 : -1;
}

int uh_usbkeep_take(char *key, size_t key_size)
{
	char answer[UH_USBKEEP_KEY_MAX + 2];
	int s = ask(), fd = -1, n;
	if (s < 0)
		return -1;
	n = put(s, "G", 1, -1) == 0 ? get(s, answer, sizeof(answer), &fd) : -1;
	close(s);
	if (n < 2 || answer[0] != 'k' || fd < 0) {
		if (fd >= 0)
			close(fd);
		return -1;
	}
	if (key && key_size) {
		strncpy(key, answer + 1, key_size - 1);
		key[key_size - 1] = '\0';
	}
	return fd;
}

void uh_usbkeep_drop(void)
{
	char answer[8];
	int s = ask(), fd = -1;
	if (s < 0)
		return;
	if (put(s, "D", 1, -1) == 0)
		(void)get(s, answer, sizeof(answer), &fd);
	if (fd >= 0)
		close(fd);
	close(s);
}
