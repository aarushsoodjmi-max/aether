/* seat_client - see seat_client.h. */
#define _GNU_SOURCE
#include "seat_client.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int g_fd = -1;
static char g_err[128];
static int g_pending_event;

const char *seat_client_error(void) { return g_err; }
int seat_client_fd(void) { return g_fd; }

/* One request/reply exchange; events that arrive in between are remembered. Returns the reply line in buf. */
static int recv_line(char *buf, size_t sz, int *fd_out, int timeout_ms)
{
    for (;;) {
        struct msghdr mh;
        struct iovec iov = { buf, sz - 1 };
        char ctl[CMSG_SPACE(sizeof(int))];
        ssize_t n;
        struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };

        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        mh.msg_control = ctl;
        mh.msg_controllen = sizeof(ctl);
        setsockopt(g_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        n = recvmsg(g_fd, &mh, MSG_CMSG_CLOEXEC);
        if (n <= 0)
            return -1;
        buf[n] = '\0';
        if (fd_out) {
            struct cmsghdr *c;

            *fd_out = -1;
            for (c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c))
                if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
                    memcpy(fd_out, CMSG_DATA(c), sizeof(int));
        }
        if (strcmp(buf, "enable") == 0) { g_pending_event = 1; continue; }
        if (strcmp(buf, "disable") == 0) { g_pending_event = 2; continue; }
        return 0;
    }
}

int seat_client_connect(void)
{
    const char *p = getenv("AETHER_SEAT");
    struct sockaddr_un sa;
    char buf[160];
    int fd;

    if (g_fd >= 0)
        return 0;
    if (!p || !*p)
        p = AETHER_SEAT_SOCK;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(p) >= sizeof(sa.sun_path))
        return -1;
    strcpy(sa.sun_path, p);
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        snprintf(g_err, sizeof(g_err), "%s: %s", p, strerror(errno));
        close(fd);
        return -1;
    }
    g_fd = fd;
    if (recv_line(buf, sizeof(buf), NULL, 2000) < 0 || strncmp(buf, "ok", 2) != 0) {
        snprintf(g_err, sizeof(g_err), "%.120s", strncmp(buf, "err ", 4) == 0 ? buf + 4 : "seat did not accept this process");
        close(g_fd);
        g_fd = -1;
        return -1;
    }
    g_pending_event = strcmp(buf, "ok enabled") == 0 ? 1 : 2;
    return 0;
}

int seat_client_open(const char *path, int *id)
{
    char buf[160], req[300];
    int fd = -1;

    if (g_fd < 0 || strlen(path) > 200)
        return -1;
    snprintf(req, sizeof(req), "open %s", path);
    if (send(g_fd, req, strlen(req), MSG_NOSIGNAL) < 0 || recv_line(buf, sizeof(buf), &fd, 2000) < 0)
        return -1;
    if (strncmp(buf, "ok ", 3) != 0 || fd < 0) {
        snprintf(g_err, sizeof(g_err), "%.120s", strncmp(buf, "err ", 4) == 0 ? buf + 4 : "unexpected reply");
        if (fd >= 0)
            close(fd);
        return -1;
    }
    if (id)
        *id = atoi(buf + 3);
    return fd;
}

void seat_client_close_device(int id)
{
    char req[32], buf[64];

    if (g_fd < 0)
        return;
    snprintf(req, sizeof(req), "close %d", id);
    if (send(g_fd, req, strlen(req), MSG_NOSIGNAL) >= 0)
        (void)recv_line(buf, sizeof(buf), NULL, 2000);
}

int seat_client_event(void)
{
    if (g_fd >= 0 && !g_pending_event) {
        char buf[64];
        ssize_t n = recv(g_fd, buf, sizeof(buf) - 1, MSG_DONTWAIT);

        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK))
            return -1;
        if (n > 0) {
            buf[n] = '\0';
            if (strcmp(buf, "enable") == 0) g_pending_event = 1;
            else if (strcmp(buf, "disable") == 0) g_pending_event = 2;
        }
    }
    {
        int e = g_pending_event;

        g_pending_event = 0;
        return e;
    }
}

void seat_client_disabled(void)
{
    if (g_fd >= 0)
        (void)send(g_fd, "disabled", 8, MSG_NOSIGNAL);
}

int seat_client_switch_vt(int vt)
{
    char req[24], buf[96];

    if (g_fd < 0)
        return -1;
    snprintf(req, sizeof(req), "switch %d", vt);
    if (send(g_fd, req, strlen(req), MSG_NOSIGNAL) < 0 || recv_line(buf, sizeof(buf), NULL, 2000) < 0)
        return -1;
    return strncmp(buf, "ok", 2) == 0 ? 0 : -1;
}
