/*
 * ASS control protocol: one text request line per connection, text reply.
 * First reply line starting with "error:" means failure. Same convention as
 * the init control socket, so aetherctl-style clients work unchanged.
 *
 *   list | status NAME | start|stop|restart|enable|disable NAME
 *   logs NAME [N] | events [N]
 *
 * ass_ctl_execute() is independent of any transport (unit-tested directly);
 * ass_ctl_serve() is the UNIX-socket front end.
 */
#define _GNU_SOURCE
#include "ass.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

typedef struct { char *buf; size_t sz, used; } Out;

static void put(Out *o, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (o->used >= o->sz)
        return;
    va_start(ap, fmt);
    n = vsnprintf(o->buf + o->used, o->sz - o->used, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    o->used += (size_t)n < o->sz - o->used ? (size_t)n : o->sz - o->used - 1;
}

static void fmt_duration(long long ms, char *buf, size_t sz)
{
    if (ms < 10000)
        snprintf(buf, sz, "%lld.%03llds", ms / 1000, ms % 1000);
    else
        snprintf(buf, sz, "%llds", ms / 1000);
}

static void print_status(Out *o, const AssManager *m, int idx)
{
    AssStatus st;
    char dur[32], tmp[ASS_RING_LINES * ASS_RING_LEN], *line, *save = NULL;

    ass_mgr_status(m, idx, &st);
    put(o, "%s: %s%s\n", st.name, st.valid ? ass_state_name(st.state) : "unusable",
        st.state == ASS_STARTING && st.pid == 0 && st.valid ? " (pending)" : "");
    if (st.description[0])
        put(o, "  description: %s\n", st.description);
    if (st.pid)
        put(o, "  pid: %d\n", (int)st.pid);
    if (st.uptime_ms) {
        fmt_duration(st.uptime_ms, dur, sizeof(dur));
        put(o, "  uptime: %s\n", dur);
    }
    put(o, "  enabled: %s%s\n", st.enabled ? "yes" : "no",
        st.enabled_overridden ? " (changed by operator)" : " (default)");
    put(o, "  wanted-by: %s\n", ass_target_name(st.wanted_by));
    put(o, "  restarts: %d/%d\n", st.restarts, st.max_restarts);
    if (st.last_signal)
        put(o, "  last exit: killed by signal %d (%s)\n", st.last_signal,
            ass_signal_name(st.last_signal));
    else if (st.last_exit_code >= 0)
        put(o, "  last exit: status %d\n", st.last_exit_code);
    if (st.ndeps) {
        put(o, "  requires:");
        for (int i = 0; i < st.ndeps; i++)
            put(o, "%s %s", i ? "," : "", st.deps[i]);
        put(o, "\n");
    }
    if (st.reason[0])
        put(o, "  reason: %s\n", st.reason);
    ass_mgr_recent_output(m, idx, 5, tmp, sizeof(tmp));
    if (tmp[0]) {
        put(o, "  recent output:\n");
        for (line = strtok_r(tmp, "\n", &save); line;
             line = strtok_r(NULL, "\n", &save))
            put(o, "    %s\n", line);
    }
}

static int parse_count(const char *s, int dflt)
{
    char *end;
    long v;

    if (!s || !*s)
        return dflt;
    v = strtol(s, &end, 10);
    if (*end || v < 1)
        return dflt;
    return v > 64 ? 64 : (int)v;
}

int ass_ctl_execute(AssManager *m, const char *request, char *reply, size_t sz)
{
    Out o = { reply, sz, 0 };
    char req[256], err[256];
    char *verb, *arg, *arg2, *save = NULL;

    if (sz == 0)
        return -1;
    reply[0] = '\0';
    if (!request || strlen(request) >= sizeof(req)) {
        put(&o, "error: request too long\n");
        return -1;
    }
    snprintf(req, sizeof(req), "%s", request);
    req[strcspn(req, "\r\n")] = '\0';
    verb = strtok_r(req, " \t", &save);
    arg = strtok_r(NULL, " \t", &save);
    arg2 = strtok_r(NULL, " \t", &save);
    if (!verb) {
        put(&o, "error: empty request\n");
        return -1;
    }

    if (strcmp(verb, "list") == 0 && !arg) {
        for (int i = 0; i < ass_mgr_count(m); i++) {
            AssStatus st;

            ass_mgr_status(m, i, &st);
            put(&o, "%s %s pid=%d enabled=%s restarts=%d/%d%s%s\n", st.name,
                st.valid ? ass_state_name(st.state) : "unusable", (int)st.pid,
                st.enabled ? "yes" : "no", st.restarts, st.max_restarts,
                st.state == ASS_FAILED || !st.valid ? " reason: " : "",
                st.state == ASS_FAILED || !st.valid ? st.reason : "");
        }
        return 0;
    }
    if (strcmp(verb, "health") == 0 && !arg) {
        AssHealth h;

        ass_mgr_health(m, &h);
        put(&o, "health: %s\n", h.state == ASS_HEALTH_OK ? "ok" : "degraded");
        put(&o, "target: %s\n", ass_target_name(h.target));
        put(&o, "services: %d total, %d running, %d exited, %d inactive, "
                "%d pending, %d stopping, %d failed, %d unusable\n",
            h.total, h.running, h.exited, h.inactive, h.pending, h.stopping,
            h.failed, h.unusable);
        if (h.failed_names[0])
            put(&o, "attention: %s\n", h.failed_names);
        return 0;
    }
    if (strcmp(verb, "events") == 0 && !arg2) {
        char tmp[ASS_EVENT_LINES * (ASS_EVENT_LEN + 1)];

        ass_mgr_recent_events(m, parse_count(arg, 20), tmp, sizeof(tmp));
        put(&o, "%s", tmp);
        return 0;
    }
    if (!arg) {
        put(&o, "error: bad request\n");
        return -1;
    }
    {
        int idx = ass_mgr_find(m, arg);
        int rc = -1;

        if (strcmp(verb, "status") == 0 && !arg2) {
            if (idx < 0) {
                put(&o, "error: unknown service '%s'\n", arg);
                return -1;
            }
            print_status(&o, m, idx);
            return 0;
        }
        if (strcmp(verb, "logs") == 0) {
            char tmp[ASS_RING_LINES * ASS_RING_LEN];

            if (idx < 0) {
                put(&o, "error: unknown service '%s'\n", arg);
                return -1;
            }
            ass_mgr_recent_output(m, idx, parse_count(arg2, 20), tmp, sizeof(tmp));
            put(&o, "%s", tmp);
            return 0;
        }
        if (arg2) {
            put(&o, "error: bad request\n");
            return -1;
        }
        if (strcmp(verb, "start") == 0)
            rc = ass_mgr_start(m, arg, err, sizeof(err));
        else if (strcmp(verb, "stop") == 0)
            rc = ass_mgr_stop(m, arg, err, sizeof(err));
        else if (strcmp(verb, "restart") == 0)
            rc = ass_mgr_restart(m, arg, err, sizeof(err));
        else if (strcmp(verb, "enable") == 0)
            rc = ass_mgr_enable(m, arg, err, sizeof(err));
        else if (strcmp(verb, "disable") == 0)
            rc = ass_mgr_disable(m, arg, err, sizeof(err));
        else {
            put(&o, "error: bad request\n");
            return -1;
        }
        if (rc != 0) {
            put(&o, "error: %s\n", err);
            return -1;
        }
        {
            AssStatus st;

            ass_mgr_status(m, ass_mgr_find(m, arg), &st);
            put(&o, "ok %s %s\n", st.name,
                (strcmp(verb, "enable") == 0 || strcmp(verb, "disable") == 0)
                    ? (st.enabled ? "enabled" : "disabled")
                    : ass_state_name(st.state));
        }
        return 0;
    }
}

int ass_ctl_listen(const char *path, char *err, size_t errsz)
{
    struct sockaddr_un sa;
    int fd;

    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(sa.sun_path)) {
        ass_seterr(err, errsz, "socket path too long: %s", path);
        return -1;
    }
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        ass_seterr(err, errsz, "socket: %s", strerror(errno));
        return -1;
    }
    unlink(path);
    /* Bind under a restrictive umask so the socket is never briefly open. */
    {
        mode_t old = umask(0177);
        int rc = bind(fd, (struct sockaddr *)&sa, sizeof(sa));

        umask(old);
        if (rc < 0 || chmod(path, 0600) < 0 || listen(fd, 8) < 0) {
            ass_seterr(err, errsz, "cannot listen on %s: %s", path,
                       strerror(errno));
            close(fd);
            return -1;
        }
    }
    return fd;
}

void ass_ctl_serve(AssManager *m, int lfd)
{
    int fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
    struct ucred cred;
    socklen_t cl = sizeof(cred);
    struct timeval tv = { 0, 200000 };      /* a stalled client must not block us */
    char req[256], reply[ASS_REPLY_MAX];
    ssize_t n;
    size_t off = 0, len;

    if (fd < 0)
        return;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &cl) < 0 ||
        (cred.uid != 0 && cred.uid != geteuid())) {
        static const char deny[] = "error: permission denied\n";

        if (write(fd, deny, sizeof(deny) - 1) < 0) { /* best effort */ }
        close(fd);
        return;
    }
    n = recv(fd, req, sizeof(req) - 1, 0);
    if (n <= 0) {
        close(fd);
        return;
    }
    req[n] = '\0';
    ass_ctl_execute(m, req, reply, sizeof(reply));
    len = strlen(reply);
    while (off < len) {
        ssize_t w = send(fd, reply + off, len - off, MSG_NOSIGNAL);

        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            break;
        off += (size_t)w;
    }
    close(fd);
}
