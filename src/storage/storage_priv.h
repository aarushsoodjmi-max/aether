/* storage_priv.h - internals shared by the storage translation units. Not an API. */
#ifndef AETHER_STORAGE_PRIV_H
#define AETHER_STORAGE_PRIV_H

#include "storage.h"
#include <limits.h>

struct Storage {
    char       root[PATH_MAX];
    StorageOps ops;
};

typedef struct {
    char name[33], parent[33], model[64];
    unsigned long long size;
    int removable, ro, part, nparts;
} StorageBlk;

typedef struct { StorageDef d; int valid; char err[160]; } StorageDefEntry;

#define STP_MAX_BLK  256
#define STP_MAX_MNT  512
#define STP_MAX_DEFS 128
#define STP_MAX_FSTAB 128

void stp_scpy(char *d, size_t n, const char *s);
int  stp_pj(char *out, size_t n, const Storage *st, const char *rel);
void stp_errf(char *err, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int  stp_read_small(const char *path, char *buf, size_t sz);
char *stp_slurp(const char *path, size_t max);
int  stp_list_dir(const char *path, char (*names)[40], int max);
int  stp_scan_blk(const Storage *st, StorageBlk *out, int max);
int  stp_blk_has(const StorageBlk *b, int n, const char *name);
int  stp_opt_has(const char *opts, const char *want);
int  stp_read_mounts(const Storage *st, StorageMountEnt **out);
const StorageMountEnt *stp_find_target(const StorageMountEnt *m, int n, const char *target);
int  stp_valid_defname(const char *s);
int  stp_load_def(const Storage *st, const char *name, StorageDef *d, char *err, size_t errsz);
int  stp_load_all_defs(const Storage *st, StorageDefEntry *out, int max);
int  stp_resolve_source(const Storage *st, const char *source, char *node, size_t nsz, char *err, size_t errsz);
unsigned long storage_def_flags_opts(const char *opts);
int  stp_type_matches(const char *def_type, const char *ident);
int  stp_validate_source(const char *src, char *err, size_t errsz);
int  stp_validate_type_opts(const char *type, const char *options, int *ro, int *rw, int *ex, int *nex, char *err, size_t errsz);

/* runner.c */
int  stp_run(const Storage *st, const char *const *argv, const char *input, int timeout_ms, StorageRunResult *res);
/* Locate a helper program by bare name in the fixed system directories (/usr/sbin /sbin /usr/bin /bin). With a non-empty root
 * (test trees only) $AETHER_STORAGE_TOOLS, a colon-separated list, REPLACES them. 0 and an absolute path in out, or -1. */
int  stp_find_tool(const Storage *st, const char *name, char *out, size_t sz);

/* fsck.c */
typedef struct {
    StorageFsckVerdict verdict;
    int  exit_code;        /* e2fsck exit status, -1 when none */
    char note[200];
} StorageFsckResult;
/* Run e2fsck on a device node (already root-joined). flags: 1 = force (-f), 2 = no repair (-n; else -p). */
void stp_fsck_run(Storage *st, const char *node, int flags, int timeout_s, StorageFsckResult *out);

/* state.c-ish (in storage.c) */
void stp_state_record(Storage *st, const char *target, const char *state, const char *fsck, const char *reason);

/* partition.c */
int  stp_partition_method(Storage *st, int argc, char **argv, AipcReply *r);
int  stp_mkfs_method(Storage *st, int argc, char **argv, AipcReply *r);

/* removable.c (Phase 3, P3.10): USB / removable mass-storage automount. Handlers of the "stored" service. */
int  stp_h_usb_mount(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r);
int  stp_h_usb_umount(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r);
int  stp_h_removable(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r);
/* Pure helpers (unit-tested). */
int  stp_removable_label(const char *label, const char *devname, char *out, size_t sz);   /* safe mount directory name */
/* mount(2) flags + data for a filesystem type on removable media; 0 and fills flags/data, -1 when the type is not allowed. */
int  stp_removable_opts(const char *fstype, unsigned uid, unsigned gid, unsigned long *flags, char *data, size_t dsz, const char **mount_type);

/* smart.c (Phase 3, P3.3): SMART health and TRIM. */
int  stp_h_smart(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r);
int  stp_h_trim(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r);

#endif
