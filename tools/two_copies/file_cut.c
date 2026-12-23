/*
 * The power goes while a script writes a file of the settings part (LD_PRELOAD for the simulated camera's busybox).
 * Every change of a file below $UHC_SETTINGS is counted in $UHC_CUT_COUNT: emptied by an open, written, renamed,
 * removed. Change number $UHC_CUT stops in its middle (a write: half of its bytes; a rename: not done) and nothing
 * after it reaches a file: what jffs2 on NOR keeps, where every change is a node of its own, written in order.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define REAL(name) ((__typeof__(&name))dlsym(RTLD_NEXT, #name))

static int below(const char *path)
{
	const char *root = getenv("UHC_SETTINGS");
	char dir[PATH_MAX], full[PATH_MAX], *slash;

	if (!root || !path)
		return 0;
	snprintf(dir, sizeof(dir), "%s", path);
	slash = strrchr(dir, '/');
	if (slash)
		*slash = 0;
	if (!realpath(slash ? (dir[0] ? dir : "/") : ".", full))
		return 0;
	return !strncmp(full, root, strlen(root));
}

static int fd_below(int fd)
{
	const char *root = getenv("UHC_SETTINGS");
	char link[64], full[PATH_MAX];
	ssize_t n;

	if (!root)
		return 0;
	snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
	n = readlink(link, full, sizeof(full) - 1);
	if (n < 0)
		return 0;
	full[n] = 0;
	return !strncmp(full, root, strlen(root));
}

/* -1: before the cut, 0: this change is cut in its middle, 1: the power is gone */
static int change(void)
{
	long cut = getenv("UHC_CUT") ? atol(getenv("UHC_CUT")) : LONG_MAX, count;
	int fd = REAL(open)(getenv("UHC_CUT_COUNT"), O_RDWR | O_CREAT | O_APPEND, 0644);

	count = lseek(fd, 0, SEEK_END) + 1;
	if (count <= cut && REAL(write)(fd, "x", 1) != 1)
		abort();
	close(fd);
	return count < cut ? -1 : count > cut;
}

static int opened(const char *path, int flags, mode_t mode)
{
	struct stat st;

	if ((flags & O_ACCMODE) != O_RDONLY && below(path)) {
		int there = !stat(path, &st);

		if (((flags & O_TRUNC) && there && st.st_size) || ((flags & O_CREAT) && !there)) {
			if (change() == 1)
				return REAL(open)("/dev/null", O_WRONLY);
		}
	}
	return REAL(open)(path, flags, mode);
}

int open(const char *path, int flags, ...)
{
	va_list ap;
	mode_t mode;

	va_start(ap, flags);
	mode = flags & O_CREAT ? va_arg(ap, int) : 0;
	va_end(ap);
	return opened(path, flags, mode);
}

int open64(const char *path, int flags, ...)
{
	va_list ap;
	mode_t mode;

	va_start(ap, flags);
	mode = flags & O_CREAT ? va_arg(ap, int) : 0;
	va_end(ap);
	return opened(path, flags | O_LARGEFILE, mode);
}

ssize_t write(int fd, const void *data, size_t size)
{
	int now = size && fd_below(fd) ? change() : -1;

	if (now == 1)
		return size;
	if (now == 0)
		return REAL(write)(fd, data, size / 2) < 0 ? -1 : (ssize_t)size;
	return REAL(write)(fd, data, size);
}

ssize_t sendfile64(int out, int in, off64_t *offset, size_t count)
{
	(void)out, (void)in, (void)offset, (void)count;
	errno = EINVAL; /* busybox then reads and writes */
	return -1;
}

ssize_t sendfile(int out, int in, off_t *offset, size_t count)
{
	(void)out, (void)in, (void)offset, (void)count;
	errno = EINVAL;
	return -1;
}

int rename(const char *from, const char *to)
{
	return below(to) && change() >= 0 ? 0 : REAL(rename)(from, to);
}

int unlink(const char *path)
{
	return below(path) && !access(path, F_OK) && change() == 1 ? 0 : REAL(unlink)(path);
}
