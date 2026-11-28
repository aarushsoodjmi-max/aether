/*
 * ASS logging: lifecycle events (log_dir/ass.log) and captured service
 * output (log_dir/NAME.log), both separate from configuration. Every line is
 * timestamped (UTC); a file that grows past max_bytes is rotated once to
 * NAME.log.1. The last lines of both are also kept in memory for diagnostics.
 * Logging can never make the manager fail: write errors are ignored.
 */
#define _GNU_SOURCE
#include "ass.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_MAX_BYTES (256u * 1024u)

struct AssLog {
    char   dir[PATH_MAX];
    char   path[PATH_MAX + 16];
    int    fd;
    size_t size;
    size_t max_bytes;
    int    mirror_fd;
    char   ring[ASS_EVENT_LINES][ASS_EVENT_LEN];
    int    ring_next, ring_n;
};

static void fmt_ts(char *buf, size_t sz)
{
    struct timespec ts;
    struct tm tm;

    clock_gettime(CLOCK_REALTIME, &ts);
    gmtime_r(&ts.tv_sec, &tm);
    snprintf(buf, sz, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
             tm.tm_min, tm.tm_sec, (int)((ts.tv_nsec / 1000000) % 1000));
}

static void write_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, p, n);

        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return;                     /* disk full etc.: drop, never fail */
        p += w;
        n -= (size_t)w;
    }
}

static int open_append(const char *path, size_t *size)
{
    struct stat st;
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW,
                  0640);

    if (fd < 0)
        return -1;
    *size = fstat(fd, &st) == 0 ? (size_t)st.st_size : 0;
    return fd;
}

/* Append a line; rotate to path.1 when the file grows past max_bytes. */
static void file_append(int *fd, const char *path, size_t *size, size_t max,
                        const char *line, size_t len)
{
    if (*fd < 0)
        return;
    write_all(*fd, line, len);
    *size += len;
    if (*size > max) {
        char old[PATH_MAX + 128];

        close(*fd);
        snprintf(old, sizeof(old), "%s.1", path);
        rename(path, old);
        *size = 0;
        *fd = open_append(path, size);
    }
}

static void ring_put(char (*ring)[ASS_RING_LEN], int *next, int *count,
                     int cap, const char *line, size_t len)
{
    size_t keep = len < ASS_RING_LEN - 1 ? len : ASS_RING_LEN - 1;

    memcpy(ring[*next], line, keep);
    ring[*next][keep] = '\0';
    *next = (*next + 1) % cap;
    if (*count < cap)
        (*count)++;
}

/* ------------------------------------------------------------- events */

AssLog *ass_log_open(const char *dir, int mirror_fd, size_t max_bytes)
{
    AssLog *log = calloc(1, sizeof(*log));

    if (!log)
        return NULL;
    log->fd = -1;
    log->mirror_fd = mirror_fd;
    log->max_bytes = max_bytes ? max_bytes : DEFAULT_MAX_BYTES;
    snprintf(log->dir, sizeof(log->dir), "%s", dir);
    if (ass_mkdir_p(dir, 0750) == 0) {
        snprintf(log->path, sizeof(log->path), "%s/ass.log", dir);
        log->fd = open_append(log->path, &log->size);
    }
    return log;
}

void ass_log_close(AssLog *log)
{
    if (!log)
        return;
    if (log->fd >= 0)
        close(log->fd);
    free(log);
}

void ass_log_event(AssLog *log, const char *svc, const char *fmt, ...)
{
    char msg[ASS_EVENT_LEN - 40], ts[64], line[ASS_EVENT_LEN + 80];
    va_list ap;
    int n;

    if (!log)
        return;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    for (char *p = msg; *p; p++)                   /* one event = one line */
        if ((unsigned char)*p < 0x20 || *p == 0x7f)
            *p = ' ';
    fmt_ts(ts, sizeof(ts));
    if (svc)
        n = snprintf(line, sizeof(line), "%s [%s] %s\n", ts, svc, msg);
    else
        n = snprintf(line, sizeof(line), "%s ass: %s\n", ts, msg);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof(line))
        n = (int)sizeof(line) - 1;
    file_append(&log->fd, log->path, &log->size, log->max_bytes, line,
                (size_t)n);
    if (log->mirror_fd >= 0)
        write_all(log->mirror_fd, line, (size_t)n);
    {
        size_t keep = (size_t)n - 1 < ASS_EVENT_LEN - 1 ? (size_t)n - 1
                                                        : ASS_EVENT_LEN - 1;

        memcpy(log->ring[log->ring_next], line, keep);
        log->ring[log->ring_next][keep] = '\0';
        log->ring_next = (log->ring_next + 1) % ASS_EVENT_LINES;
        if (log->ring_n < ASS_EVENT_LINES)
            log->ring_n++;
    }
}

size_t ass_log_recent_events(const AssLog *log, int n, char *buf, size_t sz)
{
    size_t used = 0;
    int take;

    if (!log || sz == 0)
        return 0;
    buf[0] = '\0';
    take = n < log->ring_n ? n : log->ring_n;
    for (int i = take; i > 0; i--) {
        int idx = (log->ring_next - i + 2 * ASS_EVENT_LINES) % ASS_EVENT_LINES;
        int w = snprintf(buf + used, sz - used, "%s\n", log->ring[idx]);

        if (w < 0 || (size_t)w >= sz - used)
            break;
        used += (size_t)w;
    }
    return used;
}

/* ------------------------------------------------------ service output */

void ass_out_init(AssOut *o)
{
    memset(o, 0, sizeof(*o));
    o->fd = -1;
}

int ass_out_open(AssLog *log, AssOut *o, const char *name)
{
    ass_out_close(o);
    o->fd = -1;
    if (!log)
        return -1;
    snprintf(o->path, sizeof(o->path), "%s/%s.log", log->dir, name);
    o->fd = open_append(o->path, &o->size);
    return o->fd >= 0 ? 0 : -1;
}

static void out_emit(AssLog *log, AssOut *o, const char *text, size_t len)
{
    char line[ASS_PARTIAL_MAX + 48], ts[64], clean[ASS_PARTIAL_MAX + 1];
    size_t max = log ? log->max_bytes : DEFAULT_MAX_BYTES;
    int n;

    if (len > ASS_PARTIAL_MAX)
        len = ASS_PARTIAL_MAX;
    for (size_t i = 0; i < len; i++) {            /* no terminal escapes in logs */
        unsigned char c = (unsigned char)text[i];

        clean[i] = (c < 0x20 && c != '\t') || c == 0x7f ? '?' : (char)c;
    }
    clean[len] = '\0';
    ring_put(o->ring, &o->ring_next, &o->ring_n, ASS_RING_LINES, clean, len);
    fmt_ts(ts, sizeof(ts));
    n = snprintf(line, sizeof(line), "%s | %s\n", ts, clean);
    if (n > 0)
        file_append(&o->fd, o->path, &o->size, max, line, (size_t)n);
}

void ass_out_feed(AssLog *log, AssOut *o, const char *data, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        char c = data[i];

        if (c == '\n') {
            if (o->plen > 0 && o->partial[o->plen - 1] == '\r')
                o->plen--;
            out_emit(log, o, o->partial, o->plen);
            o->plen = 0;
        } else {
            o->partial[o->plen++] = c;
            if (o->plen == ASS_PARTIAL_MAX) {     /* endless line: split it */
                out_emit(log, o, o->partial, o->plen);
                o->plen = 0;
            }
        }
    }
}

void ass_out_flush(AssLog *log, AssOut *o)
{
    if (o->plen > 0) {
        out_emit(log, o, o->partial, o->plen);
        o->plen = 0;
    }
}

void ass_out_close(AssOut *o)
{
    if (o->fd >= 0)
        close(o->fd);
    o->fd = -1;
}

size_t ass_out_recent(const AssOut *o, int n, char *buf, size_t sz)
{
    size_t used = 0;
    int take;

    if (sz == 0)
        return 0;
    buf[0] = '\0';
    take = n < o->ring_n ? n : o->ring_n;
    for (int i = take; i > 0; i--) {
        int idx = (o->ring_next - i + 2 * ASS_RING_LINES) % ASS_RING_LINES;
        int w = snprintf(buf + used, sz - used, "%s\n", o->ring[idx]);

        if (w < 0 || (size_t)w >= sz - used)
            break;
        used += (size_t)w;
    }
    return used;
}
