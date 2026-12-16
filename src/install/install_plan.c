/* install_plan.c - pure planning for `aether install`: option validation, partition layout, fstab, command line, witness parsers. */
#define _GNU_SOURCE
#include "install.h"
#include "../ipc/aperm.h"

#include <ctype.h>
#include <stdarg.h>
#include <string.h>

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

void install_opts_defaults(InstallOpts *o)
{
    memset(o, 0, sizeof(*o));
}

static int valid_target(const char *t)
{
    if (strncmp(t, "/dev/", 5) == 0)
        return aperm_valid_devname(t + 5);
    return aperm_valid_abs_path(t, 255) && strncmp(t, "/proc/", 6) != 0 && strncmp(t, "/sys/", 5) != 0;
}

static int check_inputs(const InstallOpts *o, char *err, size_t errsz)
{
    char tmp[BOOT_CMDLINE_MAX + 1];

    if (!o->target[0]) { errf(err, errsz, "no target named: say exactly which image file or /dev/NAME to install to"); return -1; }
    if (!valid_target(o->target)) { errf(err, errsz, "target must be /dev/NAME or an absolute image-file path"); return -1; }
    if (!o->want_bios && !o->want_uefi) { errf(err, errsz, "choose the firmware: --firmware bios, uefi or both"); return -1; }
    if (!aperm_valid_abs_path(o->rootfs, PATH_MAX - 1)) { errf(err, errsz, "--rootfs must be an absolute path"); return -1; }
    if (!aperm_valid_abs_path(o->kernel, PATH_MAX - 1)) { errf(err, errsz, "--kernel must be an absolute path"); return -1; }
    if (!aperm_valid_abs_path(o->initramfs, PATH_MAX - 1)) { errf(err, errsz, "--initramfs must be an absolute path"); return -1; }
    if (o->serial[0] && !boot_valid_serial(o->serial)) { errf(err, errsz, "serial must be ttyS<0-3>,<speed>"); return -1; }
    if (o->cmdline[0] && boot_cmdline_normalize(o->cmdline, tmp, sizeof(tmp), err, errsz) != 0) return -1;
    if (o->esp_mib && (o->esp_mib < 100 || o->esp_mib > 4096)) { errf(err, errsz, "the ESP must be between 100 and 4096 MiB"); return -1; }
    if (o->swap_mib && (o->swap_mib < 64 || o->swap_mib > 262144)) { errf(err, errsz, "swap must be 0 (none) or between 64 MiB and 256 GiB"); return -1; }
    if (o->home_mib && o->home_mib < 64) { errf(err, errsz, "the /home partition must be at least 64 MiB"); return -1; }
    return 0;
}

static void add(InstallPlan *p, InstallPartKind k, const char *label, const char *guid, const char *mkfs, const char *fsname,
                const char *mnt, unsigned long long mib)
{
    InstallPart *q = &p->part[p->n];

    memset(q, 0, sizeof(*q));
    q->kind = k; q->number = p->n + 1; q->label = label; q->guid = guid; q->mkfs = mkfs; q->fsname = fsname; q->mountpoint = mnt; q->mib = mib;
    p->n++;
}

int install_plan(const InstallOpts *o, unsigned long long disk_mib, InstallPlan *p, char *err, size_t errsz)
{
    unsigned long long used = 0, swap = o->swap_set ? o->swap_mib : INSTALL_DEFAULT_SWAP_MIB, esp = o->esp_mib ? o->esp_mib : INSTALL_DEFAULT_ESP_MIB;

    memset(p, 0, sizeof(*p));
    if (check_inputs(o, err, errsz) != 0)
        return -1;
    if (o->want_bios) { add(p, IP_BIOS, "BIOS boot (bios_grub)", STORAGE_GUID_BIOSGRUB, NULL, NULL, NULL, INSTALL_BIOS_MIB); used += INSTALL_BIOS_MIB; }
    if (o->want_uefi) { add(p, IP_ESP, "EFI system partition", STORAGE_GUID_ESP, "esp", "AETHER-ESP", "/boot/efi", esp); used += esp; }
    if (swap)         { add(p, IP_SWAP, "Linux swap", STORAGE_GUID_SWAP, "swap", "aether-swap", "none", swap); used += swap; }
    add(p, IP_ROOT, "Linux root (ext4)", STORAGE_GUID_LINUX, "ext4", "aether-root", "/", 0);
    if (o->home_mib)  { add(p, IP_HOME, "Linux /home (ext4)", STORAGE_GUID_LINUX, "ext4", "aether-home", "/home", o->home_mib); used += o->home_mib; }
    if (disk_mib == 0) {
        if (o->home_mib) { errf(err, errsz, "a separate /home needs a known disk size (give --create-size for a new image)"); return -1; }
        return 0;
    }
    if (disk_mib < 3 + used + INSTALL_MIN_ROOT_MIB) {
        errf(err, errsz, "the target is %llu MiB: the layout needs %llu MiB plus at least %d MiB for the root filesystem", disk_mib, used + 3, INSTALL_MIN_ROOT_MIB);
        return -1;
    }
    p->root_mib = disk_mib - 2 - used;
    if (o->home_mib) {
        for (int i = 0; i < p->n; i++)
            if (p->part[i].kind == IP_ROOT) p->part[i].mib = p->root_mib;
    }
    return 0;
}

const InstallPart *install_find(const InstallPlan *p, InstallPartKind k)
{
    for (int i = 0; i < p->n; i++)
        if (p->part[i].kind == k)
            return &p->part[i];
    return NULL;
}

int install_partition_words(const InstallPlan *p, char words[][24], int max)
{
    int n = 0;

    for (int i = 0; i < p->n && n < max; i++) {
        const InstallPart *q = &p->part[i];

        switch (q->kind) {
        case IP_BIOS: snprintf(words[n++], 24, "bios-grub"); break;
        case IP_ESP:  snprintf(words[n++], 24, "esp=%lluM", q->mib); break;
        case IP_SWAP: snprintf(words[n++], 24, "swap=%lluM", q->mib); break;
        case IP_HOME: snprintf(words[n++], 24, "home=%lluM", q->mib); break;
        case IP_ROOT: break;                        /* the rest (or what is left after home) */
        }
    }
    return n;
}

int install_part_node(const char *disk, int number, char *out, size_t sz)
{
    size_t n = strlen(disk);
    int w;

    if (n == 0 || number < 1)
        return -1;
    w = snprintf(out, sz, "%s%s%d", disk, isdigit((unsigned char)disk[n - 1]) ? "p" : "", number);
    return w > 0 && (size_t)w < sz ? 0 : -1;
}

void install_render_plan(const InstallOpts *o, const InstallPlan *p, FILE *out)
{
    fprintf(out, "install to %s (%s), firmware:%s%s\n", o->target, strncmp(o->target, "/dev/", 5) == 0 ? "block device" : "image file",
            o->want_bios ? " BIOS" : "", o->want_uefi ? " UEFI" : "");
    for (int i = 0; i < p->n; i++) {
        const InstallPart *q = &p->part[i];
        unsigned long long mib = q->mib ? q->mib : p->root_mib;

        if (mib) fprintf(out, "  %d  %-24s %6llu MiB  %s\n", q->number, q->label, mib, q->mountpoint ? q->mountpoint : "");
        else     fprintf(out, "  %d  %-24s   rest      %s\n", q->number, q->label, q->mountpoint ? q->mountpoint : "");
    }
    fprintf(out, "  rootfs %s, kernel %s, initramfs %s\n", o->rootfs, o->kernel, o->initramfs);
}

/* --------------------------------------------------------------------------------------------------- fstab + cmdline */

static int append(char *out, size_t sz, size_t *at, const char *fmt, const char *a, const char *b)
{
    int n = snprintf(out + *at, sz - *at, fmt, a, b);

    if (n < 0 || (size_t)n >= sz - *at)
        return -1;
    *at += (size_t)n;
    return 0;
}

int install_render_fstab(const char *base, const InstallPlan *p, char *out, size_t outsz, char *err, size_t errsz)
{
    static const struct { InstallPartKind k; const char *fmt; } ent[] = {
        { IP_ROOT, "UUID=%s / ext4 rw,noatime 0 1\n" }, { IP_ESP, "UUID=%s /boot/efi vfat noatime,nofail 0 2\n" },
        { IP_HOME, "UUID=%s /home ext4 noatime 0 2\n" }, { IP_SWAP, "UUID=%s none swap sw 0 0\n" } };
    size_t at = 0;
    char line[512];
    const char *s = base ? base : "";

    out[0] = '\0';
    if (append(out, outsz, &at, "# /etc/aether/fstab - written by `aether install`.\n# SOURCE TARGET TYPE [OPTIONS [DUMP [PASS]]]%s%s\n", "", "") != 0)
        goto big;
    while (*s) {
        size_t len = strcspn(s, "\n"), k = 0;
        char tok[96];

        if (len >= sizeof(line)) { errf(err, errsz, "a line of the base fstab is too long"); return -1; }
        memcpy(line, s, len);
        line[len] = '\0';
        while (line[k] == ' ' || line[k] == '\t') k++;
        if (line[k] && line[k] != '#') {
            size_t t = 0;

            while (line[k + t] && line[k + t] != ' ' && line[k + t] != '\t' && t < sizeof(tok) - 1) { tok[t] = line[k + t]; t++; }
            tok[t] = '\0';
            if (!storage_fstab_is_block_source(tok) && append(out, outsz, &at, "%s\n%s", line + k, "") != 0)
                goto big;
        }
        s += len;
        if (*s == '\n') s++;
    }
    for (size_t i = 0; i < sizeof(ent) / sizeof(ent[0]); i++) {
        const InstallPart *q = install_find(p, ent[i].k);

        if (!q)
            continue;
        if (!q->uuid[0]) { errf(err, errsz, "partition %d has no UUID yet", q->number); return -1; }
        if (append(out, outsz, &at, ent[i].fmt, q->uuid, "") != 0)
            goto big;
    }
    return (int)at;
big:
    errf(err, errsz, "fstab too large");
    return -1;
}

int install_cmdline(const InstallOpts *o, char *out, size_t outsz, char *err, size_t errsz)
{
    char con[48];

    out[0] = '\0';
    if (o->cmdline[0] && boot_cmdline_normalize(o->cmdline, out, outsz, err, errsz) != 0)
        return -1;
    if (o->serial[0]) {
        snprintf(con, sizeof(con), "console=%s", o->serial);
        if (boot_cmdline_add(out, outsz, con, err, errsz) != 0)
            return -1;
    }
    return 0;
}

/* ----------------------------------------------------------------------------------------------------- witnesses */

static const char *lower_guid_in(const char *line, const char *guid)
{
    static char buf[1024];
    size_t i = 0;

    for (; line[i] && i < sizeof(buf) - 1; i++)
        buf[i] = (char)tolower((unsigned char)line[i]);
    buf[i] = '\0';
    return strstr(buf, guid);
}

int install_check_sfdisk(const char *dump, const InstallPlan *p, char *err, size_t errsz)
{
    int found = 0;
    char copy[8192], *save = NULL, *line;

    if (!dump) { errf(err, errsz, "no sfdisk output"); return -1; }
    if (strlen(dump) >= sizeof(copy)) { errf(err, errsz, "sfdisk -d output too large"); return -1; }
    snprintf(copy, sizeof(copy), "%s", dump);
    if (!strstr(dump, "label: gpt")) { errf(err, errsz, "sfdisk -d does not report a GPT label"); return -1; }
    for (line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
        if (line[strspn(line, " \t")] != '#' && strstr(line, "start=") && strstr(line, "type="))
            found++;
    if (found != p->n) { errf(err, errsz, "sfdisk -d lists %d partitions, the plan has %d", found, p->n); return -1; }
    snprintf(copy, sizeof(copy), "%s", dump);
    for (int i = 0; i < p->n; i++) {
        int seen = 0;

        save = NULL;
        for (line = strtok_r(i ? copy : copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            if (line[strspn(line, " \t")] == '#' || !strstr(line, "start=") || !strstr(line, "type="))
                continue;
            if (++seen == p->part[i].number) {
                if (!lower_guid_in(line, p->part[i].guid)) {
                    errf(err, errsz, "sfdisk -d: partition %d does not have type %s", p->part[i].number, p->part[i].guid);
                    return -1;
                }
                break;
            }
        }
        snprintf(copy, sizeof(copy), "%s", dump);
    }
    return 0;
}

int install_check_dumpe2fs(const char *text, const char *uuid, char *err, size_t errsz)
{
    char want[96];
    const char *u = strstr(text, "Filesystem UUID:");

    snprintf(want, sizeof(want), "%s", uuid);
    if (!u) { errf(err, errsz, "dumpe2fs: no Filesystem UUID line"); return -1; }
    u += strlen("Filesystem UUID:");
    while (*u == ' ' || *u == '\t') u++;
    if (strncmp(u, want, strlen(want)) != 0) { errf(err, errsz, "dumpe2fs: UUID differs from the one in fstab"); return -1; }
    {
        const char *st = strstr(text, "Filesystem state:");

        if (st) {
            st += strlen("Filesystem state:");
            st += strspn(st, " \t");
        }
        /* the state must BE "clean": "not clean" contains the word too */
        if (!st || strncmp(st, "clean", 5) != 0 || (st[5] != '\n' && st[5] != '\0' && st[5] != '\r' && st[5] != ' ')) {
            errf(err, errsz, "dumpe2fs: the filesystem is not marked clean");
            return -1;
        }
    }
    return 0;
}

int install_check_blkid(const char *text, const char *uuid, const char *type, char *err, size_t errsz)
{
    char a[96], b[64];

    snprintf(a, sizeof(a), "UUID=\"%s\"", uuid);
    snprintf(b, sizeof(b), "TYPE=\"%s\"", type);
    if (!strstr(text, a)) { errf(err, errsz, "blkid does not report UUID %s", uuid); return -1; }
    if (!strstr(text, b)) { errf(err, errsz, "blkid does not report TYPE %s", type); return -1; }
    return 0;
}
