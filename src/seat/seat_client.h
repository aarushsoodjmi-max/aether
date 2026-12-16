/* seat_client - what a compositor links to obtain devices from the seat instead of opening them itself (docs/seat.md). */
#ifndef AETHER_SEAT_CLIENT_H
#define AETHER_SEAT_CLIENT_H

#define AETHER_SEAT_SOCK "/run/aether/seat.sock"

/* Connect to $AETHER_SEAT (or AETHER_SEAT_SOCK when it exists). Returns 0 and remembers the connection, or -1: the caller
 * then opens devices itself (the legacy root-only path, still used by headless tests). */
int  seat_client_connect(void);
int  seat_client_fd(void);                    /* the socket, for poll(); -1 when not connected */
/* open_device: fd of an allow-listed device through the seat, or -1 (errno-free; message via seat_client_error). */
int  seat_client_open(const char *path, int *id);
void seat_client_close_device(int id);
/* Read pending events: returns 1 = enable, 2 = disable (the caller must stop using devices, then call seat_client_disabled),
 * 0 = nothing, -1 = the seat went away. */
int  seat_client_event(void);
void seat_client_disabled(void);              /* acknowledge a disable */
int  seat_client_switch_vt(int vt);           /* ask the seat to change the foreground VT (Ctrl+Alt+Fn) */
const char *seat_client_error(void);
#endif
