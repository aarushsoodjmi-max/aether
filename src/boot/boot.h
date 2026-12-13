/*
 * boot - Aether bootloader integration (Phase 1, P1.5/P1.6; docs/boot.md).
 *
 * The boot configuration lives in ONE Aether file, <root>/etc/aether/bootloader.conf (strict KEY=VALUE). GRUB's grub.cfg is never edited:
 * it is rendered from that file, deterministically (the same configuration always yields the same bytes), validated, and only then
 * swapped in atomically with the previous one kept as grub.cfg.bak. GRUB itself (grub-install, built from the pinned upstream source by
 * tools/build-grub.sh) is run as a vetted external tool; Aether contains no bootloader code.
 *
 * Entries (kernel + initramfs each): aether (current), aether-previous (N-1, kept by update-kernel), aether-rescue
 * (aether.target=rescue), aether-readonly (root mounted read-only). Which one boots is the DEFAULT key, rendered straight into grub.cfg, so a
 * test or an installer can choose an entry offline without keystrokes.
 *
 * `root` (Boot.root) prefixes every path so the whole library runs on a temporary tree in tests; "" is the real system.
 */
#ifndef AETHER_BOOT_H
#define AETHER_BOOT_H

#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include "../storage/storage.h"

/* Paths below the root. */
#define BOOT_CONF_PATH     "/etc/aether/bootloader.conf"
#define BOOT_DIR           "/boot"
#define BOOT_AETHER_DIR    "/boot/aether"
#define BOOT_GRUB_DIR      "/boot/grub"
#define BOOT_GRUB_CFG      "/boot/grub/grub.cfg"
#define BOOT_ESP_DIR       "/boot/efi"
#define BOOT_EFI_REMOVABLE "/boot/efi/EFI/BOOT/BOOTX64.EFI"

/* Limits (the init reads at most 1023 bytes of /proc/cmdline, which also carries BOOT_IMAGE=...). */
#define BOOT_CMDLINE_MAX   400
#define BOOT_PARAM_MAX     120
#define BOOT_PATH_MAX      128
#define BOOT_ID_MAX        32
#define BOOT_ARGS_MAX      (BOOT_CMDLINE_MAX + 200)
#define BOOT_CFG_MAX       16384
#define BOOT_MAX_ENTRIES   4

#define BOOT_ID_NORMAL   "aether"
#define BOOT_ID_PREVIOUS "aether-previous"
#define BOOT_ID_RESCUE   "aether-rescue"
#define BOOT_ID_READONLY "aether-readonly"

typedef struct {
    int (*run)(const char *const *argv, const char *input, int timeout_ms, StorageRunResult *res);  /* NULL => storage_run_program */
} BootOps;

typedef struct {
    char    root[PATH_MAX];          /* "" = the real system */
    char    tooldirs[PATH_MAX];      /* colon-separated directories searched for helper programs; "" = /usr/sbin:/sbin:/usr/bin:/bin */
    char    grub_prefix[PATH_MAX];   /* GRUB install prefix; "" = $AETHER_GRUB_PREFIX, else <dir of this executable>/../grub/prefix */
    BootOps ops;
} Boot;

/* ops NULL => real programs. 0, or -1 when root is too long. */
int  boot_init(Boot *b, const char *root, const BootOps *ops);
int  boot_run(const Boot *b, const char *const *argv, const char *input, int timeout_ms, StorageRunResult *res);
/* Locate a helper program by bare name in b->tooldirs (or the fixed system directories). 0 and an absolute path, or -1. */
int  boot_find_tool(const Boot *b, const char *name, char *out, size_t sz);
/* root + rel (rel absolute). 0, or -1 when it does not fit. */
int  boot_path(const Boot *b, const char *rel, char *out, size_t sz);
void boot_scpy(char *dst, size_t n, const char *src);
void boot_errf(char *err, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

/* ------------------------------------------------------------------------------------------------ configuration */

typedef struct {
    int  timeout;                           /* seconds, 0..60; 0 = boot the default at once, no menu */
    char default_id[BOOT_ID_MAX + 1];
    char serial[24];                        /* "" or "ttyS<0-3>,<speed>": GRUB menu on that serial port */
    char root_spec[96];                     /* UUID=... or LABEL=...; "" until the system is installed */
    char cmdline[BOOT_CMDLINE_MAX + 1];     /* parameters common to every entry, single-space separated */
    char kernel[BOOT_PATH_MAX], initrd[BOOT_PATH_MAX];                 /* current pair ("" = none yet) */
    char prev_kernel[BOOT_PATH_MAX], prev_initrd[BOOT_PATH_MAX];       /* N-1 pair ("" = none) */
} BootConf;

void boot_conf_defaults(BootConf *c);
/* Strict parse of the file text: unknown/duplicate keys, bad values and over-long lines are errors naming the line. 0 or -1. */
int  boot_conf_parse(const char *text, BootConf *c, char *err, size_t errsz);
/* Deterministic serialisation (fixed key order). Returns the length written, or -1 when out is too small. */
int  boot_conf_format(const BootConf *c, char *out, size_t outsz);
int  boot_conf_validate(const BootConf *c, char *err, size_t errsz);

int  boot_valid_root_spec(const char *s);
int  boot_valid_serial(const char *s);
int  boot_valid_boot_path(const char *s);
int  boot_valid_id(const char *s);
/* One kernel parameter: [A-Za-z0-9._:,/=+@%-], first character alphanumeric, at most BOOT_PARAM_MAX. */
int  boot_valid_param(const char *p);
/* Parameters Aether manages itself (root, rootflags, ro, rw, aether.target, aether.entry): refused in the common command line. */
int  boot_param_reserved(const char *p);
/* Validate and normalise (single spaces) a whole command line. 0 or -1 with err. */
int  boot_cmdline_normalize(const char *in, char *out, size_t outsz, char *err, size_t errsz);
/* Add PARAM: KEY=VALUE replaces every existing KEY=... (except console=, which may repeat); a flag or an exact duplicate is added once. */
int  boot_cmdline_add(char *cmdline, size_t sz, const char *param, char *err, size_t errsz);
/* Remove PARAM: an exact token, or (no '=') the flag and every KEY=... token. Returns the number removed (0 is not an error). */
int  boot_cmdline_remove(char *cmdline, const char *param);

/* ---------------------------------------------------------------------------------------------- entries + render */

typedef struct {
    char id[BOOT_ID_MAX + 1];
    char title[48];
    char kernel[BOOT_PATH_MAX], initrd[BOOT_PATH_MAX];
    char args[BOOT_ARGS_MAX + 1];          /* everything after the kernel path */
} BootEntry;

/* The entries the configuration defines (a previous entry only when a previous pair is set; none at all before the first kernel).
 * Returns the count (0..BOOT_MAX_ENTRIES), or -1 (err) when the root device is not set or an entry would exceed the length limits. */
int  boot_entries(const BootConf *c, BootEntry out[BOOT_MAX_ENTRIES], char *err, size_t errsz);
/* Render grub.cfg. Returns the length (NUL-terminated in out), or -1 with err. Needs at least one entry and a DEFAULT that names one. */
int  boot_render_cfg(const BootConf *c, char *out, size_t outsz, char *err, size_t errsz);
/* Structural validation of a rendered or on-disk grub.cfg against the configuration. 0 or -1 with err. */
int  boot_cfg_validate(const char *cfg, const BootConf *c, char *err, size_t errsz);

/* ---------------------------------------------------------------------------------------------------- files */

/* -2 when the file does not exist (message "not configured"), -1 on a read/parse error. */
int  boot_conf_load(const Boot *b, BootConf *c, char *err, size_t errsz);
/* Atomic write with the previous file kept as bootloader.conf.bak. */
int  boot_conf_save(const Boot *b, const BootConf *c, char *err, size_t errsz);
/* Render + validate + (when grub-script-check is available) check with GRUB's own parser + referenced files exist, then replace
 * grub.cfg atomically, keeping grub.cfg.bak. *changed = 1 when the bytes differ from what was there. */
int  boot_regenerate(const Boot *b, const BootConf *c, int *changed, char *err, size_t errsz);
/* Install a new kernel/initramfs pair under /boot/aether (names carry the first 12 hex digits of their SHA-256), make it current, make the
 * old current pair the previous one, regenerate grub.cfg, and delete every pair that is neither. Crash-safe: grub.cfg only ever names
 * files that exist. msg gets a one-line summary. 0 or -1. */
int  boot_update_kernel(const Boot *b, const char *kernel_src, const char *initrd_src, char *msg, size_t msgsz, char *err, size_t errsz);
/* Create the directory and every missing parent (0755). */
int  boot_mkdir_p(const char *path, char *err, size_t errsz);
/* Copy src to dst atomically (temp file + fsync + rename), mode 0644. */
int  boot_copy_file(const char *src, const char *dst, char *err, size_t errsz);
/* SHA-256 of a file (64 hex digits + NUL). 0 or -1. */
int  boot_hash_file(const char *path, char out[65], char *err, size_t errsz);
/* Print the configuration, entries, whether grub.cfg is in sync, and which bootloader pieces are present. */
int  boot_status(const Boot *b, FILE *o);

/* ------------------------------------------------------------------------------------------- bootloader install */

typedef enum { BOOT_FW_BIOS = 1, BOOT_FW_UEFI = 2 } BootFirmware;

typedef struct {
    BootFirmware fw;
    char disk[256];          /* the whole disk (device node) for BIOS; informational for UEFI */
    int  execute;
    char confirm[256];       /* must equal disk for a BIOS install: it writes the disk's boot sector */
} BootInstallOpts;

/* Locate GRUB's tools: the install prefix (see Boot.grub_prefix). 0 with the prefix, or -1 with err. */
int  boot_grub_prefix(const Boot *b, char *out, size_t sz, char *err, size_t errsz);
/* The grub-install command line (pure: unit-tested). argv is filled with pointers into buf. 0 or -1. */
int  boot_install_argv(const Boot *b, const char *prefix, const BootInstallOpts *o, char *buf, size_t bufsz,
                       const char *argv[16], char *err, size_t errsz);
/* Dry run by default; with execute (and confirm for BIOS) runs grub-install and verifies the result with checks independent of GRUB:
 * BIOS: the boot sector has GRUB's boot code and a valid signature, the bios_grub partition is non-empty, modules are in /boot/grub.
 * UEFI: \EFI\BOOT\BOOTX64.EFI is a PE image of plausible size. 0 or -1 (err). Progress is printed to o. */
int  boot_install(const Boot *b, const BootInstallOpts *o, FILE *o_out, char *err, size_t errsz);
int  boot_verify_bios(const Boot *b, const char *disk, char *err, size_t errsz);
int  boot_verify_uefi(const Boot *b, char *err, size_t errsz);

/* CLI: `aether boot ...`. Returns -1 when argv[0] is not `boot`'s business, else the aether exit code. */
int  aether_boot_command(const char *root, const char *cmd, int argc, char **argv);
void aether_boot_usage(FILE *o);

#endif
