/* boot_files.c - reading/writing the boot configuration, regenerating grub.cfg safely, kernel retention (N-1), status. */
#define _GNU_SOURCE
#include "boot.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../ipc/aperm.h"
#include "../pkg/sha256.h"

#define CONF_TEXT_MAX 4096

/* ------------------------------------------------------------------------------------------------ low level */

int boot_mkdir_p(const char *path, char *err, size_t errsz)
{
    char tmp[PATH_MAX];
    struct stat st;

    if (strlen(path) >= sizeof(tmp)) {
        boot_errf(err, errsz, "path too long");
        return -1;
    }
    boot_scpy(tmp, sizeof(tmp), path);
    for (char *p = tmp + 1; ; p++) {
        if (*p != '/' && *p != '\0')
            continue;
        char save = *p;

        *p = '\0';
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
            boot_errf(err, errsz, "mkdir %s: %s", tmp, strerror(errno));
            return -1;
        }
        *p = save;
        if (save == '\0')
            break;
    }
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        boot_errf(err, errsz, "%s is not a directory", path);
        return -1;
    }
    return 0;
}

static void fsync_dir_of(const char *path)
{
    char dir[PATH_MAX], *slash;
    int fd;

    boot_scpy(dir, sizeof(dir), path);
    slash = strrchr(dir, '/');
    if (!slash)
        return;
    if (slash == dir)
        slash[1] = '\0';
    else
        *slash = '\0';
    fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        (void)fsync(fd);
        close(fd);
    }
}

int boot_hash_file(const char *path, char out[65], char *err, size_t errsz)
{
    static const char hex[] = "0123456789abcdef";
    unsigned char buf[65536], digest[32];
    Sha256 ctx;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    ssize_t n;

    if (fd < 0) {
        boot_errf(err, errsz, "cannot read %s: %s", path, strerror(errno));
        return -1;
    }
    sha256_init(&ctx);
    while ((n = read(fd, buf, sizeof(buf))) > 0)
        sha256_update(&ctx, buf, (size_t)n);
    if (n < 0) {
        boot_errf(err, errsz, "read %s: %s", path, strerror(errno));
        close(fd);
        return -1;
    }
    close(fd);
    sha256_final(&ctx, digest);
    for (int i = 0; i < 32; i++) {
        out[2 * i] = hex[digest[i] >> 4];
        out[2 * i + 1] = hex[digest[i] & 15];
    }
    out[64] = '\0';
    return 0;
}

int boot_copy_file(const char *src, const char *dst, char *err, size_t errsz)
{
    char tmp[PATH_MAX], buf[65536];
    int in, out, n;
    ssize_t r;

    n = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", dst, (long)getpid());
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        boot_errf(err, errsz, "path too long");
        return -1;
    }
    in = open(src, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (in < 0) {
        boot_errf(err, errsz, "cannot read %s: %s", src, strerror(errno));
        return -1;
    }
    out = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (out < 0) {
        boot_errf(err, errsz, "cannot create %s: %s", tmp, strerror(errno));
        close(in);
        return -1;
    }
    while ((r = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;

        while (off < r) {
            ssize_t w = write(out, buf + off, (size_t)(r - off));

            if (w < 0) {
                if (errno == EINTR)
                    continue;
                boot_errf(err, errsz, "write %s: %s", tmp, strerror(errno));
                goto fail;
            }
            off += w;
        }
    }
    if (r < 0) {
        boot_errf(err, errsz, "read %s: %s", src, strerror(errno));
        goto fail;
    }
    if (fsync(out) != 0 || close(out) != 0) {
        boot_errf(err, errsz, "write %s: %s", tmp, strerror(errno));
        out = -1;
        goto fail;
    }
    out = -1;
    close(in);
    if (rename(tmp, dst) != 0) {
        boot_errf(err, errsz, "rename %s: %s", tmp, strerror(errno));
        unlink(tmp);
        return -1;
    }
    fsync_dir_of(dst);
    return 0;
fail:
    close(in);
    if (out >= 0)
        close(out);
    unlink(tmp);
    return -1;
}

/* Keep the old file as PATH.bak (a hard link: no copy, and PATH itself is never missing), then replace PATH atomically. */
static int write_with_backup(const char *path, const char *data, size_t len, char *err, size_t errsz)
{
    char bak[PATH_MAX];
    struct stat st;

    if (lstat(path, &st) == 0 && S_ISREG(st.st_mode)) {
        if (snprintf(bak, sizeof(bak), "%s.bak", path) >= (int)sizeof(bak)) {
            boot_errf(err, errsz, "path too long");
            return -1;
        }
        unlink(bak);
        if (link(path, bak) != 0 && boot_copy_file(path, bak, err, errsz) != 0)
            return -1;
    }
    return aperm_write_file_atomic(path, data, len, 0644, (uid_t)-1, (gid_t)-1, err, errsz);
}

/* ------------------------------------------------------------------------------------------ configuration */

int boot_conf_load(const Boot *b, BootConf *c, char *err, size_t errsz)
{
    char path[PATH_MAX], *text;
    struct stat st;

    if (boot_path(b, BOOT_CONF_PATH, path, sizeof(path)) != 0) {
        boot_errf(err, errsz, "root path too long");
        return -1;
    }
    if (lstat(path, &st) != 0 && errno == ENOENT) {
        boot_errf(err, errsz, "bootloader not configured (%s missing)", BOOT_CONF_PATH);
        return -2;
    }
    text = aperm_read_file(path, CONF_TEXT_MAX, NULL, err, errsz);
    if (!text)
        return -1;
    if (boot_conf_parse(text, c, err, errsz) != 0) {
        free(text);
        return -1;
    }
    free(text);
    return 0;
}

int boot_conf_save(const Boot *b, const BootConf *c, char *err, size_t errsz)
{
    char path[PATH_MAX], dir[PATH_MAX], text[CONF_TEXT_MAX];
    int n;

    if (boot_conf_validate(c, err, errsz) != 0)
        return -1;
    n = boot_conf_format(c, text, sizeof(text));
    if (n < 0) {
        boot_errf(err, errsz, "configuration too large");
        return -1;
    }
    if (boot_path(b, BOOT_CONF_PATH, path, sizeof(path)) != 0 || boot_path(b, "/etc/aether", dir, sizeof(dir)) != 0) {
        boot_errf(err, errsz, "root path too long");
        return -1;
    }
    if (boot_mkdir_p(dir, err, errsz) != 0)
        return -1;
    return write_with_backup(path, text, (size_t)n, err, errsz);
}

/* -------------------------------------------------------------------------------------------------- grub.cfg */

static int regular_file_exists(const Boot *b, const char *rel)
{
    char path[PATH_MAX];
    struct stat st;

    return boot_path(b, rel, path, sizeof(path)) == 0 && lstat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int referenced_files_exist(const Boot *b, const BootConf *c, char *err, size_t errsz)
{
    const char *files[4] = { c->kernel, c->initrd, c->prev_kernel, c->prev_initrd };

    for (int i = 0; i < 4; i++)
        if (files[i][0] && !regular_file_exists(b, files[i])) {
            boot_errf(err, errsz, "%s is referenced but does not exist", files[i]);
            return -1;
        }
    return 0;
}

/* GRUB's own parser over the staged file, when the pinned GRUB is built (structural validation has already passed). */
static int grub_script_check(const Boot *b, const char *file, char *err, size_t errsz)
{
    char prefix[PATH_MAX], tool[PATH_MAX], perr[96];
    const char *argv[3];
    StorageRunResult r;

    if (boot_grub_prefix(b, prefix, sizeof(prefix), perr, sizeof(perr)) != 0)
        return 0;
    if (snprintf(tool, sizeof(tool), "%s/bin/grub-script-check", prefix) >= (int)sizeof(tool) || access(tool, X_OK) != 0)
        return 0;
    argv[0] = tool;
    argv[1] = file;
    argv[2] = NULL;
    if (boot_run(b, argv, NULL, 20000, &r) != 0 || r.exit_code != 0) {
        boot_errf(err, errsz, "grub-script-check rejected the new configuration: %.200s", r.output);
        return -1;
    }
    return 0;
}

static int same_bytes(const char *path, const char *data, size_t len)
{
    size_t got = 0;
    char *old = aperm_read_file(path, BOOT_CFG_MAX * 2, &got, NULL, 0);
    int same = old != NULL && got == len && memcmp(old, data, len) == 0;

    free(old);
    return same;
}

int boot_regenerate(const Boot *b, const BootConf *c, int *changed, char *err, size_t errsz)
{
    char cfg[BOOT_CFG_MAX], path[PATH_MAX], staged[PATH_MAX], bak[PATH_MAX], dir[PATH_MAX];
    int len;

    if (changed)
        *changed = 0;
    len = boot_render_cfg(c, cfg, sizeof(cfg), err, errsz);
    if (len < 0)
        return -1;
    if (boot_cfg_validate(cfg, c, err, errsz) != 0 || referenced_files_exist(b, c, err, errsz) != 0)
        return -1;
    if (boot_path(b, BOOT_GRUB_CFG, path, sizeof(path)) != 0 || boot_path(b, BOOT_GRUB_DIR, dir, sizeof(dir)) != 0 ||
        snprintf(staged, sizeof(staged), "%s.new", path) >= (int)sizeof(staged) ||
        snprintf(bak, sizeof(bak), "%s.bak", path) >= (int)sizeof(bak)) {
        boot_errf(err, errsz, "root path too long");
        return -1;
    }
    if (same_bytes(path, cfg, (size_t)len))
        return 0;
    if (boot_mkdir_p(dir, err, errsz) != 0)
        return -1;
    if (aperm_write_file_atomic(staged, cfg, (size_t)len, 0644, (uid_t)-1, (gid_t)-1, err, errsz) != 0)
        return -1;
    if (grub_script_check(b, staged, err, errsz) != 0) {
        unlink(staged);
        return -1;
    }
    if (access(path, F_OK) == 0) {
        unlink(bak);
        if (link(path, bak) != 0)
            (void)boot_copy_file(path, bak, NULL, 0);
    }
    if (rename(staged, path) != 0) {
        boot_errf(err, errsz, "rename %s: %s", staged, strerror(errno));
        unlink(staged);
        return -1;
    }
    fsync_dir_of(path);
    if (changed)
        *changed = 1;
    return 0;
}

/* ------------------------------------------------------------------------------------------------ retention */

static int is_hex12(const char *s)
{
    for (int i = 0; i < 12; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f')))
            return 0;
    return 1;
}

/* Only files named exactly vmlinuz-<12 hex> or initramfs-<12 hex>.img are Aether's to delete. */
static int is_managed_name(const char *name)
{
    if (strncmp(name, "vmlinuz-", 8) == 0)
        return strlen(name) == 20 && is_hex12(name + 8);
    if (strncmp(name, "initramfs-", 10) == 0)
        return strlen(name) == 26 && is_hex12(name + 10) && strcmp(name + 22, ".img") == 0;
    return 0;
}

static int referenced(const BootConf *c, const char *rel)
{
    return strcmp(rel, c->kernel) == 0 || strcmp(rel, c->initrd) == 0 || strcmp(rel, c->prev_kernel) == 0 || strcmp(rel, c->prev_initrd) == 0;
}

static int collect_garbage(const Boot *b, const BootConf *c)
{
    char dir[PATH_MAX];
    DIR *d;
    struct dirent *e;
    int removed = 0;

    if (boot_path(b, BOOT_AETHER_DIR, dir, sizeof(dir)) != 0 || !(d = opendir(dir)))
        return 0;
    while ((e = readdir(d)) != NULL) {
        char rel[BOOT_PATH_MAX], full[PATH_MAX];

        if (!is_managed_name(e->d_name))
            continue;
        if (snprintf(rel, sizeof(rel), "%s/%s", BOOT_AETHER_DIR, e->d_name) >= (int)sizeof(rel) || referenced(c, rel))
            continue;
        if (snprintf(full, sizeof(full), "%s/%s", dir, e->d_name) < (int)sizeof(full) && unlink(full) == 0)
            removed++;
    }
    closedir(d);
    return removed;
}

static int install_one(const Boot *b, const char *src, const char *rel, char *err, size_t errsz)
{
    char dst[PATH_MAX], want[65], got[65];

    if (boot_path(b, rel, dst, sizeof(dst)) != 0) {
        boot_errf(err, errsz, "root path too long");
        return -1;
    }
    if (regular_file_exists(b, rel))
        return 0;                          /* same content-addressed name: already there */
    if (boot_hash_file(src, want, err, errsz) != 0 || boot_copy_file(src, dst, err, errsz) != 0)
        return -1;
    if (boot_hash_file(dst, got, err, errsz) != 0)
        return -1;
    if (strcmp(want, got) != 0) {
        unlink(dst);
        boot_errf(err, errsz, "copy of %s does not match its source", src);
        return -1;
    }
    return 0;
}

int boot_update_kernel(const Boot *b, const char *kernel_src, const char *initrd_src, char *msg, size_t msgsz, char *err, size_t errsz)
{
    BootConf cur, old;
    char kh[65], ih[65], kdir[PATH_MAX], kernel[BOOT_PATH_MAX], initrd[BOOT_PATH_MAX], inner[96];
    int rc, changed = 0, gc;

    rc = boot_conf_load(b, &cur, err, errsz);
    if (rc == -2)
        boot_conf_defaults(&cur);          /* first kernel on a system with no bootloader.conf yet */
    else if (rc != 0)
        return -1;
    old = cur;
    if (boot_hash_file(kernel_src, kh, err, errsz) != 0 || boot_hash_file(initrd_src, ih, err, errsz) != 0)
        return -1;
    snprintf(kernel, sizeof(kernel), "%s/vmlinuz-%.12s", BOOT_AETHER_DIR, kh);
    snprintf(initrd, sizeof(initrd), "%s/initramfs-%.12s.img", BOOT_AETHER_DIR, ih);
    if (strcmp(cur.kernel, kernel) == 0 && strcmp(cur.initrd, initrd) == 0) {
        boot_errf(msg, msgsz, "already current (kernel %.12s, initramfs %.12s)", kh, ih);
        return 0;
    }
    if (boot_path(b, BOOT_AETHER_DIR, kdir, sizeof(kdir)) != 0 || boot_mkdir_p(kdir, err, errsz) != 0)
        return -1;
    if (install_one(b, kernel_src, kernel, err, errsz) != 0 || install_one(b, initrd_src, initrd, err, errsz) != 0)
        return -1;
    if (cur.kernel[0]) {                   /* the current pair becomes N-1 */
        boot_scpy(cur.prev_kernel, sizeof(cur.prev_kernel), cur.kernel);
        boot_scpy(cur.prev_initrd, sizeof(cur.prev_initrd), cur.initrd);
    }
    boot_scpy(cur.kernel, sizeof(cur.kernel), kernel);
    boot_scpy(cur.initrd, sizeof(cur.initrd), initrd);
    if (boot_conf_save(b, &cur, err, errsz) != 0)
        return -1;
    if (cur.root_spec[0] && boot_regenerate(b, &cur, &changed, err, errsz) != 0) {
        boot_scpy(inner, sizeof(inner), err ? err : "");
        (void)boot_conf_save(b, &old, NULL, 0);   /* roll the configuration back; the new files are collected below */
        collect_garbage(b, &old);
        boot_errf(err, errsz, "update rolled back: %.160s", inner);
        return -1;
    }
    gc = collect_garbage(b, &cur);
    boot_errf(msg, msgsz, "kernel %.12s, initramfs %.12s are current%s%s (%d old file(s) removed)", kh, ih,
              cur.prev_kernel[0] ? "; previous pair kept" : "", cur.root_spec[0] ? "" : "; no root set yet, grub.cfg not written", gc);
    return 0;
}

/* ---------------------------------------------------------------------------------------------------- status */

static void show_file(const Boot *b, FILE *o, const char *label, const char *rel)
{
    char path[PATH_MAX];
    struct stat st;

    if (!rel[0]) {
        fprintf(o, "  %-9s -\n", label);
        return;
    }
    if (boot_path(b, rel, path, sizeof(path)) == 0 && stat(path, &st) == 0 && S_ISREG(st.st_mode))
        fprintf(o, "  %-9s %s (%lld bytes)\n", label, rel, (long long)st.st_size);
    else
        fprintf(o, "  %-9s %s MISSING\n", label, rel);
}

static const char *cfg_state(const Boot *b, const BootConf *c)
{
    char cfg[BOOT_CFG_MAX], path[PATH_MAX];

    if (boot_path(b, BOOT_GRUB_CFG, path, sizeof(path)) != 0 || access(path, F_OK) != 0)
        return "missing";
    if (boot_render_cfg(c, cfg, sizeof(cfg), NULL, 0) < 0)
        return "cannot be rendered";
    return same_bytes(path, cfg, strlen(cfg)) ? "in sync" : "OUT OF SYNC (run: aether boot regenerate)";
}

int boot_status(const Boot *b, FILE *o)
{
    BootConf c;
    BootEntry e[BOOT_MAX_ENTRIES];
    char err[160], path[PATH_MAX];
    int rc = boot_conf_load(b, &c, err, sizeof(err)), n;

    if (rc != 0) {
        fprintf(o, "bootloader: %s\n", err);
        return rc == -2 ? 0 : -1;
    }
    fprintf(o, "bootloader: configured\n  timeout   %d s\n  default   %s\n  root      %s\n  serial    %s\n  cmdline   %s\n", c.timeout,
            c.default_id, c.root_spec[0] ? c.root_spec : "(not set)", c.serial[0] ? c.serial : "(none)", c.cmdline[0] ? c.cmdline : "(none)");
    show_file(b, o, "kernel", c.kernel);
    show_file(b, o, "initramfs", c.initrd);
    show_file(b, o, "previous", c.prev_kernel);
    show_file(b, o, "prev-init", c.prev_initrd);
    n = boot_entries(&c, e, err, sizeof(err));
    fprintf(o, "  entries   %d%s%s\n", n < 0 ? 0 : n, n < 0 ? " - " : "", n < 0 ? err : "");
    fprintf(o, "  grub.cfg  %s\n", cfg_state(b, &c));
    fprintf(o, "  BIOS      %s\n", boot_path(b, "/boot/grub/i386-pc/normal.mod", path, sizeof(path)) == 0 && access(path, F_OK) == 0 ? "GRUB modules installed (i386-pc)" : "not installed");
    fprintf(o, "  UEFI      %s\n", boot_path(b, BOOT_EFI_REMOVABLE, path, sizeof(path)) == 0 && access(path, F_OK) == 0 ? "EFI/BOOT/BOOTX64.EFI present" : "not installed");
    return 0;
}
