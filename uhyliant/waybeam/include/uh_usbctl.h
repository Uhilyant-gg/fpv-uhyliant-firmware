#ifndef UH_USBCTL_H
#define UH_USBCTL_H

/*
 * FPV Uhyliant: camera 2's picture settings on the device itself (V4L2 controls), GET /api/v1/usbctl — see
 * include/uh_usbctl_core.h. uh_pip's worker owns the device: it tells this module when one is opened (attach: its
 * controls read, 50 Hz power-line set, the kept choices put on it) and before it is closed (detach); the HTTP handler
 * only touches the device between the two, under this module's lock. NOT verified on the real SSC30KQ yet.
 */

void uh_usbctl_start(void);
/* as_it_runs: the device's stream was kept over a restart of the video service and is taken as it runs: nothing is
 * put on it and nothing is asked of it now (what was put on it when it was started is still on it). */
void uh_usbctl_attach(int fd, const char *id, int as_it_runs);
/* The stream started (some devices reset their controls with it): the kept choices put on again. */
void uh_usbctl_reapply(void);
/* Now and then while the device gives pictures: kept choices that could not be put when it was opened or started
 * (it had just let a request run out and was left alone for a while) are put now. Nothing is asked when none is owed. */
void uh_usbctl_settle(void);
void uh_usbctl_detach(void);
/* Counts the pilot's changes of the device's picture settings (any thread): uh_pip learns the grabber's black bands
 * anew after one (bench 2.1.44 bug 6: brightness max → «Авто» left black edges until a reboot). */
unsigned uh_usbctl_changes(void);

#endif
