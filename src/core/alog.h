#ifndef AETHER_ALOG_H
#define AETHER_ALOG_H

/*
 * Aether common logging interface (docs/logging.md).
 *
 * One line per message:
 *     2026-11-30T01:50:00Z INFO  init: mounted /proc
 *     +12.345678 WARN  init: console exited        (wall clock not trusted yet)
 * The wall clock is trusted once it is at or after ALOG_CLOCK_SANE (2024-01-01);
 * before that (no RTC, no NTP) the line carries seconds since boot instead, so
 * boot logs are ordered and never show 1970.
 *
 * No heap, no global state, no daemon: a caller owns an `Alog`. Messages are
 * truncated to ALOG_LINE_MAX and control characters are replaced by '?' so
 * hostile input cannot forge log lines or terminal escapes.
 */

#include <stddef.h>
#include <time.h>
#include "config.h"

#define ALOG_LINE_MAX    512
#define ALOG_CLOCK_SANE  1704067200L     /* 2024-01-01T00:00:00Z */

typedef struct {
    char            component[24];
    AetherLogLevel  level;      /* messages less severe than this are dropped */
    int             fd;         /* log file (O_APPEND) or -1 */
    int             mirror_fd;  /* also written here (console), or -1 */
} Alog;

const char *alog_level_name(AetherLogLevel level);     /* "ERROR" ... */
int         alog_level_parse(const char *s, AetherLogLevel *out); /* error|warn|info|debug */

void alog_init(Alog *log, const char *component, AetherLogLevel level);
/* Open (append, create 0640, never through a symlink). Parent directory is
 * created if missing. 0 ok, -1 failed (errno set; logging then only mirrors). */
int  alog_open_file(Alog *log, const char *path);
void alog_close(Alog *log);

void alog(Alog *log, AetherLogLevel level, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* Pure formatter (unit-tested): builds one line including the trailing '\n'.
 * wall = seconds since the epoch, uptime_s = seconds since boot. Returns the
 * length. */
size_t alog_format(char *buf, size_t size, time_t wall, double uptime_s,
                   AetherLogLevel level, const char *component, const char *msg);

/* Size-based rotation: when path is at least max_bytes, path.(keep-1) ->
 * path.keep ... path -> path.1 and a fresh empty path is left. keep == 0
 * truncates in place. max_bytes == 0 disables rotation. The oldest generation
 * beyond keep is replaced, never accumulated.
 * Returns 1 rotated, 0 not needed (or file absent), -1 error. */
int alog_rotate(const char *path, long long max_bytes, int keep);

#endif
