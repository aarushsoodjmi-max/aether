/* Unit tests: common logging (format, clock fallback, sanitising, levels, rotation). */
#define _GNU_SOURCE
#include "../src/core/alog.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
#define CHECK(c, n) do { if (c) printf("PASS: %s\n", n); else { printf("FAIL: %s\n", n); failures++; } } while (0)

static char dir[] = "/tmp/aether-alog-XXXXXX";
static char *P(const char *n) { static char b[8][300]; static int i; i = (i + 1) % 8; snprintf(b[i], 300, "%s/%s", dir, n); return b[i]; }
static void put(const char *path, const char *s) { FILE *f = fopen(path, "w"); fputs(s, f); fclose(f); }
static long size_of(const char *path) { struct stat st; return stat(path, &st) == 0 ? (long)st.st_size : -1; }
static int exists(const char *path) { return access(path, F_OK) == 0; }
static char *slurp(const char *path) { static char b[4096]; FILE *f = fopen(path, "r"); size_t n = f ? fread(b, 1, sizeof(b) - 1, f) : 0; if (f) fclose(f); b[n] = 0; return b; }

int main(void)
{
    char line[ALOG_LINE_MAX];
    Alog lg;
    AetherLogLevel lv;

    if (!mkdtemp(dir)) return 2;

    alog_format(line, sizeof(line), 1796000000, 5.0, AETHER_LOG_INFO, "init", "hello");
    CHECK(strcmp(line, "2026-11-30T00:53:20Z INFO  init: hello\n") == 0, "format: trusted clock gives UTC ISO timestamp");
    alog_format(line, sizeof(line), 100, 12.345678, AETHER_LOG_WARN, "init", "early");
    CHECK(strcmp(line, "+12.345678 WARN  init: early\n") == 0, "format: untrusted clock falls back to uptime, never 1970");
    alog_format(line, sizeof(line), 0, 1.0, AETHER_LOG_ERROR, "x", "a\nb\x1b[31mc");
    CHECK(strcmp(strchr(line, ':') ? line + strlen("+1.000000 ERROR x: ") : "", "a?b?[31mc\n") == 0 && strchr(line, '\n') == line + strlen(line) - 1,
          "format: control characters cannot forge lines or escapes");
    {
        char big[2000], small[40];
        memset(big, 'z', sizeof(big) - 1); big[sizeof(big) - 1] = 0;
        size_t n = alog_format(small, sizeof(small), 0, 1.0, AETHER_LOG_INFO, "c", big);
        CHECK(n == strlen(small) && small[n - 1] == '\n', "format: truncates safely and keeps the newline");
    }
    CHECK(alog_level_parse("debug", &lv) == 0 && lv == AETHER_LOG_DEBUG && alog_level_parse("loud", &lv) != 0 && alog_level_parse(NULL, &lv) != 0,
          "level parsing");

    alog_init(&lg, "test", AETHER_LOG_WARN);
    CHECK(alog_open_file(&lg, P("sub/dir/a.log")) == 0 && exists(P("sub/dir/a.log")), "open: creates missing parent directories");
    alog(&lg, AETHER_LOG_INFO, "dropped %d", 1);
    alog(&lg, AETHER_LOG_ERROR, "kept %d", 2);
    alog_close(&lg);
    CHECK(strstr(slurp(P("sub/dir/a.log")), "kept 2") && !strstr(slurp(P("sub/dir/a.log")), "dropped"), "level filter drops less severe messages");
    {
        struct stat st;
        stat(P("sub/dir/a.log"), &st);
        CHECK((st.st_mode & 0777) == 0640, "log file mode 0640");
    }
    symlink("/etc/passwd", P("evil.log"));
    alog_init(&lg, "t", AETHER_LOG_INFO);
    CHECK(alog_open_file(&lg, P("evil.log")) != 0 && lg.fd < 0, "open: refuses a symlink");
    alog(&lg, AETHER_LOG_ERROR, "must not crash without a file");
    CHECK(1, "logging without a file is a no-op");

    /* rotation */
    put(P("r.log"), "0123456789");
    CHECK(alog_rotate(P("r.log"), 100, 3) == 0 && size_of(P("r.log")) == 10, "rotate: below limit does nothing");
    CHECK(alog_rotate(P("missing.log"), 10, 3) == 0, "rotate: absent file is not an error");
    CHECK(alog_rotate(P("r.log"), 0, 3) == 0, "rotate: limit 0 disables");
    CHECK(alog_rotate(P("r.log"), 10, 2) == 1 && size_of(P("r.log")) == 0 && strcmp(slurp(P("r.log.1")), "0123456789") == 0, "rotate: current -> .1, fresh empty file");
    put(P("r.log"), "second_____");
    alog_rotate(P("r.log"), 10, 2);
    put(P("r.log"), "third______");
    alog_rotate(P("r.log"), 10, 2);
    CHECK(strcmp(slurp(P("r.log.1")), "third______") == 0 && strcmp(slurp(P("r.log.2")), "second_____") == 0 && !exists(P("r.log.3")),
          "rotate: keeps exactly N generations, oldest dropped");
    put(P("t.log"), "0123456789");
    CHECK(alog_rotate(P("t.log"), 5, 0) == 1 && size_of(P("t.log")) == 0 && !exists(P("t.log.1")), "rotate: keep=0 truncates in place");

    printf(failures ? "FAILED (%d)\n" : "ALL PASSED (%d failures)\n", failures);
    return failures ? 1 : 0;
}
