/*
 * storage - Aether storage management foundation (docs/storage.md).
 *
 * Read-only discovery of block devices, filesystems and mounts, persistent mount *definitions*
 * (/etc/aether/mounts.d/NAME.mount) and block-backed /etc/aether/fstab entries that can be mounted/unmounted
 * safely, with an fsck policy and a read-only fallback (Phase 1, P1.3), plus partition/format wrappers around
 * upstream tools with safety gates (P1.4). Nothing is mounted that is not defined, and nothing is partitioned or
 * formatted without a dry run having been the default, an explicit confirmation and a device that passed every gate.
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

/* Result of running an external program (fsck, sfdisk, mke2fs, ...). */
typedef struct {
    int  exit_code;       /* exit status; -1 if it did not exit normally */
    int  term_signal;     /* signal that ended it, else 0 */
    int  timed_out;       /* it was killed because timeout_ms elapsed */
    int  spawn_errno;     /* != 0: it could not be started (errno); nothing else is meaningful */
    char output[1024];    /* the LAST bytes of stdout+stderr, printable ASCII only, NUL-terminated */
} StorageRunResult;

/* Run argv (argv[0] an absolute path; no shell, no PATH search, minimal environment, own process group, all other
 * fds closed). `input` (may be NULL) is written to stdin. A program still running after timeout_ms (1..3600000) is
 * killed (SIGTERM, then SIGKILL). Returns 0 if it was started and has been reaped, -1 otherwise (spawn_errno set). */
int storage_run_program(const char *const *argv, const char *input, int timeout_ms, StorageRunResult *res);

/* Return 0 on success, or -1 with errno set. */
typedef struct {
    int (*mount)(const char *src, const char *target, const char *fstype,
                 unsigned long flags, const char *data);
    int (*umount)(const char *target);
    /* NULL => storage_run_program. Tests inject a fake so no external program is needed. */
    int (*run)(const char *const *argv, const char *input, int timeout_ms, StorageRunResult *res);
} StorageOps;

/* ops NULL => real mount(2) / umount2(target, 0) (never MNT_FORCE). root NULL or "" => real system. */
Storage *storage_new(const char *root, const StorageOps *ops);
void     storage_free(Storage *st);
/* Mount every definition with AUTO=yes. Failures are logged to `log` (may be NULL) and are not
 * fatal. Returns the number of definitions mounted by this call. */
int      storage_automount(Storage *st, FILE *log);
/* Orderly shutdown of everything stored mounted (fstab block entries and definitions): sync, unmount in reverse
 * mount order, a busy filesystem is remounted read-only. Returns the number unmounted cleanly. */
int      storage_shutdown(Storage *st, FILE *log);
/* Methods (ACL any: devices filesystems mounts status defs check fstab degraded; root: define undefine mount umount
 * mount-all umount-all fsck partition mkfs). */
const AipcService *storage_service(void);

/* Phase 3: weekly TRIM of discard-capable SSDs (P3.3) and orderly unmount of removable media at shutdown (P3.10). */
void     storage_trim_if_due(Storage *st, FILE *log);
int      storage_removable_shutdown(Storage *st, FILE *log);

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
    char majmin[16];       /* "MAJOR:MINOR" of the backing device ("0:NN" for anonymous filesystems) */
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
    int  pass;             /* PASS= 0 (default: no fsck), 1 or 2: run fsck before mounting (ext2/3/4) */
} StorageDef;

/* Parse the text of NAME.mount. Strict: KEY=VALUE only, known keys, no CR, lines <= 512 bytes, no duplicates.
 * Also validates the result. 0 or -1 with err. */
int storage_parse_def(const char *name, const char *text, StorageDef *d, char *err, size_t errsz);
int storage_validate_def(const StorageDef *d, char *err, size_t errsz);
/* mount(2) flags for the definition: MS_NOSUID|MS_NODEV plus the requested ones. */
unsigned long storage_def_flags(const StorageDef *d);

/* ---------------------------------------------------------------------------------- /etc/aether/fstab */

/* SOURCE TARGET TYPE [OPTIONS [DUMP [PASS]]], whitespace separated, '#' comments. Entries whose source is not
 * block-backed (tmpfs, devpts, ...) belong to init and are only parsed (managed = 0). Block-backed entries
 * (/dev/NAME, UUID=, LABEL=, PARTUUID=) belong to aether-stored and are validated strictly. */
typedef struct {
    int  line;
    int  managed;          /* block-backed: handled by aether-stored */
    int  valid;            /* managed entries only: passed validation (err explains otherwise) */
    char source[128], target[256], type[32], options[128];
    int  dump, pass;       /* pass 0, 1 or 2 */
    char err[160];
} StorageFstabEnt;

int storage_fstab_is_block_source(const char *source);
/* Parse fstab text; returns the number of entries stored (<= max). Lines that are not even four-to-six fields go
 * in as managed=0, valid=0 with err set, so a caller can report them; blank lines and comments are skipped. */
int storage_parse_fstab(const char *text, StorageFstabEnt *out, int max);

/* --------------------------------------------------------------------------------------- GPT reader */

typedef struct {
    unsigned long long first_lba, last_lba;
    char type_guid[40], part_guid[40];
    char name[72];         /* printable ASCII */
} StorageGptPart;

typedef struct {
    int  valid;                      /* signature, header CRC, entry-array CRC and sanity checks all passed */
    int  signature;                  /* the primary-header signature was present, even if the table is damaged */
    unsigned long long disk_lbas;    /* from the header (backup LBA + 1) */
    char disk_guid[40];
    int  nparts;                     /* used entries */
    StorageGptPart parts[128];
} StorageGpt;

#define STORAGE_GUID_ESP   "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"
#define STORAGE_GUID_SWAP  "0657fd6d-a4ab-43c4-84e5-0933c84b4f4f"
#define STORAGE_GUID_LINUX "0fc63daf-8483-4772-8e79-3d69d8477de4"
#define STORAGE_GUID_BIOSGRUB "21686148-6449-6e6f-744e-656564454649"

/* Read and verify the primary GPT of a device node or image file (512-byte sectors). 0 = a valid GPT was read into
 * *g; 1 = no GPT signature; -1 = unreadable (err). g->signature distinguishes a damaged table from a read failure. */
int storage_gpt_read(const char *path, StorageGpt *g, char *err, size_t errsz);
unsigned long storage_crc32(const void *data, size_t len);

/* ------------------------------------------------------------------------------------------- fsck policy */

typedef enum {
    STORAGE_FSCK_SKIPPED = 0,   /* pass 0, or a filesystem type without a checker */
    STORAGE_FSCK_OK,            /* exit 0 */
    STORAGE_FSCK_CORRECTED,     /* exit 1: errors were corrected */
    STORAGE_FSCK_CORRECTED_REBOOT, /* exit 2 (bit): corrected; only a reboot matters for the ROOT filesystem */
    STORAGE_FSCK_FAILED,        /* exit has bit 4/8/16/32/128, or killed by a signal */
    STORAGE_FSCK_TIMEOUT,       /* did not finish in time (killed) */
    STORAGE_FSCK_NO_TOOL        /* required but e2fsck is not installed */
} StorageFsckVerdict;

const char *storage_fsck_verdict_name(StorageFsckVerdict v);
/* The verdicts after which the filesystem may be mounted read-write. */
int storage_fsck_allows_rw(StorageFsckVerdict v);
/* Pure: classify a finished e2fsck run (documented exit-code bits). */
StorageFsckVerdict storage_fsck_classify(const StorageRunResult *r);
int storage_fsck_supported(const char *fstype);       /* ext2, ext3, ext4 */
#define STORAGE_FSCK_DEFAULT_TIMEOUT_S 300

/* --------------------------------------------------------------------------------------------- state */

typedef struct {
    char target[256];
    char state[16];        /* ok | degraded | failed | absent */
    char fsck[16];         /* verdict name, or "-" */
    char reason[160];
} StorageStateEnt;

/* The persistent result of the last mount attempt per target (/run/aether/storage-state, rewritten atomically). */
int storage_state_read(const Storage *st, StorageStateEnt *out, int max);

#endif
