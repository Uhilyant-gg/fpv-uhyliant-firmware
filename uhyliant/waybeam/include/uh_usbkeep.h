/*
 * FPV Uhyliant: a started USB video device is never stopped while it is plugged in (bench 2.1.49).
 *
 * The owner's thermal camera (32c9:2004) does not survive its stream being stopped: after the first stop (the window
 * of camera 2 closed, the video service restarted, the camera restarted) it answers nothing (-71) until its power is
 * cut. The stream of a V4L2 device ends when the file that started it is closed, and every restart of the video
 * service (a new sensor mode, a hang, an update of its settings: a new process each time) closed it.
 *
 * So a small program of its own, uhuvchold (src/uh_uvchold.c, started by S60uhuvc), keeps a second handle of that
 * same open file: the stream lives on while the video service is gone, and the next one takes the file back as it is
 * (same buffers, no stop, no start). Any UVC device and any capture card: one that would have survived a stop is
 * simply not stopped either.
 *
 * key: what the stream is («id=32c9:2004 node=0 fourcc=1196444237 w=640 h=512 fps=50 bufs=3»), so the taker can tell
 * whether it is the device and the picture it wants.
 */
#ifndef UH_USBKEEP_H
#define UH_USBKEEP_H

#include <stddef.h>

#ifndef UH_USBKEEP_SOCK
#define UH_USBKEEP_SOCK "/tmp/uhuvchold.sock"
#endif
#define UH_USBKEEP_KEY_MAX 120

/* A second handle of fd is kept outside this process under key. 0 = kept. */
int uh_usbkeep_give(int fd, const char *key);
/* The kept file (this process's own handle of it now) and its key; -1 = none kept, or no keeper. */
int uh_usbkeep_take(char *key, size_t key_size);
/* The keeper lets its handle go (the stream ends when ours is closed too). */
void uh_usbkeep_drop(void);

#endif /* UH_USBKEEP_H */
