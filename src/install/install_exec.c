/* install_exec.c - the executor behind `aether install`: the sequence (install_run) and the real operations (install_real_ops). */
#define _GNU_SOURCE
#include "install.h"
#include "storage_priv_bridge.h"
#include "../ipc/aperm.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <linux/fs.h>
#include <unistd.h>

#define MAX_NODES 5

static void errf(char *err, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void errf(char *err, size_t n, const char *fmt, ...)
{
    va_list ap;

    if (!err || n == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(err, n, fmt, ap);
    va_end(ap);
}

/* a + b into out; -1 when it does not fit (no format literal, so no silent truncation). */
static int pj(char *out, size_t sz, const char *a, const char *b)
{
    int n = snprintf(out, sz, "%s%s", a, b);

    return n >= 0 && (size_t)n < sz ? 0 : -1;
}

/* ============================================================================================ real operations */

static int find_tool(const char *name, char *out, size_t sz)
{
    static const char *const dirs[] = { "/usr/sbin", "/sbin", "/usr/bin", "/bin" };

    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        int n = snprintf(out, sz, "%s/%s", dirs[i], name);

        if (n > 0 && (size_t)n < sz && access(out, X_OK) == 0)
            return 0;
    }
    return -1;
}

/* Run a program, capture all of stdout+stderr (up to sz-1 bytes). Returns the exit status, or -1. */
static int capture(const char *const *argv, char *out, size_t sz)
{
    int pfd[2], st = 0;
    pid_t pid;
    size_t got = 0;
    ssize_t r;
    char tmp[512];

    out[0] = '\0';
    if (pipe2(pfd, O_CLOEXEC) != 0)
        return -1;
    pid = fork();
    if (pid < 0) {
        close(pfd[0]); close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        static char *const envp[] = { (char *)"PATH=/usr/sbin:/sbin:/usr/bin:/bin", (char *)"LC_ALL=C", NULL };
        int nul = open("/dev/null", O_RDONLY);

        if (nul >= 0) dup2(nul, 0);
        dup2(pfd[1], 1);
        dup2(pfd[1], 2);
        execve(argv[0], (char *const *)argv, envp);
        _exit(127);
    }
    close(pfd[1]);
    while ((r = read(pfd[0], tmp, sizeof(tmp))) > 0)
        for (ssize_t i = 0; i < r && got + 1 < sz; i++)
            out[got++] = tmp[i];
    out[got] = '\0';
    close(pfd[0]);
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
        ;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int op_create_image(void *ctx, const char *path, unsigned long long mib, char *err, size_t n)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);

    (void)ctx;
    if (fd < 0) { errf(err, n, "cannot create %s: %s", path, strerror(errno)); return -1; }
    if (ftruncate(fd, (off_t)(mib << 20)) != 0) {
        errf(err, n, "cannot size %s: %s", path, strerror(errno));
        close(fd);
        unlink(path);
        return -1;
    }
    close(fd);
    return 0;
}

static int op_target_mib(void *ctx, const char *target, unsigned long long *mib, char *err, size_t n)
{
    struct stat st;
    unsigned long long bytes = 0;

    (void)ctx;
    if (stat(target, &st) != 0) { errf(err, n, "%s: %s", target, strerror(errno)); return -1; }
    if (S_ISBLK(st.st_mode)) {
        int fd = open(target, O_RDONLY | O_CLOEXEC);

        if (fd < 0 || ioctl(fd, BLKGETSIZE64, &bytes) != 0) {
            if (fd >= 0) close(fd);
            errf(err, n, "cannot read the size of %s", target);
            return -1;
        }
        close(fd);
    } else if (S_ISREG(st.st_mode)) {
        bytes = (unsigned long long)st.st_size;
    } else {
        errf(err, n, "%s is neither a block device nor an image file", target);
        return -1;
    }
    *mib = bytes >> 20;
    return 0;
}

/* Run a storage wrapper method (all of its gates apply) and collect its output. */
static int run_method(int (*method)(Storage *, int, char **, AipcReply *), char **argv, int argc, char *out, size_t outsz, char *err, size_t n)
{
    Storage *st = storage_new(NULL, NULL);
    AipcReply r;
    char buf[4096];
    int rc;

    if (!st) { errf(err, n, "out of memory"); return -1; }
    memset(&r, 0, sizeof(r));
    r.buf = buf; r.sz = sizeof(buf);
    buf[0] = '\0';
    rc = method(st, argc, argv, &r);
    storage_free(st);
    if (out && outsz) snprintf(out, outsz, "%s", buf);
    if (rc != 0) { errf(err, n, "%s", r.msg); return -1; }
    return 0;
}

static int op_partition(void *ctx, const char *dev, const char *const *words, int nwords, int execute, const char *confirm, int wipe,
                        char *out, size_t outsz, char *err, size_t n)
{
    char *argv[16], cf[300];
    int argc = 0;

    (void)ctx;
    if (nwords > 8) { errf(err, n, "too many partition words"); return -1; }
    argv[argc++] = (char *)dev;
    for (int i = 0; i < nwords; i++)
        argv[argc++] = (char *)words[i];
    if (execute) {
        snprintf(cf, sizeof(cf), "confirm=%s", confirm);
        argv[argc++] = (char *)"execute";
        argv[argc++] = cf;
        if (wipe) argv[argc++] = (char *)"wipe-existing";
    }
    return run_method(stp_partition_method, argv, argc, out, outsz, err, n);
}

/* Without udev (a container, a minimal chroot) the partition nodes of a fresh loop device may not exist: create them from sysfs. */
static void ensure_nodes(const char *dev)
{
    const char *name = strrchr(dev, '/') ? strrchr(dev, '/') + 1 : dev;

    for (int i = 1; i <= MAX_NODES; i++) {
        char node[PATH_MAX], sys[PATH_MAX], text[32];
        unsigned maj, min;
        FILE *f;

        if (install_part_node(dev, i, node, sizeof(node)) != 0 || access(node, F_OK) == 0)
            continue;
        snprintf(sys, sizeof(sys), "/sys/class/block/%sp%d/dev", name, i);
        f = fopen(sys, "r");
        if (!f)
            continue;
        if (fgets(text, sizeof(text), f) && sscanf(text, "%u:%u", &maj, &min) == 2)
            (void)mknod(node, S_IFBLK | 0600, makedev(maj, min));
        fclose(f);
    }
}

static int op_attach(void *ctx, const char *target, char *dev, size_t devsz, int *attached, char *err, size_t n)
{
    char tool[PATH_MAX], out[512];
    const char *argv[6];
    int rc;

    (void)ctx;
    if (strncmp(target, "/dev/", 5) == 0) {
        snprintf(dev, devsz, "%s", target);
        *attached = 0;
        ensure_nodes(dev);
        return 0;
    }
    if (find_tool("losetup", tool, sizeof(tool)) != 0) { errf(err, n, "losetup is not installed"); return -1; }
    argv[0] = tool; argv[1] = "-f"; argv[2] = "-P"; argv[3] = "--show"; argv[4] = target; argv[5] = NULL;
    rc = capture(argv, out, sizeof(out));
    out[strcspn(out, "\n")] = '\0';
    if (rc != 0 || strncmp(out, "/dev/loop", 9) != 0) { errf(err, n, "losetup failed: %.200s", out); return -1; }
    snprintf(dev, devsz, "%s", out);
    *attached = 1;
    return 0;
}

static int op_detach(void *ctx, const char *dev)
{
    char tool[PATH_MAX], out[256];
    const char *argv[4];

    (void)ctx;
    if (find_tool("losetup", tool, sizeof(tool)) != 0)
        return -1;
    argv[0] = tool; argv[1] = "-d"; argv[2] = dev; argv[3] = NULL;
    return capture(argv, out, sizeof(out)) == 0 ? 0 : -1;
}

static int op_mkfs(void *ctx, const char *kind, const char *dev, const char *label, const char *confirm, int wipe, char *err, size_t n)
{
    char lab[64], cf[300], *argv[7];
    int argc = 0;

    (void)ctx;
    snprintf(lab, sizeof(lab), "label=%s", label);
    snprintf(cf, sizeof(cf), "confirm=%s", confirm);
    argv[argc++] = (char *)kind; argv[argc++] = (char *)dev; argv[argc++] = lab;
    argv[argc++] = (char *)"execute"; argv[argc++] = cf;
    if (wipe) argv[argc++] = (char *)"wipe-existing";
    return run_method(stp_mkfs_method, argv, argc, NULL, 0, err, n);
}

static int op_identify(void *ctx, const char *dev, StorageFs *fs, char *err, size_t n)
{
    (void)ctx;
    return storage_identify(dev, fs, err, n);
}

static int op_mount(void *ctx, const char *dev, const char *fstype, const char *dir, char *err, size_t n)
{
    (void)ctx;
    if (mount(dev, dir, fstype, MS_NOATIME, NULL) != 0) { errf(err, n, "mount %s on %s: %s", dev, dir, strerror(errno)); return -1; }
    return 0;
}

static int op_umount(void *ctx, const char *dir, char *err, size_t n)
{
    (void)ctx;
    sync();
    if (umount2(dir, 0) != 0) { errf(err, n, "umount %s: %s", dir, strerror(errno)); return -1; }
    return 0;
}

static int op_copy_tree(void *ctx, const char *src, const char *dir, char *err, size_t n)
{
    char tool[PATH_MAX], from[PATH_MAX], out[512];
    const char *argv[7];
    int rc;

    (void)ctx;
    if (find_tool("cp", tool, sizeof(tool)) != 0) { errf(err, n, "cp is not installed"); return -1; }
    snprintf(from, sizeof(from), "%s/.", src);
    argv[0] = tool; argv[1] = "-a"; argv[2] = "--no-preserve=ownership"; argv[3] = "--"; argv[4] = from; argv[5] = dir; argv[6] = NULL;
    rc = capture(argv, out, sizeof(out));
    if (rc != 0) { errf(err, n, "copying the root filesystem failed (cp exit %d): %.200s", rc, out); return -1; }
    return 0;
}

static int op_bootloader(void *ctx, BootFirmware fw, const char *disk, const char *mnt, char *err, size_t n)
{
    Boot b;
    BootInstallOpts bo;

    (void)ctx;
    if (boot_init(&b, mnt, NULL) != 0) { errf(err, n, "mount path too long"); return -1; }
    memset(&bo, 0, sizeof(bo));
    bo.fw = fw;
    bo.execute = 1;
    snprintf(bo.disk, sizeof(bo.disk), "%s", disk);
    snprintf(bo.confirm, sizeof(bo.confirm), "%s", disk);
    return boot_install(&b, &bo, stdout, err, n);
}

static int witness(const char *tool_name, const char *const *args, char *out, size_t sz, FILE *log, int *missing)
{
    char tool[PATH_MAX];
    const char *argv[8];
    int n = 1;

    *missing = 0;
    if (find_tool(tool_name, tool, sizeof(tool)) != 0) {
        fprintf(log, "  warning: %s is not installed; that witness was skipped\n", tool_name);
        *missing = 1;
        return 0;
    }
    argv[0] = tool;
    for (int i = 0; args[i] && n < 7; i++)
        argv[n++] = args[i];
    argv[n] = NULL;
    return capture(argv, out, sz);
}

static int op_verify(void *ctx, const char *disk, const InstallPlan *p, const char *mnt, FILE *log, char *err, size_t n)
{
    char out[16384], node[PATH_MAX];
    const char *a1[3], *a2[4];
    int missing;

    (void)ctx; (void)mnt;
    a1[0] = "-d"; a1[1] = disk; a1[2] = NULL;
    if (witness("sfdisk", a1, out, sizeof(out), log, &missing) != 0 && !missing) { errf(err, n, "sfdisk -d failed"); return -1; }
    if (!missing) {
        if (install_check_sfdisk(out, p, err, n) != 0) return -1;
        fprintf(log, "  witness sfdisk -d: GPT with %d partitions of the planned types\n", p->n);
    }
    for (int i = 0; i < p->n; i++) {
        const InstallPart *q = &p->part[i];
        const char *type = q->kind == IP_ESP ? "vfat" : q->kind == IP_SWAP ? "swap" : "ext4";

        if (!q->mkfs)
            continue;
        if (install_part_node(disk, q->number, node, sizeof(node)) != 0) { errf(err, n, "bad partition node"); return -1; }
        a2[0] = "-o"; a2[1] = "export"; a2[2] = node; a2[3] = NULL;
        if (witness("blkid", a2, out, sizeof(out), log, &missing) == 0 && !missing) {
            char fmt[16384], *save = NULL, *l;
            size_t k = 0;

            /* `-o export` is KEY=VALUE lines; install_check_blkid wants the default quoted form: rebuild it. */
            fmt[0] = '\0';
            for (l = strtok_r(out, "\n", &save); l && k + 80 < sizeof(fmt); l = strtok_r(NULL, "\n", &save)) {
                const char *eq = strchr(l, '=');

                if (eq && (strncmp(l, "UUID=", 5) == 0 || strncmp(l, "TYPE=", 5) == 0))
                    k += (size_t)snprintf(fmt + k, sizeof(fmt) - k, "%.*s=\"%s\" ", (int)(eq - l), l, eq + 1);
            }
            if (install_check_blkid(fmt, q->uuid, type, err, n) != 0) return -1;
            fprintf(log, "  witness blkid: partition %d is %s with the UUID in fstab\n", q->number, type);
        } else if (!missing) {
            errf(err, n, "blkid failed on partition %d", q->number);
            return -1;
        }
        if (strcmp(type, "ext4") == 0) {
            a2[0] = "-h"; a2[1] = node; a2[2] = NULL;
            if (witness("dumpe2fs", a2, out, sizeof(out), log, &missing) != 0 && !missing) { errf(err, n, "dumpe2fs failed on partition %d", q->number); return -1; }
            if (!missing) {
                if (install_check_dumpe2fs(out, q->uuid, err, n) != 0) return -1;
                fprintf(log, "  witness dumpe2fs: partition %d is a clean ext4 with that UUID\n", q->number);
            }
        }
    }
    return 0;
}

static int op_mktemp(void *ctx, char *dir, size_t sz, char *err, size_t n)
{
    char t[] = "/tmp/aether-install-XXXXXX";

    (void)ctx;
    if (!mkdtemp(t)) { errf(err, n, "cannot create a scratch directory: %s", strerror(errno)); return -1; }
    snprintf(dir, sz, "%s", t);
    return 0;
}

static void op_rmdir(void *ctx, const char *dir)
{
    (void)ctx;
    (void)rmdir(dir);
}

void install_real_ops(InstallOps *ops)
{
    memset(ops, 0, sizeof(*ops));
    ops->create_image = op_create_image; ops->target_mib = op_target_mib; ops->partition = op_partition;
    ops->attach = op_attach; ops->detach = op_detach; ops->mkfs = op_mkfs; ops->identify = op_identify;
    ops->mount = op_mount; ops->umount = op_umount; ops->copy_tree = op_copy_tree; ops->bootloader = op_bootloader;
    ops->verify = op_verify; ops->mktemp_dir = op_mktemp; ops->rmdir_ = op_rmdir;
}

/* =================================================================================================== the sequence */

typedef struct {
    const InstallOps *ops;
    const InstallOpts *o;
    InstallPlan plan;
    FILE *log;
    char dev[256];            /* the whole disk as the kernel sees it (the loop device for an image) */
    int attached;
    char tmp[PATH_MAX], mnt[PATH_MAX];
    char mounted[3][PATH_MAX];  /* mount points, in mount order */
    int nmounted;
} Run;

static int exists_file(const char *p)
{
    struct stat st;

    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static int check_sources(const InstallOpts *o, char *err, size_t n)
{
    struct stat st;
    char init[PATH_MAX];

    if (stat(o->rootfs, &st) != 0 || !S_ISDIR(st.st_mode)) { errf(err, n, "--rootfs %s is not a directory (run `make disk-rootfs`)", o->rootfs); return -1; }
    if (pj(init, sizeof(init), o->rootfs, "/usr/bin/aether") != 0) { errf(err, n, "--rootfs path too long"); return -1; }
    if (!exists_file(init)) { errf(err, n, "%s does not look like an Aether root filesystem (no usr/bin/aether)", o->rootfs); return -1; }
    if (!exists_file(o->kernel)) { errf(err, n, "--kernel %s is not a file", o->kernel); return -1; }
    if (!exists_file(o->initramfs)) { errf(err, n, "--initramfs %s is not a file", o->initramfs); return -1; }
    return 0;
}

static int plan_step(const InstallOps *ops, const InstallOpts *o, InstallPlan *plan, FILE *log, char *err, size_t n)
{
    unsigned long long mib = 0;
    struct stat st;
    int missing = stat(o->target, &st) != 0;

    /* Before anything looks at the path: an empty target would otherwise be reported as a missing file with a blank name. */
    if (!o->target[0]) { errf(err, n, "no target named: say exactly which image file or /dev/NAME to install to"); return -1; }
    if (check_sources(o, err, n) != 0)
        return -1;
    if (missing && strncmp(o->target, "/dev/", 5) != 0) {
        if (!o->create_mib) { errf(err, n, "%s does not exist; give --create-size to make a new image", o->target); return -1; }
        mib = o->create_mib;
    } else if (o->create_mib && !missing) {
        errf(err, n, "%s already exists: --create-size only makes new images", o->target);
        return -1;
    } else if (ops->target_mib(ops->ctx, o->target, &mib, err, n) != 0) {
        return -1;
    }
    if (install_plan(o, mib, plan, err, n) != 0)
        return -1;
    install_render_plan(o, plan, log);
    return 0;
}

static void cleanup(Run *r)
{
    char e[160];

    for (int i = r->nmounted - 1; i >= 0; i--)
        (void)r->ops->umount(r->ops->ctx, r->mounted[i], e, sizeof(e));
    r->nmounted = 0;
    if (r->attached) { (void)r->ops->detach(r->ops->ctx, r->dev); r->attached = 0; }
    if (r->tmp[0]) { r->ops->rmdir_(r->ops->ctx, r->mnt); r->ops->rmdir_(r->ops->ctx, r->tmp); r->tmp[0] = '\0'; }
}

static int mount_one(Run *r, const InstallPart *q, const char *dir, char *err, size_t n)
{
    char node[PATH_MAX];

    if (install_part_node(r->dev, q->number, node, sizeof(node)) != 0) { errf(err, n, "bad partition node"); return -1; }
    if (boot_mkdir_p(dir, err, n) != 0) return -1;
    if (r->ops->mount(r->ops->ctx, node, strcmp(q->mkfs, "esp") == 0 ? "vfat" : "ext4", dir, err, n) != 0) return -1;
    snprintf(r->mounted[r->nmounted++], PATH_MAX, "%s", dir);
    return 0;
}

static int make_filesystems(Run *r, char *err, size_t n)
{
    StorageFs fs;
    char node[PATH_MAX];

    for (int i = 0; i < r->plan.n; i++) {
        InstallPart *q = &r->plan.part[i];

        if (!q->mkfs)
            continue;
        if (install_part_node(r->dev, q->number, node, sizeof(node)) != 0) { errf(err, n, "bad partition node"); return -1; }
        fprintf(r->log, "mkfs %s on %s\n", q->mkfs, node);
        if (r->ops->mkfs(r->ops->ctx, q->mkfs, node, q->fsname, node, r->o->wipe, err, n) != 0) return -1;
        memset(&fs, 0, sizeof(fs));
        if (r->ops->identify(r->ops->ctx, node, &fs, err, n) != 0) return -1;
        if (!fs.uuid[0]) { errf(err, n, "%s has no UUID after formatting", node); return -1; }
        snprintf(q->uuid, sizeof(q->uuid), "%s", fs.uuid);
    }
    return 0;
}

static int mount_all(Run *r, char *err, size_t n)
{
    const InstallPart *q;
    char dir[PATH_MAX];

    if (mount_one(r, install_find(&r->plan, IP_ROOT), r->mnt, err, n) != 0) return -1;
    if ((q = install_find(&r->plan, IP_ESP))) {
        if (pj(dir, sizeof(dir), r->mnt, "/boot/efi") != 0 || boot_mkdir_p(dir, err, n) != 0 || mount_one(r, q, dir, err, n) != 0) return -1;
    }
    if ((q = install_find(&r->plan, IP_HOME))) {
        if (pj(dir, sizeof(dir), r->mnt, "/home") != 0 || mount_one(r, q, dir, err, n) != 0) return -1;
    }
    return 0;
}

static int write_config(Run *r, char *err, size_t n)
{
    char path[PATH_MAX], *base, text[4096], msg[256];
    BootConf c;
    Boot b;
    int len;
    const InstallPart *root = install_find(&r->plan, IP_ROOT);

    if (pj(path, sizeof(path), r->o->rootfs, "/etc/aether/fstab") != 0) { errf(err, n, "path too long"); return -1; }
    base = aperm_read_file(path, 8192, NULL, NULL, 0);
    len = install_render_fstab(base, &r->plan, text, sizeof(text), err, n);
    free(base);
    if (len < 0) return -1;
    if (pj(path, sizeof(path), r->mnt, "/etc/aether") != 0 || boot_mkdir_p(path, err, n) != 0) return -1;
    if (pj(path, sizeof(path), r->mnt, "/etc/aether/fstab") != 0) { errf(err, n, "path too long"); return -1; }
    if (aperm_write_file_atomic(path, text, (size_t)len, 0644, (uid_t)-1, (gid_t)-1, err, n) != 0) return -1;

    boot_conf_defaults(&c);
    snprintf(c.root_spec, sizeof(c.root_spec), "UUID=%s", root->uuid);
    snprintf(c.serial, sizeof(c.serial), "%s", r->o->serial);
    if (install_cmdline(r->o, c.cmdline, sizeof(c.cmdline), err, n) != 0) return -1;
    if (boot_init(&b, r->mnt, NULL) != 0) { errf(err, n, "mount path too long"); return -1; }
    if (boot_conf_save(&b, &c, err, n) != 0) return -1;
    if (boot_update_kernel(&b, r->o->kernel, r->o->initramfs, msg, sizeof(msg), err, n) != 0) return -1;
    fprintf(r->log, "bootloader configuration: %s\n", msg);
    return 0;
}

static int boot_all(Run *r, char *err, size_t n)
{
    if (r->o->want_bios && r->ops->bootloader(r->ops->ctx, BOOT_FW_BIOS, r->dev, r->mnt, err, n) != 0) return -1;
    if (r->o->want_uefi && r->ops->bootloader(r->ops->ctx, BOOT_FW_UEFI, r->dev, r->mnt, err, n) != 0) return -1;
    return 0;
}

static int execute(Run *r, char *err, size_t n)
{
    const InstallOpts *o = r->o;
    char words[INSTALL_MAX_PARTS][24], out[4096];
    const char *wp[INSTALL_MAX_PARTS];
    int nw = install_partition_words(&r->plan, words, INSTALL_MAX_PARTS);
    struct stat st;

    for (int i = 0; i < nw; i++) wp[i] = words[i];
    if (stat(o->target, &st) != 0 && o->create_mib) {
        fprintf(r->log, "creating a %llu MiB sparse image %s\n", o->create_mib, o->target);
        if (r->ops->create_image(r->ops->ctx, o->target, o->create_mib, err, n) != 0) return -1;
    }
    fprintf(r->log, "partitioning %s\n", o->target);
    if (r->ops->partition(r->ops->ctx, o->target, wp, nw, 1, o->target, o->wipe, out, sizeof(out), err, n) != 0) return -1;
    if (r->ops->attach(r->ops->ctx, o->target, r->dev, sizeof(r->dev), &r->attached, err, n) != 0) return -1;
    if (make_filesystems(r, err, n) != 0) return -1;
    if (r->ops->mktemp_dir(r->ops->ctx, r->tmp, sizeof(r->tmp), err, n) != 0) { r->tmp[0] = '\0'; return -1; }
    if (pj(r->mnt, sizeof(r->mnt), r->tmp, "/mnt") != 0) { errf(err, n, "path too long"); return -1; }
    if (mount_all(r, err, n) != 0) return -1;
    fprintf(r->log, "copying the root filesystem from %s\n", o->rootfs);
    if (r->ops->copy_tree(r->ops->ctx, o->rootfs, r->mnt, err, n) != 0) return -1;
    if (write_config(r, err, n) != 0 || boot_all(r, err, n) != 0) return -1;
    for (int i = r->nmounted - 1; i >= 0; i--)
        if (r->ops->umount(r->ops->ctx, r->mounted[i], err, n) != 0) return -1;
    r->nmounted = 0;
    fprintf(r->log, "verifying with independent tools:\n");
    return r->ops->verify(r->ops->ctx, r->dev, &r->plan, r->mnt, r->log, err, n);
}

int install_run(const InstallOps *ops, const InstallOpts *o, FILE *log, char *err, size_t errsz)
{
    Run r;
    char out[4096], words[INSTALL_MAX_PARTS][24];
    const char *wp[INSTALL_MAX_PARTS];
    int nw, rc;

    memset(&r, 0, sizeof(r));
    r.ops = ops; r.o = o; r.log = log;
    if (plan_step(ops, o, &r.plan, log, err, errsz) != 0)
        return -1;
    if (!o->execute) {
        struct stat st;

        nw = install_partition_words(&r.plan, words, INSTALL_MAX_PARTS);
        for (int i = 0; i < nw; i++) wp[i] = words[i];
        if (stat(o->target, &st) == 0) {      /* the storage gates speak even in a dry run (root, mounted, swap, existing data) */
            if (ops->partition(ops->ctx, o->target, wp, nw, 0, NULL, 0, out, sizeof(out), err, errsz) != 0)
                return -1;
            fputs(out, log);
        }
        fprintf(log, "DRY RUN: nothing was changed. To install: repeat with --execute --confirm %s%s\n", o->target,
                "  (add --wipe-existing if the target holds data you mean to destroy)");
        return 0;
    }
    if (strcmp(o->confirm, o->target) != 0) {
        errf(err, errsz, "refusing: --execute needs --confirm %s (the target exactly as named)", o->target);
        return -1;
    }
    rc = execute(&r, err, errsz);
    cleanup(&r);
    if (rc == 0)
        fprintf(log, "installed. Boot it with firmware:%s%s.\n", o->want_bios ? " BIOS" : "", o->want_uefi ? " UEFI" : "");
    return rc;
}
