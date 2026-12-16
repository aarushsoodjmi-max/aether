/* aether-sessiond: user, group and session service, authentication of sessions, and the seat. See docs/users-sessions.md,
 * docs/authentication.md and docs/seat.md. */
#define _GNU_SOURCE
#include "users.h"
#include "../ipc/aipc_daemon.h"
#include "../seat/seat.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <unistd.h>

typedef struct { Users *u; Seat *seat; int vtsig; } Ctx;

static void tick(void *ctx) { users_tick(((Ctx *)ctx)->u); }

/* poll slot 0 = the VT signals (SIGUSR1: leave the VT, SIGUSR2: a managed VT arrived), then the seat's sockets. */
static int extra_fds(void *ctx, struct pollfd *pf, int max)
{
    Ctx *c = ctx;
    int n = 0;

    if (!c->seat)
        return 0;
    if (c->vtsig >= 0 && n < max)
        pf[n++] = (struct pollfd){ c->vtsig, POLLIN, 0 };
    return n + seat_poll_fds(c->seat, pf + n, max - n);
}

static void extra_ready(void *ctx, const struct pollfd *pf, int n)
{
    Ctx *c = ctx;
    int skip = 0;

    if (c->vtsig >= 0 && n > 0 && pf[0].fd == c->vtsig) {
        skip = 1;
        if (pf[0].revents & POLLIN) {
            struct signalfd_siginfo si;

            while (read(c->vtsig, &si, sizeof(si)) == (ssize_t)sizeof(si)) {
                if (si.ssi_signo == SIGUSR1)
                    seat_vt_release_requested(c->seat);
                else if (si.ssi_signo == SIGUSR2)
                    seat_vt_acquired(c->seat);
            }
        }
    }
    seat_poll_ready(c->seat, pf + skip, n - skip);
}

int main(int argc, char **argv)
{
    const char *root = "", *ipc = NULL, *seat_sock = "/run/aether/seat.sock";
    int use_seat = 1, test_devices = 0;
    Ctx c = { NULL, NULL, -1 };
    AipcDaemon d;
    int rc;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
            root = argv[++i];
        } else if (strcmp(argv[i], "--ipc-dir") == 0 && i + 1 < argc) {
            ipc = argv[++i];
        } else if (strcmp(argv[i], "--seat-sock") == 0 && i + 1 < argc) {
            seat_sock = argv[++i];
        } else if (strcmp(argv[i], "--no-seat") == 0) {
            use_seat = 0;
        } else if (strcmp(argv[i], "--seat-test-devices") == 0) {
            test_devices = 1;                 /* TESTS ONLY: socketpairs instead of device nodes, no VT ioctls */
        } else {
            fprintf(stderr, "usage: aether-sessiond [--root DIR] [--ipc-dir DIR] [--seat-sock PATH] [--no-seat] [--seat-test-devices]\n");
            return strcmp(argv[i], "--help") == 0 ? 0 : 2;
        }
    }
    c.u = users_new(root);
    if (!c.u) {
        fprintf(stderr, "sessiond: out of memory or root path too long\n");
        return 1;
    }
    if (use_seat) {
        char err[200];
        sigset_t set;

        c.seat = seat_new(c.u, seat_real_ops(test_devices), root);
        if (!c.seat) {
            fprintf(stderr, "sessiond: seat: out of memory\n");
            return 1;
        }
        seat_attach(c.seat, c.u);
        if (seat_listen(c.seat, seat_sock, err, sizeof(err)) < 0) {
            fprintf(stderr, "sessiond: seat: cannot listen: %s (continuing without device access for graphical sessions)\n", err);
        } else {
            fprintf(stderr, "sessiond: seat0 listening on %s%s\n", seat_sock, test_devices ? " (TEST DEVICES: no real hardware access)" : "");
        }
        sigemptyset(&set);
        sigaddset(&set, SIGUSR1);
        sigaddset(&set, SIGUSR2);
        sigprocmask(SIG_BLOCK, &set, NULL);
        c.vtsig = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
    }
    memset(&d, 0, sizeof(d));
    d.name = "sessiond";
    d.svc = users_service();
    d.ctx = &c;
    d.svc_ctx = c.u;                    /* the user/session handlers work on the Users object; tick and the seat poll slots on Ctx */
    d.sock_mode = 0666;                 /* read methods are public; the ACL protects the rest */
    d.tick_ms = 1000;
    d.tick = tick;
    d.extra_fds = extra_fds;
    d.extra_ready = extra_ready;
    rc = aipc_daemon_run(&d, ipc);
    seat_free(c.seat);
    users_free(c.u);
    return rc;
}
