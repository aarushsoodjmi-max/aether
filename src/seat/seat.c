/* seat - seat0 device access for the active session. See seat.h and docs/seat.md. */
#define _GNU_SOURCE
#include "seat.h"
#include "../auth/auth.h"

#include <drm/drm.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef EVIOCREVOKE
#define EVIOCREVOKE _IOW('E', 0x91, int)
#endif

#define SEAT_MAX_CLIENTS 16
#define SEAT_MAX_DEVS    32
#define SEAT_LINE        256
#define DISABLE_WAIT_MS  500

typedef struct { int fd, id; SeatDevKind kind; } Dev;
typedef struct {
    int      fd;
    char     sid[16];
    unsigned uid;
    Dev      dev[SEAT_MAX_DEVS];
    int      ndev, next_id;
} Client;

struct Seat {
    Users  *u;
    SeatOps ops;
    char    root[256];
    int     lfd;
    Client  c[SEAT_MAX_CLIENTS];
    char    active[16];
    int     active_vt, last_vt;
    char    managed[64];
};

/* ------------------------------------------------------------------ allow-list */

static int all_digits(const char *s, size_t min, size_t max)
{
    size_t n = strlen(s);

    if (n < min || n > max)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (s[i] < '0' || s[i] > '9')
            return 0;
    return 1;
}

SeatDevKind seat_classify_path(const char *p)
{
    if (!p || strstr(p, "..") || strstr(p, "//"))
        return SEAT_DEV_NONE;
    if (strncmp(p, "/dev/dri/card", 13) == 0 && all_digits(p + 13, 1, 2))
        return SEAT_DEV_DRM;
    if (strncmp(p, "/dev/input/event", 16) == 0 && all_digits(p + 16, 1, 3))
        return SEAT_DEV_INPUT;
    if (strncmp(p, "/dev/snd/", 9) == 0) {
        const char *n = p + 9;
        int a, b, used = 0;
        char t;

        if (strcmp(n, "timer") == 0 || strcmp(n, "seq") == 0)
            return SEAT_DEV_AUDIO;
        if (strncmp(n, "controlC", 8) == 0 && all_digits(n + 8, 1, 2))
            return SEAT_DEV_AUDIO;
        if (sscanf(n, "pcmC%dD%d%c%n", &a, &b, &t, &used) == 3 && n[used] == '\0' && (t == 'p' || t == 'c') && a >= 0 && a < 32 &&
            b >= 0 && b < 32)
            return SEAT_DEV_AUDIO;
        return SEAT_DEV_NONE;
    }
    if (strncmp(p, "/dev/aether-test/", 17) == 0) {
        size_t n = strlen(p + 17);

        if (n < 1 || n > 16)
            return SEAT_DEV_NONE;
        for (size_t i = 0; i < n; i++)
            if (!((p[17 + i] >= 'a' && p[17 + i] <= 'z') || (p[17 + i] >= '0' && p[17 + i] <= '9')))
                return SEAT_DEV_NONE;
        return SEAT_DEV_TEST;
    }
    return SEAT_DEV_NONE;
}

/* ------------------------------------------------------------------ real kernel operations */

static int g_test_devices;
static int g_vtfd[64];
static int g_tty0 = -1;
static int g_test_peer[64], g_ntest;

static int real_open(void *ud, const char *path, SeatDevKind *kind)
{
    SeatDevKind k = seat_classify_path(path);
    struct stat st;
    int fd;

    (void)ud;
    if (k == SEAT_DEV_NONE)
        return -1;
    if (k == SEAT_DEV_TEST) {
        int sv[2];

        if (!g_test_devices || g_ntest >= 64 || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0)
            return -1;
        g_test_peer[g_ntest++] = sv[1];                       /* the "device" end stays with the seat */
        (void)!write(sv[1], "A", 1);
        *kind = k;
        return sv[0];
    }
    fd = open(path, (k == SEAT_DEV_INPUT ? O_RDONLY : O_RDWR) | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
    if (fd < 0)
        return -1;
    if (fstat(fd, &st) < 0 || !S_ISCHR(st.st_mode) ||
        major(st.st_rdev) != (k == SEAT_DEV_DRM ? 226u : k == SEAT_DEV_INPUT ? 13u : 116u)) {
        close(fd);                                            /* a node that is not the device class its name claims */
        return -1;
    }
    *kind = k;
    return fd;
}

static void real_revoke(void *ud, int fd, SeatDevKind kind)
{
    (void)ud;
    if (kind == SEAT_DEV_INPUT)
        (void)ioctl(fd, EVIOCREVOKE, 0);
    else if (kind == SEAT_DEV_DRM)
        (void)ioctl(fd, DRM_IOCTL_DROP_MASTER, 0);
    else if (kind == SEAT_DEV_TEST)
        (void)shutdown(fd, SHUT_RDWR);
}

static void real_grant(void *ud, int fd, SeatDevKind kind)
{
    (void)ud;
    if (kind == SEAT_DEV_DRM)
        (void)ioctl(fd, DRM_IOCTL_SET_MASTER, 0);
}

static int real_vt_setup(void *ud, int vt)
{
    char p[24];
    struct vt_mode m;
    int fd;

    (void)ud;
    if (vt < 1 || vt > 63 || g_test_devices)
        return g_test_devices ? 0 : -1;
    snprintf(p, sizeof(p), "/dev/tty%d", vt);
    fd = open(p, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    memset(&m, 0, sizeof(m));
    m.mode = VT_PROCESS;
    m.relsig = SIGUSR1;
    m.acqsig = SIGUSR2;
    if (ioctl(fd, KDSETMODE, KD_GRAPHICS) < 0 || ioctl(fd, KDSKBMODE, K_OFF) < 0 || ioctl(fd, VT_SETMODE, &m) < 0) {
        (void)ioctl(fd, KDSKBMODE, K_UNICODE);
        (void)ioctl(fd, KDSETMODE, KD_TEXT);
        close(fd);
        return -1;
    }
    g_vtfd[vt] = fd;
    return 0;
}

static void real_vt_release(void *ud, int vt)
{
    struct vt_mode m;

    (void)ud;
    if (vt < 1 || vt > 63 || g_vtfd[vt] <= 0)
        return;
    memset(&m, 0, sizeof(m));
    m.mode = VT_AUTO;
    (void)ioctl(g_vtfd[vt], VT_SETMODE, &m);
    (void)ioctl(g_vtfd[vt], KDSKBMODE, K_UNICODE);
    (void)ioctl(g_vtfd[vt], KDSETMODE, KD_TEXT);
    close(g_vtfd[vt]);
    g_vtfd[vt] = 0;
}

static int real_vt_switch(void *ud, int vt)
{
    (void)ud;
    if (g_test_devices)
        return 0;
    if (g_tty0 < 0)
        g_tty0 = open("/dev/tty0", O_RDWR | O_NOCTTY | O_CLOEXEC);
    return g_tty0 >= 0 && ioctl(g_tty0, VT_ACTIVATE, vt) == 0 ? 0 : -1;
}

static void real_vt_ack(void *ud, int vt, int what)
{
    (void)ud;
    if (vt >= 1 && vt <= 63 && g_vtfd[vt] > 0)
        (void)ioctl(g_vtfd[vt], VT_RELDISP, what == 2 ? VT_ACKACQ : (what ? 1 : 0));
}

static int real_vt_current(void *ud)
{
    struct vt_stat st;

    (void)ud;
    if (g_tty0 < 0)
        g_tty0 = open("/dev/tty0", O_RDWR | O_NOCTTY | O_CLOEXEC);
    return g_tty0 >= 0 && ioctl(g_tty0, VT_GETSTATE, &st) == 0 ? (int)st.v_active : -1;
}

const SeatOps *seat_real_ops(int test_devices)
{
    static const SeatOps ops = { NULL, real_open, real_revoke, real_grant, real_vt_setup, real_vt_release, real_vt_switch,
                                 real_vt_ack, real_vt_current };

    g_test_devices = test_devices;
    return &ops;
}

/* ------------------------------------------------------------------ the policy */

static void reply(int fd, const char *msg, int passfd)
{
    struct iovec iov = { (void *)msg, strlen(msg) };
    char ctl[CMSG_SPACE(sizeof(int))];
    struct msghdr mh;

    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    if (passfd >= 0) {
        struct cmsghdr *c;

        memset(ctl, 0, sizeof(ctl));
        mh.msg_control = ctl;
        mh.msg_controllen = sizeof(ctl);
        c = CMSG_FIRSTHDR(&mh);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &passfd, sizeof(int));
    }
    (void)sendmsg(fd, &mh, MSG_NOSIGNAL | MSG_DONTWAIT);
}

static void client_drop_devices(Seat *s, Client *c, int revoke)
{
    for (int i = 0; i < c->ndev; i++) {
        if (revoke)
            s->ops.revoke(s->ops.ud, c->dev[i].fd, c->dev[i].kind);
        close(c->dev[i].fd);
    }
    c->ndev = 0;
}

static void client_close(Seat *s, Client *c)
{
    client_drop_devices(s, c, 1);
    if (c->fd >= 0)
        close(c->fd);
    c->fd = -1;
    c->sid[0] = '\0';
}

static int find_info(Seat *s, const char *sid, UsersSessInfo *out)
{
    UsersSessInfo l[USERS_MAX_SESSIONS];
    int n = users_session_list(s->u, l, USERS_MAX_SESSIONS);

    for (int i = 0; i < n; i++)
        if (strcmp(l[i].id, sid) == 0) {
            *out = l[i];
            return 0;
        }
    return -1;
}

static int seat_capable(const UsersSessInfo *i) { return strcmp(i->type, "graphical") == 0 || strcmp(i->type, "greeter") == 0; }

/* Take everything back from the active session: ask it to stop, give it a moment, then revoke at the kernel. */
static void deactivate_active(Seat *s)
{
    if (!s->active[0])
        return;
    for (int i = 0; i < SEAT_MAX_CLIENTS; i++) {
        Client *c = &s->c[i];

        if (c->fd < 0 || strcmp(c->sid, s->active) != 0)
            continue;
        reply(c->fd, "disable", -1);
        {
            struct pollfd p = { c->fd, POLLIN, 0 };
            char buf[SEAT_LINE];

            while (poll(&p, 1, DISABLE_WAIT_MS) > 0) {
                ssize_t n = recv(c->fd, buf, sizeof(buf) - 1, MSG_DONTWAIT);

                if (n <= 0)
                    break;
                buf[n] = '\0';
                if (strncmp(buf, "disabled", 8) == 0)
                    break;
            }
        }
        for (int d = 0; d < c->ndev;) {          /* input and audio are taken away for good; DRM keeps its description, minus master */
            if (c->dev[d].kind == SEAT_DEV_DRM) {
                s->ops.revoke(s->ops.ud, c->dev[d].fd, SEAT_DEV_DRM);
                d++;
            } else {
                s->ops.revoke(s->ops.ud, c->dev[d].fd, c->dev[d].kind);
                close(c->dev[d].fd);
                c->dev[d] = c->dev[--c->ndev];
            }
        }
    }
    auth_audit(s->root, "SEAT deactivate session=%s", s->active);
    s->last_vt = s->active_vt;
    s->active[0] = '\0';
    s->active_vt = 0;
    (void)users_mark_active(s->u, NULL);
}

static void enable_session(Seat *s, const UsersSessInfo *info)
{
    snprintf(s->active, sizeof(s->active), "%s", info->id);
    s->active_vt = info->vt;
    (void)users_mark_active(s->u, info->id);
    auth_audit(s->root, "SEAT activate session=%s user=%s vt=%d", info->id, info->user, info->vt);
    for (int i = 0; i < SEAT_MAX_CLIENTS; i++) {
        Client *c = &s->c[i];

        if (c->fd < 0 || strcmp(c->sid, info->id) != 0)
            continue;
        for (int d = 0; d < c->ndev; d++)
            s->ops.grant(s->ops.ud, c->dev[d].fd, c->dev[d].kind);
        reply(c->fd, "enable", -1);
    }
}

int seat_activate(Seat *s, const char *sid, char *err, size_t errsz)
{
    UsersSessInfo info;

    if (find_info(s, sid, &info) < 0) {
        snprintf(err, errsz, "no such session: %s", sid);
        return -1;
    }
    if (!seat_capable(&info)) {
        snprintf(err, errsz, "a %s session cannot hold the seat", info.type);
        return -1;
    }
    if (strcmp(s->active, sid) == 0)
        return 0;
    deactivate_active(s);
    if (info.vt > 0 && s->ops.vt_current(s->ops.ud) != info.vt && s->ops.vt_switch(s->ops.ud, info.vt) < 0) {
        snprintf(err, errsz, "cannot switch to vt%d", info.vt);
        return -1;
    }
    enable_session(s, &info);
    return 0;
}

void seat_vt_release_requested(Seat *s)
{
    int vt = s->active[0] ? s->active_vt : s->last_vt;

    if (s->active[0])
        deactivate_active(s);
    s->ops.vt_ack(s->ops.ud, vt, 1);
}

void seat_vt_acquired(Seat *s)
{
    int cur = s->ops.vt_current(s->ops.ud);
    UsersSessInfo l[USERS_MAX_SESSIONS];
    int n = users_session_list(s->u, l, USERS_MAX_SESSIONS);

    for (int i = 0; i < n; i++)
        if (l[i].vt == cur && seat_capable(&l[i]) && cur > 0) {
            s->ops.vt_ack(s->ops.ud, cur, 2);
            if (strcmp(s->active, l[i].id) != 0) {
                deactivate_active(s);
                enable_session(s, &l[i]);
            }
            return;
        }
}

const char *seat_active(const Seat *s) { return s->active; }

int seat_device_count(const Seat *s, const char *sid)
{
    int n = 0;

    for (int i = 0; i < SEAT_MAX_CLIENTS; i++)
        if (s->c[i].fd >= 0 && strcmp(s->c[i].sid, sid) == 0)
            n += s->c[i].ndev;
    return n;
}

/* ------------------------------------------------------------------ session hooks */

static void hook_added(void *ud, const UsersSessInfo *i)
{
    Seat *s = ud;
    char err[160];

    if (!seat_capable(i) || i->vt <= 0)
        return;
    if (i->vt < 64 && s->ops.vt_setup(s->ops.ud, i->vt) == 0)
        s->managed[i->vt] = 1;
    else
        fprintf(stderr, "sessiond: seat: vt%d of %s could not be prepared (the session still works, but VT switching is not guarded)\n", i->vt, i->id);
    if (!s->active[0] && seat_activate(s, i->id, err, sizeof(err)) < 0)
        fprintf(stderr, "sessiond: seat: cannot activate %s: %s\n", i->id, err);
}

static void hook_removed(void *ud, const UsersSessInfo *i)
{
    Seat *s = ud;

    for (int k = 0; k < SEAT_MAX_CLIENTS; k++)
        if (s->c[k].fd >= 0 && strcmp(s->c[k].sid, i->id) == 0)
            client_close(s, &s->c[k]);
    if (strcmp(s->active, i->id) == 0) {
        s->last_vt = s->active_vt;
        s->active[0] = '\0';
        s->active_vt = 0;
        auth_audit(s->root, "SEAT release session=%s (ended)", i->id);
    }
    if (i->vt > 0 && i->vt < 64 && s->managed[i->vt]) {
        s->ops.vt_release(s->ops.ud, i->vt);
        s->managed[i->vt] = 0;
    }
}

static int hook_activate(void *ud, const char *id, char *err, size_t errsz) { return seat_activate(ud, id, err, errsz); }

void seat_attach(Seat *s, Users *u)
{
    UsersHooks h;

    memset(&h, 0, sizeof(h));
    h.ud = s;
    h.session_added = hook_added;
    h.session_removed = hook_removed;
    h.session_activate = hook_activate;
    s->u = u;
    users_set_hooks(u, &h);
}

Seat *seat_new(Users *u, const SeatOps *ops, const char *root)
{
    Seat *s = calloc(1, sizeof(*s));

    if (!s)
        return NULL;
    s->u = u;
    s->ops = *ops;
    s->lfd = -1;
    snprintf(s->root, sizeof(s->root), "%s", root ? root : "");
    for (int i = 0; i < SEAT_MAX_CLIENTS; i++)
        s->c[i].fd = -1;
    return s;
}

void seat_free(Seat *s)
{
    if (!s)
        return;
    for (int i = 0; i < SEAT_MAX_CLIENTS; i++)
        if (s->c[i].fd >= 0)
            client_close(s, &s->c[i]);
    if (s->lfd >= 0)
        close(s->lfd);
    free(s);
}

/* ------------------------------------------------------------------ socket */

int seat_listen(Seat *s, const char *path, char *err, size_t errsz)
{
    struct sockaddr_un sa;
    mode_t um;
    int fd;

    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(sa.sun_path)) {
        snprintf(err, errsz, "socket path too long");
        return -1;
    }
    strcpy(sa.sun_path, path);
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        snprintf(err, errsz, "socket: %s", strerror(errno));
        return -1;
    }
    unlink(path);
    um = umask(0);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || chmod(path, 0666) < 0 || listen(fd, 8) < 0) {
        snprintf(err, errsz, "%s: %s", path, strerror(errno));
        umask(um);
        close(fd);
        return -1;
    }
    umask(um);
    s->lfd = fd;
    return fd;
}

static void accept_client(Seat *s)
{
    int fd = accept4(s->lfd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    struct ucred cr;
    socklen_t len = sizeof(cr);
    UsersSessInfo info;
    Client *c = NULL;

    if (fd < 0)
        return;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) < 0) {
        close(fd);
        return;
    }
    if (users_session_of_pid(s->u, cr.pid, &info) < 0 || info.uid != cr.uid || !seat_capable(&info)) {
        reply(fd, "err not a graphical session of this seat", -1);
        auth_audit(s->root, "SEAT refused connection pid=%ld uid=%u reason=no-session", (long)cr.pid, (unsigned)cr.uid);
        close(fd);
        return;
    }
    for (int i = 0; i < SEAT_MAX_CLIENTS; i++)
        if (s->c[i].fd < 0) {
            c = &s->c[i];
            break;
        }
    if (!c) {
        reply(fd, "err too many clients", -1);
        close(fd);
        return;
    }
    memset(c, 0, sizeof(*c));
    c->fd = fd;
    snprintf(c->sid, sizeof(c->sid), "%s", info.id);
    c->uid = info.uid;
    c->next_id = 1;
    reply(fd, strcmp(s->active, info.id) == 0 ? "ok enabled" : "ok disabled", -1);
}

static void handle_line(Seat *s, Client *c, char *line)
{
    if (strncmp(line, "open ", 5) == 0) {
        SeatDevKind kind = SEAT_DEV_NONE;
        const char *path = line + 5;
        int fd;
        char msg[32];

        if (strcmp(c->sid, s->active) != 0) {
            reply(c->fd, "err session is not active", -1);
            auth_audit(s->root, "SEAT refused open session=%s path=%.60s reason=inactive", c->sid, path);
            return;
        }
        if (seat_classify_path(path) == SEAT_DEV_NONE) {
            reply(c->fd, "err device not allowed", -1);
            auth_audit(s->root, "SEAT refused open session=%s path=%.60s reason=not-allow-listed", c->sid, path);
            return;
        }
        if (c->ndev >= SEAT_MAX_DEVS) {
            reply(c->fd, "err too many devices", -1);
            return;
        }
        fd = s->ops.open_dev(s->ops.ud, path, &kind);
        if (fd < 0) {
            reply(c->fd, "err cannot open device", -1);
            return;
        }
        s->ops.grant(s->ops.ud, fd, kind);
        c->dev[c->ndev].fd = fd;
        c->dev[c->ndev].kind = kind;
        c->dev[c->ndev].id = c->next_id++;
        snprintf(msg, sizeof(msg), "ok %d", c->dev[c->ndev].id);
        c->ndev++;
        reply(c->fd, msg, fd);
    } else if (strncmp(line, "close ", 6) == 0) {
        int id = atoi(line + 6);

        for (int i = 0; i < c->ndev; i++)
            if (c->dev[i].id == id) {
                s->ops.revoke(s->ops.ud, c->dev[i].fd, c->dev[i].kind);
                close(c->dev[i].fd);
                c->dev[i] = c->dev[--c->ndev];
                reply(c->fd, "ok", -1);
                return;
            }
        reply(c->fd, "err no such device", -1);
    } else if (strncmp(line, "switch ", 7) == 0) {
        int vt = atoi(line + 7);

        if (strcmp(c->sid, s->active) != 0) {
            reply(c->fd, "err session is not active", -1);
            return;
        }
        if (vt < 1 || vt > 63 || s->ops.vt_switch(s->ops.ud, vt) < 0) {
            reply(c->fd, "err cannot switch", -1);
            return;
        }
        auth_audit(s->root, "SEAT vt-switch session=%s to=vt%d", c->sid, vt);
        reply(c->fd, "ok", -1);
    } else if (strcmp(line, "disabled") == 0) {
        /* acknowledgement is consumed by deactivate_active; a stray one is harmless */
    } else {
        reply(c->fd, "err unknown request", -1);
    }
}

int seat_poll_fds(Seat *s, struct pollfd *pf, int max)
{
    int n = 0;

    if (s->lfd >= 0 && n < max)
        pf[n++] = (struct pollfd){ s->lfd, POLLIN, 0 };
    for (int i = 0; i < SEAT_MAX_CLIENTS && n < max; i++)
        if (s->c[i].fd >= 0)
            pf[n++] = (struct pollfd){ s->c[i].fd, POLLIN, 0 };
    return n;
}

void seat_poll_ready(Seat *s, const struct pollfd *pf, int n)
{
    for (int i = 0; i < n; i++) {
        if (!(pf[i].revents & (POLLIN | POLLHUP | POLLERR)))
            continue;
        if (pf[i].fd == s->lfd) {
            accept_client(s);
            continue;
        }
        for (int k = 0; k < SEAT_MAX_CLIENTS; k++)
            if (s->c[k].fd == pf[i].fd) {
                char buf[SEAT_LINE + 1];
                ssize_t r = recv(s->c[k].fd, buf, SEAT_LINE, MSG_DONTWAIT);

                if (r <= 0) {
                    client_close(s, &s->c[k]);
                } else {
                    buf[r] = '\0';
                    buf[strcspn(buf, "\r\n")] = '\0';
                    handle_line(s, &s->c[k], buf);
                }
            }
    }
}

void seat_tick(Seat *s) { (void)s; }
