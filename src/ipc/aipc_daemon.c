/* aipc_daemon - shared poll loop for Aether IPC daemons. See aipc_daemon.h. */
#define _GNU_SOURCE
#include "aipc_daemon.h"
#include "aperm.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <unistd.h>

int aipc_daemon_run(const AipcDaemon *d, const char *ipc_dir)
{
    char dir[4096], path[4200], err[256];
    sigset_t set;
    int lfd, sfd, rc = 0;
    const char *e;

    if (!d || !d->svc || !aipc_valid_service(d->name)) {
        fprintf(stderr, "aipc daemon: invalid service description\n");
        return 1;
    }
    e = ipc_dir ? ipc_dir : getenv("AETHER_IPC_DIR");
    snprintf(dir, sizeof(dir), "%s", e && *e ? e : AIPC_DEFAULT_DIR);
    if (aperm_ensure_dir(dir, APERM_MODE_RUNDIR, geteuid(), getegid(), err, sizeof(err)) < 0) {
        fprintf(stderr, "%s: cannot prepare %s: %s\n", d->name, dir, err);
        return 1;
    }
    if (aipc_socket_path(path, sizeof(path), dir, d->name) < 0) {
        fprintf(stderr, "%s: socket path too long\n", d->name);
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    sigprocmask(SIG_BLOCK, &set, NULL);
    sfd = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
    if (sfd < 0) {
        fprintf(stderr, "%s: signalfd: %s\n", d->name, strerror(errno));
        return 1;
    }
    lfd = aipc_listen(path, d->sock_mode, err, sizeof(err));
    if (lfd < 0) {
        fprintf(stderr, "%s: cannot listen: %s\n", d->name, err);
        close(sfd);
        return 1;
    }
    fprintf(stderr, "%s: listening on %s\n", d->name, path);
    if (d->started)
        d->started(d->ctx);
    for (;;) {
        struct pollfd pf[2 + 48] = { { lfd, POLLIN, 0 }, { sfd, POLLIN, 0 } };
        int nx = d->extra_fds ? d->extra_fds(d->ctx, pf + 2, 48) : 0;
        int pr = poll(pf, (nfds_t)(2 + nx), d->tick_ms > 0 ? d->tick_ms : -1);

        if (pr < 0 && errno != EINTR) {
            fprintf(stderr, "%s: poll: %s\n", d->name, strerror(errno));
            rc = 1;
            break;
        }
        if (pr > 0 && (pf[1].revents & POLLIN)) {
            struct signalfd_siginfo si;

            if (read(sfd, &si, sizeof(si)) > 0) {
                fprintf(stderr, "%s: stopping (signal %u)\n", d->name, si.ssi_signo);
                break;
            }
        }
        if (pr > 0 && (pf[0].revents & POLLIN))
            aipc_serve_one(lfd, d->svc, d->svc_ctx ? d->svc_ctx : d->ctx, 0);
        if (pr > 0 && nx > 0 && d->extra_ready)
            d->extra_ready(d->ctx, pf + 2, nx);
        if (d->tick)
            d->tick(d->ctx);
    }
    if (d->stopping)
        d->stopping(d->ctx);
    close(lfd);
    unlink(path);
    close(sfd);
    return rc;
}
