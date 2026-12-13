/* swap.h - swap and zram (Phase 1, P1.9). `aether swap ...`, and `aether swap serve` as an ASS service.
 *
 * Swap partitions come from /etc/aether/fstab lines of type swap (SOURCE none swap [sw|pri=N] 0 0); they are never mounted, so
 * aether-stored ignores them and this module owns them. Only a device that the kernel's block layer knows AND that identifies as
 * swap is ever passed to swapon. zram is configured from /etc/aether/zram.conf:
 *   ENABLE=yes|no  (default yes)   SIZE_PERCENT=1..200 of RAM (default 50)   MIN_MB / MAX_MB bounds (default 64 / 8192; MAX_MB=0 = none)
 *   ALGORITHM=lzo-rle (lzo-rle|lzo|lz4|zstd)   PRIORITY=0..32767 (default 100, above disk swap so zram fills first)
 * Size policy: size = clamp(MemTotal * SIZE_PERCENT / 100, MIN_MB, MAX_MB). The zram device holds compressed pages, so it uses far less RAM
 * than its size (a 50% device usually costs 15-25% of RAM when full). */
#ifndef AETHER_SWAP_H
#define AETHER_SWAP_H

#include <limits.h>
#include <stdio.h>
#include "storage.h"

#define ZRAM_CONF_PATH "/etc/aether/zram.conf"

typedef struct {
    int (*swapon)(const char *path, int flags);
    int (*swapoff)(const char *path);
    int (*run)(const char *const *argv, const char *input, int timeout_ms, StorageRunResult *res);   /* NULL => storage_run_program */
} SwapOps;

typedef struct {
    char root[PATH_MAX];            /* "" = the real system */
    char tooldirs[PATH_MAX];        /* "" = /usr/sbin:/sbin:/usr/bin:/bin */
    SwapOps ops;
} Swap;

int swap_init(Swap *s, const char *root, const SwapOps *ops);

typedef struct {
    int  enable;
    int  size_percent;
    unsigned long long min_mb, max_mb;
    char algorithm[16];
    int  priority;
} ZramConf;

void zram_conf_defaults(ZramConf *c);
/* Strict parse (unknown keys, bad values: -1 with err naming the line). */
int  zram_conf_parse(const char *text, ZramConf *c, char *err, size_t errsz);
/* The documented size policy, in bytes. */
unsigned long long zram_size_bytes(const ZramConf *c, unsigned long long mem_total_kb);
/* MemTotal in kB from /proc/meminfo text. 0 when absent. */
unsigned long long swap_meminfo_total_kb(const char *meminfo);

typedef struct {
    char node[64];                  /* /dev/NAME after resolution; "" until resolved */
    char source[128];
    int  priority;                  /* -1 = kernel default */
    int  nofail;
} SwapEntry;

/* The swap lines of an fstab text. Returns the count (<= max); malformed swap lines are skipped. */
int  swap_parse_fstab(const char *text, SwapEntry *out, int max);
/* "pri=N" / "nofail" / "sw" / "defaults" option words. 0 or -1. */
int  swap_parse_options(const char *opts, int *prio, int *nofail);

/* Enable every fstab swap entry whose device exists, identifies as swap, and is not already active. Returns the number enabled
 * (log gets one line per entry). Missing devices are reported, not fatal. */
int  swap_on_all(Swap *s, FILE *log);
int  swap_off_all(Swap *s, FILE *log);
/* zram: configure and enable / disable. 0 ok (including "disabled by configuration"), -1 with err. */
int  zram_setup(Swap *s, FILE *log, char *err, size_t errsz);
int  zram_teardown(Swap *s, FILE *log, char *err, size_t errsz);
/* Report: /proc/swaps and the zram configuration. */
int  swap_status(Swap *s, FILE *o);

int  aether_swap_command(const char *root, const char *cmd, int argc, char **argv);
void aether_swap_usage(FILE *o);

#endif
