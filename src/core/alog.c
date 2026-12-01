#define _GNU_SOURCE
#include "alog.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *const kNames[4] = { "ERROR", "WARN ", "INFO ", "DEBUG" };

const char *alog_level_name(AetherLogLevel level)
{
    return (level >= AETHER_LOG_ERROR && level <= AETHER_LOG_DEBUG) ? kNames[level] : "?????";
}

int alog_level_parse(const char *s, AetherLogLevel *out)
{
    static const char *const n[4] = { "error", "warn", "info", "debug" };

    if (!s)
        return -1;
    for (int i = 0; i < 4; i++)
        if (strcmp(s, n[i]) == 0) {
            if (out)
                *out = (AetherLogLevel)i;
            return 0;
        }
    return -1;
}

void alog_init(Alog *log, const char *component, AetherLogLevel level)
{
    memset(log, 0, sizeof(*log));
    snprintf(log->component, sizeof(log->component), "%s", component ? component : "aether");
    log->level = level;
    log->fd = -1;
    log->mirror_fd = -1;
}

static int mkdir_parent(const char *path)
{
    char tmp[256];
    char *slash;

    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp))
        return -1;
    slash = strrchr(tmp, '/');
    if (!slash || slash == tmp)
        return 0;
    *slash = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
            return -1;
        *p = '/';
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

int alog_open_file(Alog *log, const char *path)
{
    int fd;

    if (log->fd >= 0) {
        close(log->fd);
        log->fd = -1;
    }
    if (mkdir_parent(path) != 0)
        return -1;
    fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0640);
    if (fd < 0)
        return -1;
    log->fd = fd;
    return 0;
}

void alog_close(Alog *log)
{
    if (log->fd >= 0)
        close(log->fd);
    log->fd = -1;
}

size_t alog_format(char *buf, size_t size, time_t wall, double uptime_s,
                   AetherLogLevel level, const char *component, const char *msg)
{
    char stamp[40];
    size_t n, i;
    int w;

    if (size < 2)
        return 0;
    if (wall >= ALOG_CLOCK_SANE) {
        struct tm tm;

        gmtime_r(&wall, &tm);
        strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &tm);
    } else {
        snprintf(stamp, sizeof(stamp), "+%.6f", uptime_s < 0 ? 0.0 : uptime_s);
    }
    w = snprintf(buf, size, "%s %s %s: ", stamp, alog_level_name(level),
                 component ? component : "?");
    if (w < 0)
        return 0;
    n = (size_t)w < size ? (size_t)w : size - 1;
    for (i = 0; msg && msg[i] && n + 2 < size; i++) {
        unsigned char c = (unsigned char)msg[i];

        buf[n++] = (c < 0x20 || c == 0x7f) ? '?' : (char)c;
    }
    buf[n++] = '\n';
    buf[n] = '\0';
    return n;
}

void alog(Alog *log, AetherLogLevel level, const char *fmt, ...)
{
    char msg[ALOG_LINE_MAX - 64], line[ALOG_LINE_MAX];
    struct timespec up;
    va_list ap;
    size_t n;

    if (!log || level > log->level)
        return;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (clock_gettime(CLOCK_BOOTTIME, &up) != 0)
        clock_gettime(CLOCK_MONOTONIC, &up);
    n = alog_format(line, sizeof(line), time(NULL),
                    (double)up.tv_sec + (double)up.tv_nsec / 1e9, level,
                    log->component, msg);
    if (log->fd >= 0 && write(log->fd, line, n) < 0) {
        /* the log itself failing must never fail the caller */
    }
    if (log->mirror_fd >= 0 && write(log->mirror_fd, line, n) < 0) {
    }
}

int alog_rotate(const char *path, long long max_bytes, int keep)
{
    struct stat st;
    char from[300], to[300];

    if (max_bytes <= 0 || keep < 0)
        return 0;
    if (lstat(path, &st) != 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISREG(st.st_mode))
        return -1;
    if ((long long)st.st_size < max_bytes)
        return 0;
    if (keep == 0)
        return truncate(path, 0) == 0 ? 1 : -1;
    for (int i = keep - 1; i >= 1; i--) {
        if (snprintf(from, sizeof(from), "%s.%d", path, i) >= (int)sizeof(from) ||
            snprintf(to, sizeof(to), "%s.%d", path, i + 1) >= (int)sizeof(to))
            return -1;
        if (rename(from, to) != 0 && errno != ENOENT)
            return -1;
    }
    if (snprintf(to, sizeof(to), "%s.1", path) >= (int)sizeof(to))
        return -1;
    if (rename(path, to) != 0)
        return -1;
    {   /* fresh file with the same permissions so writers keep working */
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, st.st_mode & 07777);

        if (fd >= 0)
            close(fd);
    }
    return 1;
}
