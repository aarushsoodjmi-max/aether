/* Device access for the compositor: through the seat when one is available (the normal, unprivileged path), otherwise a
 * plain open() (legacy root-only path, headless tests). With a seat there is NO fallback to open(): a refusal by the seat
 * is final, so an inactive session can never regain a device by opening it itself. See docs/seat.md. */
#ifndef AETHER_DEVOPEN_H
#define AETHER_DEVOPEN_H

int  gui_seat_connect(void);              /* 1 = seat in use, 0 = direct opens */
int  gui_seat_enabled(void);
int  gui_dev_open(const char *path, int flags, int *id);    /* fd or -1 (errno set on the direct path) */
void gui_dev_close(int fd, int id);
#endif
