/* partition.c - GPT partitioning and mkfs wrappers (Phase 1, P1.4). Wrappers only: sfdisk, mke2fs, mkswap and mkfs.fat
 * (upstream, pinned) do the work; nothing here writes a partition table or a filesystem itself.
 *
 * Safety gates, ALL of which every operation passes, in this order:
 *   1. Named explicitly: exactly one device, spelled out (/dev/NAME known to sysfs, or an absolute image-file path).
 *      No default, no wildcard, no "all", no "the largest disk".
 *   2. Never the root device, never anything mounted (the device itself, its partitions, or a loop device backing an
 *      image file), never active swap, never a read-only device.
 *   3. DRY RUN is the default. Executing needs BOTH the word `execute` and `confirm=<the device exactly as named>`.
 *   4. Existing data (a filesystem, GPT or MBR signature) additionally needs `wipe-existing`; the dry run lists it.
 *   5. After running, the result is verified with code independent of the tool that wrote it. */
#define _GNU_SOURCE
#include "storage_priv.h"
#include "../ipc/aperm.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    char dev[256];             /* as named by the caller */
    char node[PATH_MAX];       /* root-joined path that is opened */
    int  is_image;
    int  is_partition;
    unsigned long long bytes;
    char name[40];             /* sysfs name (block devices) */
} Target;

#define FAM_MAX 160
typedef struct { char n[FAM_MAX][40]; int cnt; } Family;

static void fam_add(Family *f, const char *name)
{
    for (int i = 0; i < f->cnt; i++)
        if (strcmp(f->n[i], name) == 0)
            return;
    if (f->cnt < FAM_MAX)
        stp_scpy(f->n[f->cnt++], sizeof(f->n[0]), name);
}

static int fam_has(const Family *f, const char *name)
{
    for (int i = 0; i < f->cnt; i++)
        if (strcmp(f->n[i], name) == 0)
            return 1;
    return 0;
}

static void fam_with_children(const StorageBlk *b, int nb, const char *name, Family *f)
{
    fam_add(f, name);
    for (int i = 0; i < nb; i++)
        if (b[i].part && strcmp(b[i].parent, name) == 0)
            fam_add(f, b[i].name);
}

/* The device name behind a mount entry: sysfs by major:minor when available ("/dev/root" is not a name), else the source. */
static void mount_dev_name(const Storage *st, const StorageMountEnt *m, char *out, size_t sz)
{
    char rel[96], p[PATH_MAX], link[PATH_MAX];
    ssize_t n;
    const char *slash;

    out[0] = '\0';
    if (strncmp(m->source, "/dev/", 5) == 0)
        stp_scpy(out, sz, m->source + 5);
    if (m->majmin[0] && strncmp(m->majmin, "0:", 2) != 0) {
        snprintf(rel, sizeof(rel), "/sys/dev/block/%s", m->majmin);
        if (stp_pj(p, sizeof(p), st, rel) == 0 && (n = readlink(p, link, sizeof(link) - 1)) > 0) {
            link[n] = '\0';
            slash = strrchr(link, '/');
            stp_scpy(out, sz, slash ? slash + 1 : link);
        }
    }
}

static int read_line_file(const Storage *st, const char *rel, char *buf, size_t sz)
{
    char p[PATH_MAX];

    if (stp_pj(p, sizeof(p), st, rel) < 0 || stp_read_small(p, buf, sz) < 0)
        return -1;
    buf[strcspn(buf, "\n")] = '\0';
    return 0;
}

/* Loop devices whose backing file is this image (so an image that is loop-mounted is treated as mounted). */
static void loops_backing(const Storage *st, const char *image, const StorageBlk *b, int nb, Family *f)
{
    char (*names)[40] = malloc((size_t)STP_MAX_BLK * 40), base[PATH_MAX], rp_img[PATH_MAX];
    int n;

    if (!names || stp_pj(base, sizeof(base), st, "/sys/block") < 0) { free(names); return; }
    if (!realpath(image, rp_img)) stp_scpy(rp_img, sizeof(rp_img), image);
    n = stp_list_dir(base, names, STP_MAX_BLK);
    for (int i = 0; i < n; i++) {
        char rel[160], line[PATH_MAX], rp[PATH_MAX];

        if (strncmp(names[i], "loop", 4) != 0) continue;
        snprintf(rel, sizeof(rel), "/sys/block/%s/loop/backing_file", names[i]);
        if (read_line_file(st, rel, line, sizeof(line)) < 0) continue;
        if (strcmp(line, image) == 0 || (realpath(line, rp) && strcmp(rp, rp_img) == 0))
            fam_with_children(b, nb, names[i], f);
    }
    free(names);
}

/* Gates 1 and 2. 0 = the target may be modified; -1 = refused, err says why. */
static int target_check(Storage *st, const char *devarg, Target *t, char *err, size_t errsz)
{
    StorageBlk *b = NULL;
    StorageMountEnt *m = NULL;
    Family fam, rootfam;
    char swaps[4096], rel[96];
    struct stat sb;
    int nb = 0, nm, rc = -1;

    memset(t, 0, sizeof(*t));
    memset(&fam, 0, sizeof(fam));
    memset(&rootfam, 0, sizeof(rootfam));
    if (!devarg || !*devarg) {
        stp_errf(err, errsz, "no device named: partition and format operations never pick a device themselves");
        return -1;
    }
    if (strlen(devarg) >= sizeof(t->dev)) {
        stp_errf(err, errsz, "device name too long");
        return -1;
    }
    stp_scpy(t->dev, sizeof(t->dev), devarg);
    b = malloc(sizeof(*b) * STP_MAX_BLK);
    if (!b) { stp_errf(err, errsz, "out of memory"); return -1; }
    nb = stp_scan_blk(st, b, STP_MAX_BLK);

    if (strncmp(devarg, "/dev/", 5) == 0) {
        const char *name = devarg + 5;
        int idx = -1;

        if (!aperm_valid_devname(name)) { stp_errf(err, errsz, "invalid device name"); goto out; }
        for (int i = 0; i < nb; i++)
            if (strcmp(b[i].name, name) == 0) idx = i;
        if (idx < 0) { stp_errf(err, errsz, "%s is not a known block device (not in /sys/block)", devarg); goto out; }
        if (stp_pj(t->node, sizeof(t->node), st, devarg) < 0 || stat(t->node, &sb) != 0) {
            stp_errf(err, errsz, "%s has no device node", devarg); goto out;
        }
        if (!S_ISBLK(sb.st_mode) && !(st->root[0] && S_ISREG(sb.st_mode))) {
            stp_errf(err, errsz, "%s is not a block device", devarg); goto out;
        }
        if (b[idx].ro) { stp_errf(err, errsz, "refusing: %s is read-only", devarg); goto out; }
        t->bytes = b[idx].size;
        t->is_partition = b[idx].part;
        stp_scpy(t->name, sizeof(t->name), name);
        fam_with_children(b, nb, name, &fam);
    } else {
        if (!aperm_valid_abs_path(devarg, 255)) {
            stp_errf(err, errsz, "not a /dev/NAME device or an absolute image-file path");
            goto out;
        }
        if (strncmp(devarg, "/dev/", 5) == 0 || strncmp(devarg, "/proc/", 6) == 0 || strncmp(devarg, "/sys/", 5) == 0) {
            stp_errf(err, errsz, "refusing: %s is not an image file", devarg); goto out;
        }
        if (stp_pj(t->node, sizeof(t->node), st, devarg) < 0 || lstat(t->node, &sb) != 0) {
            stp_errf(err, errsz, "%s: %s", devarg, strerror(errno)); goto out;
        }
        if (!S_ISREG(sb.st_mode)) {
            stp_errf(err, errsz, "refusing: %s is not a regular file (symbolic links and special files are not accepted)", devarg);
            goto out;
        }
        t->is_image = 1;
        t->bytes = (unsigned long long)sb.st_size;
        loops_backing(st, t->node, b, nb, &fam);
    }

    /* root device(s): whatever backs "/" */
    nm = stp_read_mounts(st, &m);
    if (nm < 0) { stp_errf(err, errsz, "cannot read the mount table; refusing"); goto out; }
    for (int i = 0; i < nm; i++) {
        char nmz[40];

        mount_dev_name(st, &m[i], nmz, sizeof(nmz));
        if (!nmz[0]) continue;
        if (strcmp(m[i].target, "/") == 0)
            fam_with_children(b, nb, nmz, &rootfam);
    }
    for (int i = 0; i < nm; i++) {
        char nmz[40];

        mount_dev_name(st, &m[i], nmz, sizeof(nmz));
        if (nmz[0] && strcmp(m[i].target, "/") == 0 && fam_has(&fam, nmz)) {
            stp_errf(err, errsz, "refusing: %s holds the root filesystem", devarg); goto out;
        }
    }
    for (int i = 0; i < nm; i++) {
        char nmz[40];

        mount_dev_name(st, &m[i], nmz, sizeof(nmz));
        if (nmz[0] && fam_has(&fam, nmz)) {
            stp_errf(err, errsz, "refusing: %s (%s) is mounted at %s", devarg, nmz, m[i].target); goto out;
        }
    }
    /* a disk that is the parent of the root partition */
    for (int i = 0; i < rootfam.cnt; i++)
        if (fam_has(&fam, rootfam.n[i])) { stp_errf(err, errsz, "refusing: %s holds the root filesystem", devarg); goto out; }
    /* active swap */
    snprintf(rel, sizeof(rel), "/proc/swaps");
    {
        char p[PATH_MAX], *txt, *line, *save = NULL;

        if (stp_pj(p, sizeof(p), st, rel) == 0 && (txt = stp_slurp(p, sizeof(swaps)))) {
            for (line = strtok_r(txt, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
                char path[256];

                if (sscanf(line, "%255s", path) != 1 || strncmp(path, "/dev/", 5) != 0) continue;
                if (fam_has(&fam, path + 5)) {
                    stp_errf(err, errsz, "refusing: %s is in use as swap", devarg);
                    free(txt);
                    goto out;
                }
            }
            free(txt);
        }
    }
    if (t->bytes < (4ULL << 20)) { stp_errf(err, errsz, "%s is smaller than 4 MiB", devarg); goto out; }
    rc = 0;
out:
    free(b);
    free(m);
    return rc;
}

/* What would be destroyed. Returns 1 and fills what[] when something recognisable is there. */
static int existing_data(const Target *t, char *what, size_t sz)
{
    StorageFs fs;
    StorageGpt *g = malloc(sizeof(*g));
    unsigned char mbr[512];
    char e[160];
    int fd, found = 0, grc;

    what[0] = '\0';
    if (!g) return 0;
    grc = storage_gpt_read(t->node, g, e, sizeof(e));
    if (grc == 0) {
        snprintf(what, sz, "a GPT partition table with %d partition%s", g->nparts, g->nparts == 1 ? "" : "s");
        found = 1;
    } else if (grc < 0 && (!t->is_partition || !g->signature)) {
        snprintf(what, sz, "a damaged GPT partition table");
        found = 1;
    }
    free(g);
    if (!found && storage_identify(t->node, &fs, e, sizeof(e)) == 0 && strcmp(fs.fstype, "unknown") != 0) {
        snprintf(what, sz, "a %s filesystem", fs.fstype);
        found = 1;
    }
    if (!found && (fd = open(t->node, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) >= 0) {
        if (pread(fd, mbr, sizeof(mbr), 0) == (ssize_t)sizeof(mbr) && mbr[510] == 0x55 && mbr[511] == 0xAA) {
            for (int i = 446; i < 510; i++)
                if (mbr[i]) { snprintf(what, sz, "an MBR partition table"); found = 1; break; }
        }
        close(fd);
    }
    return found;
}

/* "512M", "2G", "512MiB", "2GiB". 0 and MiB, or -1. */
static int parse_size_mib(const char *s, unsigned long long *mib)
{
    char *end;
    unsigned long long v;

    if (!isdigit((unsigned char)s[0]) || strlen(s) > 12) return -1;
    errno = 0;
    v = strtoull(s, &end, 10);
    if (errno || v == 0) return -1;
    if (strcmp(end, "M") == 0 || strcmp(end, "MiB") == 0) { *mib = v; return 0; }
    if (strcmp(end, "G") == 0 || strcmp(end, "GiB") == 0) { if (v > 1048576) return -1; *mib = v * 1024; return 0; }
    return -1;
}

typedef struct {
    int execute, wipe;
    char confirm[256];
    char label[40];
    unsigned long long esp_mib, swap_mib, home_mib;
    int bios_grub;
    char dev[256], kind[8];
} Opts;

static int parse_opts(char **argv, int argc, int first, Opts *o, int partition, char *err, size_t errsz)
{
    for (int i = first; i < argc; i++) {
        const char *a = argv[i];

        if (strcmp(a, "execute") == 0) o->execute = 1;
        else if (strcmp(a, "wipe-existing") == 0) o->wipe = 1;
        else if (strncmp(a, "confirm=", 8) == 0) {
            if (strlen(a + 8) >= sizeof(o->confirm)) { stp_errf(err, errsz, "confirm= too long"); return -1; }
            stp_scpy(o->confirm, sizeof(o->confirm), a + 8);
        } else if (!partition && strncmp(a, "label=", 6) == 0) {
            if (strlen(a + 6) >= sizeof(o->label)) { stp_errf(err, errsz, "label too long"); return -1; }
            stp_scpy(o->label, sizeof(o->label), a + 6);
        } else if (partition && strncmp(a, "esp=", 4) == 0) {
            if (parse_size_mib(a + 4, &o->esp_mib) < 0 || o->esp_mib < 100 || o->esp_mib > 4096) {
                stp_errf(err, errsz, "esp= must be a size like 512M between 100M and 4G"); return -1;
            }
        } else if (partition && strcmp(a, "bios-grub") == 0) {
            o->bios_grub = 1;
        } else if (partition && strncmp(a, "home=", 5) == 0) {
            if (parse_size_mib(a + 5, &o->home_mib) < 0 || o->home_mib < 64) {
                stp_errf(err, errsz, "home= must be a size like 20G (at least 64M)"); return -1;
            }
        } else if (partition && strncmp(a, "swap=", 5) == 0) {
            if (parse_size_mib(a + 5, &o->swap_mib) < 0 || o->swap_mib < 64 || o->swap_mib > 262144) {
                stp_errf(err, errsz, "swap= must be a size like 2G between 64M and 256G"); return -1;
            }
        } else {
            stp_errf(err, errsz, "unknown option '%.30s'", a);
            return -1;
        }
    }
    return 0;
}

static int valid_label(const char *l, size_t max, int fat)
{
    size_t n = strlen(l);

    if (n == 0 || n > max) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)l[i];

        if (fat ? !((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_')
                : !(isalnum(c) || c == '-' || c == '_' || c == '.'))
            return 0;
    }
    return 1;
}

/* Gate 3 + 4. Returns 0 to proceed, else the reply code (message set). */
static int gates_for_execute(const Opts *o, int has_data, const char *what, AipcReply *r)
{
    if (!o->execute)
        return -1;                       /* dry run: not an error */
    if (strcmp(o->confirm, o->dev) != 0)
        return aipc_fail(r, AIPC_E_DENIED, "refusing to execute: add confirm=%s (the device exactly as named) to confirm", o->dev);
    if (has_data && !o->wipe)
        return aipc_fail(r, AIPC_E_DENIED, "refusing to execute: %s holds %s; add wipe-existing to destroy it", o->dev, what);
    return 0;
}

static void dry_footer(AipcReply *r, const Opts *o, int has_data, const char *what, const char *verb)
{
    aipc_reply_line(r, "DRY RUN: nothing was changed.");
    if (has_data)
        aipc_reply_line(r, "WARNING: %s currently holds %s, which %s would DESTROY.", o->dev, what, verb);
    aipc_reply_line(r, "To execute: repeat the command with execute confirm=%s%s", o->dev, has_data ? " wipe-existing" : "");
}

/* ------------------------------------------------------------------------------------ partition */

#define SECT_PER_MIB 2048ULL

int stp_partition_method(Storage *st, int argc, char **argv, AipcReply *r)
{
    Opts o;
    Target t;
    char err[256], what[100], tool[PATH_MAX], script[1024];
    int has_data, rc, np = 0;
    unsigned long long used_mib = 0, root_mib, total_mib;
    struct { const char *label, *guid, *name; unsigned long long mib; } p[5];
    StorageRunResult rr;
    const char *av[8];
    StorageGpt *g;

    memset(&o, 0, sizeof(o));
    if (argc < 1)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "usage: partition DEVICE [bios-grub] [esp=SIZE] [swap=SIZE] [home=SIZE] [execute confirm=DEVICE] [wipe-existing]");
    stp_scpy(o.dev, sizeof(o.dev), argv[0]);
    if (parse_opts(argv, argc, 1, &o, 1, err, sizeof(err)) < 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "%s", err);
    if (target_check(st, argv[0], &t, err, sizeof(err)) < 0)
        return aipc_fail(r, strstr(err, "no such") || strstr(err, "not a known") ? AIPC_E_NOT_FOUND : AIPC_E_DENIED, "%s", err);
    total_mib = t.bytes >> 20;
    if (total_mib < 3)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "device too small");
    total_mib -= 2;                                  /* GPT primary + backup headers and alignment */
    if (o.bios_grub) { p[np].label = "BIOS boot (bios_grub)"; p[np].guid = STORAGE_GUID_BIOSGRUB; p[np].name = "BIOS boot"; p[np].mib = 1; used_mib += 1; np++; }
    if (o.esp_mib) { p[np].label = "EFI system partition"; p[np].guid = STORAGE_GUID_ESP; p[np].name = "EFI System"; p[np].mib = o.esp_mib; used_mib += o.esp_mib; np++; }
    if (o.swap_mib) { p[np].label = "Linux swap"; p[np].guid = STORAGE_GUID_SWAP; p[np].name = "swap"; p[np].mib = o.swap_mib; used_mib += o.swap_mib; np++; }
    if (used_mib + 64 > total_mib)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "the requested partitions (%llu MiB) leave less than 64 MiB of the %llu MiB for the root partition",
                         used_mib, total_mib);
    if (o.home_mib && used_mib + o.home_mib + 64 > total_mib)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "home (%llu MiB) plus the other partitions leave less than 64 MiB for the root partition", o.home_mib);
    root_mib = total_mib - used_mib - o.home_mib;
    p[np].label = "Linux filesystem"; p[np].guid = STORAGE_GUID_LINUX; p[np].name = "aether-root";
    p[np].mib = o.home_mib ? root_mib : 0;           /* the root takes "the rest" only when it is the last partition */
    np++;
    if (o.home_mib) { p[np].label = "Linux filesystem (/home)"; p[np].guid = STORAGE_GUID_LINUX; p[np].name = "aether-home"; p[np].mib = o.home_mib; np++; }

    has_data = existing_data(&t, what, sizeof(what));
    aipc_reply_line(r, "partition %s (%s, %llu MiB): new GPT with %d partition%s", o.dev, t.is_image ? "image file" : "block device",
                    t.bytes >> 20, np, np == 1 ? "" : "s");
    for (int i = 0; i < np; i++) {
        if (p[i].mib) aipc_reply_line(r, "  %d  %-22s %6llu MiB", i + 1, p[i].label, p[i].mib);
        else          aipc_reply_line(r, "  %d  %-22s %6llu MiB (the rest)", i + 1, p[i].label, root_mib);
    }
    if (stp_find_tool(st, "sfdisk", tool, sizeof(tool)) < 0) {
        aipc_reply_line(r, "WARNING: sfdisk is not installed; executing would fail");
        tool[0] = '\0';
    } else {
        aipc_reply_line(r, "tool: %s (GPT script on stdin; no shell is involved)", tool);
    }
    rc = gates_for_execute(&o, has_data, what, r);
    if (rc == -1) {
        dry_footer(r, &o, has_data, what, "partitioning");
        return 0;
    }
    if (rc != 0)
        return rc;
    if (!tool[0])
        return aipc_fail(r, AIPC_E_FAILED, "sfdisk is not installed");
    {
        size_t len = (size_t)snprintf(script, sizeof(script), "label: gpt\n");

        for (int i = 0; i < np; i++) {
            char guid[40];

            for (size_t k = 0; k <= strlen(p[i].guid) && k < sizeof(guid); k++)
                guid[k] = (char)toupper((unsigned char)p[i].guid[k]);
            guid[sizeof(guid) - 1] = '\0';
            if (p[i].mib)
                len += (size_t)snprintf(script + len, sizeof(script) - len, "size=%lluMiB, type=%s, name=\"%s\"\n", p[i].mib, guid, p[i].name);
            else
                len += (size_t)snprintf(script + len, sizeof(script) - len, "type=%s, name=\"%s\"\n", guid, p[i].name);
        }
    }
    av[0] = tool; av[1] = "--quiet"; av[2] = "--wipe"; av[3] = "always"; av[4] = "--wipe-partitions"; av[5] = "always";
    av[6] = t.node; av[7] = NULL;
    (void)stp_run(st, av, script, 120000, &rr);
    if (rr.spawn_errno || rr.timed_out || rr.exit_code != 0)
        return aipc_fail(r, AIPC_E_FAILED, "sfdisk failed (exit %d%s): %.200s", rr.exit_code, rr.timed_out ? ", timed out" : "", rr.output);
    /* Gate 5: verify with our own GPT reader. */
    g = malloc(sizeof(*g));
    if (!g)
        return aipc_fail(r, AIPC_E_FAILED, "out of memory");
    if (storage_gpt_read(t.node, g, err, sizeof(err)) != 0 || g->nparts != np) {
        int got = g->nparts;

        free(g);
        return aipc_fail(r, AIPC_E_FAILED, "sfdisk reported success but the table does not verify (%s, %d partitions, expected %d)", err[0] ? err : "no GPT", got, np);
    }
    for (int i = 0; i < np; i++) {
        unsigned long long sectors = g->parts[i].last_lba - g->parts[i].first_lba + 1;

        if (strcmp(g->parts[i].type_guid, p[i].guid) != 0 || g->parts[i].first_lba % SECT_PER_MIB != 0 ||
            (p[i].mib && sectors != p[i].mib * SECT_PER_MIB)) {
            free(g);
            return aipc_fail(r, AIPC_E_FAILED, "partition %d does not match the plan after writing", i + 1);
        }
    }
    free(g);
    aipc_reply_line(r, "partitioned %s: GPT written and verified (%d partition%s, 1 MiB aligned, header and entry CRCs valid)", o.dev, np, np == 1 ? "" : "s");
    if (t.is_image)
        aipc_reply_line(r, "note: an image file has no partition device nodes; attach it with a loop device (losetup -P) to format the partitions");
    else
        aipc_reply_line(r, "next: format the partitions with `aether storage mkfs` (they appear as %s1, %s2, ... once the kernel re-reads the table)", o.dev, o.dev);
    return 0;
}

/* ----------------------------------------------------------------------------------------- mkfs */

int stp_mkfs_method(Storage *st, int argc, char **argv, AipcReply *r)
{
    Opts o;
    Target t;
    char err[256], what[100], tool[PATH_MAX], lab[48];
    const char *av[10], *prog, *want_fs;
    int has_data, rc, n = 0;
    StorageRunResult rr;
    StorageFs fs;

    memset(&o, 0, sizeof(o));
    if (argc < 2)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "usage: mkfs ext4|esp|swap DEVICE [label=NAME] [execute confirm=DEVICE] [wipe-existing]");
    stp_scpy(o.kind, sizeof(o.kind), argv[0]);
    stp_scpy(o.dev, sizeof(o.dev), argv[1]);
    if (strcmp(o.kind, "ext4") == 0) { prog = "mke2fs"; want_fs = "ext4"; }
    else if (strcmp(o.kind, "esp") == 0) { prog = "mkfs.fat"; want_fs = "vfat"; }
    else if (strcmp(o.kind, "swap") == 0) { prog = "mkswap"; want_fs = "swap"; }
    else return aipc_fail(r, AIPC_E_INVALID_ARG, "unknown filesystem kind '%.10s' (ext4, esp or swap)", o.kind);
    if (parse_opts(argv, argc, 2, &o, 0, err, sizeof(err)) < 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "%s", err);
    if (!o.label[0])
        stp_scpy(o.label, sizeof(o.label), strcmp(o.kind, "esp") == 0 ? "ESP" : strcmp(o.kind, "swap") == 0 ? "aether-swap" : "aether");
    if (!valid_label(o.label, strcmp(o.kind, "ext4") == 0 ? 16 : strcmp(o.kind, "swap") == 0 ? 15 : 11, strcmp(o.kind, "esp") == 0))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid label for %s (%s)", o.kind,
                         strcmp(o.kind, "esp") == 0 ? "A-Z 0-9 - _, at most 11 characters" : "letters digits - _ ., at most 16 (swap 15) characters");
    if (target_check(st, argv[1], &t, err, sizeof(err)) < 0)
        return aipc_fail(r, strstr(err, "not a known") ? AIPC_E_NOT_FOUND : AIPC_E_DENIED, "%s", err);
    if (strcmp(o.kind, "esp") == 0 && t.bytes < (33ULL << 20))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "%s is too small for a FAT32 EFI system partition (minimum 33 MiB)", o.dev);

    has_data = existing_data(&t, what, sizeof(what));
    if (stp_find_tool(st, prog, tool, sizeof(tool)) < 0) tool[0] = '\0';
    aipc_reply_line(r, "mkfs %s on %s (%s, %llu MiB), label %s", o.kind, o.dev, t.is_image ? "image file" : "block device", t.bytes >> 20, o.label);
    if (tool[0]) aipc_reply_line(r, "tool: %s", tool);
    else aipc_reply_line(r, "WARNING: %s is not installed; executing would fail", prog);
    rc = gates_for_execute(&o, has_data, what, r);
    if (rc == -1) {
        dry_footer(r, &o, has_data, what, "formatting");
        return 0;
    }
    if (rc != 0)
        return rc;
    if (!tool[0])
        return aipc_fail(r, AIPC_E_FAILED, "%s is not installed", prog);
    av[n++] = tool;
    if (strcmp(o.kind, "ext4") == 0) {
        av[n++] = "-t"; av[n++] = "ext4"; av[n++] = "-F"; av[n++] = "-q"; av[n++] = "-L"; stp_scpy(lab, sizeof(lab), o.label); av[n++] = lab;
    } else if (strcmp(o.kind, "esp") == 0) {
        av[n++] = "-F"; av[n++] = "32"; av[n++] = "-n"; stp_scpy(lab, sizeof(lab), o.label); av[n++] = lab;
    } else {
        av[n++] = "-L"; stp_scpy(lab, sizeof(lab), o.label); av[n++] = lab;
    }
    av[n++] = t.node;
    av[n] = NULL;
    (void)stp_run(st, av, NULL, 300000, &rr);
    if (rr.spawn_errno || rr.timed_out || rr.exit_code != 0)
        return aipc_fail(r, AIPC_E_FAILED, "%s failed (exit %d%s): %.200s", prog, rr.exit_code, rr.timed_out ? ", timed out" : "", rr.output);
    if (storage_identify(t.node, &fs, err, sizeof(err)) != 0 || strcmp(fs.fstype, want_fs) != 0)
        return aipc_fail(r, AIPC_E_FAILED, "%s reported success but %s does not identify as %s afterwards (it says %s)", prog, o.dev, want_fs,
                         fs.fstype[0] ? fs.fstype : "nothing");
    aipc_reply_line(r, "formatted %s as %s and verified it (identified as %s)", o.dev, o.kind, fs.fstype);
    return 0;
}
