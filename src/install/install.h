/* install.h - `aether install`: write an Aether system to a disk image or an explicitly named device (Phase 1, P1.7).
 *
 * The planner (install_plan.c) and the text it renders are pure and unit-tested. The executor (install_exec.c) drives every
 * side effect through InstallOps, so tests run the whole sequence with fakes; the default ops use the storage wrappers
 * (partition, mkfs: all their safety gates apply), losetup, mount(2), cp and the pinned GRUB.
 * Dry run is the default. Executing needs --execute and --confirm <target exactly as named>. */
#ifndef AETHER_INSTALL_H
#define AETHER_INSTALL_H

#include <limits.h>
#include <stdio.h>
#include "../boot/boot.h"
#include "../storage/storage.h"

#define INSTALL_MAX_PARTS 5
#define INSTALL_DEFAULT_ESP_MIB  256
#define INSTALL_DEFAULT_SWAP_MIB 512
#define INSTALL_MIN_ROOT_MIB     256
#define INSTALL_BIOS_MIB         1

typedef enum { IP_BIOS = 0, IP_ESP, IP_SWAP, IP_ROOT, IP_HOME } InstallPartKind;

typedef struct {
    char target[256];                 /* /dev/NAME or an absolute image-file path, spelled out by the user */
    int  want_bios, want_uefi;
    unsigned long long esp_mib, swap_mib, home_mib;   /* 0 = default for esp, none for swap/home (swap_mib: see swap_set) */
    int  swap_set;                    /* 1 when --swap was given (0 MiB = no swap) */
    unsigned long long create_mib;    /* create a sparse image of this size when the image does not exist */
    char rootfs[PATH_MAX], kernel[PATH_MAX], initramfs[PATH_MAX];
    char serial[24];                  /* "" or ttyS<N>,<speed> */
    char cmdline[BOOT_CMDLINE_MAX + 1];
    int  execute, wipe;
    char confirm[256];
} InstallOpts;

typedef struct {
    InstallPartKind kind;
    int  number;                      /* 1-based partition number */
    unsigned long long mib;           /* 0 = the rest of the disk (root without /home) */
    const char *label;                /* human label in the plan */
    const char *guid;                 /* GPT type */
    const char *mkfs;                 /* "ext4" "esp" "swap", or NULL (bios_grub is not a filesystem) */
    const char *fsname;               /* filesystem label */
    const char *mountpoint;           /* "/" "/boot/efi" "/home" "none" or NULL */
    char uuid[40];                    /* filled in after mkfs */
} InstallPart;

typedef struct {
    InstallPart part[INSTALL_MAX_PARTS];
    int n;
    unsigned long long root_mib;
} InstallPlan;

void install_opts_defaults(InstallOpts *o);
/* Validate options and lay out the partitions for a disk of disk_mib MiB (0 = unknown, size checks skipped). 0 or -1 with err. */
int  install_plan(const InstallOpts *o, unsigned long long disk_mib, InstallPlan *p, char *err, size_t errsz);
const InstallPart *install_find(const InstallPlan *p, InstallPartKind k);
/* The word list `aether storage partition` takes for this plan ("bios-grub esp=256M swap=512M home=2G"). Returns the count (<= max). */
int  install_partition_words(const InstallPlan *p, char words[][24], int max);
/* Partition device node for a disk node: /dev/loop0 -> /dev/loop0p1, /dev/sda -> /dev/sda1. */
int  install_part_node(const char *disk, int number, char *out, size_t sz);
void install_render_plan(const InstallOpts *o, const InstallPlan *p, FILE *out);

/* fstab text: the non-block lines of base (tmpfs, devpts, ...) unchanged, then UUID entries for the plan's partitions. */
int  install_render_fstab(const char *base, const InstallPlan *p, char *out, size_t outsz, char *err, size_t errsz);
/* Kernel command line for the installed system: user parameters, plus console= for a serial port. */
int  install_cmdline(const InstallOpts *o, char *out, size_t outsz, char *err, size_t errsz);

/* Independent witnesses, as pure checks on the text of the tools' output. */
int  install_check_sfdisk(const char *dump, const InstallPlan *p, char *err, size_t errsz);
int  install_check_dumpe2fs(const char *text, const char *uuid, char *err, size_t errsz);
int  install_check_blkid(const char *text, const char *uuid, const char *type, char *err, size_t errsz);

/* ------------------------------------------------------------------------------------------------------ executor */

typedef struct {
    void *ctx;
    /* Create a sparse image file of mib MiB. */
    int (*create_image)(void *ctx, const char *path, unsigned long long mib, char *err, size_t n);
    /* Size of the target in MiB (image file or block device). */
    int (*target_mib)(void *ctx, const char *target, unsigned long long *mib, char *err, size_t n);
    /* Run the partition wrapper with these words after the device: dev words... Exactly the storage gates apply. */
    int (*partition)(void *ctx, const char *dev, const char *const *words, int nwords, int execute, const char *confirm, int wipe,
                     char *out, size_t outsz, char *err, size_t n);
    /* Attach an image with partition nodes (losetup -fP --show); a block device is returned as is (*attached = 0). */
    int (*attach)(void *ctx, const char *target, char *dev, size_t devsz, int *attached, char *err, size_t n);
    int (*detach)(void *ctx, const char *dev);
    int (*mkfs)(void *ctx, const char *kind, const char *dev, const char *label, const char *confirm, int wipe, char *err, size_t n);
    int (*identify)(void *ctx, const char *dev, StorageFs *fs, char *err, size_t n);
    /* Mount dev at dir. The directory exists. */
    int (*mount)(void *ctx, const char *dev, const char *fstype, const char *dir, char *err, size_t n);
    int (*umount)(void *ctx, const char *dir, char *err, size_t n);
    /* Copy the tree src (its contents) into dir, preserving modes, links and times, not owners. */
    int (*copy_tree)(void *ctx, const char *src, const char *dir, char *err, size_t n);
    /* Install the bootloader for one firmware into the mounted tree. */
    int (*bootloader)(void *ctx, BootFirmware fw, const char *disk, const char *mnt, char *err, size_t n);
    /* Independent verification after everything is written. */
    int (*verify)(void *ctx, const char *disk, const InstallPlan *p, const char *mnt, FILE *log, char *err, size_t n);
    /* Scratch directory for the mounts (created, returned absolute) and its removal. */
    int (*mktemp_dir)(void *ctx, char *dir, size_t sz, char *err, size_t n);
    void (*rmdir_)(void *ctx, const char *dir);
} InstallOps;

/* The real operations. */
void install_real_ops(InstallOps *ops);

/* Run the whole installation (or the dry run). 0 = success (or dry run), -1 with err. Always detaches/unmounts what it set up. */
int  install_run(const InstallOps *ops, const InstallOpts *o, FILE *log, char *err, size_t errsz);

/* CLI: `aether install ...`. Returns -1 when cmd is not install, else the exit code. */
int  aether_install_command(const char *root, const char *cmd, int argc, char **argv);
void aether_install_usage(FILE *o);

#endif
