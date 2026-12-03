/*
 * storage - Aether storage management foundation (docs/storage.md).
 *
 * Read-only discovery of block devices, filesystems and mounts, plus persistent mount
 * *definitions* (/etc/aether/mounts.d/NAME.mount) that can be mounted/unmounted safely.
 * Nothing here formats, partitions, writes to a device or mounts something that is not defined.
 *
 * Exposed as an aipc service (`storage_service()`); the handler context is a `Storage *`.
 * `root` prefixes /sys/block, /dev, /proc/self/mountinfo and /etc/aether/mounts.d so the logic
 * can be tested on a fake tree. Mount-state comparisons use the logical (unprefixed) paths, the
 * mount/umount operations receive the root-joined paths (identical when root is "").
 */
#ifndef AETHER_STORAGE_H
#define AETHER_STORAGE_H

#include <stddef.h>
#include <stdio.h>
#include "../ipc/aipc.h"

typedef struct Storage Storage;

/* Return 0 on success, or -1 with errno set. */
typedef struct {
    int (*mount)(const char *src, const char *target, const char *fstype,
                 unsigned long flags, const char *data);
    int (*umount)(const char *target);
} StorageOps;

/* ops NULL => real mount(2) / umount2(target, 0) (never MNT_FORCE). root NULL or "" => real system. */
Storage *storage_new(const char *root, const StorageOps *ops);
void     storage_free(Storage *st);
/* Mount every definition with AUTO=yes. Failures are logged to `log` (may be NULL) and are not
 * fatal. Returns the number of definitions mounted by this call. */
int      storage_automount(Storage *st, FILE *log);
/* Methods (ACL any: devices filesystems mounts status defs check; root: define undefine mount umount). */
const AipcService *storage_service(void);

/* ----------------------------------------------------- building blocks (unit-tested) */

typedef struct {
    char fstype[16];   /* "ext4", "vfat", "xfs", ... or "unknown" */
    char detail[16];   /* e.g. "FAT32"; may be empty */
    char label[64];    /* sanitised (printable ASCII), may be empty */
    char uuid[40];     /* may be empty */
} StorageFs;

/* Identify the filesystem on a block device node or an image file by reading its first ~64 KiB.
 * Read-only (O_RDONLY|O_NOFOLLOW). 0 on success ("unknown" is a success), -1 + err otherwise. */
int storage_identify(const char *path, StorageFs *fs, char *err, size_t errsz);

typedef struct {
    int  id;
    int  ro;               /* read-only per-mount or superblock option */
    char source[256];
    char target[512];
    char fstype[32];
    char options[256];     /* per-mount options */
} StorageMountEnt;

/* Parse /proc/self/mountinfo text. Returns the number of entries (<= max); malformed lines are skipped. */
int storage_parse_mountinfo(const char *text, StorageMountEnt *out, int max);

typedef struct {
    char name[33];
    char source[128];      /* /dev/NAME, UUID=... or LABEL=... */
    char target[256];
    char type[16];
    char options[128];     /* allow-listed, comma separated; nosuid,nodev are always applied on top */
    int  automount;
} StorageDef;

/* Parse the text of NAME.mount. Strict: KEY=VALUE only, known keys, no CR, lines <= 512 bytes, no duplicates.
 * Also validates the result. 0 or -1 with err. */
int storage_parse_def(const char *name, const char *text, StorageDef *d, char *err, size_t errsz);
int storage_validate_def(const StorageDef *d, char *err, size_t errsz);
/* mount(2) flags for the definition: MS_NOSUID|MS_NODEV plus the requested ones. */
unsigned long storage_def_flags(const StorageDef *d);

#endif
