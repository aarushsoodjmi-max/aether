/* ASS helpers: clock, directories, atomic files, /proc, user lookup. */
#define _GNU_SOURCE
#include "ass.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

void ass_seterr(char *err, size_t errsz, const char *fmt, ...)
{
    va_list ap;

    if (!err || errsz == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(err, errsz, fmt, ap);
    va_end(ap);
}

long long ass_now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int ass_mkdir_p(const char *path, mode_t mode)
{
    char tmp[PATH_MAX];
    size_t len = strlen(path);

    if (len == 0 || len >= sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(tmp, path, len + 1);
    for (char *c = tmp + 1; ; c++) {
        if (*c == '/' || *c == '\0') {
            char save = *c;
            struct stat st;

            *c = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST)
                return -1;
            if (stat(tmp, &st) != 0)
                return -1;
            if (!S_ISDIR(st.st_mode)) {
                errno = ENOTDIR;
                return -1;
            }
            *c = save;
            if (!save)
                break;
        }
    }
    return 0;
}

int ass_write_file_atomic(const char *path, const char *data, size_t len,
                          mode_t mode)
{
    char tmp[PATH_MAX];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp%d", path, (int)getpid());
    int fd;
    size_t off = 0;

    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (fd < 0 && errno == EEXIST) {       /* leftover of a crashed writer */
        unlink(tmp);
        fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    }
    if (fd < 0)
        return -1;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);

        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0) {
            int e = errno ? errno : EIO;
            close(fd);
            unlink(tmp);
            errno = e;
            return -1;
        }
        off += (size_t)w;
    }
    if (fsync(fd) != 0 || close(fd) != 0 || rename(tmp, path) != 0) {
        int e = errno;
        unlink(tmp);
        errno = e;
        return -1;
    }
    return 0;
}

unsigned long long ass_proc_starttime(pid_t pid)
{
    char path[64], buf[1024];
    FILE *f;
    char *p;

    if (pid <= 0)
        return 0;
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    f = fopen(path, "re");
    if (!f)
        return 0;
    p = fgets(buf, sizeof(buf), f);
    fclose(f);
    if (!p)
        return 0;
    p = strrchr(buf, ')');
    if (!p)
        return 0;
    p++;
    /* After ") " the fields are 3, 4, ...; starttime is field 22 = token 20. */
    for (int tok = 1; tok <= 20; tok++) {
        while (*p == ' ')
            p++;
        if (*p == '\0')
            return 0;
        if (tok == 20) {
            char *end;
            unsigned long long v;

            errno = 0;
            v = strtoull(p, &end, 10);
            return (errno || end == p) ? 0 : v;
        }
        while (*p && *p != ' ')
            p++;
    }
    return 0;
}

const char *ass_signal_name(int sig)
{
    switch (sig) {
    case SIGHUP:  return "SIGHUP";
    case SIGINT:  return "SIGINT";
    case SIGQUIT: return "SIGQUIT";
    case SIGILL:  return "SIGILL";
    case SIGABRT: return "SIGABRT";
    case SIGBUS:  return "SIGBUS";
    case SIGFPE:  return "SIGFPE";
    case SIGKILL: return "SIGKILL";
    case SIGSEGV: return "SIGSEGV";
    case SIGPIPE: return "SIGPIPE";
    case SIGALRM: return "SIGALRM";
    case SIGTERM: return "SIGTERM";
    case SIGUSR1: return "SIGUSR1";
    case SIGUSR2: return "SIGUSR2";
    default:      return "signal";
    }
}

/* ---- USER / GROUP resolution (no NSS: static binaries) ---- */

static int parse_id(const char *s, unsigned long *out)
{
    char *end;
    unsigned long v;

    if (!*s)
        return 0;
    for (const char *p = s; *p; p++)
        if (*p < '0' || *p > '9')
            return 0;
    errno = 0;
    v = strtoul(s, &end, 10);
    if (errno || *end || v > 0x7fffffffUL)
        return 0;
    *out = v;
    return 1;
}

/* Find an entry in a colon-separated file. match_name or match_id selects the
 * entry; *id_out receives the numeric id (field 3), *gid_out field 4. */
static int colon_lookup(const char *file, const char *match_name,
                        long match_id, unsigned long *id_out,
                        unsigned long *gid_out)
{
    FILE *f = fopen(file, "re");
    char line[512];
    int found = 0;

    if (!f)
        return 0;
    while (!found && fgets(line, sizeof(line), f)) {
        char *fld[5] = { 0 };
        char *p = line;
        unsigned long id, gid = 0;

        if (line[0] == '#' || line[0] == '\n')
            continue;
        line[strcspn(line, "\n")] = '\0';
        for (int i = 0; i < 5 && p; i++) {
            fld[i] = p;
            p = strchr(p, ':');
            if (p)
                *p++ = '\0';
        }
        if (!fld[0] || !fld[2] || !parse_id(fld[2], &id))
            continue;
        if (fld[3])
            parse_id(fld[3], &gid);
        if ((match_name && strcmp(fld[0], match_name) == 0) ||
            (!match_name && match_id >= 0 && (unsigned long)match_id == id)) {
            *id_out = id;
            *gid_out = gid;
            found = 1;
        }
    }
    fclose(f);
    return found;
}

int ass_resolve_ids(const char *user, const char *group, uid_t *uid, gid_t *gid,
                    char *err, size_t errsz)
{
    unsigned long id, pgid, v;
    int have_pw = 0;

    *uid = (uid_t)-1;
    *gid = (gid_t)-1;

    if (user && user[0]) {
        if (parse_id(user, &v)) {
            id = v;
            have_pw = colon_lookup("/etc/passwd", NULL, (long)v, &id, &pgid);
        } else {
            have_pw = colon_lookup("/etc/passwd", user, -1, &id, &pgid);
            if (!have_pw) {
                ass_seterr(err, errsz, "unknown user '%s'", user);
                return -1;
            }
        }
        *uid = (uid_t)id;
        if (have_pw)
            *gid = (gid_t)pgid;
        else if (!group || !group[0]) {
            ass_seterr(err, errsz,
                       "user %s has no passwd entry; GROUP is required", user);
            return -1;
        }
    }
    if (group && group[0]) {
        if (parse_id(group, &v)) {
            *gid = (gid_t)v;
        } else if (colon_lookup("/etc/group", group, -1, &id, &pgid)) {
            *gid = (gid_t)id;
        } else {
            ass_seterr(err, errsz, "unknown group '%s'", group);
            return -1;
        }
    }
    return 0;
}
