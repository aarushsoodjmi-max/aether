#define _GNU_SOURCE
#include "initlib.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef PROC_SUPER_MAGIC
#define PROC_SUPER_MAGIC 0x9fa0
#endif
#ifndef SYSFS_MAGIC
#define SYSFS_MAGIC 0x62656572
#endif
#ifndef TMPFS_MAGIC
#define TMPFS_MAGIC 0x01021994
#endif

/* devtmpfs reports TMPFS_MAGIC. */
const AInitMount ainit_boot_mounts[] = {
    { "devtmpfs", "/dev",  "devtmpfs", 0, NULL, TMPFS_MAGIC,     1 },
    { "proc",     "/proc", "proc",     MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL, PROC_SUPER_MAGIC, 1 },
    { "sysfs",    "/sys",  "sysfs",    MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL, SYSFS_MAGIC,      0 },
    { "tmpfs",    "/run",  "tmpfs",    MS_NOSUID | MS_NODEV, "mode=0755", TMPFS_MAGIC,           0 },
};
const int ainit_boot_mount_count =
    (int)(sizeof(ainit_boot_mounts) / sizeof(ainit_boot_mounts[0]));

int ainit_action_for_signal(int signo)
{
    switch (signo) {
    case SIGTERM:
    case SIGINT:
    case SIGUSR2:
        return AINIT_ACT_POWEROFF;
    case SIGUSR1:
        return AINIT_ACT_REBOOT;
    default:
        return AINIT_ACT_NONE;
    }
}

int ainit_restart_decide(int restart_enabled, int *count, int max,
                         long long uptime_ms, long long stable_ms)
{
    if (!count)
        return 0;
    if (uptime_ms >= stable_ms)
        *count = 0;
    if (restart_enabled && *count < max) {
        (*count)++;
        return 1;
    }
    return 0;
}

int ainit_mkdir_p(const char *path, mode_t mode)
{
    char tmp[PATH_MAX];

    if (!path || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    for (char *c = tmp + 1; ; c++) {
        if (*c == '/' || *c == '\0') {
            char save = *c;

            *c = '\0';
            if (mkdir(tmp, mode) != 0) {
                struct stat st;

                if (errno != EEXIST)
                    return -1;
                if (stat(tmp, &st) != 0)
                    return -1;
                if (!S_ISDIR(st.st_mode)) {
                    errno = ENOTDIR;
                    return -1;
                }
            }
            *c = save;
            if (!save)
                break;
        }
    }
    return 0;
}

int ainit_is_mountpoint(const char *path)
{
    struct stat st, parent;
    char up[PATH_MAX];

    if (stat(path, &st) != 0)
        return -1;
    if (!S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    if (snprintf(up, sizeof(up), "%s/..", path) >= (int)sizeof(up)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (stat(up, &parent) != 0)
        return -1;
    if (st.st_dev != parent.st_dev)
        return 1;
    return st.st_ino == parent.st_ino;      /* "/" is its own parent */
}

int ainit_fs_type_is(const char *path, long magic)
{
    struct statfs sf;

    if (statfs(path, &sf) != 0)
        return -1;
    return (long)sf.f_type == magic;
}

AInitMountResult ainit_mount(const char *source, const char *target,
                             const char *type, unsigned long flags,
                             const char *data, long magic, int *created,
                             int *err)
{
    struct stat st;
    int mp;

    if (created)
        *created = 0;
    if (err)
        *err = 0;
    if (!source || !target || !type || target[0] != '/') {
        if (err)
            *err = EINVAL;
        return AINIT_MOUNT_FAIL;
    }

    if (stat(target, &st) != 0) {
        if (errno != ENOENT || ainit_mkdir_p(target, 0755) != 0) {
            if (err)
                *err = errno;
            return AINIT_MOUNT_FAIL;
        }
        if (created)
            *created = 1;
    } else if (!S_ISDIR(st.st_mode)) {
        if (err)
            *err = ENOTDIR;
        return AINIT_MOUNT_FAIL;
    }

    mp = ainit_is_mountpoint(target);
    if (mp < 0) {
        if (err)
            *err = errno;
        return AINIT_MOUNT_FAIL;
    }
    if (mp == 1) {
        if (magic != 0 && ainit_fs_type_is(target, magic) != 1)
            return AINIT_MOUNT_MISMATCH;
        return AINIT_MOUNT_ALREADY;
    }

    if (mount(source, target, type, flags, data) != 0) {
        if (err)
            *err = errno;
        return AINIT_MOUNT_FAIL;
    }
    return AINIT_MOUNT_OK;
}

const char *ainit_mount_result_name(AInitMountResult r)
{
    switch (r) {
    case AINIT_MOUNT_OK:       return "mounted";
    case AINIT_MOUNT_ALREADY:  return "already mounted";
    case AINIT_MOUNT_MISMATCH: return "occupied by another filesystem";
    default:                   return "failed";
    }
}

static int fd_open(int fd)
{
    return fcntl(fd, F_GETFD) != -1;
}

static int attach_one(int fd, const char *path)
{
    int n = open(path, O_RDWR | O_NOCTTY);

    if (n < 0)
        return -1;
    if (n != fd) {
        if (dup2(n, fd) < 0) {
            close(n);
            return -1;
        }
        close(n);
    }
    return 0;
}

int ainit_console_attach(const char *console, const char *fallback)
{
    int used_fallback = 0, failed = 0;

    for (int fd = 0; fd <= 2; fd++) {
        if (fd_open(fd))
            continue;
        if (console && attach_one(fd, console) == 0)
            continue;
        if (fallback && attach_one(fd, fallback) == 0) {
            used_fallback = 1;
            continue;
        }
        failed = 1;
    }
    if (failed)
        return -1;
    return used_fallback;
}

int ainit_reap_children(AInitReapFn fn, void *ctx)
{
    int n = 0;

    for (;;) {
        int status = 0;
        pid_t pid = waitpid(-1, &status, WNOHANG);

        if (pid > 0) {
            n++;
            if (fn)
                fn(pid, status, ctx);
            continue;
        }
        if (pid < 0 && errno == EINTR)
            continue;
        return n;                       /* 0: none ready, <0: no children */
    }
}

int ainit_signal_service(pid_t pid, int sig)
{
    if (pid <= 1)
        return 0;
    if (kill(-pid, sig) == 0)           /* pid leads a group: this reaches pid too */
        return 1;
    return kill(pid, sig) == 0 ? 1 : 0; /* not a group leader (or already gone) */
}

/* ---- root handoff ---- */

int ainit_cmdline_get(const char *cmdline, const char *key, char *out, size_t outsz)
{
    size_t klen;
    const char *p;

    if (!cmdline || !key || !out || outsz == 0) return 0;
    out[0] = '\0';
    klen = strlen(key);
    for (p = cmdline; *p; ) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
        if (!*p) break;
        const char *tok = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
        size_t tlen = (size_t)(p - tok);
        if (tlen > klen + 1 && strncmp(tok, key, klen) == 0 && tok[klen] == '=') {
            size_t vlen = tlen - klen - 1;
            if (vlen >= outsz) vlen = outsz - 1;
            memcpy(out, tok + klen + 1, vlen);
            out[vlen] = '\0';
            return 1;
        }
    }
    return 0;
}


static void uuid_to_str(const unsigned char u[16], char out[37])
{
    static const char *hex = "0123456789abcdef";
    int j = 0;
    static const int dashes[] = {4,6,8,10,-1};
    int di = 0;
    for (int i = 0; i < 16; i++) {
        out[j++] = hex[(u[i] >> 4) & 0xf];
        out[j++] = hex[u[i] & 0xf];
        if (dashes[di] == i + 1) { out[j++] = '-'; di++; }
    }
    out[j] = '\0';
}

static int read_ext4_id(const char *dev, char *uuid, size_t uuidsz, char *label, size_t labelsz)
{
    unsigned char sb[512];
    int fd = open(dev, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    /* ext4 superblock starts at offset 1024 */
    if (lseek(fd, 1024, SEEK_SET) != 1024 || read(fd, sb, sizeof(sb)) != (ssize_t)sizeof(sb)) {
        close(fd); return 0;
    }
    close(fd);
    unsigned short magic = (unsigned short)(sb[0x38] | (sb[0x39] << 8));
    if (magic != 0xEF53) return 0;
    if (uuid && uuidsz >= 37) uuid_to_str(sb + 0x68, uuid);
    if (label && labelsz > 0) {
        size_t n = 16;
        if (n >= labelsz) n = labelsz - 1;
        memcpy(label, sb + 0x78, n);
        label[n] = '\0';
        while (n > 0 && (label[n-1] == ' ' || label[n-1] == '\0')) { label[n-1] = '\0'; n--; }
    }
    return 1;
}

static int streq_nocase(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++; b++;
    }
    return *a == *b;
}

static int try_resolve_by_id(const char *kind, const char *value, char *dev, size_t devsz)
{
    char path[PATH_MAX];
    struct stat st;
    snprintf(path, sizeof(path), "/dev/disk/by-%s/%s", kind, value);
    if (stat(path, &st) == 0) {
        char *rp = realpath(path, NULL);
        if (rp) {
            snprintf(dev, devsz, "%s", rp);
            free(rp);
            return 1;
        }
        snprintf(dev, devsz, "%s", path);
        return 1;
    }
    return 0;
}

static int scan_dev_match(const char *want_uuid, const char *want_label, char *dev, size_t devsz)
{
    static const char *dirs[] = { "/dev", NULL };
    for (int di = 0; dirs[di]; di++) {
        DIR *d = opendir(dirs[di]);
        if (!d) continue;
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            char path[PATH_MAX];
            struct stat st;
            if (de->d_name[0] == '.') continue;
            snprintf(path, sizeof(path), "%s/%s", dirs[di], de->d_name);
            if (stat(path, &st) != 0 || !S_ISBLK(st.st_mode)) continue;
            char uuid[37] = "", label[17] = "";
            if (!read_ext4_id(path, uuid, sizeof(uuid), label, sizeof(label))) continue;
            if (want_uuid && want_uuid[0] && streq_nocase(uuid, want_uuid)) {
                snprintf(dev, devsz, "%s", path); closedir(d); return 1;
            }
            if (want_label && want_label[0] && strcmp(label, want_label) == 0) {
                snprintf(dev, devsz, "%s", path); closedir(d); return 1;
            }
        }
        closedir(d);
    }
    return 0;
}

int ainit_resolve_root(const char *spec, char *dev, size_t devsz)
{
    struct stat st;
    if (!spec || !*spec || !dev || devsz == 0) return 0;
    if (strncmp(spec, "/dev/", 5) == 0) {
        if (stat(spec, &st) == 0) { snprintf(dev, devsz, "%s", spec); return 1; }
        return 0;
    }
    if (strncmp(spec, "UUID=", 5) == 0) {
        const char *v = spec + 5;
        if (try_resolve_by_id("uuid", v, dev, devsz)) return 1;
        return scan_dev_match(v, NULL, dev, devsz);
    }
    if (strncmp(spec, "LABEL=", 6) == 0) {
        const char *v = spec + 6;
        if (try_resolve_by_id("label", v, dev, devsz)) return 1;
        return scan_dev_match(NULL, v, dev, devsz);
    }
    if (strncmp(spec, "PARTUUID=", 9) == 0) {
        const char *v = spec + 9;
        return try_resolve_by_id("partuuid", v, dev, devsz);
    }
    return 0;
}

static int move_mount_api(const char *src, const char *dst)
{
    if (mount(src, dst, NULL, MS_MOVE, NULL) == 0) return 0;
    return -1;
}

int ainit_handoff_root(const char *root_spec, const char *rootfstype,
                       const char *rootflags, const char *init_path,
                       const char *cmdline)
{
    char dev[PATH_MAX] = "";
    char newroot[] = "/newroot";
    const char *fstype = (rootfstype && *rootfstype) ? rootfstype : "ext4";
    const char *initp = (init_path && *init_path) ? init_path : "/sbin/init";
    unsigned long flags = 0;
    char data[256] = "";
    (void)cmdline;

    if (!root_spec || !*root_spec) return -1;

    /* wait for device (rootwait behavior: short bounded retry) */
    for (int i = 0; i < 50; i++) {
        if (ainit_resolve_root(root_spec, dev, sizeof(dev))) break;
        struct timespec ts = {0, 100000000L};
        nanosleep(&ts, NULL);
    }
    if (dev[0] == '\0') {
        fprintf(stderr, "Aether: init: cannot resolve root=%s\n", root_spec);
        return -1;
    }

    if (ainit_mkdir_p(newroot, 0755) != 0) {
        fprintf(stderr, "Aether: init: cannot create %s: %s\n", newroot, strerror(errno));
        return -1;
    }

    /* parse rootflags (minimal: ro/rw) */
    if (rootflags && *rootflags) {
        char tmp[256];
        snprintf(tmp, sizeof(tmp), "%s", rootflags);
        for (char *t = strtok(tmp, ","); t; t = strtok(NULL, ",")) {
            if (strcmp(t, "ro") == 0) flags |= MS_RDONLY;
            else if (strcmp(t, "rw") == 0) { /* default */ }
            else {
                size_t l = strlen(data);
                if (l + strlen(t) + 2 < sizeof(data)) {
                    if (l) data[l++] = ',';
                    strcpy(data + l, t);
                }
            }
        }
    }

    if (mount(dev, newroot, fstype, flags, data[0] ? data : NULL) != 0) {
        fprintf(stderr, "Aether: init: mount root %s (%s) on %s failed: %s\n",
                dev, fstype, newroot, strerror(errno));
        return -1;
    }
    printf("Aether: init: mounted root %s (%s) on %s\n", dev, fstype, newroot);
    fflush(stdout);

    /* ensure mount points exist on new root */
    ainit_mkdir_p("/newroot/dev", 0755);
    ainit_mkdir_p("/newroot/proc", 0555);
    ainit_mkdir_p("/newroot/sys", 0555);
    ainit_mkdir_p("/newroot/run", 0755);

    /* move API filesystems */
    if (move_mount_api("/dev", "/newroot/dev") != 0)
        fprintf(stderr, "Aether: init: move-mount /dev failed: %s\n", strerror(errno));
    if (move_mount_api("/proc", "/newroot/proc") != 0)
        fprintf(stderr, "Aether: init: move-mount /proc failed: %s\n", strerror(errno));
    if (move_mount_api("/sys", "/newroot/sys") != 0)
        fprintf(stderr, "Aether: init: move-mount /sys failed: %s\n", strerror(errno));
    if (move_mount_api("/run", "/newroot/run") != 0)
        fprintf(stderr, "Aether: init: move-mount /run failed: %s\n", strerror(errno));

    /* switch_root: try busybox applet/symlink first */
    char *const argv_sr[] = { "switch_root", newroot, (char *)initp, NULL };
    execv("/bin/switch_root", argv_sr);
    char *const argv_sr2[] = { "switch_root", newroot, (char *)initp, NULL };
    execv("/sbin/switch_root", argv_sr2);

    /* manual fallback: chroot + exec init */
    if (chdir(newroot) != 0 || mount(".", "/", NULL, MS_MOVE, NULL) != 0) {
        fprintf(stderr, "Aether: init: switch_root fallback failed: %s\n", strerror(errno));
        return -1;
    }
    if (chroot(".") != 0 || chdir("/") != 0) {
        fprintf(stderr, "Aether: init: chroot failed: %s\n", strerror(errno));
        return -1;
    }
    char *const argv_init[] = { (char *)initp, NULL };
    execv(initp, argv_init);
    fprintf(stderr, "Aether: init: exec %s failed: %s\n", initp, strerror(errno));
    return -1;
}
