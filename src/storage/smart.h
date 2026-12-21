/*
 * smart - drive health (SMART) and TRIM for `aether storage smart` / `aether storage trim` (Phase 3, P3.3). docs/storage.md.
 *
 * SATA: ATA SMART through SG_IO (ATA PASS-THROUGH(16)): READ DATA for the attribute table, RETURN STATUS for the drive's own
 * verdict. NVMe: the SMART/Health Information log page (0x02) through NVME_IOCTL_ADMIN_CMD. The parsers are pure functions on
 * the 512-byte reply so they are unit-tested on fixtures; the ioctls themselves need a real drive (not run in the sandbox).
 * TRIM: FITRIM on a mounted filesystem. Nothing here ever writes to a disk except discarding free blocks of a mounted,
 * read-write filesystem on a device that advertises discard support.
 */
#ifndef AETHER_SMART_H
#define AETHER_SMART_H

#include <stddef.h>

typedef struct {
    char  kind[8];                 /* "ata" or "nvme" */
    int   health;                  /* 1 passed, 0 failed, -1 unknown */
    int   temp_c;                  /* -1000 unknown */
    long long power_on_hours;      /* -1 unknown */
    long long power_cycles;
    long long reallocated;         /* ATA: attribute 5 raw */
    long long pending;             /* ATA: attribute 197 raw */
    long long uncorrectable;       /* ATA 198 raw */
    int   percent_used;            /* wear: 0..100+, -1 unknown (NVMe "percentage used", ATA derived from SSD life attributes) */
    int   spare_percent;           /* NVMe available spare, -1 */
    long long media_errors;        /* NVMe */
    long long unsafe_shutdowns;    /* NVMe */
    long long bytes_written;       /* NVMe data units written * 512000; -1 unknown */
    int   critical_warning;        /* NVMe byte 0 bit mask, 0 none; -1 unknown */
    int   nattrs;
    struct { int id; int value, worst; long long raw; } attrs[30];
} StorageSmart;

/* Pure parsers. `data` is exactly 512 bytes. ata_status: 1 = drive says passed, 0 = failed, -1 = not queried. 0 ok, -1 bad checksum/shape. */
int storage_smart_parse_ata(const unsigned char *data, int ata_status, StorageSmart *out);
int storage_smart_parse_nvme(const unsigned char *log, StorageSmart *out);
/* Real drive. node = "/dev/sda" or "/dev/nvme0n1" (the namespace or controller node). 0 ok; -1 with err (e.g. unsupported bridge). */
int storage_smart_read(const char *node, StorageSmart *out, char *err, size_t errsz);

/* TRIM one mounted filesystem. Returns 0 and the number of bytes trimmed, or -1 with err. */
int storage_trim_mount(const char *mountpoint, unsigned long long *trimmed, char *err, size_t errsz);

#endif
