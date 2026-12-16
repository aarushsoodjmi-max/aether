/*
 * aipc_daemon - the poll loop shared by Aether's IPC daemons (sessiond, netd, stored).
 *
 * A daemon supplies its AipcService (methods) and an optional periodic tick; this does the
 * rest: creates the discovery directory, listens on <ipc-dir>/NAME.sock, handles SIGTERM/SIGINT
 * (clean exit, socket removed) and ignores SIGPIPE. It logs to stderr, which ASS captures
 * into the service's log file.
 */
#ifndef AETHER_AIPC_DAEMON_H
#define AETHER_AIPC_DAEMON_H

#include <poll.h>
#include "aipc.h"

typedef struct {
    const char        *name;        /* service name: [a-z0-9_-]{1,32} */
    const AipcService *svc;
    void              *ctx;            /* passed to tick, started, the extra_ hooks and stopping */
    void              *svc_ctx;        /* passed to the service handlers; ctx when NULL */
    mode_t             sock_mode;   /* 0666 when it has public methods (the ACL decides), else 0600 */
    int                tick_ms;     /* >0: call tick() at least this often */
    void             (*tick)(void *ctx);   /* called after every wake-up (a request or tick_ms): throttle it yourself */
    void             (*started)(void *ctx);   /* once, after the socket is listening (optional) */
    /* Optional extra descriptors (the seat's client sockets, VT signals): filled before every poll(), at most `max`
     * entries; extra_ready() gets the same array back with revents set. */
    int              (*extra_fds)(void *ctx, struct pollfd *pf, int max);
    void             (*extra_ready)(void *ctx, const struct pollfd *pf, int n);
    void             (*stopping)(void *ctx);  /* once, when the loop ends on SIGTERM/SIGINT, before the socket goes away (optional) */
} AipcDaemon;

/* ipc_dir NULL => $AETHER_IPC_DIR or /run/aether/ipc. Returns the process exit status
 * (0 after a clean signal-driven shutdown, 1 if it could not start). */
int aipc_daemon_run(const AipcDaemon *d, const char *ipc_dir);

#endif
