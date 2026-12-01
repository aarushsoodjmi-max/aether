/*
 * aether-svcd: the Aether System Services daemon.
 *
 *   aether-svcd [--defs DIR] [--state DIR] [--run DIR] [--log DIR]
 *               [--shutdown-ms N] [--user] [--no-autostart]
 *
 * System instance (default, started by Aether Init as an ordinary service,
 * see config/services/ass.conf):
 *   defs  /etc/aether/ass/services    state /var/lib/aether/ass
 *   run   /run/aether/ass             log   /var/log/aether/ass
 * --user selects per-user locations (XDG) for an unprivileged instance.
 *
 * SIGTERM / SIGINT: orderly shutdown (reverse dependency order, bounded by
 * --shutdown-ms, default 4000 < init's 5 s grace). A second signal during
 * shutdown kills everything immediately.
 * Init only needs: start it, restart it if it dies, SIGTERM it at shutdown.
 */
#define _GNU_SOURCE
#include "ass.h"
#include "../core/config.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <unistd.h>

static int usage(FILE *f, int rc)
{
    fprintf(f, "Usage: aether-svcd [--defs DIR] [--state DIR] [--run DIR] "
               "[--log DIR]\n                   [--shutdown-ms N] [--user] "
               "[--no-autostart]\n                   [--target rescue|multi-user|graphical] "
               "[--target-file FILE] [--config DIR]\n");
    return rc;
}

/* Boot target: --target wins; else the file init wrote (system instance only).
 * Missing file = ASS_TARGET_ANY (v0.1 behaviour: every enabled service starts).
 * A present but invalid file is reported and treated as multi-user. */
static int read_target_file(const char *path)
{
    char buf[64];
    FILE *f = fopen(path, "r");
    int t;

    if (!f)
        return ASS_TARGET_ANY;
    if (!fgets(buf, sizeof(buf), f))
        buf[0] = '\0';
    fclose(f);
    buf[strcspn(buf, "\r\n")] = '\0';
    t = ass_target_parse(buf);
    if (t < 0) {
        fprintf(stderr, "aether-svcd: %s: invalid boot target '%.20s'; using multi-user\n", path, buf);
        return ASS_TARGET_MULTI_USER;
    }
    return t;
}

static void join(char *dst, size_t sz, const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);

    if (la + lb + 1 > sz) {                 /* too long: refuse, not truncate */
        dst[0] = '\0';
        return;
    }
    memcpy(dst, a, la);
    memcpy(dst + la, b, lb + 1);
}

static void user_dirs(char *defs, char *state, char *run, char *log, size_t sz)
{
    const char *home = getenv("HOME"), *xrt = getenv("XDG_RUNTIME_DIR");
    const char *xcfg = getenv("XDG_CONFIG_HOME"), *xst = getenv("XDG_STATE_HOME");
    char cfg[PATH_MAX], st[PATH_MAX], tmp[64];

    if (!home)
        home = "/tmp";
    if (xcfg && *xcfg)
        snprintf(cfg, sizeof(cfg), "%.*s", 3000, xcfg);
    else
        join(cfg, sizeof(cfg), home, "/.config");
    if (xst && *xst)
        snprintf(st, sizeof(st), "%.*s", 3000, xst);
    else
        join(st, sizeof(st), home, "/.local/state");
    join(defs, sz, cfg, "/aether/ass/services");
    join(state, sz, st, "/aether/ass/state");
    join(log, sz, st, "/aether/ass/log");
    if (xrt && *xrt) {
        snprintf(tmp, sizeof(tmp), "%s", "/aether/ass");
        join(run, sz, xrt, tmp);
    } else {
        snprintf(tmp, sizeof(tmp), "/tmp/aether-ass-%d", (int)geteuid());
        snprintf(run, sz, "%s", tmp);
    }
}

int main(int argc, char **argv)
{
    char defs[PATH_MAX] = "/etc/aether/ass/services";
    char state[PATH_MAX] = "/var/lib/aether/ass";
    char run[PATH_MAX] = "/run/aether/ass";
    char logd[PATH_MAX] = "/var/log/aether/ass";
    long shutdown_ms = 0;                 /* 0: derive from services.conf */
    int autostart = 1, user_mode = 0, target = -1;
    const char *config_dir = AETHER_CONFIG_DIR;
    const char *target_file = AETHER_RUN_TARGET_FILE;
    AetherConfig acfg;
    AetherConfigReport arep;
    char err[256], sockpath[PATH_MAX + 16];
    AssConfig cfg;
    AssManager *m;
    sigset_t set;
    int sfd, lfd, rc = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        char *val = (i + 1 < argc) ? argv[i + 1] : NULL;

        if (strcmp(a, "--user") == 0) {
            user_mode = 1;
            user_dirs(defs, state, run, logd, PATH_MAX);
        } else if (strcmp(a, "--no-autostart") == 0) {
            autostart = 0;
        } else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            return usage(stdout, 0);
        } else if (val && strcmp(a, "--defs") == 0) {
            snprintf(defs, sizeof(defs), "%s", val); i++;
        } else if (val && strcmp(a, "--state") == 0) {
            snprintf(state, sizeof(state), "%s", val); i++;
        } else if (val && strcmp(a, "--run") == 0) {
            snprintf(run, sizeof(run), "%s", val); i++;
        } else if (val && strcmp(a, "--log") == 0) {
            snprintf(logd, sizeof(logd), "%s", val); i++;
        } else if (val && strcmp(a, "--target") == 0) {
            target = ass_target_parse(val);
            if (target < 0) {
                fprintf(stderr, "aether-svcd: bad --target (rescue, multi-user or graphical)\n");
                return 2;
            }
            i++;
        } else if (val && strcmp(a, "--target-file") == 0) {
            target_file = val; i++;
        } else if (val && strcmp(a, "--config") == 0) {
            config_dir = val; i++;
        } else if (val && strcmp(a, "--shutdown-ms") == 0) {
            char *end;

            shutdown_ms = strtol(val, &end, 10);
            if (*end || shutdown_ms < 100 || shutdown_ms > 600000) {
                fprintf(stderr, "aether-svcd: bad --shutdown-ms\n");
                return 2;
            }
            i++;
        } else {
            return usage(stderr, 2);
        }
    }

    /* Core configuration (system instance only): the stop grace and the
     * per-service log size come from /etc/aether. Never fatal. */
    aether_config_load(user_mode ? "/nonexistent" : config_dir, &acfg, &arep);
    if (!user_mode && arep.issue_count > 0)
        aether_config_print_issues(stderr, &arep, "aether-svcd: ");
    if (shutdown_ms == 0) {
        shutdown_ms = acfg.services.stop_grace_ms - 1000;   /* stay inside init's grace */
        if (shutdown_ms < 500)
            shutdown_ms = 500;
        if (user_mode)
            shutdown_ms = ASS_SHUTDOWN_DEFAULT_MS;
    }
    if (target < 0)
        target = user_mode ? ASS_TARGET_ANY : read_target_file(target_file);

    memset(&cfg, 0, sizeof(cfg));
    cfg.target = target;
    if (!user_mode)
        cfg.log_max_bytes = (size_t)acfg.logging.service_max_size_kb * 1024;
    cfg.defs_dir = defs;
    cfg.state_dir = state;
    cfg.run_dir = run;
    cfg.log_dir = logd;
    cfg.log_mirror_fd = STDERR_FILENO;       /* init sends stderr to its log */
    cfg.reap_all = 1;
    cfg.shutdown_ms = shutdown_ms;

    /* Signals are consumed synchronously; none has a handler. */
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    sigprocmask(SIG_BLOCK, &set, NULL);
    signal(SIGPIPE, SIG_IGN);
    sfd = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
    if (sfd < 0) {
        fprintf(stderr, "aether-svcd: signalfd: %s\n", strerror(errno));
        return 1;
    }
    /* Adopt grandchildren whose parent died, so nothing is left a zombie. */
    prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0);

    m = ass_mgr_new(&cfg, err, sizeof(err));
    if (!m) {
        fprintf(stderr, "aether-svcd: %s\n", err);
        return 1;
    }
    snprintf(sockpath, sizeof(sockpath), "%s/ass.sock", run);
    lfd = ass_ctl_listen(sockpath, err, sizeof(err));
    if (lfd < 0)                              /* services still run, just no control */
        fprintf(stderr, "aether-svcd: control socket unavailable: %s\n", err);
    if (autostart) {
        int n = ass_mgr_start_enabled(m);

        fprintf(stderr, "aether-svcd: ready; target %s; %d of %d service(s) scheduled\n",
                ass_target_name(target), n, ass_mgr_count(m));
    }

    for (;;) {
        struct pollfd pfd[2 + ASS_MAX_SERVICES];
        int fds[ASS_MAX_SERVICES], np, npoll = 0, stop = 0;
        long to;

        ass_mgr_tick(m);
        to = ass_mgr_next_timeout_ms(m);
        if (to < 0 || to > 1000)
            to = 1000;
        pfd[npoll++] = (struct pollfd){ sfd, POLLIN, 0 };
        if (lfd >= 0)
            pfd[npoll++] = (struct pollfd){ lfd, POLLIN, 0 };
        np = ass_mgr_pipe_fds(m, fds, ASS_MAX_SERVICES);
        for (int i = 0; i < np; i++)
            pfd[npoll++] = (struct pollfd){ fds[i], POLLIN, 0 };
        if (poll(pfd, (nfds_t)npoll, (int)to) < 0 && errno != EINTR)
            continue;

        if (pfd[0].revents & POLLIN) {
            struct signalfd_siginfo ssi;

            while (read(sfd, &ssi, sizeof(ssi)) == (ssize_t)sizeof(ssi))
                if (ssi.ssi_signo == SIGTERM || ssi.ssi_signo == SIGINT)
                    stop = 1;
        }
        if (stop)
            break;
        if (lfd >= 0 && (pfd[1].revents & POLLIN))
            ass_ctl_serve(m, lfd);
    }

    /* Orderly shutdown; a second TERM/INT escalates to SIGKILL at once. */
    ass_mgr_shutdown_begin(m);
    {
        long long hard = ass_now_ms() + shutdown_ms + ASS_KILL_WAIT_MS + 500;

        while (!ass_mgr_shutdown_done(m) && ass_now_ms() < hard) {
            struct pollfd p = { sfd, POLLIN, 0 };
            long to = ass_mgr_next_timeout_ms(m);

            if (to < 0 || to > 50)
                to = 50;
            if (poll(&p, 1, (int)to) > 0) {
                struct signalfd_siginfo ssi;

                while (read(sfd, &ssi, sizeof(ssi)) == (ssize_t)sizeof(ssi)) {
                    if (ssi.ssi_signo == SIGTERM || ssi.ssi_signo == SIGINT)
                        ass_mgr_shutdown_force(m);
                }
            }
            ass_mgr_tick(m);              /* also drains service output */
        }
    }
    rc = ass_mgr_shutdown_done(m) ? 0 : 1;
    fprintf(stderr, "aether-svcd: shutdown %s\n", rc ? "INCOMPLETE" : "complete");
    if (lfd >= 0) {
        close(lfd);
        unlink(sockpath);
    }
    ass_mgr_free(m);
    return rc;
}
