/* Unit tests, Phase 1 (P1.9): zram configuration and size policy, swap lines of fstab, swapon/swapoff decisions, zram setup/teardown
 * through a fake sysfs. A fake root tree, fake swapon/swapoff and a fake runner: nothing real is enabled and no root is needed.
 * Built with ASan+UBSan and -Werror; run from the repository root (make unit). */
#define _GNU_SOURCE
#include "../src/storage/swap.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(c, n) do { checks++; if (c) printf("PASS: %s\n", n); else { printf("FAIL: %s\n", n); failures++; } } while (0)

static char root[] = "/tmp/aether-swap-XXXXXX";
static char *P(const char *rel) { static char b[8][512]; static int i; i = (i + 1) % 8; snprintf(b[i], 512, "%s%s", root, rel); return b[i]; }
static void wfile(const char *path, const void *d, size_t n)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd < 0 || (n && write(fd, d, n) != (ssize_t)n)) { perror(path); exit(2); }
    close(fd);
}
static void wstr(const char *rel, const char *s) { wfile(P(rel), s, strlen(s)); }
static void mk(const char *rel) { char c[700]; snprintf(c, sizeof(c), "mkdir -p '%s'", P(rel)); if (system(c) != 0) exit(2); }
static char *slurp(const char *rel)
{
    static char buf[8192];
    FILE *f = fopen(P(rel), "r");
    size_t n;
    if (!f) return NULL;
    n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = '\0';
    fclose(f);
    return buf;
}

static char g_on[8][300], g_off[8][300];
static int g_flags[8], g_non, g_noff, g_swapon_fail, g_run_exit, g_run_calls;
static char g_run_dev[300];
static int f_swapon(const char *p, int flags) { if (g_swapon_fail) return -1; snprintf(g_on[g_non], 300, "%s", p); g_flags[g_non++] = flags; return 0; }
static int f_swapoff(const char *p) { snprintf(g_off[g_noff++], 300, "%s", p); return 0; }
static int f_run(const char *const *argv, const char *in, int to, StorageRunResult *r)
{
    int n = 0;

    (void)in; (void)to;
    while (argv[n]) n++;
    memset(r, 0, sizeof(*r));
    r->exit_code = g_run_exit;
    snprintf(r->output, sizeof(r->output), "fake mkswap output");
    snprintf(g_run_dev, sizeof(g_run_dev), "%s", argv[n - 1]);
    g_run_calls++;
    return 0;
}
static void reset(void) { g_non = g_noff = g_swapon_fail = g_run_exit = g_run_calls = 0; g_run_dev[0] = '\0'; }

static void disk(const char *name, const char *sectors)
{
    char rel[128];
    snprintf(rel, sizeof(rel), "/sys/block/%s", name); mk(rel);
    snprintf(rel, sizeof(rel), "/sys/block/%s/size", name); wstr(rel, sectors);
    snprintf(rel, sizeof(rel), "/sys/block/%s/ro", name); wstr(rel, "0\n");
    snprintf(rel, sizeof(rel), "/sys/block/%s/removable", name); wstr(rel, "0\n");
}
static void part(const char *dsk, const char *name, const char *sectors)
{
    char rel[160];
    snprintf(rel, sizeof(rel), "/sys/block/%s/%s", dsk, name); mk(rel);
    snprintf(rel, sizeof(rel), "/sys/block/%s/%s/partition", dsk, name); wstr(rel, "1\n");
    snprintf(rel, sizeof(rel), "/sys/block/%s/%s/size", dsk, name); wstr(rel, sectors);
}
static void swap_image(const char *rel)
{
    unsigned char *b = calloc(1, 1 << 20);

    memcpy(b + 4086, "SWAPSPACE2", 10);
    for (int i = 0; i < 16; i++) b[1036 + i] = (unsigned char)(0xa1 + i);
    wfile(P(rel), b, 1 << 20);
    free(b);
}
#define SWAPUUID "a1a2a3a4-a5a6-a7a8-a9aa-abacadaeafb0"

static void test_conf(void)
{
    ZramConf c;
    char err[200];

    zram_conf_defaults(&c);
    CHECK(c.enable == 1 && c.size_percent == 50 && c.min_mb == 64 && c.max_mb == 8192 && strcmp(c.algorithm, "lzo-rle") == 0 && c.priority == 100, "zram conf: documented defaults");
    CHECK(zram_conf_parse("", &c, err, sizeof(err)) == 0 && c.size_percent == 50, "zram conf: an empty file is the defaults");
    CHECK(zram_conf_parse("# c\nENABLE=no\nSIZE_PERCENT=25\nMIN_MB=128\nMAX_MB=0\nALGORITHM=zstd\nPRIORITY=10\n", &c, err, sizeof(err)) == 0 &&
          c.enable == 0 && c.size_percent == 25 && c.min_mb == 128 && c.max_mb == 0 && strcmp(c.algorithm, "zstd") == 0 && c.priority == 10, "zram conf: every key parses");
    CHECK(zram_conf_parse("SIZE_PERCENT=0\n", &c, err, sizeof(err)) != 0 && strstr(err, "line 1") != NULL, "zram conf: SIZE_PERCENT=0 is refused, with the line number");
    CHECK(zram_conf_parse("SIZE_PERCENT=201\n", &c, err, sizeof(err)) != 0, "zram conf: SIZE_PERCENT above 200 is refused");
    CHECK(zram_conf_parse("ALGORITHM=rot13\n", &c, err, sizeof(err)) != 0, "zram conf: an unknown algorithm is refused (it would be written into sysfs)");
    CHECK(zram_conf_parse("ENABLE=maybe\n", &c, err, sizeof(err)) != 0, "zram conf: ENABLE must be yes or no");
    CHECK(zram_conf_parse("PRIORITY=40000\n", &c, err, sizeof(err)) != 0, "zram conf: PRIORITY above 32767 is refused");
    CHECK(zram_conf_parse("COLOUR=blue\n", &c, err, sizeof(err)) != 0 && strstr(err, "COLOUR") != NULL, "zram conf: an unknown key is refused");
    CHECK(zram_conf_parse("MIN_MB=900\nMAX_MB=100\n", &c, err, sizeof(err)) != 0, "zram conf: MIN_MB above MAX_MB is refused");
    CHECK(zram_conf_parse("garbage\n", &c, err, sizeof(err)) != 0, "zram conf: a line without = is refused");
    CHECK(zram_conf_parse("MIN_MB=-5\n", &c, err, sizeof(err)) != 0, "zram conf: a negative number is refused");
}

static void test_policy(void)
{
    ZramConf c;

    zram_conf_defaults(&c);
    CHECK(zram_size_bytes(&c, 8388608ULL) == 4096ULL << 20, "policy: 8 GiB RAM at 50% is 4096 MiB");
    CHECK(zram_size_bytes(&c, 4194304ULL) == 2048ULL << 20, "policy: 4 GiB RAM at 50% is 2048 MiB");
    CHECK(zram_size_bytes(&c, 65536ULL) == 64ULL << 20, "policy: tiny RAM is raised to MIN_MB (64)");
    CHECK(zram_size_bytes(&c, 67108864ULL) == 8192ULL << 20, "policy: huge RAM is capped at MAX_MB (8192)");
    c.max_mb = 0;
    CHECK(zram_size_bytes(&c, 67108864ULL) == 32768ULL << 20, "policy: MAX_MB=0 means no cap");
    c.size_percent = 100;
    CHECK(zram_size_bytes(&c, 1048576ULL) == 1024ULL << 20, "policy: 100% of 1 GiB");
    CHECK(swap_meminfo_total_kb("MemFree: 5 kB\nMemTotal:       16384 kB\n") == 16384ULL && swap_meminfo_total_kb("nothing") == 0, "policy: MemTotal parsing");
}

static void test_fstab(void)
{
    SwapEntry e[8];
    int prio, nofail, n;
    const char *t = "tmpfs /tmp tmpfs rw 0 0\nUUID=u1 none swap sw 0 0\nUUID=u2 none swap pri=5,nofail 0 0\n/dev/vdc /data ext4 rw 0 2\nUUID=u3 none swap bogus 0 0\n/dev/vdd none swap defaults 0 0\n";

    CHECK(swap_parse_options("sw", &prio, &nofail) == 0 && prio == -1 && !nofail, "swap options: sw");
    CHECK(swap_parse_options("pri=7,nofail", &prio, &nofail) == 0 && prio == 7 && nofail, "swap options: pri= and nofail");
    CHECK(swap_parse_options("pri=99999", &prio, &nofail) != 0 && swap_parse_options("noexec", &prio, &nofail) != 0 && swap_parse_options("pri=", &prio, &nofail) != 0, "swap options: out-of-range or unknown words are refused");
    n = swap_parse_fstab(t, e, 8);
    CHECK(n == 3 && strcmp(e[0].source, "UUID=u1") == 0 && e[0].priority == -1 && strcmp(e[1].source, "UUID=u2") == 0 && e[1].priority == 5 && e[1].nofail &&
          strcmp(e[2].source, "/dev/vdd") == 0, "swap fstab: only swap lines with valid options and block sources are returned");
    CHECK(swap_parse_fstab("", e, 8) == 0, "swap fstab: empty text");
}

static void test_swap_on_off(void)
{
    Swap s;
    SwapOps ops = { f_swapon, f_swapoff, f_run };
    char *buf = NULL;
    size_t sz = 0;
    FILE *log;
    int n;

    mk("/dev"); mk("/sys/block"); mk("/proc"); mk("/etc/aether");
    disk("vdb", "4096\n"); part("vdb", "vdb1", "2048\n"); part("vdb", "vdb2", "2048\n");
    disk("vdc", "2048\n");
    swap_image("/dev/vdb2");
    {   /* vdb1 holds an ext4 image: a swap line pointing at it by UUID must be refused */
        unsigned char *b = calloc(1, 1 << 20);
        unsigned compat = 0x4, incompat = 0x40;

        b[1080] = 0x53; b[1081] = 0xEF;
        memcpy(b + 1116, &compat, 4); memcpy(b + 1120, &incompat, 4);
        for (int i = 0; i < 16; i++) b[1128 + i] = (unsigned char)(0x10 + i);
        wfile(P("/dev/vdb1"), b, 1 << 20);
        free(b);
    }
    wstr("/proc/swaps", "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n");
    wstr("/etc/aether/fstab", "UUID=" SWAPUUID " none swap sw,pri=7 0 0\n/dev/vdb1 none swap sw 0 0\nUUID=ffffffff-0000-0000-0000-000000000000 none swap sw,nofail 0 0\n");
    swap_init(&s, root, &ops);

    reset();
    log = open_memstream(&buf, &sz);
    n = swap_on_all(&s, log);
    fclose(log);
    CHECK(n == 1 && g_non == 1 && strcmp(g_on[0], P("/dev/vdb2")) == 0, "swapon: the swap partition found by UUID is enabled");
    CHECK(g_flags[0] == (int)(SWAP_FLAG_PREFER | (7u << SWAP_FLAG_PRIO_SHIFT)), "swapon: pri=7 is passed as the kernel's priority flags");
    CHECK(strstr(buf, "is not a swap device; refusing") != NULL && strstr(buf, "/dev/vdb1") != NULL, "swapon: a line whose device is not swap is refused and said so (never swapon on data)");
    CHECK(strstr(buf, "device not present") != NULL && strstr(buf, "(nofail)") != NULL, "swapon: a missing device is reported, not fatal");
    free(buf); buf = NULL;

    wstr("/proc/swaps", "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n/dev/vdb2                               partition\t1024\t0\t-2\n");
    reset();
    log = open_memstream(&buf, &sz);
    n = swap_on_all(&s, log);
    fclose(log);
    CHECK(n == 0 && g_non == 0 && strstr(buf, "already active") != NULL, "swapon: a device already in /proc/swaps is not enabled twice");
    free(buf); buf = NULL;

    reset(); g_swapon_fail = 1;
    wstr("/proc/swaps", "Filename\n");
    log = open_memstream(&buf, &sz);
    n = swap_on_all(&s, log);
    fclose(log);
    CHECK(n == 0 && strstr(buf, "swapon") != NULL && strstr(buf, "failed") != NULL, "swapon: a failing swapon is reported and counted as not enabled");
    free(buf); buf = NULL;

    wstr("/proc/swaps", "Filename\n/dev/vdb2 partition 1024 0 -2\n");
    reset();
    log = open_memstream(&buf, &sz);
    n = swap_off_all(&s, log);
    fclose(log);
    CHECK(n == 1 && g_noff == 1 && strcmp(g_off[0], P("/dev/vdb2")) == 0, "swapoff: the active fstab swap is disabled");
    free(buf); buf = NULL;
    wstr("/proc/swaps", "Filename\n");
    reset();
    log = open_memstream(&buf, &sz);
    n = swap_off_all(&s, log);
    fclose(log);
    CHECK(n == 0 && g_noff == 0, "swapoff: nothing active, nothing to do");
    free(buf);
}

static void zram_tree(const char *meminfo)
{
    mk("/sys/block/zram0"); mk("/proc"); mk("/bin"); mk("/dev");
    wstr("/sys/block/zram0/reset", ""); wstr("/sys/block/zram0/comp_algorithm", ""); wstr("/sys/block/zram0/disksize", "");
    wstr("/proc/meminfo", meminfo);
    wstr("/proc/swaps", "Filename\n");
    wstr("/bin/mkswap", "#!/bin/sh\n");
}

static void test_zram(void)
{
    Swap s;
    SwapOps ops = { f_swapon, f_swapoff, f_run };
    char err[300], *buf = NULL;
    size_t sz = 0;
    FILE *log;

    zram_tree("MemTotal:        8388608 kB\n");
    swap_init(&s, root, &ops);
    snprintf(s.tooldirs, sizeof(s.tooldirs), "%s", P("/bin"));
    unlink(P("/etc/aether/zram.conf"));

    reset();
    log = open_memstream(&buf, &sz);
    CHECK(zram_setup(&s, log, err, sizeof(err)) == 0, "zram setup: succeeds with the default policy");
    fclose(log);
    CHECK(strcmp(slurp("/sys/block/zram0/disksize"), "4294967296") == 0, "zram setup: disksize is 4 GiB on an 8 GiB machine");
    CHECK(strcmp(slurp("/sys/block/zram0/comp_algorithm"), "lzo-rle") == 0 && strcmp(slurp("/sys/block/zram0/reset"), "1") == 0, "zram setup: the device is reset and the algorithm set");
    CHECK(g_run_calls == 1 && strcmp(g_run_dev, P("/dev/zram0")) == 0, "zram setup: mkswap runs on the zram device");
    CHECK(g_non == 1 && strcmp(g_on[0], P("/dev/zram0")) == 0 && g_flags[0] == (int)(SWAP_FLAG_PREFER | (100u << SWAP_FLAG_PRIO_SHIFT)), "zram setup: swapon with priority 100");
    CHECK(strstr(buf, "4096 MiB") != NULL, "zram setup: the log states the size");
    free(buf); buf = NULL;

    wstr("/etc/aether/zram.conf", "ENABLE=no\n");
    wstr("/sys/block/zram0/disksize", "");
    reset();
    log = open_memstream(&buf, &sz);
    CHECK(zram_setup(&s, log, err, sizeof(err)) == 0 && g_non == 0 && g_run_calls == 0 && strcmp(slurp("/sys/block/zram0/disksize"), "") == 0, "zram setup: ENABLE=no changes nothing");
    fclose(log);
    CHECK(strstr(buf, "disabled") != NULL, "zram setup: and says it is disabled by configuration");
    free(buf); buf = NULL;

    wstr("/etc/aether/zram.conf", "SIZE_PERCENT=100\nMAX_MB=1000\nALGORITHM=zstd\nPRIORITY=5\n");
    reset();
    log = open_memstream(&buf, &sz);
    CHECK(zram_setup(&s, log, err, sizeof(err)) == 0 && strcmp(slurp("/sys/block/zram0/disksize"), "1048576000") == 0 && strcmp(slurp("/sys/block/zram0/comp_algorithm"), "zstd") == 0 &&
          g_flags[0] == (int)(SWAP_FLAG_PREFER | (5u << SWAP_FLAG_PRIO_SHIFT)), "zram setup: a custom configuration (cap 1000 MiB, zstd, priority 5) is honoured");
    fclose(log);
    free(buf); buf = NULL;

    wstr("/etc/aether/zram.conf", "SIZE_PERCENT=banana\n");
    reset();
    log = open_memstream(&buf, &sz);
    CHECK(zram_setup(&s, log, err, sizeof(err)) != 0 && g_non == 0 && strstr(err, "SIZE_PERCENT") != NULL, "zram setup: an invalid configuration is an error and enables nothing");
    fclose(log);
    free(buf); buf = NULL;

    unlink(P("/etc/aether/zram.conf"));
    wstr("/proc/swaps", "Filename\n/dev/zram0 partition 4194300 0 100\n");
    reset();
    log = open_memstream(&buf, &sz);
    CHECK(zram_setup(&s, log, err, sizeof(err)) == 0 && g_non == 0 && g_run_calls == 0, "zram setup: already active is left alone");
    fclose(log);
    free(buf); buf = NULL;
    reset();
    log = open_memstream(&buf, &sz);
    CHECK(zram_teardown(&s, log, err, sizeof(err)) == 0 && g_noff == 1 && strcmp(g_off[0], P("/dev/zram0")) == 0 && strcmp(slurp("/sys/block/zram0/reset"), "1") == 0,
          "zram teardown: swapoff first, then reset");
    fclose(log);
    free(buf); buf = NULL;

    wstr("/proc/swaps", "Filename\n");
    wstr("/proc/meminfo", "MemTotal:  65536 kB\n");
    wstr("/sys/block/zram0/disksize", "");
    reset();
    log = open_memstream(&buf, &sz);
    zram_setup(&s, log, err, sizeof(err));
    fclose(log);
    CHECK(strcmp(slurp("/sys/block/zram0/disksize"), "67108864") == 0, "zram setup: 64 MiB RAM gets the 64 MiB minimum");
    free(buf); buf = NULL;

    wstr("/proc/meminfo", "MemTotal:  8388608 kB\n");
    reset(); g_run_exit = 1;
    log = open_memstream(&buf, &sz);
    CHECK(zram_setup(&s, log, err, sizeof(err)) != 0 && strstr(err, "mkswap failed") != NULL && g_non == 0, "zram setup: a failing mkswap is an error and nothing is enabled");
    fclose(log);
    free(buf); buf = NULL;

    wstr("/proc/meminfo", "nothing here\n");
    reset();
    log = open_memstream(&buf, &sz);
    CHECK(zram_setup(&s, log, err, sizeof(err)) != 0 && strstr(err, "MemTotal") != NULL, "zram setup: unreadable MemTotal is an error");
    fclose(log);
    free(buf); buf = NULL;

    {   /* a kernel without zram: skipped quietly */
        Swap s2;
        char r2[] = "/tmp/aether-swap2-XXXXXX";
        char cmd[300];

        if (!mkdtemp(r2)) exit(2);
        swap_init(&s2, r2, &ops);
        reset();
        log = open_memstream(&buf, &sz);
        CHECK(zram_setup(&s2, log, err, sizeof(err)) == 0 && g_non == 0, "zram setup: a kernel without /sys/block/zram0 is skipped, not an error");
        fclose(log);
        CHECK(strstr(buf, "skipped") != NULL, "zram setup: and the log says so");
        free(buf); buf = NULL;
        CHECK(zram_teardown(&s2, stdout, err, sizeof(err)) == 0, "zram teardown: without zram is a no-op");
        snprintf(cmd, sizeof(cmd), "rm -rf -- '%s'", r2);
        if (system(cmd) != 0) exit(2);
    }
}

static void test_status_and_cli(void)
{
    Swap s;
    SwapOps ops = { f_swapon, f_swapoff, f_run };
    char *buf = NULL, *argv[3];
    size_t sz = 0;
    FILE *log;

    swap_init(&s, root, &ops);
    wstr("/proc/meminfo", "MemTotal:  8388608 kB\n");
    wstr("/proc/swaps", "Filename\n/dev/zram0 partition 1 0 100\n");
    unlink(P("/etc/aether/zram.conf"));
    log = open_memstream(&buf, &sz);
    swap_status(&s, log);
    fclose(log);
    CHECK(strstr(buf, "/dev/zram0") != NULL && strstr(buf, "50% of RAM") != NULL && strstr(buf, "4096 MiB") != NULL, "status: shows active swap, the policy and what zram would be here");
    free(buf);
    CHECK(aether_swap_command(root, "other", 0, argv) == -1, "cli: another command is not swap's (-1)");
    argv[0] = (char *)"bogus";
    CHECK(aether_swap_command(root, "swap", 1, argv) == 2, "cli: an unknown subcommand is a usage error (2)");
    argv[0] = (char *)"status"; argv[1] = (char *)"extra";
    CHECK(aether_swap_command(root, "swap", 2, argv) == 2, "cli: extra arguments are a usage error");
}

int main(void)
{
    if (!mkdtemp(root)) { perror("mkdtemp"); return 2; }
    test_conf();
    test_policy();
    test_fstab();
    test_swap_on_off();
    test_zram();
    test_status_and_cli();
    {
        char cmd[600];

        snprintf(cmd, sizeof(cmd), "rm -rf -- '%s'", root);
        if (system(cmd) != 0) fprintf(stderr, "cleanup failed\n");
    }
    printf("\nSWAP: %d checks, %d failure(s)\n", checks, failures);
    if (failures) { printf("%d FAILURE(S)\n", failures); return 1; }
    puts("ALL PASSED (0 failures)");
    return 0;
}
