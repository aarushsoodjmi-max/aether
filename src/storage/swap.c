/* swap.c - swap partitions from fstab and zram, behind injectable ops (Phase 1, P1.9). */
#define _GNU_SOURCE
#include "swap.h"
#include "storage_priv.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <unistd.h>

#define ZRAM_DEV "zram0"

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

static int real_swapon(const char *p, int f) { return swapon(p, f); }
static int real_swapoff(const char *p) { return swapoff(p); }

int swap_init(Swap *s, const char *root, const SwapOps *ops)
{
    memset(s, 0, sizeof(*s));
    if (root && strlen(root) >= sizeof(s->root))
        return -1;
    if (root)
        snprintf(s->root, sizeof(s->root), "%s", root);
    if (ops)
        s->ops = *ops;
    if (!s->ops.swapon) s->ops.swapon = real_swapon;
    if (!s->ops.swapoff) s->ops.swapoff = real_swapoff;
    return 0;
}

static int pj(const Swap *s, const char *rel, char *out, size_t sz)
{
    int n = snprintf(out, sz, "%s%s", s->root, rel);

    return n >= 0 && (size_t)n < sz ? 0 : -1;
}

static int run(const Swap *s, const char *const *argv, StorageRunResult *r)
{
    return s->ops.run ? s->ops.run(argv, NULL, 120000, r) : storage_run_program(argv, NULL, 120000, r);
}

static int find_tool(const Swap *s, const char *name, char *out, size_t sz)
{
    char list[PATH_MAX], *save = NULL, *d;

    snprintf(list, sizeof(list), "%s", s->tooldirs[0] ? s->tooldirs : "/usr/sbin:/sbin:/usr/bin:/bin");
    for (d = strtok_r(list, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
        int n = snprintf(out, sz, "%s/%s", d, name);

        if (n > 0 && (size_t)n < sz && access(out, X_OK) == 0)
            return 0;
    }
    return -1;
}

/* ---------------------------------------------------------------------------------------------- zram config */

void zram_conf_defaults(ZramConf *c)
{
    memset(c, 0, sizeof(*c));
    c->enable = 1; c->size_percent = 50; c->min_mb = 64; c->max_mb = 8192; c->priority = 100;
    snprintf(c->algorithm, sizeof(c->algorithm), "lzo-rle");
}

static int parse_uint(const char *v, unsigned long long max, unsigned long long *out)
{
    char *end;
    unsigned long long x;

    if (!isdigit((unsigned char)v[0]) || strlen(v) > 10)
        return -1;
    x = strtoull(v, &end, 10);
    if (*end || x > max)
        return -1;
    *out = x;
    return 0;
}

static int conf_line(ZramConf *c, const char *k, const char *v, char *why, size_t wn)
{
    unsigned long long x;

    if (strcmp(k, "ENABLE") == 0) {
        if (strcmp(v, "yes") == 0) c->enable = 1;
        else if (strcmp(v, "no") == 0) c->enable = 0;
        else { errf(why, wn, "ENABLE must be yes or no"); return -1; }
    } else if (strcmp(k, "SIZE_PERCENT") == 0) {
        if (parse_uint(v, 200, &x) != 0 || x < 1) { errf(why, wn, "SIZE_PERCENT must be 1-200"); return -1; }
        c->size_percent = (int)x;
    } else if (strcmp(k, "MIN_MB") == 0 || strcmp(k, "MAX_MB") == 0) {
        if (parse_uint(v, 4194304, &x) != 0) { errf(why, wn, "%s must be a number of MiB", k); return -1; }
        if (k[1] == 'I') c->min_mb = x; else c->max_mb = x;
    } else if (strcmp(k, "ALGORITHM") == 0) {
        if (strcmp(v, "lzo-rle") && strcmp(v, "lzo") && strcmp(v, "lz4") && strcmp(v, "zstd")) { errf(why, wn, "ALGORITHM must be lzo-rle, lzo, lz4 or zstd"); return -1; }
        snprintf(c->algorithm, sizeof(c->algorithm), "%s", v);
    } else if (strcmp(k, "PRIORITY") == 0) {
        if (parse_uint(v, 32767, &x) != 0) { errf(why, wn, "PRIORITY must be 0-32767"); return -1; }
        c->priority = (int)x;
    } else {
        errf(why, wn, "unknown key %s", k);
        return -1;
    }
    return 0;
}

int zram_conf_parse(const char *text, ZramConf *c, char *err, size_t errsz)
{
    const char *p = text;
    int ln = 0;

    zram_conf_defaults(c);
    while (*p) {
        size_t len = strcspn(p, "\n");
        char line[256], why[96], *eq;

        ln++;
        if (len >= sizeof(line)) { errf(err, errsz, "line %d: too long", ln); return -1; }
        memcpy(line, p, len);
        line[len] = '\0';
        p += len + (p[len] == '\n');
        if (line[0] == '#' || line[strspn(line, " \t\r")] == '\0')
            continue;
        eq = strchr(line, '=');
        if (!eq) { errf(err, errsz, "line %d: expected KEY=VALUE", ln); return -1; }
        *eq = '\0';
        if (conf_line(c, line, eq + 1, why, sizeof(why)) != 0) { errf(err, errsz, "line %d: %s", ln, why); return -1; }
    }
    if (c->max_mb && c->min_mb > c->max_mb) { errf(err, errsz, "MIN_MB is larger than MAX_MB"); return -1; }
    return 0;
}

unsigned long long zram_size_bytes(const ZramConf *c, unsigned long long mem_total_kb)
{
    unsigned long long mb = mem_total_kb / 1024 * (unsigned long long)c->size_percent / 100;

    if (mb < c->min_mb) mb = c->min_mb;
    if (c->max_mb && mb > c->max_mb) mb = c->max_mb;
    return mb << 20;
}

unsigned long long swap_meminfo_total_kb(const char *meminfo)
{
    const char *p = strstr(meminfo, "MemTotal:");

    return p ? strtoull(p + 9, NULL, 10) : 0;
}

/* ------------------------------------------------------------------------------------------------ fstab swap */

int swap_parse_options(const char *opts, int *prio, int *nofail)
{
    char list[128], *save = NULL, *w;

    *prio = -1; *nofail = 0;
    if (strlen(opts) >= sizeof(list))
        return -1;
    snprintf(list, sizeof(list), "%s", opts);
    for (w = strtok_r(list, ",", &save); w; w = strtok_r(NULL, ",", &save)) {
        unsigned long long x;

        if (strcmp(w, "sw") == 0 || strcmp(w, "defaults") == 0) continue;
        if (strcmp(w, "nofail") == 0) { *nofail = 1; continue; }
        if (strncmp(w, "pri=", 4) == 0 && parse_uint(w + 4, 32767, &x) == 0) { *prio = (int)x; continue; }
        return -1;
    }
    return 0;
}

int swap_parse_fstab(const char *text, SwapEntry *out, int max)
{
    StorageFstabEnt *e = malloc(sizeof(*e) * STP_MAX_FSTAB);
    int n = e ? storage_parse_fstab(text, e, STP_MAX_FSTAB) : 0, k = 0;

    for (int i = 0; i < n && k < max; i++) {
        if (strcmp(e[i].type, "swap") != 0 || !storage_fstab_is_block_source(e[i].source))
            continue;
        memset(&out[k], 0, sizeof(out[k]));
        snprintf(out[k].source, sizeof(out[k].source), "%s", e[i].source);
        if (swap_parse_options(e[i].options, &out[k].priority, &out[k].nofail) != 0)
            continue;
        k++;
    }
    free(e);
    return k;
}

static char *read_rel(const Swap *s, const char *rel)
{
    char p[PATH_MAX];

    return pj(s, rel, p, sizeof(p)) == 0 ? stp_slurp(p, 1 << 16) : NULL;
}

static int is_active(const char *swaps, const char *node)
{
    char *copy = swaps ? strdup(swaps) : NULL, *save = NULL, *l;
    int hit = 0;

    if (!copy) return 0;
    for (l = strtok_r(copy, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char path[128];

        if (sscanf(l, "%127s", path) == 1 && strcmp(path, node) == 0) hit = 1;
    }
    free(copy);
    return hit;
}

static int entries_load(Swap *s, SwapEntry *e, int max, Storage **st_out)
{
    char *fstab = read_rel(s, "/etc/aether/fstab");
    Storage *st = storage_new(s->root, NULL);
    int n;

    *st_out = st;
    if (!fstab || !st) { free(fstab); return 0; }
    n = swap_parse_fstab(fstab, e, max);
    free(fstab);
    return n;
}

static int dev_path(const Swap *s, const char *node, char *out, size_t sz)
{
    return pj(s, node, out, sz);
}

int swap_on_all(Swap *s, FILE *log)
{
    SwapEntry e[16];
    Storage *st;
    int n = entries_load(s, e, 16, &st), on = 0;
    char *swaps = read_rel(s, "/proc/swaps");

    for (int i = 0; i < n; i++) {
        char err[160], node[64], real[PATH_MAX];
        StorageFs fs;
        int rc = stp_resolve_source(st, e[i].source, node, sizeof(node), err, sizeof(err));

        if (rc != 0) {
            fprintf(log, "swap: %s: %s%s\n", e[i].source, rc == -1 ? "device not present" : err, e[i].nofail ? " (nofail)" : "");
            continue;
        }
        if (is_active(swaps, node)) { fprintf(log, "swap: %s (%s) already active\n", e[i].source, node); continue; }
        if (dev_path(s, node, real, sizeof(real)) != 0 || storage_identify(real, &fs, err, sizeof(err)) != 0 || strcmp(fs.fstype, "swap") != 0) {
            fprintf(log, "swap: %s (%s) is not a swap device; refusing to enable it\n", e[i].source, node);
            continue;
        }
        if (s->ops.swapon(real, e[i].priority >= 0 ? (int)(SWAP_FLAG_PREFER | ((unsigned)e[i].priority << SWAP_FLAG_PRIO_SHIFT)) : 0) != 0) {
            fprintf(log, "swap: swapon %s failed: %s\n", node, strerror(errno));
            continue;
        }
        fprintf(log, "swap: enabled %s (%s)\n", node, e[i].source);
        on++;
    }
    free(swaps);
    storage_free(st);
    return on;
}

int swap_off_all(Swap *s, FILE *log)
{
    SwapEntry e[16];
    Storage *st;
    int n = entries_load(s, e, 16, &st), off = 0;
    char *swaps = read_rel(s, "/proc/swaps");

    for (int i = n - 1; i >= 0; i--) {
        char err[160], node[64], real[PATH_MAX];

        if (stp_resolve_source(st, e[i].source, node, sizeof(node), err, sizeof(err)) != 0 || !is_active(swaps, node))
            continue;
        if (dev_path(s, node, real, sizeof(real)) != 0 || s->ops.swapoff(real) != 0) {
            fprintf(log, "swap: swapoff %s failed: %s\n", node, strerror(errno));
            continue;
        }
        fprintf(log, "swap: disabled %s\n", node);
        off++;
    }
    free(swaps);
    storage_free(st);
    return off;
}

/* ------------------------------------------------------------------------------------------------------ zram */

static int sysfs_write(const Swap *s, const char *attr, const char *val, char *err, size_t n)
{
    char rel[160], p[PATH_MAX];
    int fd;
    ssize_t w;

    snprintf(rel, sizeof(rel), "/sys/block/%s/%s", ZRAM_DEV, attr);
    if (pj(s, rel, p, sizeof(p)) != 0) { errf(err, n, "path too long"); return -1; }
    fd = open(p, O_WRONLY | O_CLOEXEC | O_TRUNC);
    if (fd < 0) { errf(err, n, "cannot open %s: %s", rel, strerror(errno)); return -1; }
    w = write(fd, val, strlen(val));
    close(fd);
    if (w != (ssize_t)strlen(val)) { errf(err, n, "cannot write %s: %s", rel, strerror(errno)); return -1; }
    return 0;
}

static int zram_present(const Swap *s)
{
    char p[PATH_MAX];

    return pj(s, "/sys/block/" ZRAM_DEV, p, sizeof(p)) == 0 && access(p, F_OK) == 0;
}

static int zram_load_conf(const Swap *s, ZramConf *c, char *err, size_t n)
{
    char *t = read_rel(s, ZRAM_CONF_PATH);
    int rc = 0;

    if (!t) { zram_conf_defaults(c); return 0; }
    rc = zram_conf_parse(t, c, err, n);
    free(t);
    return rc;
}

int zram_setup(Swap *s, FILE *log, char *err, size_t errsz)
{
    ZramConf c;
    char *mem, *swaps, tool[PATH_MAX], dev[PATH_MAX], size[32], prio[16];
    const char *argv[5];
    StorageRunResult r;
    unsigned long long kb, bytes;

    if (zram_load_conf(s, &c, err, errsz) != 0) return -1;
    if (!c.enable) { fprintf(log, "zram: disabled by %s\n", ZRAM_CONF_PATH); return 0; }
    if (!zram_present(s)) { fprintf(log, "zram: /sys/block/%s is not there (kernel without zram); skipped\n", ZRAM_DEV); return 0; }
    swaps = read_rel(s, "/proc/swaps");
    if (is_active(swaps, "/dev/" ZRAM_DEV)) { free(swaps); fprintf(log, "zram: already active\n"); return 0; }
    free(swaps);
    mem = read_rel(s, "/proc/meminfo");
    kb = mem ? swap_meminfo_total_kb(mem) : 0;
    free(mem);
    if (kb == 0) { errf(err, errsz, "cannot read MemTotal"); return -1; }
    bytes = zram_size_bytes(&c, kb);
    if (find_tool(s, "mkswap", tool, sizeof(tool)) != 0) { errf(err, errsz, "mkswap is not installed"); return -1; }
    /* A device must be reset before disksize or the algorithm can change; reset of an idle device is harmless. */
    if (sysfs_write(s, "reset", "1", err, errsz) != 0) return -1;
    if (sysfs_write(s, "comp_algorithm", c.algorithm, err, errsz) != 0) return -1;
    snprintf(size, sizeof(size), "%llu", bytes);
    if (sysfs_write(s, "disksize", size, err, errsz) != 0) return -1;
    if (pj(s, "/dev/" ZRAM_DEV, dev, sizeof(dev)) != 0) { errf(err, errsz, "path too long"); return -1; }
    argv[0] = tool; argv[1] = "-L"; argv[2] = "aether-zram"; argv[3] = dev; argv[4] = NULL;
    if (run(s, argv, &r) != 0 || r.exit_code != 0) { errf(err, errsz, "mkswap failed: %.200s", r.output); return -1; }
    if (s->ops.swapon(dev, (int)(SWAP_FLAG_PREFER | ((unsigned)c.priority << SWAP_FLAG_PRIO_SHIFT))) != 0) {
        errf(err, errsz, "swapon %s failed: %s", dev, strerror(errno));
        return -1;
    }
    snprintf(prio, sizeof(prio), "%d", c.priority);
    fprintf(log, "zram: enabled %s, %llu MiB (%d%% of RAM, bounds %llu..%llu MiB), %s, priority %s\n", ZRAM_DEV, bytes >> 20,
            c.size_percent, c.min_mb, c.max_mb, c.algorithm, prio);
    return 0;
}

int zram_teardown(Swap *s, FILE *log, char *err, size_t errsz)
{
    char *swaps, dev[PATH_MAX];

    if (!zram_present(s)) return 0;
    swaps = read_rel(s, "/proc/swaps");
    if (pj(s, "/dev/" ZRAM_DEV, dev, sizeof(dev)) != 0) { free(swaps); errf(err, errsz, "path too long"); return -1; }
    if (is_active(swaps, "/dev/" ZRAM_DEV) && s->ops.swapoff(dev) != 0) {
        free(swaps);
        errf(err, errsz, "swapoff %s failed: %s", dev, strerror(errno));
        return -1;
    }
    free(swaps);
    if (sysfs_write(s, "reset", "1", err, errsz) != 0) return -1;
    fprintf(log, "zram: disabled and reset\n");
    return 0;
}

int swap_status(Swap *s, FILE *o)
{
    ZramConf c;
    char err[160], *swaps = read_rel(s, "/proc/swaps"), *mem = read_rel(s, "/proc/meminfo");
    unsigned long long kb = mem ? swap_meminfo_total_kb(mem) : 0;

    fprintf(o, "active swap:\n%s", swaps && swaps[0] ? swaps : "  (none)\n");
    if (zram_load_conf(s, &c, err, sizeof(err)) != 0) fprintf(o, "zram config: invalid (%s)\n", err);
    else fprintf(o, "zram: %s, policy %d%% of RAM within %llu..%llu MiB, %s, priority %d%s\n", c.enable ? "enabled" : "disabled",
                 c.size_percent, c.min_mb, c.max_mb, c.algorithm, c.priority, zram_present(s) ? "" : " (kernel has no zram)");
    if (kb && c.enable) fprintf(o, "zram would be %llu MiB on this machine\n", zram_size_bytes(&c, kb) >> 20);
    free(swaps);
    free(mem);
    return 0;
}

/* ------------------------------------------------------------------------------------------------------- CLI */

void aether_swap_usage(FILE *o)
{
    fputs("  swap status | on | off | zram-setup | zram-teardown | serve\n", o);
}

static volatile sig_atomic_t g_stop;
static void on_term(int sig) { (void)sig; g_stop = 1; }

static int serve(Swap *s)
{
    struct sigaction sa;
    char err[200];

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    (void)swap_on_all(s, stdout);
    if (zram_setup(s, stdout, err, sizeof(err)) != 0)
        fprintf(stderr, "aether swap: zram: %s\n", err);
    fflush(stdout);
    while (!g_stop)
        pause();
    if (zram_teardown(s, stdout, err, sizeof(err)) != 0)
        fprintf(stderr, "aether swap: zram: %s\n", err);
    (void)swap_off_all(s, stdout);
    fflush(stdout);
    return 0;
}

int aether_swap_command(const char *root, const char *cmd, int argc, char **argv)
{
    Swap s;
    char err[200];
    const char *sub = argc > 0 ? argv[0] : "status";

    if (strcmp(cmd, "swap") != 0)
        return -1;
    if (swap_init(&s, root, NULL) != 0 || argc > 1) { aether_swap_usage(stderr); return 2; }
    if (strcmp(sub, "status") == 0) return swap_status(&s, stdout) == 0 ? 0 : 1;
    if (strcmp(sub, "on") == 0) { (void)swap_on_all(&s, stdout); return 0; }
    if (strcmp(sub, "off") == 0) { (void)swap_off_all(&s, stdout); return 0; }
    if (strcmp(sub, "zram-setup") == 0) {
        if (zram_setup(&s, stdout, err, sizeof(err)) != 0) { fprintf(stderr, "aether swap: %s\n", err); return 1; }
        return 0;
    }
    if (strcmp(sub, "zram-teardown") == 0) {
        if (zram_teardown(&s, stdout, err, sizeof(err)) != 0) { fprintf(stderr, "aether swap: %s\n", err); return 1; }
        return 0;
    }
    if (strcmp(sub, "serve") == 0) return serve(&s);
    aether_swap_usage(stderr);
    return 2;
}
