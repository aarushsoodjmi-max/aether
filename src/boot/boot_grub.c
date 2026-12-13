/* boot_grub.c - running the pinned upstream GRUB's installer and checking what it left behind with independent witnesses. */
#define _GNU_SOURCE
#include "boot.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../ipc/aperm.h"

#define GRUB_INSTALL_TIMEOUT_MS 180000
#define EFI_MIN_BYTES 65536

static int tool_ok(const char *prefix)
{
    char p[PATH_MAX];

    return snprintf(p, sizeof(p), "%s/sbin/grub-install", prefix) < (int)sizeof(p) && access(p, X_OK) == 0;
}

int boot_grub_prefix(const Boot *b, char *out, size_t sz, char *err, size_t errsz)
{
    const char *env = getenv("AETHER_GRUB_PREFIX");
    char exe[PATH_MAX], cand[PATH_MAX], *slash;
    ssize_t n;

    if (b->grub_prefix[0]) {
        if (tool_ok(b->grub_prefix)) {
            boot_scpy(out, sz, b->grub_prefix);
            return 0;
        }
        boot_errf(err, errsz, "no grub-install under %s/sbin", b->grub_prefix);
        return -1;
    }
    if (env && env[0]) {
        if (tool_ok(env)) {
            boot_scpy(out, sz, env);
            return 0;
        }
        boot_errf(err, errsz, "AETHER_GRUB_PREFIX=%s has no sbin/grub-install", env);
        return -1;
    }
    n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        slash = strrchr(exe, '/');
        if (slash) {
            *slash = '\0';
            if (snprintf(cand, sizeof(cand), "%s/../grub/prefix", exe) < (int)sizeof(cand) && tool_ok(cand)) {
                boot_scpy(out, sz, cand);
                return 0;
            }
        }
    }
    boot_errf(err, errsz, "pinned GRUB not found: run `make grub` (build/grub/prefix) or set AETHER_GRUB_PREFIX");
    return -1;
}

/* Append one NUL-terminated argument to buf. Returns the new offset, or (size_t)-1 when it does not fit. */
static size_t push(char *buf, size_t bufsz, size_t off, const char *fmt, const char *a, const char *b)
{
    int n;

    if (off == (size_t)-1 || off >= bufsz)
        return (size_t)-1;
    n = snprintf(buf + off, bufsz - off, fmt, a, b);
    if (n < 0 || (size_t)n >= bufsz - off)
        return (size_t)-1;
    return off + (size_t)n + 1;
}

int boot_install_argv(const Boot *b, const char *prefix, const BootInstallOpts *o, char *buf, size_t bufsz,
                      const char *argv[16], char *err, size_t errsz)
{
    size_t off[12], at = 0;
    int n = 0;
    const char *platform = o->fw == BOOT_FW_BIOS ? "i386-pc" : "x86_64-efi";

    if (o->fw != BOOT_FW_BIOS && o->fw != BOOT_FW_UEFI) {
        boot_errf(err, errsz, "firmware must be bios or uefi");
        return -1;
    }
    if (o->fw == BOOT_FW_BIOS && !aperm_valid_abs_path(o->disk, sizeof(o->disk))) {
        boot_errf(err, errsz, "a BIOS install needs --disk /dev/NAME");
        return -1;
    }
#define ARG(fmt, a, c) do { off[n] = at; at = push(buf, bufsz, at, fmt, a, c); n++; } while (0)
    ARG("%s/sbin/grub-install%s", prefix, "");
    ARG("--target=%s%s", platform, "");
    ARG("--directory=%s/lib/grub/%s", prefix, platform);
    ARG("--boot-directory=%s%s/boot", b->root, "");
    if (o->fw == BOOT_FW_UEFI) {
        ARG("--efi-directory=%s%s/boot/efi", b->root, "");
        ARG("--removable%s%s", "", "");
        ARG("--no-nvram%s%s", "", "");
        ARG("--modules=part_gpt ext2 fat%s%s", "", "");
    } else {
        ARG("--modules=part_gpt ext2%s%s", "", "");
        ARG("%s%s", o->disk, "");
    }
#undef ARG
    if (at == (size_t)-1) {
        boot_errf(err, errsz, "grub-install command line too long");
        return -1;
    }
    for (int i = 0; i < n; i++)
        argv[i] = buf + off[i];
    argv[n] = NULL;
    return 0;
}

/* ------------------------------------------------------------------------------------------------ witnesses */

static int read_at(const char *path, off_t pos, unsigned char *buf, size_t n)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t r;

    if (fd < 0)
        return -1;
    r = pread(fd, buf, n, pos);
    close(fd);
    return r == (ssize_t)n ? 0 : -1;
}

static int bios_grub_nonempty(const char *disk, char *err, size_t errsz)
{
    StorageGpt g;
    unsigned char sec[512];
    int rc = storage_gpt_read(disk, &g, err, errsz);

    if (rc != 0) {
        if (rc == 1)
            boot_errf(err, errsz, "%s has no GPT: BIOS boot needs a bios_grub partition", disk);
        return -1;
    }
    for (int i = 0; i < g.nparts; i++) {
        int zero = 1;

        if (strcmp(g.parts[i].type_guid, STORAGE_GUID_BIOSGRUB) != 0)
            continue;
        if (read_at(disk, (off_t)(g.parts[i].first_lba * 512ULL), sec, sizeof(sec)) != 0) {
            boot_errf(err, errsz, "cannot read the bios_grub partition of %s", disk);
            return -1;
        }
        for (size_t k = 0; k < sizeof(sec); k++)
            if (sec[k])
                zero = 0;
        if (zero) {
            boot_errf(err, errsz, "the bios_grub partition of %s is empty: GRUB's core image was not embedded", disk);
            return -1;
        }
        return 0;
    }
    boot_errf(err, errsz, "%s has no bios_grub partition", disk);
    return -1;
}

int boot_verify_bios(const Boot *b, const char *disk, char *err, size_t errsz)
{
    char path[PATH_MAX];
    unsigned char mbr[512];

    if (boot_path(b, "/boot/grub/i386-pc/normal.mod", path, sizeof(path)) != 0 || access(path, R_OK) != 0) {
        boot_errf(err, errsz, "GRUB modules are not in /boot/grub/i386-pc");
        return -1;
    }
    if (read_at(disk, 0, mbr, sizeof(mbr)) != 0) {
        boot_errf(err, errsz, "cannot read the boot sector of %s", disk);
        return -1;
    }
    if (mbr[510] != 0x55 || mbr[511] != 0xAA || mbr[0] != 0xEB) {
        boot_errf(err, errsz, "boot sector of %s has no GRUB boot code (signature %02x%02x, first byte %02x)", disk, mbr[510], mbr[511], mbr[0]);
        return -1;
    }
    return bios_grub_nonempty(disk, err, errsz);
}

int boot_verify_uefi(const Boot *b, char *err, size_t errsz)
{
    char path[PATH_MAX];
    unsigned char hdr[0x40], pe[4];
    struct stat st;
    unsigned off;

    if (boot_path(b, BOOT_EFI_REMOVABLE, path, sizeof(path)) != 0 || stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        boot_errf(err, errsz, "%s was not created", BOOT_EFI_REMOVABLE);
        return -1;
    }
    if (st.st_size < EFI_MIN_BYTES) {
        boot_errf(err, errsz, "%s is only %lld bytes", BOOT_EFI_REMOVABLE, (long long)st.st_size);
        return -1;
    }
    if (read_at(path, 0, hdr, sizeof(hdr)) != 0 || hdr[0] != 'M' || hdr[1] != 'Z') {
        boot_errf(err, errsz, "%s is not a PE image (no MZ header)", BOOT_EFI_REMOVABLE);
        return -1;
    }
    off = (unsigned)hdr[0x3c] | ((unsigned)hdr[0x3d] << 8);
    if (read_at(path, (off_t)off, pe, sizeof(pe)) != 0 || memcmp(pe, "PE\0\0", 4) != 0) {
        boot_errf(err, errsz, "%s has no PE signature", BOOT_EFI_REMOVABLE);
        return -1;
    }
    return 0;
}

/* -------------------------------------------------------------------------------------------------- install */

int boot_install(const Boot *b, const BootInstallOpts *o, FILE *out, char *err, size_t errsz)
{
    char prefix[PATH_MAX], buf[2048], esp[PATH_MAX];
    const char *argv[16];
    StorageRunResult r;
    struct stat st;

    if (boot_grub_prefix(b, prefix, sizeof(prefix), err, errsz) != 0)
        return -1;
    if (boot_install_argv(b, prefix, o, buf, sizeof(buf), argv, err, errsz) != 0)
        return -1;
    fprintf(out, "bootloader install (%s):\n ", o->fw == BOOT_FW_BIOS ? "BIOS, i386-pc" : "UEFI, x86_64-efi, removable path, no NVRAM");
    for (int i = 0; argv[i]; i++)
        fprintf(out, " '%s'", argv[i]);
    fprintf(out, "\n");
    if (o->fw == BOOT_FW_BIOS && (stat(o->disk, &st) != 0 || !S_ISBLK(st.st_mode))) {
        boot_errf(err, errsz, "%s is not a block device (attach an image file with losetup first)", o->disk);
        return -1;
    }
    if (o->fw == BOOT_FW_UEFI && (boot_path(b, BOOT_ESP_DIR, esp, sizeof(esp)) != 0 || stat(esp, &st) != 0 || !S_ISDIR(st.st_mode))) {
        boot_errf(err, errsz, "%s is not a directory: mount the EFI system partition there first", BOOT_ESP_DIR);
        return -1;
    }
    if (!o->execute) {
        fprintf(out, "dry run: nothing was changed. Repeat with --execute%s to install.\n", o->fw == BOOT_FW_BIOS ? " --confirm DISK" : "");
        return 0;
    }
    if (o->fw == BOOT_FW_BIOS && strcmp(o->confirm, o->disk) != 0) {
        boot_errf(err, errsz, "refusing: a BIOS install rewrites the boot sector of %s; repeat with --confirm %s", o->disk, o->disk);
        return -1;
    }
    if (boot_run(b, argv, NULL, GRUB_INSTALL_TIMEOUT_MS, &r) != 0 || r.exit_code != 0) {
        boot_errf(err, errsz, "grub-install failed (exit %d%s): %.300s", r.exit_code, r.timed_out ? ", timed out" : "", r.output);
        return -1;
    }
    if (o->fw == BOOT_FW_BIOS ? boot_verify_bios(b, o->disk, err, errsz) != 0 : boot_verify_uefi(b, err, errsz) != 0)
        return -1;
    fprintf(out, "bootloader installed and verified (%s)\n", o->fw == BOOT_FW_BIOS ? "boot sector, bios_grub partition, modules" : "EFI/BOOT/BOOTX64.EFI");
    return 0;
}
