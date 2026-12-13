/* state.c - see state.h. */
#define _GNU_SOURCE
#include "state.h"
#include "../core/alog.h"
#include "../ipc/aperm.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DEPTH_MAX 8

static void errf(char *err, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void errf(char *err, size_t n, const char *fmt, ...)
{
    va_list ap;

    if (!err || n == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(err, n, fmt, ap);
    va_end(ap);
}

static int pj(char *out, size_t sz, const char *a, const char *b)
{
    int n = snprintf(out, sz, "%s%s", a, b);

    return n >= 0 && (size_t)n < sz ? 0 : -1;
}

int state_init(State *s, const char *root)
{
    memset(s, 0, sizeof(*s));
    if (root && strlen(root) >= sizeof(s->root))
        return -1;
    if (root)
        snprintf(s->root, sizeof(s->root), "%s", root);
    return 0;
}

/* mkdir -p with a fixed mode for every directory that has to be created. */
static int mkdirs(const char *path, mode_t mode, char *err, size_t n)
{
    char tmp[PATH_MAX];
    size_t len = strlen(path);

    if (len == 0 || len >= sizeof(tmp)) { errf(err, n, "bad path"); return -1; }
    memcpy(tmp, path, len + 1);
    for (size_t i = 1; i <= len; i++) {
        if (tmp[i] != '/' && tmp[i] != '\0')
            continue;
        tmp[i] = '\0';
        if (mkdir(tmp, mode) != 0 && errno != EEXIST) { errf(err, n, "mkdir %s: %s", tmp, strerror(errno)); return -1; }
        if (i < len) tmp[i] = '/';
    }
    return 0;
}

int state_ensure_dirs(const State *s, char *err, size_t errsz)
{
    static const struct { const char *p; mode_t m; } d[] = {
        { "/etc/aether", 0755 }, { "/var/lib/aether", 0755 }, { STATE_DIR, 0755 }, { STATE_LOGDIR, 0755 },
        { "/var/tmp", 01777 }, { "/home", 0755 }, { "/root", 0700 } };
    char p[PATH_MAX];

    for (size_t i = 0; i < sizeof(d) / sizeof(d[0]); i++) {
        if (pj(p, sizeof(p), s->root, d[i].p) != 0) { errf(err, errsz, "path too long"); return -1; }
        if (mkdirs(p, d[i].m, err, errsz) != 0)
            return -1;
        (void)chmod(p, d[i].m);                          /* the documented mode whatever the umask was */
    }
    return 0;
}

static int copy_new(const char *src, const char *dst, mode_t mode, char *err, size_t n)
{
    char buf[8192];
    int in = open(src, O_RDONLY | O_CLOEXEC | O_NOFOLLOW), out;
    ssize_t r;

    if (in < 0) { errf(err, n, "%s: %s", src, strerror(errno)); return -1; }
    out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, mode & 0777);
    if (out < 0) {
        int e = errno;

        close(in);
        if (e == EEXIST) return 1;
        errf(err, n, "%s: %s", dst, strerror(e));
        return -1;
    }
    while ((r = read(in, buf, sizeof(buf))) > 0) {
        if (write(out, buf, (size_t)r) != r) { errf(err, n, "write %s: %s", dst, strerror(errno)); close(in); close(out); unlink(dst); return -1; }
    }
    close(in);
    if (r < 0 || fsync(out) != 0) { errf(err, n, "%s: %s", dst, strerror(errno)); close(out); unlink(dst); return -1; }
    close(out);
    return 0;
}

static int walk(const char *srcdir, const char *dstdir, int depth, int *copied, int *skipped, char *err, size_t n)
{
    DIR *d;
    struct dirent *e;
    int rc = 0;

    if (depth > DEPTH_MAX) { errf(err, n, "defaults tree too deep"); return -1; }
    d = opendir(srcdir);
    if (!d) { errf(err, n, "%s: %s", srcdir, strerror(errno)); return -1; }
    while (rc == 0 && (e = readdir(d))) {
        char s[PATH_MAX], t[PATH_MAX], sub[PATH_MAX];
        struct stat st;

        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        if (pj(sub, sizeof(sub), "/", e->d_name) != 0 || pj(s, sizeof(s), srcdir, sub) != 0 || pj(t, sizeof(t), dstdir, sub) != 0) {
            errf(err, n, "path too long");
            rc = -1;
        } else if (lstat(s, &st) != 0) {
            continue;
        } else if (S_ISDIR(st.st_mode)) {
            if (mkdirs(t, 0755, err, n) != 0 || walk(s, t, depth + 1, copied, skipped, err, n) != 0) rc = -1;
        } else if (S_ISREG(st.st_mode)) {
            int c = copy_new(s, t, st.st_mode, err, n);

            if (c == 0) (*copied)++;
            else if (c == 1) (*skipped)++;
            else rc = -1;
        }
    }
    closedir(d);
    return rc;
}

int state_populate(const State *s, int *skipped, char *err, size_t errsz)
{
    char src[PATH_MAX];
    int copied = 0, sk = 0;
    struct stat st;

    if (pj(src, sizeof(src), s->root, STATE_DEFAULTS) != 0) { errf(err, errsz, "path too long"); return -1; }
    if (stat(src, &st) != 0 || !S_ISDIR(st.st_mode)) { if (skipped) *skipped = 0; return 0; }   /* nothing shipped: nothing to do */
    if (walk(src, s->root[0] ? s->root : "", 0, &copied, &sk, err, errsz) != 0)
        return -1;
    if (skipped) *skipped = sk;
    return copied;
}

static int touch(const char *path, const char *text, char *err, size_t n)
{
    return aperm_write_file_atomic(path, text, strlen(text), 0644, (uid_t)-1, (gid_t)-1, err, n);
}

const char *state_prev_name(StatePrev p)
{
    return p == STATE_PREV_FIRST ? "first-boot" : p == STATE_PREV_CLEAN ? "clean" : "unclean";
}

StatePrev state_boot_check(const State *s, char *err, size_t errsz)
{
    char first[PATH_MAX], clean[PATH_MAX], last[PATH_MAX], line[96];
    struct stat st;
    StatePrev prev;

    if (pj(first, sizeof(first), s->root, STATE_FIRSTBOOT) != 0 || pj(clean, sizeof(clean), s->root, STATE_CLEAN) != 0 ||
        pj(last, sizeof(last), s->root, STATE_LASTBOOT) != 0) {
        errf(err, errsz, "path too long");
        return STATE_PREV_UNCLEAN;
    }
    if (stat(first, &st) != 0)
        prev = STATE_PREV_FIRST;
    else
        prev = stat(clean, &st) == 0 ? STATE_PREV_CLEAN : STATE_PREV_UNCLEAN;
    (void)unlink(clean);                              /* consumed: a crash from here on leaves no marker */
    snprintf(line, sizeof(line), "previous-shutdown=%s\n", state_prev_name(prev));
    if (touch(last, line, err, errsz) != 0)
        return prev;
    if (prev == STATE_PREV_FIRST)
        (void)touch(first, "1\n", err, errsz);
    return prev;
}

int state_rotate_logs(const State *s, long long max_bytes, int keep)
{
    char dir[PATH_MAX];
    DIR *d;
    struct dirent *e;
    int rotated = 0;

    if (pj(dir, sizeof(dir), s->root, STATE_LOGDIR) != 0 || !(d = opendir(dir)))
        return 0;
    while ((e = readdir(d))) {
        size_t l = strlen(e->d_name);
        char p[PATH_MAX], sub[PATH_MAX];

        if (l < 5 || strcmp(e->d_name + l - 4, ".log") != 0)
            continue;
        if (pj(sub, sizeof(sub), "/", e->d_name) != 0 || pj(p, sizeof(p), dir, sub) != 0)
            continue;
        if (alog_rotate(p, max_bytes, keep) == 1)
            rotated++;
    }
    closedir(d);
    return rotated;
}

int state_status(const State *s, FILE *o)
{
    char p[PATH_MAX], *t;

    if (pj(p, sizeof(p), s->root, STATE_LASTBOOT) == 0 && (t = aperm_read_file(p, 256, NULL, NULL, 0))) {
        fprintf(o, "%s", t);
        free(t);
    } else {
        fprintf(o, "previous-shutdown=unknown (state init has not run)\n");
    }
    fprintf(o, "first-boot-done: %s\n", pj(p, sizeof(p), s->root, STATE_FIRSTBOOT) == 0 && access(p, F_OK) == 0 ? "yes" : "no");
    return 0;
}

/* ------------------------------------------------------------------------------------------------------- CLI */

void aether_state_usage(FILE *o)
{
    fputs("  state init | status | rotate-logs [--max-kb N] [--keep N]\n", o);
}

int aether_state_command(const char *root, const char *cmd, int argc, char **argv)
{
    State s;
    char err[200];
    const char *sub = argc > 0 ? argv[0] : "";

    if (strcmp(cmd, "state") != 0)
        return -1;
    if (state_init(&s, root) != 0) { fprintf(stderr, "aether state: root path too long\n"); return 1; }
    if (strcmp(sub, "status") == 0 && argc == 1)
        return state_status(&s, stdout);
    if (strcmp(sub, "init") == 0 && argc == 1) {
        int skipped = 0, n;
        StatePrev prev;

        if (state_ensure_dirs(&s, err, sizeof(err)) != 0) { fprintf(stderr, "aether state: %s\n", err); return 1; }
        if (state_rotate_logs(&s, 1024 * 1024, 5) < 0) return 1;
        prev = state_boot_check(&s, err, sizeof(err));
        n = state_populate(&s, &skipped, err, sizeof(err));
        if (n < 0) { fprintf(stderr, "aether state: %s\n", err); return 1; }
        printf("state: previous shutdown: %s; defaults: %d installed, %d kept as they were\n", state_prev_name(prev), n, skipped);
        if (prev == STATE_PREV_UNCLEAN)
            printf("state: WARNING the last shutdown was not clean (crash or power loss); filesystems were checked by aether-stored\n");
        return 0;
    }
    if (strcmp(sub, "rotate-logs") == 0) {
        long long kb = 1024;
        int keep = 5;

        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--max-kb") == 0 && i + 1 < argc) kb = atoll(argv[++i]);
            else if (strcmp(argv[i], "--keep") == 0 && i + 1 < argc) keep = atoi(argv[++i]);
            else { aether_state_usage(stderr); return 2; }
        }
        if (kb < 1 || keep < 0 || keep > 20) { aether_state_usage(stderr); return 2; }
        printf("rotated %d log file(s)\n", state_rotate_logs(&s, kb * 1024, keep));
        return 0;
    }
    aether_state_usage(stderr);
    return 2;
}
