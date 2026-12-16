/* Unit tests, Phase 1 (P1.7): the `aether install` planner (option validation, partition layout, fstab, command line, witness
 * parsers) and the executor's sequencing, refusal gates and cleanup, run against FAKE operations: no disk, no loop device, no mount,
 * no root. Golden file: tests/golden/install/fstab-full.txt. Built with ASan+UBSan and -Werror; run from the repository root. */
#define _GNU_SOURCE
#include "../src/install/install.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(c, n) do { checks++; if (c) printf("PASS: %s\n", n); else { printf("FAIL: %s\n", n); failures++; } } while (0)

static char root[] = "/tmp/aether-inst-XXXXXX";
static char *P(const char *rel) { static char b[8][512]; static int i; i = (i + 1) % 8; snprintf(b[i], 512, "%s%s", root, rel); return b[i]; }
static void wfile(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd < 0 || write(fd, s, strlen(s)) != (ssize_t)strlen(s)) { perror(path); exit(2); }
    close(fd);
}
static void mkp(const char *path) { char cmd[700]; snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", path); if (system(cmd) != 0) exit(2); }
static char *slurp(const char *path)
{
    static char buf[65536];
    FILE *f = fopen(path, "r");
    size_t n;
    if (!f) return NULL;
    n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = '\0';
    fclose(f);
    return buf;
}

static void good_opts(InstallOpts *o)
{
    install_opts_defaults(o);
    snprintf(o->target, sizeof(o->target), "/dev/loop9");
    o->want_bios = o->want_uefi = 1;
    snprintf(o->rootfs, sizeof(o->rootfs), "/srv/rootfs");
    snprintf(o->kernel, sizeof(o->kernel), "/srv/vmlinuz");
    snprintf(o->initramfs, sizeof(o->initramfs), "/srv/initramfs.img");
}

static void test_plan(void)
{
    InstallOpts o;
    InstallPlan p;
    char err[300], words[INSTALL_MAX_PARTS][24];
    int n;

    good_opts(&o);
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) == 0 && p.n == 4, "plan: BIOS+UEFI with the default swap is bios_grub, ESP, swap, root");
    CHECK(p.part[0].kind == IP_BIOS && p.part[1].kind == IP_ESP && p.part[2].kind == IP_SWAP && p.part[3].kind == IP_ROOT, "plan: partitions are in the documented order");
    CHECK(p.part[0].number == 1 && p.part[3].number == 4 && p.part[0].mkfs == NULL, "plan: numbers are sequential and bios_grub has no filesystem");
    CHECK(p.root_mib == 4096 - 2 - 1 - 256 - 512, "plan: root gets what is left (minus the 1 MiB GPT alignment at each end)");
    CHECK(strcmp(p.part[0].guid, STORAGE_GUID_BIOSGRUB) == 0 && strcmp(p.part[1].guid, STORAGE_GUID_ESP) == 0 && strcmp(p.part[2].guid, STORAGE_GUID_SWAP) == 0 &&
          strcmp(p.part[3].guid, STORAGE_GUID_LINUX) == 0, "plan: GPT type GUIDs");
    n = install_partition_words(&p, words, INSTALL_MAX_PARTS);
    CHECK(n == 3 && strcmp(words[0], "bios-grub") == 0 && strcmp(words[1], "esp=256M") == 0 && strcmp(words[2], "swap=512M") == 0, "plan: words for the partition wrapper (root is implicit)");

    o.home_mib = 1024;
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) == 0 && p.n == 5 && p.part[4].kind == IP_HOME && p.root_mib == 4096 - 2 - 1 - 256 - 512 - 1024, "plan: a separate /home is last and root shrinks");
    n = install_partition_words(&p, words, INSTALL_MAX_PARTS);
    CHECK(n == 4 && strcmp(words[3], "home=1024M") == 0 && p.part[3].mib == p.root_mib, "plan: home word, and root is explicit when it is not last");

    good_opts(&o);
    o.want_bios = 0;
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) == 0 && install_find(&p, IP_BIOS) == NULL && p.part[0].kind == IP_ESP, "plan: UEFI only has no bios_grub partition");
    good_opts(&o);
    o.want_uefi = 0;
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) == 0 && install_find(&p, IP_ESP) == NULL, "plan: BIOS only has no ESP");
    good_opts(&o);
    o.swap_set = 1; o.swap_mib = 0;
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) == 0 && install_find(&p, IP_SWAP) == NULL, "plan: --swap 0 means no swap partition");
    good_opts(&o);
    CHECK(install_plan(&o, 0, &p, err, sizeof(err)) == 0 && p.root_mib == 0, "plan: an unknown disk size still plans (root = the rest)");
    o.home_mib = 512;
    CHECK(install_plan(&o, 0, &p, err, sizeof(err)) != 0 && strstr(err, "disk size") != NULL, "plan: /home needs a known disk size");

    good_opts(&o);
    CHECK(install_plan(&o, 700, &p, err, sizeof(err)) != 0 && strstr(err, "MiB") != NULL, "gate: a disk too small for the layout plus a root filesystem is refused");
    CHECK(install_plan(&o, 1024 + 3 + 256, &p, err, sizeof(err)) != 0 || p.root_mib >= INSTALL_MIN_ROOT_MIB, "gate: the root filesystem never gets less than the minimum");

    good_opts(&o); o.target[0] = '\0';
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) != 0 && strstr(err, "no target") != NULL, "gate: no target named is refused (nothing is ever guessed)");
    good_opts(&o); snprintf(o.target, sizeof(o.target), "relative.img");
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) != 0, "gate: a relative image path is refused");
    good_opts(&o); snprintf(o.target, sizeof(o.target), "/proc/self/mem");
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) != 0, "gate: /proc paths are refused");
    good_opts(&o); snprintf(o.target, sizeof(o.target), "/dev/sda;rm");
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) != 0, "gate: a malformed device name is refused");
    good_opts(&o); snprintf(o.target, sizeof(o.target), "/dev/");
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) != 0, "gate: /dev/ alone is refused");
    good_opts(&o); o.want_bios = o.want_uefi = 0;
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) != 0 && strstr(err, "firmware") != NULL, "gate: no firmware chosen is refused");
    good_opts(&o); o.rootfs[0] = '\0';
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) != 0, "gate: a missing --rootfs is refused");
    good_opts(&o); snprintf(o.kernel, sizeof(o.kernel), "vmlinuz");
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) != 0, "gate: a relative --kernel is refused");
    good_opts(&o); snprintf(o.serial, sizeof(o.serial), "ttyS9,1");
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) != 0, "gate: a bad serial spec is refused");
    good_opts(&o); snprintf(o.cmdline, sizeof(o.cmdline), "quiet root=/dev/sda1");
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) != 0 && strstr(err, "root") != NULL, "gate: a reserved parameter in --cmdline is refused");
    good_opts(&o); o.esp_mib = 50;
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) != 0, "gate: an ESP under 100 MiB is refused");
    good_opts(&o); o.swap_set = 1; o.swap_mib = 10;
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) != 0, "gate: a swap under 64 MiB is refused");
    good_opts(&o); o.home_mib = 10;
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) != 0, "gate: a /home under 64 MiB is refused");
    good_opts(&o); snprintf(o.target, sizeof(o.target), "/tmp/disk.img");
    CHECK(install_plan(&o, 4096, &p, err, sizeof(err)) == 0, "plan: an absolute image path is a valid target");
}

static void test_nodes_and_render(void)
{
    char n[64];
    InstallOpts o;
    InstallPlan p;
    char *text;
    FILE *f;
    char buf[4096];

    CHECK(install_part_node("/dev/loop0", 1, n, sizeof(n)) == 0 && strcmp(n, "/dev/loop0p1") == 0, "node: loop devices get a p separator");
    CHECK(install_part_node("/dev/sda", 3, n, sizeof(n)) == 0 && strcmp(n, "/dev/sda3") == 0, "node: sd devices do not");
    CHECK(install_part_node("/dev/nvme0n1", 2, n, sizeof(n)) == 0 && strcmp(n, "/dev/nvme0n1p2") == 0, "node: nvme devices get a p separator");
    CHECK(install_part_node("/dev/sda", 1, n, 8) != 0 && install_part_node("", 1, n, sizeof(n)) != 0 && install_part_node("/dev/sda", 0, n, sizeof(n)) != 0, "node: overflow, empty and zero are errors");

    good_opts(&o);
    snprintf(o.target, sizeof(o.target), "/tmp/x.img");
    install_plan(&o, 4096, &p, buf, sizeof(buf));
    text = (char *)calloc(1, 4096);
    f = fmemopen(text, 4096, "w");
    install_render_plan(&o, &p, f);
    fclose(f);
    CHECK(strstr(text, "image file") != NULL && strstr(text, "BIOS UEFI") != NULL && strstr(text, "rest") == NULL && strstr(text, "3325 MiB") != NULL, "render-plan: says image file, both firmwares and the root size");
    free(text);
}

static void fill_uuids(InstallPlan *p)
{
    for (int i = 0; i < p->n; i++)
        snprintf(p->part[i].uuid, sizeof(p->part[i].uuid), "aaaaaaaa-0000-0000-0000-00000000000%d", p->part[i].number);
}

static void test_fstab_cmdline(void)
{
    InstallOpts o;
    InstallPlan p;
    char out[2048], err[200], c[BOOT_CMDLINE_MAX + 1];
    const char *base = "# old\ntmpfs /tmp tmpfs rw,nosuid,nodev 0 0\nUUID=old-uuid / ext4 rw 0 1\n\n/dev/sdb1 /data ext4 rw 0 2\ndevpts /dev/pts devpts rw 0 0\n";
    char *golden = slurp("tests/golden/install/fstab-full.txt");

    good_opts(&o);
    o.home_mib = 1024;
    install_plan(&o, 8192, &p, err, sizeof(err));
    /* plan order here is bios=1 esp=2 swap=3 root=4 home=5, matching the golden's UUID suffixes */
    fill_uuids(&p);
    CHECK(install_render_fstab(base, &p, out, sizeof(out), err, sizeof(err)) > 0 && golden && strcmp(out, golden) == 0,
          "fstab: output matches the golden file (non-block lines kept, block lines dropped, UUID entries appended)");
    CHECK(strstr(out, "old-uuid") == NULL && strstr(out, "/dev/sdb1") == NULL, "fstab: block-backed lines of the base never survive");
    {
        InstallPlan q = p;

        q.part[3].uuid[0] = '\0';
        CHECK(install_render_fstab(base, &q, out, sizeof(out), err, sizeof(err)) < 0 && strstr(err, "no UUID") != NULL, "fstab: a partition without a UUID is an error");
    }
    CHECK(install_render_fstab(base, &p, out, 60, err, sizeof(err)) < 0, "fstab: a too-small buffer is an error");
    CHECK(install_render_fstab(NULL, &p, out, sizeof(out), err, sizeof(err)) > 0 && strstr(out, "/boot/efi") != NULL, "fstab: a missing base fstab is fine");
    {   /* every generated line must satisfy the storage fstab parser */
        StorageFstabEnt *e = calloc(64, sizeof(*e));
        int n, managed_invalid = 0, swaps = 0;

        CHECK(install_render_fstab(base, &p, out, sizeof(out), err, sizeof(err)) > 0, "fstab: rendering with the base file again");
        n = storage_parse_fstab(out, e, 64);

        for (int i = 0; i < n; i++) {
            if (e[i].managed && !e[i].valid) managed_invalid++;
            if (strcmp(e[i].type, "swap") == 0) swaps += !e[i].managed;
        }
        CHECK(n == 6 && managed_invalid == 0 && swaps == 1, "fstab: aether-stored's own parser accepts every generated line; swap is unmanaged");
        free(e);
    }

    good_opts(&o);
    CHECK(install_cmdline(&o, c, sizeof(c), err, sizeof(err)) == 0 && c[0] == '\0', "cmdline: empty by default");
    snprintf(o.serial, sizeof(o.serial), "ttyS0,115200");
    snprintf(o.cmdline, sizeof(o.cmdline), "quiet");
    CHECK(install_cmdline(&o, c, sizeof(c), err, sizeof(err)) == 0 && strcmp(c, "quiet console=ttyS0,115200") == 0, "cmdline: --serial adds console=");
}

static void test_witnesses(void)
{
    InstallOpts o;
    InstallPlan p;
    char err[200];
    const char *sfdisk =
        "label: gpt\nlabel-id: 8F1D5D3C-1111-2222-3333-444455556666\ndevice: /dev/loop9\nunit: sectors\nfirst-lba: 2048\nlast-lba: 8388574\nsector-size: 512\n\n"
        "/dev/loop9p1 : start=        2048, size=        2048, type=21686148-6449-6E6F-744E-656564454649, uuid=A, name=\"BIOS boot\"\n"
        "/dev/loop9p2 : start=        4096, size=      524288, type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B, uuid=B, name=\"EFI system\"\n"
        "/dev/loop9p3 : start=      528384, size=     1048576, type=0657FD6D-A4AB-43C4-84E5-0933C84B4F4F, uuid=C, name=\"swap\"\n"
        "/dev/loop9p4 : start=     1576960, size=     6811600, type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, uuid=D, name=\"aether-root\"\n";

    good_opts(&o);
    install_plan(&o, 4096, &p, err, sizeof(err));
    CHECK(install_check_sfdisk(sfdisk, &p, err, sizeof(err)) == 0, "witness sfdisk: GPT, four partitions, the planned types in order");
    CHECK(install_check_sfdisk("label: dos\n", &p, err, sizeof(err)) != 0 && strstr(err, "GPT") != NULL, "witness sfdisk: an MBR label is rejected");
    {
        char bad[4096], *q;

        snprintf(bad, sizeof(bad), "%s", sfdisk);
        q = strstr(bad, "0657FD6D");
        if (q) memcpy(q, "0FC63DAF", 8);
        CHECK(install_check_sfdisk(bad, &p, err, sizeof(err)) != 0 && strstr(err, "partition 3") != NULL, "witness sfdisk: a wrong partition type is named");
        snprintf(bad, sizeof(bad), "%s", sfdisk);
        q = strstr(bad, "/dev/loop9p4");
        if (q) *q = '#';
        CHECK(install_check_sfdisk(bad, &p, err, sizeof(err)) != 0 && strstr(err, "3 partitions") != NULL, "witness sfdisk: a missing partition is detected by count");
    }
    {
        const char *de = "Filesystem volume name:   aether-root\nFilesystem UUID:          aaaaaaaa-0000-0000-0000-000000000004\nFilesystem state:         clean\n";

        CHECK(install_check_dumpe2fs(de, "aaaaaaaa-0000-0000-0000-000000000004", err, sizeof(err)) == 0, "witness dumpe2fs: UUID matches and the filesystem is clean");
        CHECK(install_check_dumpe2fs(de, "bbbbbbbb-0000-0000-0000-000000000004", err, sizeof(err)) != 0, "witness dumpe2fs: a different UUID is rejected");
        CHECK(install_check_dumpe2fs("Filesystem UUID: aaaaaaaa-0000-0000-0000-000000000004\nFilesystem state: not clean\n", "aaaaaaaa-0000-0000-0000-000000000004", err, sizeof(err)) != 0,
              "witness dumpe2fs: 'not clean' is rejected");
        CHECK(install_check_dumpe2fs("garbage", "x", err, sizeof(err)) != 0, "witness dumpe2fs: unparsable output is rejected");
    }
    CHECK(install_check_blkid("UUID=\"u1\" TYPE=\"ext4\" ", "u1", "ext4", err, sizeof(err)) == 0, "witness blkid: UUID and TYPE found");
    CHECK(install_check_blkid("UUID=\"u1\" TYPE=\"ext4\" ", "u1", "vfat", err, sizeof(err)) != 0 && install_check_blkid("UUID=\"u2\" TYPE=\"ext4\" ", "u1", "ext4", err, sizeof(err)) != 0,
          "witness blkid: wrong type or UUID rejected");
}

/* ------------------------------------------------------------------------------------------------ fake operations */

static char g_log[4096];
static char g_tmp[512];
static const char *g_fail;           /* name of the operation that fails */
static int g_exec_seen;
static void ev(const char *fmt, const char *a)
{
    char one[300];

    snprintf(one, sizeof(one), fmt, a);
    strncat(g_log, one, sizeof(g_log) - strlen(g_log) - 1);
    strncat(g_log, ";", sizeof(g_log) - strlen(g_log) - 1);
}
static int hit(const char *name, char *err, size_t n)
{
    if (g_fail && strcmp(g_fail, name) == 0) { snprintf(err, n, "fake %s failure", name); return 1; }
    return 0;
}
static int f_create(void *c, const char *path, unsigned long long mib, char *err, size_t n) { (void)c; (void)mib; if (hit("create", err, n)) return -1; ev("create", ""); wfile(path, "img"); return 0; }
static int f_size(void *c, const char *t, unsigned long long *mib, char *err, size_t n) { (void)c; (void)t; if (hit("size", err, n)) return -1; *mib = 4096; return 0; }
static int f_part(void *c, const char *dev, const char *const *w, int nw, int exec, const char *confirm, int wipe, char *out, size_t os, char *err, size_t n)
{
    char t[200] = "";

    (void)c; (void)dev; (void)confirm; (void)os;
    for (int i = 0; i < nw; i++) { strncat(t, w[i], sizeof(t) - strlen(t) - 2); strncat(t, " ", sizeof(t) - strlen(t) - 1); }
    if (hit(exec ? "partition-exec" : "partition-dry", err, n)) return -1;
    ev(exec ? "partition-exec" : "partition-dry", "");
    ev(wipe ? "wipe" : "nowipe", "");
    ev(t, "");
    out[0] = '\0';
    if (exec) g_exec_seen = 1;
    return 0;
}
static int f_attach(void *c, const char *t, char *dev, size_t ds, int *att, char *err, size_t n) { (void)c; (void)t; if (hit("attach", err, n)) return -1; snprintf(dev, ds, "/dev/loop9"); *att = 1; ev("attach", ""); return 0; }
static int f_detach(void *c, const char *dev) { (void)c; ev("detach:%s", dev); return 0; }
static int f_mkfs(void *c, const char *kind, const char *dev, const char *label, const char *confirm, int wipe, char *err, size_t n)
{
    (void)c; (void)label; (void)wipe;
    if (strcmp(confirm, dev) != 0) { snprintf(err, n, "confirm must equal the device"); return -1; }
    if (hit("mkfs", err, n)) return -1;
    ev("mkfs:%s", kind);
    return 0;
}
static int f_ident(void *c, const char *dev, StorageFs *fs, char *err, size_t n)
{
    (void)c; (void)err; (void)n;
    memset(fs, 0, sizeof(*fs));
    snprintf(fs->uuid, sizeof(fs->uuid), "aaaaaaaa-0000-0000-0000-00000000000%c", dev[strlen(dev) - 1]);
    return 0;
}
static int f_mount(void *c, const char *dev, const char *fst, const char *dir, char *err, size_t n) { (void)c; (void)dir; if (hit("mount", err, n)) return -1; ev("mount:%s", dev); (void)fst; return 0; }
static int f_umount(void *c, const char *dir, char *err, size_t n) { (void)c; (void)err; (void)n; ev("umount:%s", strrchr(dir, '/') + 1); return 0; }
static int f_copy(void *c, const char *src, const char *dir, char *err, size_t n)
{
    char p[600];

    (void)c; (void)src;
    if (hit("copy", err, n)) return -1;
    snprintf(p, sizeof(p), "%s/etc/aether", dir);
    mkp(p);
    ev("copy", "");
    return 0;
}
static int f_boot(void *c, BootFirmware fw, const char *disk, const char *mnt, char *err, size_t n)
{
    (void)c; (void)mnt; (void)disk;
    if (hit("bootloader", err, n)) return -1;
    ev(fw == BOOT_FW_BIOS ? "grub:bios" : "grub:uefi", "");
    return 0;
}
static int f_verify(void *c, const char *disk, const InstallPlan *p, const char *mnt, FILE *log, char *err, size_t n)
{
    (void)c; (void)disk; (void)p; (void)mnt; (void)log;
    if (hit("verify", err, n)) return -1;
    ev("verify", "");
    return 0;
}
static int f_mktemp(void *c, char *dir, size_t sz, char *err, size_t n)
{
    (void)c; (void)err; (void)n;
    snprintf(dir, sz, "%s/scratch", root);
    mkp(dir);
    snprintf(g_tmp, sizeof(g_tmp), "%s", dir);
    return 0;
}
static void f_rmdir(void *c, const char *dir) { (void)c; (void)rmdir(dir); }

static void fake_ops(InstallOps *ops)
{
    memset(ops, 0, sizeof(*ops));
    ops->create_image = f_create; ops->target_mib = f_size; ops->partition = f_part; ops->attach = f_attach; ops->detach = f_detach;
    ops->mkfs = f_mkfs; ops->identify = f_ident; ops->mount = f_mount; ops->umount = f_umount; ops->copy_tree = f_copy;
    ops->bootloader = f_boot; ops->verify = f_verify; ops->mktemp_dir = f_mktemp; ops->rmdir_ = f_rmdir;
}

static void reset_run(void)
{
    char cmd[700];

    g_log[0] = '\0'; g_fail = NULL; g_exec_seen = 0;
    snprintf(cmd, sizeof(cmd), "rm -rf '%s/scratch'", root);
    if (system(cmd) != 0) exit(2);
}

static void run_opts(InstallOpts *o)
{
    good_opts(o);
    snprintf(o->target, sizeof(o->target), "%s/disk.img", root);
    snprintf(o->rootfs, sizeof(o->rootfs), "%s/rootfs", root);
    snprintf(o->kernel, sizeof(o->kernel), "%s/vmlinuz", root);
    snprintf(o->initramfs, sizeof(o->initramfs), "%s/initramfs.img", root);
}

static void test_executor(void)
{
    InstallOps ops;
    InstallOpts o;
    char err[400];
    FILE *log = fopen("/dev/null", "w");
    char *t;
    char path[700];
    int rc;

    mkp(P("/rootfs/usr/bin")); mkp(P("/rootfs/etc/aether"));
    wfile(P("/rootfs/usr/bin/aether"), "x");
    wfile(P("/rootfs/etc/aether/fstab"), "tmpfs /tmp tmpfs rw,nosuid,nodev 0 0\n");
    wfile(P("/vmlinuz"), "kernel image bytes"); wfile(P("/initramfs.img"), "initramfs bytes");
    wfile(P("/disk.img"), "image");
    fake_ops(&ops);

    reset_run(); run_opts(&o);
    rc = install_run(&ops, &o, log, err, sizeof(err));
    CHECK(rc == 0 && strcmp(g_log, "partition-dry;nowipe;bios-grub esp=256M swap=512M ;") == 0 && !g_exec_seen,
          "dry run: only the partition dry run (storage gates speak) runs; nothing is changed");

    reset_run(); run_opts(&o); o.execute = 1;
    rc = install_run(&ops, &o, log, err, sizeof(err));
    CHECK(rc != 0 && strstr(err, "--confirm") != NULL && strstr(g_log, "mkfs") == NULL && !g_exec_seen, "gate: --execute without --confirm is refused before any change");
    reset_run(); run_opts(&o); o.execute = 1; snprintf(o.confirm, sizeof(o.confirm), "/dev/loop9");
    rc = install_run(&ops, &o, log, err, sizeof(err));
    CHECK(rc != 0 && strstr(err, "exactly as named") != NULL && !g_exec_seen, "gate: --confirm naming another device is refused");

    reset_run(); run_opts(&o); o.execute = 1; snprintf(o.confirm, sizeof(o.confirm), "%s", o.target);
    snprintf(o.serial, sizeof(o.serial), "ttyS0,115200");
    rc = install_run(&ops, &o, log, err, sizeof(err));
    CHECK(rc == 0, "execute: the full sequence succeeds with fake operations");
    CHECK(strstr(g_log, "partition-exec;nowipe;bios-grub esp=256M swap=512M ;attach;mkfs:esp;mkfs:swap;mkfs:ext4;mount:/dev/loop9p4;mount:/dev/loop9p2;copy;grub:bios;grub:uefi;umount:efi;umount:mnt;verify;detach:/dev/loop9;") != NULL,
          "execute: order is partition, attach, mkfs x3, mount root then ESP, copy, bootloaders, umount ESP then root, verify, detach");
    CHECK(strstr(g_log, "umount:efi;umount:mnt;verify") != NULL, "execute: everything is unmounted BEFORE the independent verification reads the disk");
    snprintf(path, sizeof(path), "%s/mnt/etc/aether/fstab", g_tmp);
    t = slurp(path);
    CHECK(t && strstr(t, "UUID=aaaaaaaa-0000-0000-0000-000000000004 / ext4 rw,noatime 0 1") != NULL && strstr(t, "tmpfs /tmp tmpfs") != NULL &&
          strstr(t, "UUID=aaaaaaaa-0000-0000-0000-000000000003 none swap sw 0 0") != NULL, "execute: fstab on the target has UUID entries (from identify) and the rootfs's tmpfs line");
    snprintf(path, sizeof(path), "%s/mnt/etc/aether/bootloader.conf", g_tmp);
    t = slurp(path);
    CHECK(t && strstr(t, "ROOT=UUID=aaaaaaaa-0000-0000-0000-000000000004") != NULL && strstr(t, "SERIAL=ttyS0,115200") != NULL &&
          strstr(t, "CMDLINE=console=ttyS0,115200") != NULL && strstr(t, "KERNEL=/boot/aether/vmlinuz-") != NULL, "execute: bootloader.conf has root=UUID of the new root, the serial console and the kernel");
    snprintf(path, sizeof(path), "%s/mnt/boot/grub/grub.cfg", g_tmp);
    t = slurp(path);
    CHECK(t && strstr(t, "search --no-floppy --fs-uuid --set=root aaaaaaaa-0000-0000-0000-000000000004") != NULL && strstr(t, "--id aether-rescue") != NULL &&
          strstr(t, "--id aether-readonly") != NULL, "execute: grub.cfg exists, finds the root by UUID, and has the rescue and read-only entries");
    snprintf(path, sizeof(path), "%s/mnt/boot/efi", g_tmp);
    CHECK(access(path, F_OK) == 0, "execute: the ESP mount point was created");

    reset_run(); run_opts(&o); o.execute = 1; o.wipe = 1; o.want_uefi = 0; snprintf(o.confirm, sizeof(o.confirm), "%s", o.target);
    install_run(&ops, &o, log, err, sizeof(err));
    CHECK(strstr(g_log, "partition-exec;wipe;bios-grub swap=512M ;") != NULL && strstr(g_log, "grub:uefi") == NULL && strstr(g_log, "mkfs:esp") == NULL, "execute: --wipe-existing is passed through; BIOS-only makes no ESP and no UEFI loader");

    {   /* failure at every step still detaches and unmounts */
        static const char *const steps[] = { "partition-exec", "attach", "mkfs", "mount", "copy", "bootloader", "verify" };

        for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
            char name[120];

            reset_run(); run_opts(&o); o.execute = 1; snprintf(o.confirm, sizeof(o.confirm), "%s", o.target);
            g_fail = steps[i];
            rc = install_run(&ops, &o, log, err, sizeof(err));
            snprintf(name, sizeof(name), "failure at %s: reported, and any attached loop device is detached", steps[i]);
            CHECK(rc != 0 && strstr(err, steps[i]) != NULL && (i <= 1 || strstr(g_log, "detach:/dev/loop9") != NULL), name);
            if (strcmp(steps[i], "copy") == 0 || strcmp(steps[i], "bootloader") == 0) {
                snprintf(name, sizeof(name), "failure at %s: every mounted filesystem is unmounted", steps[i]);
                CHECK(strstr(g_log, "umount:efi;umount:mnt;detach:") != NULL, name);
            }
            if (strcmp(steps[i], "verify") != 0) {
                snprintf(name, sizeof(name), "failure at %s: the independent verification does not run on a half-built system", steps[i]);
                CHECK(strstr(g_log, "verify;") == NULL, name);
            }
        }
    }

    reset_run(); run_opts(&o); snprintf(o.target, sizeof(o.target), "%s/missing.img", root);
    CHECK(install_run(&ops, &o, log, err, sizeof(err)) != 0 && strstr(err, "--create-size") != NULL, "gate: a missing image without --create-size is refused");
    o.create_mib = 2048;
    reset_run();
    CHECK(install_run(&ops, &o, log, err, sizeof(err)) == 0 && strstr(g_log, "create") == NULL, "dry run: --create-size does not create the image");
    reset_run(); o.execute = 1; snprintf(o.confirm, sizeof(o.confirm), "%s", o.target);
    CHECK(install_run(&ops, &o, log, err, sizeof(err)) == 0 && strncmp(g_log, "create;", 7) == 0, "execute: --create-size makes the image first");
    reset_run(); run_opts(&o); o.create_mib = 2048;
    CHECK(install_run(&ops, &o, log, err, sizeof(err)) != 0 && strstr(err, "already exists") != NULL, "gate: --create-size on an existing image is refused (never silently re-created)");

    reset_run(); run_opts(&o); snprintf(o.rootfs, sizeof(o.rootfs), "%s/nope", root);
    CHECK(install_run(&ops, &o, log, err, sizeof(err)) != 0 && strstr(err, "rootfs") != NULL, "gate: a missing rootfs is refused");
    reset_run(); run_opts(&o); snprintf(o.rootfs, sizeof(o.rootfs), "%s", P("/rootfs/etc"));
    CHECK(install_run(&ops, &o, log, err, sizeof(err)) != 0 && strstr(err, "does not look like an Aether root") != NULL, "gate: a directory that is not an Aether rootfs is refused");
    reset_run(); run_opts(&o); snprintf(o.kernel, sizeof(o.kernel), "%s/none", root);
    CHECK(install_run(&ops, &o, log, err, sizeof(err)) != 0 && strstr(err, "--kernel") != NULL, "gate: a missing kernel is refused");
    reset_run(); run_opts(&o); g_fail = "size";
    CHECK(install_run(&ops, &o, log, err, sizeof(err)) != 0 && strstr(err, "size") != NULL, "gate: an unreadable target size stops the plan");
    reset_run(); run_opts(&o); g_fail = "partition-dry";
    CHECK(install_run(&ops, &o, log, err, sizeof(err)) != 0 && !g_exec_seen, "dry run: a storage gate refusal (root, mounted, swap, existing data) is surfaced and stops the run");
    fclose(log);
}

int main(void)
{
    if (!mkdtemp(root)) { perror("mkdtemp"); return 2; }
    test_plan();
    test_nodes_and_render();
    test_fstab_cmdline();
    test_witnesses();
    test_executor();
    {
        char cmd[600];

        snprintf(cmd, sizeof(cmd), "rm -rf -- '%s'", root);
        if (system(cmd) != 0) fprintf(stderr, "cleanup failed\n");
    }
    printf("\nINSTALL: %d checks, %d failure(s)\n", checks, failures);
    if (failures) { printf("%d FAILURE(S)\n", failures); return 1; }
    puts("ALL PASSED (0 failures)");
    return 0;
}
