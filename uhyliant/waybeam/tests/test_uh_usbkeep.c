/* FPV Uhyliant: the keeper of a started USB video device (uhuvchold, src/uh_uvchold.c) and the video service's side
 * of it (src/uh_usbkeep.c), talking over a real socket between two real processes: the file given by one «video
 * service» is the same open file the next one takes (bench 2.1.49: the stream must live through a restart of the
 * video service). What the kernel does with a V4L2 file kept this way is played in test_uh_pip_swap.c. */
#define UH_UVCHOLD_NO_MAIN
#include "../src/uh_usbkeep.c"
#include "../src/uh_uvchold.c"

#include <assert.h>
#include <sys/wait.h>
#include <time.h>

static double now_s(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* One «video service»: a process of its own that does its part and ends (its handles close with it). */
#define SERVICE(body)                                                                                                  \
	do {                                                                                                           \
		pid_t p_ = fork();                                                                                     \
		int st_ = 0;                                                                                           \
		assert(p_ >= 0);                                                                                       \
		if (!p_) {                                                                                             \
			body;                                                                                          \
			_exit(0);                                                                                      \
		}                                                                                                      \
		assert(waitpid(p_, &st_, 0) == p_);                                                                    \
		assert(WIFEXITED(st_) && WEXITSTATUS(st_) == 0);                                                       \
	} while (0)

int main(void)
{
	char key[UH_USBKEEP_KEY_MAX + 1], file[] = "/tmp/uhkeep-test-XXXXXX", big[400];
	double t;
	pid_t keeper;
	int fd, i;

	/* no keeper at all (an older image, a keeper that died): nothing kept, and nobody waits for it */
	(void)unlink(UH_USBKEEP_SOCK);
	t = now_s();
	assert(uh_usbkeep_take(key, sizeof(key)) < 0);
	uh_usbkeep_drop();
	fd = mkstemp(file);
	assert(fd >= 0);
	assert(uh_usbkeep_give(fd, "id=1:2") != 0);
	assert(now_s() - t < 1.0);
	close(fd);

	keeper = fork();
	assert(keeper >= 0);
	if (!keeper)
		_exit(keep(UH_USBKEEP_SOCK));
	for (i = 0; i < 200 && access(UH_USBKEEP_SOCK, F_OK) != 0; i++)
		usleep(10000);

	assert(uh_usbkeep_take(key, sizeof(key)) < 0); /* nothing kept yet */

	/* the first video service starts the device and ends; its file lives on in the keeper */
	SERVICE({
		int f = open(file, O_RDWR);
		assert(f >= 0);
		assert(write(f, "started", 7) == 7); /* the open file's own state: where it writes next */
		assert(uh_usbkeep_give(f, "id=32c9:2004 node=0 fourcc=1196444237 w=640 h=512 bufs=3") == 0);
	});
	/* the next one takes the very same open file (not the same path opened again: it writes on from 7) */
	SERVICE({
		char k[UH_USBKEEP_KEY_MAX + 1];
		int f = uh_usbkeep_take(k, sizeof(k));
		assert(f >= 0);
		assert(!strcmp(k, "id=32c9:2004 node=0 fourcc=1196444237 w=640 h=512 bufs=3"));
		assert(lseek(f, 0, SEEK_CUR) == 7);
		assert(write(f, "+on", 3) == 3);
	});
	/* and the one after it again: taking does not take it away from the keeper */
	SERVICE({
		char k[UH_USBKEEP_KEY_MAX + 1];
		int f = uh_usbkeep_take(k, sizeof(k));
		assert(f >= 0 && lseek(f, 0, SEEK_CUR) == 10);
	});
	/* another device comes: the old file is let go, the new one is kept */
	SERVICE({
		int f = open(file, O_RDONLY);
		assert(f >= 0);
		assert(uh_usbkeep_give(f, "id=534d:2109") == 0);
	});
	fd = uh_usbkeep_take(key, sizeof(key));
	assert(fd >= 0 && !strcmp(key, "id=534d:2109") && lseek(fd, 0, SEEK_CUR) == 0);
	close(fd);
	/* told to let go (the device is to be stopped after all: the station chose another one) */
	uh_usbkeep_drop();
	assert(uh_usbkeep_take(key, sizeof(key)) < 0);
	/* a key too long for the wire is refused, never cut into another device's key */
	memset(big, 'x', sizeof(big) - 1);
	big[sizeof(big) - 1] = '\0';
	fd = open(file, O_RDONLY);
	assert(uh_usbkeep_give(fd, big) != 0);
	assert(uh_usbkeep_take(key, sizeof(key)) < 0);
	close(fd);
	/* rubbish on the socket does not stop it */
	{
		struct sockaddr_un a;
		int s = socket(AF_UNIX, SOCK_STREAM, 0);
		memset(&a, 0, sizeof(a));
		a.sun_family = AF_UNIX;
		strcpy(a.sun_path, UH_USBKEEP_SOCK);
		assert(connect(s, (struct sockaddr *)&a, sizeof(a)) == 0);
		assert(write(s, "?\xff\x00zzz", 6) == 6);
		close(s);
		s = socket(AF_UNIX, SOCK_STREAM, 0);
		assert(connect(s, (struct sockaddr *)&a, sizeof(a)) == 0);
		close(s); /* said nothing */
	}
	fd = open(file, O_RDONLY);
	assert(uh_usbkeep_give(fd, "id=1:2") == 0);
	close(fd);
	fd = uh_usbkeep_take(key, sizeof(key));
	assert(fd >= 0 && !strcmp(key, "id=1:2"));
	close(fd);

	/* the port's power: a hub that is not there cannot be asked (2), never «done» */
	assert(power(250, 250, 1, 1) == 2);
	assert(reset(250, 250) == 2);

	kill(keeper, SIGTERM);
	(void)waitpid(keeper, NULL, 0);
	(void)unlink(UH_USBKEEP_SOCK);
	(void)unlink(file);
	printf("uh_usbkeep: all passed\n");
	return 0;
}
