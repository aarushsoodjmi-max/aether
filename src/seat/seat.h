/*
 * seat - Aether seat management (P2.6, docs/seat.md). Runs inside sessiond: the session manager knows who the
 * active session of seat0 is, so the same daemon decides who may touch the GPU, the input devices and the sound card.
 *
 * Model (the one libseat/seatd and logind use): graphics and input device nodes stay root-only (0600). An unprivileged
 * compositor never opens them; it asks the seat over /run/aether/seat.sock, and the seat opens the node as root and
 * passes the descriptor (SCM_RIGHTS) -- but ONLY to the active session of the seat. When the active session changes
 * (VT switch, `aether session activate`, termination) the seat takes the access back with the kernel's own revocation:
 *   input   EVIOCREVOKE on the shared open file description: the client's descriptor stops delivering events for good;
 *   DRM     DRM_IOCTL_DROP_MASTER on the shared description: the client can no longer modeset or scan out;
 *   audio   no kernel revocation exists for ALSA descriptors: the seat refuses new opens to inactive sessions and
 *           sends `disable`, but an already-open sound fd cannot be taken back (documented limitation).
 * Client identity is SO_PEERCRED (kernel-provided pid/uid) mapped to a session through the leader's process tree.
 *
 * Wire protocol: AF_UNIX SOCK_SEQPACKET, one text line per packet, at most 256 bytes.
 *   client -> seat   open PATH | close ID | switch N | disabled
 *   seat -> client   ok [ID] (+fd on `open`) | err MESSAGE | enable | disable
 */
#ifndef AETHER_SEAT_H
#define AETHER_SEAT_H

#include <poll.h>
#include <stddef.h>
#include "../users/users.h"

typedef enum { SEAT_DEV_NONE = 0, SEAT_DEV_DRM, SEAT_DEV_INPUT, SEAT_DEV_AUDIO, SEAT_DEV_TEST } SeatDevKind;

/* Everything that touches the kernel goes through this table, so the policy is unit-testable with a fake. */
typedef struct {
    void *ud;
    /* Open an already allow-listed device node as the seat; returns fd (and kind) or -1. */
    int  (*open_dev)(void *ud, const char *path, SeatDevKind *kind);
    void (*revoke)(void *ud, int fd, SeatDevKind kind);        /* take access back from every holder of this description */
    void (*grant)(void *ud, int fd, SeatDevKind kind);         /* give it to the active holder (DRM_IOCTL_SET_MASTER) */
    int  (*vt_setup)(void *ud, int vt);                        /* KD_GRAPHICS, K_OFF, VT_PROCESS for a managed VT */
    void (*vt_release)(void *ud, int vt);                      /* undo vt_setup */
    int  (*vt_switch)(void *ud, int vt);                       /* VT_ACTIVATE */
    void (*vt_ack)(void *ud, int vt, int allow);               /* VT_RELDISP: answer a release request / acknowledge acquire */
    int  (*vt_current)(void *ud);                              /* VT_GETSTATE: the foreground VT, or -1 */
} SeatOps;

typedef struct Seat Seat;

/* Real kernel operations. test_devices != 0 substitutes socketpairs for device nodes (--seat-test-devices, tests only). */
const SeatOps *seat_real_ops(int test_devices);

Seat *seat_new(Users *u, const SeatOps *ops, const char *root);
void  seat_free(Seat *s);
/* Registers the session hooks on `u` (call once). */
void  seat_attach(Seat *s, Users *u);
/* Listening socket (mode 0666: the identity check, not the mode, decides). Returns fd or -1 with err. */
int   seat_listen(Seat *s, const char *path, char *err, size_t errsz);
/* Poll integration for the daemon loop. */
int   seat_poll_fds(Seat *s, struct pollfd *pf, int max);
void  seat_poll_ready(Seat *s, const struct pollfd *pf, int n);
void  seat_tick(Seat *s);
/* Policy entry points (also what the signals and the IPC method call). 0 or -1 with err. */
int   seat_activate(Seat *s, const char *sid, char *err, size_t errsz);
void  seat_vt_release_requested(Seat *s);     /* SIGUSR1: the kernel asks to leave the VT of the active session */
void  seat_vt_acquired(Seat *s);              /* SIGUSR2: a managed VT became the foreground */
const char *seat_active(const Seat *s);       /* id of the active session or "" */
int   seat_device_count(const Seat *s, const char *sid);

/* Allow-list (exposed for tests): the kind of a path, or SEAT_DEV_NONE. */
SeatDevKind seat_classify_path(const char *path);

#endif
