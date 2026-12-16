/* logincommon - see logincommon.h */
#define _GNU_SOURCE
#include "logincommon.h"
#include "../ipc/aipc.h"
#include "../ipc/aperm.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static int pw_parse(const char *line, PwEnt *o)
{
    char buf[1024], *f[8];
    int n = 0;

    if (strlen(line) >= sizeof(buf))
        return -1;
    strcpy(buf, line);
    f[n++] = buf;
    for (char *c = buf; *c && n < 7; c++)
        if (*c == ':') { *c = '\0'; f[n++] = c + 1; }
    if (n < 7 || strlen(f[0]) > 32 || strlen(f[4]) > 80 || strlen(f[5]) > 255 || strlen(f[6]) > 255)
        return -1;
    memset(o, 0, sizeof(*o));
    strcpy(o->name, f[0]); strcpy(o->gecos, f[4]); strcpy(o->home, f[5]); strcpy(o->shell, f[6]);
    o->uid = (unsigned)strtoul(f[2], NULL, 10);
    o->gid = (unsigned)strtoul(f[3], NULL, 10);
    return aperm_valid_username(o->name) ? 0 : -1;
}

static char *slurp(const char *root, const char *rel)
{
    char p[400];

    snprintf(p, sizeof(p), "%s%s", root ? root : "", rel);
    return aperm_read_file(p, 1024 * 1024, NULL, NULL, 0);
}

static int pw_find(const char *root, const char *name, long uid, PwEnt *out)
{
    char *t = slurp(root, "/etc/passwd"), *save = NULL, *ln;
    int rc = -1;

    if (!t)
        return -1;
    for (ln = strtok_r(t, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        PwEnt e;

        if (ln[0] == '#' || pw_parse(ln, &e) < 0)
            continue;
        if ((name && strcmp(e.name, name) == 0) || (!name && (long)e.uid == uid)) {
            *out = e;
            rc = 0;
            break;
        }
    }
    free(t);
    return rc;
}

int pw_by_name(const char *root, const char *name, PwEnt *out) { return name && aperm_valid_username(name) ? pw_find(root, name, -1, out) : -1; }
int pw_by_uid(const char *root, unsigned uid, PwEnt *out) { return pw_find(root, NULL, (long)uid, out); }

static int member_of(const char *members, const char *user)
{
    size_t ul = strlen(user);

    for (const char *p = members; *p;) {
        const char *e = strchr(p, ',');
        size_t l = e ? (size_t)(e - p) : strlen(p);

        if (l == ul && strncmp(p, user, ul) == 0)
            return 1;
        p += l + (e ? 1 : 0);
        if (!e)
            break;
    }
    return 0;
}

int pw_groups(const char *root, const char *user, unsigned primary, gid_t *out, int max)
{
    char *t = slurp(root, "/etc/group"), *save = NULL, *ln;
    int n = 0;

    if (max < 1)
        return 0;
    out[n++] = (gid_t)primary;
    if (!t)
        return n;
    for (ln = strtok_r(t, "\n", &save); ln && n < max; ln = strtok_r(NULL, "\n", &save)) {
        char *f[4], *c = ln;
        int k = 0;

        f[k++] = c;
        for (; *c && k < 4; c++)
            if (*c == ':') { *c = '\0'; f[k++] = c + 1; }
        if (k == 4 && member_of(f[3], user)) {
            gid_t g = (gid_t)strtoul(f[2], NULL, 10);
            int dup = 0;

            for (int i = 0; i < n; i++)
                dup |= out[i] == g;
            if (!dup)
                out[n++] = g;
        }
    }
    free(t);
    return n;
}

int pw_in_group(const char *root, const PwEnt *u, const char *group)
{
    char *t = slurp(root, "/etc/group"), *save = NULL, *ln;
    int yes = 0;

    if (!t)
        return 0;
    for (ln = strtok_r(t, "\n", &save); ln && !yes; ln = strtok_r(NULL, "\n", &save)) {
        char *f[4], *c = ln;
        int k = 0;

        f[k++] = c;
        for (; *c && k < 4; c++)
            if (*c == ':') { *c = '\0'; f[k++] = c + 1; }
        if (k == 4 && strcmp(f[0], group) == 0)
            yes = (unsigned)strtoul(f[2], NULL, 10) == u->gid || member_of(f[3], u->name);
    }
    free(t);
    return yes;
}

int tty_read_line(const char *prompt, int echo, char *buf, size_t sz, int timeout_s)
{
    struct termios t, old;
    int have = tcgetattr(0, &old) == 0;
    size_t n = 0;
    int rc = 0;

    if (prompt) {
        (void)!write(2, prompt, strlen(prompt));   /* stderr: never pollute a command's stdout */
    }
    if (have && !echo) {
        t = old;
        t.c_lflag &= ~(tcflag_t)ECHO;
        t.c_lflag |= ECHONL;
        tcsetattr(0, TCSAFLUSH, &t);
    }
    for (;;) {
        struct pollfd p = { 0, POLLIN, 0 };
        char c;
        ssize_t r;

        if (timeout_s > 0 && poll(&p, 1, timeout_s * 1000) <= 0) { rc = -1; break; }
        r = read(0, &c, 1);
        if (r <= 0) { rc = -1; break; }
        if (c == '\n' || c == '\r')
            break;
        if (c == 4 && n == 0) { rc = -1; break; }                 /* ^D on an empty line */
        if (n + 1 < sz)
            buf[n++] = c;
        else
            rc = -2;                                              /* too long: keep draining the line, then refuse */
    }
    buf[n] = '\0';
    if (have && !echo)
        tcsetattr(0, TCSAFLUSH, &old);
    return rc == 0 ? (int)n : -1;
}

int tty_acquire(const char *path, int hangup_first, char *err, size_t errsz)
{
    int fd;

    if (hangup_first) {                      /* kill every earlier process that still holds this terminal open */
        fd = open(path, O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (fd >= 0) {
            signal(SIGHUP, SIG_IGN);
            ioctl(fd, TIOCSCTTY, 1);
            vhangup();
            close(fd);
        }
    }
    fd = open(path, O_RDWR | O_NOCTTY);
    if (fd < 0) { snprintf(err, errsz, "%s: %s", path, strerror(errno)); return -1; }
    if (!isatty(fd)) { snprintf(err, errsz, "%s is not a terminal", path); close(fd); return -1; }
    if (ioctl(fd, TIOCSCTTY, 0) < 0 && errno != EPERM) { snprintf(err, errsz, "cannot take %s as the controlling terminal: %s", path, strerror(errno)); close(fd); return -1; }
    dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
    if (fd > 2)
        close(fd);
    return 0;
}

int sessiond_call(const char *method, const char *const *args, int nargs, char *out, size_t outsz)
{
    char path[300];
    AipcResult res;
    AipcCode c;

    if (aipc_socket_path(path, sizeof(path), NULL, "sessiond") < 0)
        return AIPC_E_UNAVAILABLE;
    c = aipc_call(path, method, args, nargs, 20000, out, outsz, &res);
    if (c != AIPC_OK && out && outsz) {
        snprintf(out, outsz, "%s", res.message);
    }
    return (int)c;
}
