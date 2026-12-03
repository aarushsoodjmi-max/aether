/* storage - discovery, identification, mount definitions and safe mount/umount. See storage.h. */
#define _GNU_SOURCE
#include "storage.h"
#include "../ipc/aperm.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <strings.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define MAX_BLK   256
#define MAX_MNT   512
#define MAX_DEFS  128
#define IDENT_LEN 65664      /* covers the btrfs magic at 0x10040 */
#define DEF_MAX   4096
#define LINE_MAX_ 512

struct Storage {
    char       root[PATH_MAX];
    StorageOps ops;
};

/* ------------------------------------------------------------------ small helpers */

static void scpy(char *d, size_t n, const char *s)
{
    size_t l = strlen(s);

    if (n == 0)
        return;
    if (l >= n)
        l = n - 1;
    memcpy(d, s, l);
    d[l] = '\0';
}

static int pj(char *out, size_t n, const Storage *st, const char *rel)
{
    int w = snprintf(out, n, "%s%s", st->root, rel);

    return (w < 0 || (size_t)w >= n) ? -1 : 0;
}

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

/* sysfs attributes report st_size 4096; read what is there. */
static int read_small(const char *path, char *buf, size_t sz)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY);
    ssize_t n;

    if (fd < 0)
        return -1;
    n = read(fd, buf, sz - 1);
    close(fd);
    if (n < 0)
        return -1;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
        buf[--n] = '\0';
    for (char *p = buf; *p; p++)
        if ((unsigned char)*p < 0x20 || (unsigned char)*p > 0x7e)
            *p = '?';
    return 0;
}

/* /proc files report size 0; read to EOF. */
static char *slurp(const char *path, size_t max)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY);
    char *buf;
    size_t got = 0;

    if (fd < 0)
        return NULL;
    buf = malloc(max + 1);
    if (!buf) {
        close(fd);
        return NULL;
    }
    for (;;) {
        ssize_t n;

        if (got >= max)
            break;
        n = read(fd, buf + got, max - got);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    close(fd);
    buf[got] = '\0';
    return buf;
}

static void hsize(unsigned long long b, char *o, size_t n)
{
    static const char u[] = "BKMGTP";
    double v = (double)b;
    int i = 0;

    while (v >= 1024.0 && i < 5) {
        v /= 1024.0;
        i++;
    }
    if (i == 0)
        snprintf(o, n, "%lluB", b);
    else
        snprintf(o, n, "%.1f%c", v, u[i]);
}

static int cmp_str(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

/* ------------------------------------------------------------ filesystem identification */

static int has(const unsigned char *b, size_t len, size_t off, const void *s, size_t n)
{
    return off + n <= len && memcmp(b + off, s, n) == 0;
}

static unsigned le16(const unsigned char *p) { return (unsigned)(p[0] | (p[1] << 8)); }
static unsigned long le32(const unsigned char *p)
{
    return (unsigned long)p[0] | ((unsigned long)p[1] << 8) | ((unsigned long)p[2] << 16) | ((unsigned long)p[3] << 24);
}

static void set_label(char *dst, size_t n, const unsigned char *p, size_t len)
{
    size_t o = 0;

    for (size_t i = 0; i < len && p[i] && o + 1 < n; i++)
        dst[o++] = (p[i] >= 0x20 && p[i] <= 0x7e) ? (char)p[i] : '?';
    while (o > 0 && dst[o - 1] == ' ')
        o--;
    dst[o] = '\0';
}

static void set_uuid16(char *dst, size_t n, const unsigned char *p)
{
    static const char hex[] = "0123456789abcdef";
    int zero = 1, o = 0;

    for (int i = 0; i < 16; i++)
        if (p[i])
            zero = 0;
    dst[0] = '\0';
    if (zero || n < 37)
        return;
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            dst[o++] = '-';
        dst[o++] = hex[p[i] >> 4];
        dst[o++] = hex[p[i] & 15];
    }
    dst[o] = '\0';
}

static void classify(const unsigned char *b, size_t len, StorageFs *fs)
{
    scpy(fs->fstype, sizeof(fs->fstype), "unknown");
    if (has(b, len, 0, "LUKS\xba\xbe", 6)) {
        scpy(fs->fstype, sizeof(fs->fstype), "luks");
    } else if (has(b, len, 4086, "SWAPSPACE2", 10) || has(b, len, 4086, "SWAP-SPACE", 10)) {
        scpy(fs->fstype, sizeof(fs->fstype), "swap");
        if (has(b, len, 4086, "SWAPSPACE2", 10) && len >= 1024 + 0x40 + 16) {
            set_uuid16(fs->uuid, sizeof(fs->uuid), b + 1036);
            set_label(fs->label, sizeof(fs->label), b + 1052, 16);
        }
    } else if (has(b, len, 0, "XFSB", 4)) {
        scpy(fs->fstype, sizeof(fs->fstype), "xfs");
        if (len >= 120) {
            set_uuid16(fs->uuid, sizeof(fs->uuid), b + 32);
            set_label(fs->label, sizeof(fs->label), b + 108, 12);
        }
    } else if (has(b, len, 0, "hsqs", 4)) {
        scpy(fs->fstype, sizeof(fs->fstype), "squashfs");
    } else if (has(b, len, 65600, "_BHRfS_M", 8)) {
        scpy(fs->fstype, sizeof(fs->fstype), "btrfs");
        if (len >= 65536 + 0x20 + 16)
            set_uuid16(fs->uuid, sizeof(fs->uuid), b + 65536 + 0x20);
    } else if (len >= 1028 && le32(b + 1024) == 0xF2F52010UL) {
        scpy(fs->fstype, sizeof(fs->fstype), "f2fs");
    } else if (has(b, len, 3, "EXFAT   ", 8)) {
        scpy(fs->fstype, sizeof(fs->fstype), "exfat");
    } else if (has(b, len, 3, "NTFS    ", 8)) {
        scpy(fs->fstype, sizeof(fs->fstype), "ntfs");
    } else if (len >= 1082 && le16(b + 1080) == 0xEF53) {
        unsigned long compat = le32(b + 1116), incompat = le32(b + 1120);

        if (incompat & (0x40UL | 0x80UL | 0x200UL))
            scpy(fs->fstype, sizeof(fs->fstype), "ext4");
        else if (compat & 0x4UL)
            scpy(fs->fstype, sizeof(fs->fstype), "ext3");
        else
            scpy(fs->fstype, sizeof(fs->fstype), "ext2");
        set_uuid16(fs->uuid, sizeof(fs->uuid), b + 1128);
        set_label(fs->label, sizeof(fs->label), b + 1144, 16);
    } else if (has(b, len, 32769, "CD001", 5)) {
        scpy(fs->fstype, sizeof(fs->fstype), "iso9660");
        if (len >= 32808 + 32)
            set_label(fs->label, sizeof(fs->label), b + 32808, 32);
    } else if (len >= 512 && b[510] == 0x55 && b[511] == 0xAA &&
               (has(b, len, 82, "FAT32   ", 8) || has(b, len, 54, "FAT", 3))) {
        int fat32 = has(b, len, 82, "FAT32   ", 8);
        size_t so = fat32 ? 67 : 39, lo = fat32 ? 71 : 43;

        scpy(fs->fstype, sizeof(fs->fstype), "vfat");
        scpy(fs->detail, sizeof(fs->detail),
             fat32 ? "FAT32" : has(b, len, 54, "FAT12", 5) ? "FAT12" : has(b, len, 54, "FAT16", 5) ? "FAT16" : "FAT");
        set_label(fs->label, sizeof(fs->label), b + lo, 11);
        if (strcmp(fs->label, "NO NAME") == 0)
            fs->label[0] = '\0';
        {
            unsigned long ser = le32(b + so);

            if (ser)
                snprintf(fs->uuid, sizeof(fs->uuid), "%04lX-%04lX", (ser >> 16) & 0xFFFFUL, ser & 0xFFFFUL);
        }
    }
}

int storage_identify(const char *path, StorageFs *fs, char *err, size_t errsz)
{
    struct stat st;
    unsigned char *buf;
    size_t got = 0;
    int fd;

    memset(fs, 0, sizeof(*fs));
    scpy(fs->fstype, sizeof(fs->fstype), "unknown");
    fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) {
        errf(err, errsz, "%s: %s", path, strerror(errno));
        return -1;
    }
    if (fstat(fd, &st) < 0 || !(S_ISBLK(st.st_mode) || S_ISREG(st.st_mode))) {
        errf(err, errsz, "%s: not a block device or image file", path);
        close(fd);
        return -1;
    }
    buf = calloc(1, IDENT_LEN);
    if (!buf) {
        errf(err, errsz, "out of memory");
        close(fd);
        return -1;
    }
    while (got < IDENT_LEN) {
        ssize_t n = pread(fd, buf + got, IDENT_LEN - got, (off_t)got);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    close(fd);
    classify(buf, got, fs);
    free(buf);
    return 0;
}

/* ------------------------------------------------------------------------ block devices */

typedef struct {
    char name[33], parent[33], model[64];
    unsigned long long size;
    int removable, ro, part, nparts;
} Blk;

static int read_ull(const char *path, unsigned long long *v)
{
    char b[64], *end;

    if (read_small(path, b, sizeof(b)) < 0 || !b[0])
        return -1;
    errno = 0;
    *v = strtoull(b, &end, 10);
    return (*end || errno) ? -1 : 0;
}

static int list_dir(const char *path, char (*names)[40], int max)
{
    DIR *d = opendir(path);
    struct dirent *de;
    int n = 0;

    if (!d)
        return -1;
    while ((de = readdir(d)) != NULL && n < max) {
        if (de->d_name[0] == '.' || strlen(de->d_name) > 39)
            continue;
        scpy(names[n++], 40, de->d_name);
    }
    closedir(d);
    qsort(names, (size_t)n, 40, cmp_str);
    return n;
}

static void fill_blk(const Storage *st, const char *disk_rel, Blk *b)
{
    char p[PATH_MAX], v[96];
    unsigned long long x;

    if (pj(p, sizeof(p), st, disk_rel) < 0)
        return;
    {
        char q[PATH_MAX + 32];

        snprintf(q, sizeof(q), "%s/size", p);
        b->size = read_ull(q, &x) == 0 ? x * 512ULL : 0;
        snprintf(q, sizeof(q), "%s/removable", p);
        b->removable = read_ull(q, &x) == 0 && x == 1;
        snprintf(q, sizeof(q), "%s/ro", p);
        b->ro = read_ull(q, &x) == 0 && x == 1;
        if (!b->part) {
            char vendor[40] = "", model[40] = "";

            snprintf(q, sizeof(q), "%s/device/vendor", p);
            (void)read_small(q, vendor, sizeof(vendor));
            snprintf(q, sizeof(q), "%s/device/model", p);
            (void)read_small(q, model, sizeof(model));
            snprintf(v, sizeof(v), "%s%s%s", vendor, vendor[0] && model[0] ? " " : "", model);
            scpy(b->model, sizeof(b->model), v);
        }
    }
}

/* Disks followed by their partitions. Returns the count. */
static int scan_blk(const Storage *st, Blk *out, int max)
{
    char (*disks)[40] = malloc((size_t)MAX_BLK * 40), base[PATH_MAX];
    int n = 0, nd;

    if (!disks || pj(base, sizeof(base), st, "/sys/block") < 0) {
        free(disks);
        return 0;
    }
    nd = list_dir(base, disks, MAX_BLK);
    for (int i = 0; i < nd && n < max; i++) {
        const char *dn = disks[i];
        char rel[128], dp[PATH_MAX], (*subs)[40];
        Blk *b = &out[n];
        int ns, first = n;

        if (!aperm_valid_devname(dn) || strncmp(dn, "ram", 3) == 0)
            continue;
        memset(b, 0, sizeof(*b));
        scpy(b->name, sizeof(b->name), dn);
        snprintf(rel, sizeof(rel), "/sys/block/%s", dn);
        fill_blk(st, rel, b);
        if (strncmp(dn, "loop", 4) == 0 && b->size == 0)
            continue;
        n++;
        if (pj(dp, sizeof(dp), st, rel) < 0)
            continue;
        subs = malloc((size_t)MAX_BLK * 40);
        if (!subs)
            continue;
        ns = list_dir(dp, subs, MAX_BLK);
        for (int j = 0; j < ns && n < max; j++) {
            char pp[PATH_MAX + 80];
            struct stat sb;

            if (strncmp(subs[j], dn, strlen(dn)) != 0 || !aperm_valid_devname(subs[j]))
                continue;
            snprintf(pp, sizeof(pp), "%s/%s/partition", dp, subs[j]);
            if (stat(pp, &sb) != 0)
                continue;
            memset(&out[n], 0, sizeof(out[n]));
            scpy(out[n].name, sizeof(out[n].name), subs[j]);
            scpy(out[n].parent, sizeof(out[n].parent), dn);
            out[n].part = 1;
            snprintf(rel, sizeof(rel), "/sys/block/%s/%s", dn, subs[j]);
            fill_blk(st, rel, &out[n]);
            out[first].nparts++;
            n++;
        }
        free(subs);
    }
    free(disks);
    return n;
}

static int blk_has(const Blk *b, int n, const char *name)
{
    for (int i = 0; i < n; i++)
        if (strcmp(b[i].name, name) == 0)
            return 1;
    return 0;
}

/* ----------------------------------------------------------------------------- mounts */

static void unescape_mi(char *s)
{
    size_t o = 0;

    for (size_t i = 0; s[i]; i++) {
        if (s[i] == '\\' && s[i + 1] >= '0' && s[i + 1] <= '3' && s[i + 2] >= '0' && s[i + 2] <= '7' &&
            s[i + 3] >= '0' && s[i + 3] <= '7') {
            s[o++] = (char)(((s[i + 1] - '0') << 6) | ((s[i + 2] - '0') << 3) | (s[i + 3] - '0'));
            i += 3;
        } else {
            s[o++] = s[i];
        }
    }
    s[o] = '\0';
}

static int opt_has(const char *opts, const char *want)
{
    size_t l = strlen(want);

    for (const char *p = opts; *p;) {
        const char *e = strchr(p, ',');
        size_t n = e ? (size_t)(e - p) : strlen(p);

        if (n == l && strncmp(p, want, l) == 0)
            return 1;
        if (!e)
            break;
        p = e + 1;
    }
    return 0;
}

int storage_parse_mountinfo(const char *text, StorageMountEnt *out, int max)
{
    char *copy, *line, *save = NULL;
    int n = 0;

    if (!text)
        return 0;
    copy = strdup(text);
    if (!copy)
        return 0;
    for (line = strtok_r(copy, "\n", &save); line && n < max; line = strtok_r(NULL, "\n", &save)) {
        char *tok[48], *ts = NULL, *t;
        int nt = 0, dash = -1;
        StorageMountEnt *e = &out[n];

        for (t = strtok_r(line, " ", &ts); t && nt < 48; t = strtok_r(NULL, " ", &ts))
            tok[nt++] = t;
        for (int i = 6; i < nt; i++)
            if (strcmp(tok[i], "-") == 0) {
                dash = i;
                break;
            }
        if (nt < 10 || dash < 0 || dash + 2 >= nt)
            continue;
        memset(e, 0, sizeof(*e));
        e->id = atoi(tok[0]);
        unescape_mi(tok[4]);
        unescape_mi(tok[5]);
        unescape_mi(tok[dash + 1]);
        unescape_mi(tok[dash + 2]);
        scpy(e->target, sizeof(e->target), tok[4]);
        scpy(e->options, sizeof(e->options), tok[5]);
        scpy(e->fstype, sizeof(e->fstype), tok[dash + 1]);
        scpy(e->source, sizeof(e->source), tok[dash + 2]);
        e->ro = opt_has(tok[5], "ro") || (dash + 3 < nt && opt_has(tok[dash + 3], "ro"));
        n++;
    }
    free(copy);
    return n;
}

static int read_mounts(const Storage *st, StorageMountEnt **out)
{
    char p[PATH_MAX], *txt;
    int n;

    *out = NULL;
    if (pj(p, sizeof(p), st, "/proc/self/mountinfo") < 0)
        return -1;
    txt = slurp(p, 1 << 20);
    if (!txt)
        return -1;
    *out = malloc(sizeof(**out) * MAX_MNT);
    if (!*out) {
        free(txt);
        return -1;
    }
    n = storage_parse_mountinfo(txt, *out, MAX_MNT);
    free(txt);
    return n;
}

static const StorageMountEnt *find_target(const StorageMountEnt *m, int n, const char *target)
{
    const StorageMountEnt *last = NULL;

    for (int i = 0; i < n; i++)
        if (strcmp(m[i].target, target) == 0)
            last = &m[i];
    return last;
}

/* ------------------------------------------------------------------------- definitions */

static const char *const kTypes[] = { "ext2", "ext3", "ext4", "vfat", "exfat", "xfs", "btrfs", "f2fs",
                                      "iso9660", "squashfs", "ntfs3", NULL };
static const char *const kOpts[] = { "ro", "rw", "noexec", "exec", "noatime", "relatime", "nodiratime",
                                     "sync", "nofail", NULL };
static const char *const kPrefix[] = { "/mnt/", "/media/", "/srv/", NULL };

static int in_list(const char *const *l, const char *s, size_t n)
{
    for (; *l; l++)
        if (strlen(*l) == n && strncmp(*l, s, n) == 0)
            return 1;
    return 0;
}

static int valid_defname(const char *s)
{
    size_t n = s ? strlen(s) : 0;

    if (n == 0 || n > 32)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '-' || s[i] == '_'))
            return 0;
    return 1;
}

static int valid_tag(const char *s, size_t max, int allow_dot)
{
    size_t n = strlen(s);

    if (n == 0 || n > max)
        return 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];

        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
              c == '_' || (allow_dot && c == '.')))
            return 0;
    }
    return 1;
}

int storage_validate_def(const StorageDef *d, char *err, size_t errsz)
{
    int ro = 0, rw = 0, ex = 0, nex = 0, any = 0;
    const char *src = d->source;

    if (!valid_defname(d->name)) {
        errf(err, errsz, "invalid definition name");
        return -1;
    }
    if (strncmp(src, "/dev/", 5) == 0) {
        if (!aperm_valid_devname(src + 5)) {
            errf(err, errsz, "SOURCE: invalid device name");
            return -1;
        }
    } else if (strncmp(src, "UUID=", 5) == 0) {
        if (!valid_tag(src + 5, 40, 0)) {
            errf(err, errsz, "SOURCE: invalid UUID");
            return -1;
        }
    } else if (strncmp(src, "LABEL=", 6) == 0) {
        if (!valid_tag(src + 6, 32, 1)) {
            errf(err, errsz, "SOURCE: invalid label");
            return -1;
        }
    } else {
        errf(err, errsz, "SOURCE must be /dev/NAME, UUID=... or LABEL=...");
        return -1;
    }
    if (!aperm_valid_abs_path(d->target, 255)) {
        errf(err, errsz, "TARGET: not a valid absolute path");
        return -1;
    }
    {
        int ok = 0;

        for (const char *const *p = kPrefix; *p; p++)
            if (strncmp(d->target, *p, strlen(*p)) == 0 && d->target[strlen(*p)] != '\0')
                ok = 1;
        if (!ok) {
            errf(err, errsz, "TARGET must be below /mnt, /media or /srv");
            return -1;
        }
    }
    if (!in_list(kTypes, d->type, strlen(d->type))) {
        errf(err, errsz, "TYPE '%.16s' is not allowed", d->type);
        return -1;
    }
    for (const char *p = d->options; *p;) {
        const char *e = strchr(p, ',');
        size_t n = e ? (size_t)(e - p) : strlen(p);

        if (n == 0 || !in_list(kOpts, p, n)) {
            errf(err, errsz, "OPTIONS: '%.*s' is not allowed", (int)(n > 20 ? 20 : n), p);
            return -1;
        }
        if (n == 2 && strncmp(p, "ro", 2) == 0) ro = 1;
        if (n == 2 && strncmp(p, "rw", 2) == 0) rw = 1;
        if (n == 6 && strncmp(p, "noexec", 6) == 0) nex = 1;
        if (n == 4 && strncmp(p, "exec", 4) == 0) ex = 1;
        any++;
        if (!e)
            break;
        p = e + 1;
        if (!*p) {
            errf(err, errsz, "OPTIONS: trailing comma");
            return -1;
        }
    }
    (void)any;
    if ((ro && rw) || (ex && nex)) {
        errf(err, errsz, "OPTIONS: contradictory options");
        return -1;
    }
    return 0;
}

unsigned long storage_def_flags(const StorageDef *d)
{
    unsigned long f = MS_NOSUID | MS_NODEV;

    if (opt_has(d->options, "ro")) f |= MS_RDONLY;
    if (opt_has(d->options, "noexec")) f |= MS_NOEXEC;
    if (opt_has(d->options, "noatime")) f |= MS_NOATIME;
    if (opt_has(d->options, "relatime")) f |= MS_RELATIME;
    if (opt_has(d->options, "nodiratime")) f |= MS_NODIRATIME;
    if (opt_has(d->options, "sync")) f |= MS_SYNCHRONOUS;
    return f;
}

static char *trim(char *s)
{
    char *e;

    while (*s == ' ' || *s == '\t')
        s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t'))
        *--e = '\0';
    return s;
}

int storage_parse_def(const char *name, const char *text, StorageDef *d, char *err, size_t errsz)
{
    char *copy, *line;
    int seen_src = 0, seen_tgt = 0, seen_type = 0, seen_opt = 0, seen_auto = 0, lineno = 0;

    memset(d, 0, sizeof(*d));
    if (!valid_defname(name) || strlen(name) > 32) {
        errf(err, errsz, "invalid definition name");
        return -1;
    }
    scpy(d->name, sizeof(d->name), name);
    if (!text || strlen(text) > DEF_MAX) {
        errf(err, errsz, "definition missing or larger than %d bytes", DEF_MAX);
        return -1;
    }
    if (strchr(text, '\r')) {
        errf(err, errsz, "carriage return in definition (use Unix line endings)");
        return -1;
    }
    copy = strdup(text);
    if (!copy) {
        errf(err, errsz, "out of memory");
        return -1;
    }
    /* iterate lines manually so empty lines keep numbering */
    for (line = copy; line && *line; ) {
        char *nl = strchr(line, '\n'), *eq, *k, *v;

        if (nl)
            *nl = '\0';
        lineno++;
        if (strlen(line) > LINE_MAX_) {
            errf(err, errsz, "line %d longer than %d bytes", lineno, LINE_MAX_);
            goto bad;
        }
        k = trim(line);
        if (*k && *k != '#') {
            eq = strchr(k, '=');
            if (!eq) {
                errf(err, errsz, "line %d: expected KEY=VALUE", lineno);
                goto bad;
            }
            *eq = '\0';
            v = trim(eq + 1);
            k = trim(k);
            if (strcmp(k, "SOURCE") == 0 && !seen_src++) {
                if (strlen(v) >= sizeof(d->source)) { errf(err, errsz, "line %d: SOURCE too long", lineno); goto bad; }
                scpy(d->source, sizeof(d->source), v);
            } else if (strcmp(k, "TARGET") == 0 && !seen_tgt++) {
                if (strlen(v) >= sizeof(d->target)) { errf(err, errsz, "line %d: TARGET too long", lineno); goto bad; }
                scpy(d->target, sizeof(d->target), v);
            } else if (strcmp(k, "TYPE") == 0 && !seen_type++) {
                if (strlen(v) >= sizeof(d->type)) { errf(err, errsz, "line %d: TYPE too long", lineno); goto bad; }
                scpy(d->type, sizeof(d->type), v);
            } else if (strcmp(k, "OPTIONS") == 0 && !seen_opt++) {
                if (strlen(v) >= sizeof(d->options)) { errf(err, errsz, "line %d: OPTIONS too long", lineno); goto bad; }
                scpy(d->options, sizeof(d->options), v);
            } else if (strcmp(k, "AUTO") == 0 && !seen_auto++) {
                if (strcmp(v, "yes") == 0) d->automount = 1;
                else if (strcmp(v, "no") == 0) d->automount = 0;
                else { errf(err, errsz, "line %d: AUTO must be yes or no", lineno); goto bad; }
            } else {
                errf(err, errsz, "line %d: unknown or duplicate key '%.20s'", lineno, k);
                goto bad;
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    free(copy);
    if (!seen_src || !seen_tgt || !seen_type) {
        errf(err, errsz, "SOURCE, TARGET and TYPE are required");
        return -1;
    }
    return storage_validate_def(d, err, errsz);
bad:
    free(copy);
    return -1;
}

static int owner_check_needed(const Storage *st)
{
    return st->root[0] == '\0' || geteuid() == 0;
}

/* Returns 0, 1 = not found, -1 = invalid (err set). */
static int load_def(const Storage *st, const char *name, StorageDef *d, char *err, size_t errsz)
{
    char rel[128], p[PATH_MAX], *txt;
    struct stat sb;
    int rc;

    if (!valid_defname(name)) {
        errf(err, errsz, "invalid definition name");
        return -1;
    }
    snprintf(rel, sizeof(rel), "/etc/aether/mounts.d/%s.mount", name);
    if (pj(p, sizeof(p), st, rel) < 0)
        return -1;
    if (lstat(p, &sb) != 0 && errno == ENOENT)
        return 1;
    if (owner_check_needed(st) && aperm_check_file(p, (uid_t)-1, 022, err, errsz) < 0)
        return -1;
    txt = aperm_read_file(p, DEF_MAX, NULL, err, errsz);
    if (!txt)
        return -1;
    rc = storage_parse_def(name, txt, d, err, errsz);
    free(txt);
    return rc;
}

typedef struct { StorageDef d; int valid; char err[160]; } DefEntry;

static int load_all_defs(const Storage *st, DefEntry *out, int max)
{
    char dir[PATH_MAX], (*names)[40] = malloc((size_t)MAX_DEFS * 40);
    int n = 0, nn;

    if (!names || pj(dir, sizeof(dir), st, "/etc/aether/mounts.d") < 0) {
        free(names);
        return 0;
    }
    nn = list_dir(dir, names, MAX_DEFS);
    for (int i = 0; i < nn && n < max; i++) {
        size_t l = strlen(names[i]);
        char nm[40], e[160] = "";
        int rc;

        if (l < 7 || strcmp(names[i] + l - 6, ".mount") != 0)
            continue;
        memcpy(nm, names[i], l - 6);
        nm[l - 6] = '\0';
        if (!valid_defname(nm))
            continue;
        memset(&out[n], 0, sizeof(out[n]));
        rc = load_def(st, nm, &out[n].d, e, sizeof(e));
        out[n].valid = rc == 0;
        if (rc != 0) {
            scpy(out[n].d.name, sizeof(out[n].d.name), nm);
            scpy(out[n].err, sizeof(out[n].err), rc == 1 ? "disappeared" : e);
        }
        n++;
    }
    free(names);
    return n;
}

/* ----------------------------------------------------------------- source resolution */

/* Resolve a definition source to a logical "/dev/NAME". 0 ok; -1 not found; -2 ambiguous/other (err set). */
static int resolve_source(const Storage *st, const char *source, char *node, size_t nsz, char *err, size_t errsz)
{
    Blk *b = malloc(sizeof(*b) * MAX_BLK);
    int nb, found = 0, rc = -1;
    char match[40] = "";

    if (!b)
        return -2;
    nb = scan_blk(st, b, MAX_BLK);
    if (strncmp(source, "/dev/", 5) == 0) {
        if (blk_has(b, nb, source + 5)) {
            scpy(node, nsz, source);
            rc = 0;
        } else {
            errf(err, errsz, "%s is not a known block device", source);
        }
        free(b);
        return rc;
    }
    for (int i = 0; i < nb; i++) {
        char p[PATH_MAX], e[64];
        StorageFs fs;

        if (!b[i].part && b[i].nparts > 0)
            continue;
        snprintf(e, sizeof(e), "/dev/%s", b[i].name);
        if (pj(p, sizeof(p), st, e) < 0 || storage_identify(p, &fs, NULL, 0) < 0)
            continue;
        if ((strncmp(source, "UUID=", 5) == 0 && fs.uuid[0] && strcasecmp(fs.uuid, source + 5) == 0) ||
            (strncmp(source, "LABEL=", 6) == 0 && fs.label[0] && strcmp(fs.label, source + 6) == 0)) {
            found++;
            scpy(match, sizeof(match), b[i].name);
        }
    }
    free(b);
    if (found == 1) {
        snprintf(node, nsz, "/dev/%s", match);
        return 0;
    }
    if (found > 1) {
        errf(err, errsz, "%s matches %d devices (ambiguous)", source, found);
        return -2;
    }
    errf(err, errsz, "no device matches %s", source);
    return -1;
}

static int type_matches(const char *def_type, const char *ident)
{
    if (strcmp(def_type, "ntfs3") == 0)
        return strcmp(ident, "ntfs") == 0;
    return strcmp(def_type, ident) == 0;
}

/* ------------------------------------------------------------------------ real ops */

static int real_mount(const char *src, const char *target, const char *fstype, unsigned long flags, const char *data)
{
    return mount(src, target, fstype, flags, data);
}

static int real_umount(const char *target)
{
    return umount2(target, 0);
}

Storage *storage_new(const char *root, const StorageOps *ops)
{
    Storage *st = calloc(1, sizeof(*st));

    if (!st)
        return NULL;
    if (root && *root && strcmp(root, "/") != 0) {
        size_t n = strlen(root);

        if (n >= sizeof(st->root)) {
            free(st);
            return NULL;
        }
        memcpy(st->root, root, n + 1);
        while (n > 1 && st->root[n - 1] == '/')
            st->root[--n] = '\0';
    }
    st->ops.mount = ops && ops->mount ? ops->mount : real_mount;
    st->ops.umount = ops && ops->umount ? ops->umount : real_umount;
    return st;
}

void storage_free(Storage *st)
{
    free(st);
}

/* ------------------------------------------------------------------- mount / umount */

static int do_mount(Storage *st, const char *name, AipcReply *r)
{
    StorageDef d;
    StorageMountEnt *m = NULL;
    StorageFs fs;
    char err[200], node[64], jsrc[PATH_MAX], jtgt[PATH_MAX], rp[PATH_MAX], rr[PATH_MAX], want[PATH_MAX * 2];
    struct stat sb;
    int nm, rc;

    rc = load_def(st, name, &d, err, sizeof(err));
    if (rc == 1)
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no mount definition named %s", name);
    if (rc < 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "definition %s: %s", name, err);
    rc = resolve_source(st, d.source, node, sizeof(node), err, sizeof(err));
    if (rc != 0)
        return aipc_fail(r, rc == -1 ? AIPC_E_NOT_FOUND : AIPC_E_FAILED, "%s", err);
    if (pj(jsrc, sizeof(jsrc), st, node) < 0 || pj(jtgt, sizeof(jtgt), st, d.target) < 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "path too long");
    if (storage_identify(jsrc, &fs, err, sizeof(err)) < 0)
        return aipc_fail(r, AIPC_E_FAILED, "cannot identify %s: %s", node, err);
    if (!type_matches(d.type, fs.fstype))
        return aipc_fail(r, AIPC_E_FAILED, "refusing: %s holds '%s' but the definition says %s", node, fs.fstype, d.type);
    nm = read_mounts(st, &m);
    if (nm < 0)
        return aipc_fail(r, AIPC_E_FAILED, "cannot read the mount table");
    if (find_target(m, nm, d.target)) {
        free(m);
        return aipc_fail(r, AIPC_E_BUSY, "something is already mounted at %s", d.target);
    }
    for (int i = 0; i < nm; i++)
        if (strcmp(m[i].source, node) == 0) {
            char at[64];

            scpy(at, sizeof(at), m[i].target);
            free(m);
            return aipc_fail(r, AIPC_E_BUSY, "%s is already mounted at %s", node, at);
        }
    free(m);
    if (lstat(jtgt, &sb) != 0) {
        if (errno != ENOENT)
            return aipc_fail(r, AIPC_E_FAILED, "%s: %s", d.target, strerror(errno));
        if (aperm_ensure_dir(jtgt, 0755, geteuid(), getegid(), err, sizeof(err)) < 0)
            return aipc_fail(r, AIPC_E_FAILED, "cannot create mount point: %s", err);
    } else if (!S_ISDIR(sb.st_mode)) {
        return aipc_fail(r, AIPC_E_FAILED, "%s exists and is not a directory", d.target);
    }
    if (!realpath(jtgt, rp) || !realpath(st->root[0] ? st->root : "/", rr))
        return aipc_fail(r, AIPC_E_FAILED, "cannot resolve %s", d.target);
    snprintf(want, sizeof(want), "%s%s", strcmp(rr, "/") == 0 ? "" : rr, d.target);
    if (strcmp(rp, want) != 0)
        return aipc_fail(r, AIPC_E_FAILED, "refusing: mount point path contains a symbolic link");
    if (st->ops.mount(jsrc, jtgt, d.type, storage_def_flags(&d), NULL) != 0)
        return aipc_fail(r, AIPC_E_FAILED, "mount failed: %s", strerror(errno));
    aipc_reply_line(r, "mounted %s: %s -> %s (%s, nosuid,nodev%s%s)", d.name, node, d.target, d.type,
                    d.options[0] ? "," : "", d.options);
    return 0;
}

static int do_umount(Storage *st, const char *name, AipcReply *r)
{
    StorageDef d;
    StorageMountEnt *m = NULL;
    const StorageMountEnt *e;
    char err[200], node[64], jtgt[PATH_MAX];
    int nm, rc;

    rc = load_def(st, name, &d, err, sizeof(err));
    if (rc == 1)
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no mount definition named %s", name);
    if (rc < 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "definition %s: %s", name, err);
    nm = read_mounts(st, &m);
    if (nm < 0)
        return aipc_fail(r, AIPC_E_FAILED, "cannot read the mount table");
    e = find_target(m, nm, d.target);
    if (!e) {
        free(m);
        return aipc_fail(r, AIPC_E_FAILED, "%s is not mounted at %s", name, d.target);
    }
    if (resolve_source(st, d.source, node, sizeof(node), err, sizeof(err)) != 0 || strcmp(e->source, node) != 0) {
        free(m);
        return aipc_fail(r, AIPC_E_FAILED, "refusing: what is mounted at %s was not mounted from this definition's source", d.target);
    }
    free(m);
    if (pj(jtgt, sizeof(jtgt), st, d.target) < 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "path too long");
    if (st->ops.umount(jtgt) != 0) {
        int e2 = errno;

        return aipc_fail(r, e2 == EBUSY ? AIPC_E_BUSY : AIPC_E_FAILED, "umount failed: %s",
                         e2 == EBUSY ? "target is busy (files or processes are using it)" : strerror(e2));
    }
    aipc_reply_line(r, "unmounted %s from %s", d.name, d.target);
    return 0;
}

int storage_automount(Storage *st, FILE *log)
{
    DefEntry *defs = malloc(sizeof(*defs) * MAX_DEFS);
    int n, ok = 0;

    if (!defs)
        return 0;
    n = load_all_defs(st, defs, MAX_DEFS);
    for (int i = 0; i < n; i++) {
        char buf[4096];
        AipcReply r;
        StorageMountEnt *m = NULL;
        int nm, rc;

        if (!defs[i].valid) {
            if (log)
                fprintf(log, "stored: skipping %s: %s\n", defs[i].d.name, defs[i].err);
            continue;
        }
        if (!defs[i].d.automount)
            continue;
        nm = read_mounts(st, &m);
        if (nm >= 0 && find_target(m, nm, defs[i].d.target)) {
            free(m);
            continue;
        }
        free(m);
        memset(&r, 0, sizeof(r));
        r.buf = buf;
        r.sz = sizeof(buf);
        buf[0] = '\0';
        rc = do_mount(st, defs[i].d.name, &r);
        if (rc == 0) {
            ok++;
            if (log)
                fprintf(log, "stored: automounted %s at %s\n", defs[i].d.name, defs[i].d.target);
        } else if (log) {
            fprintf(log, "stored: automount of %s failed: %s\n", defs[i].d.name, r.msg);
        }
    }
    free(defs);
    return ok;
}

/* --------------------------------------------------------------------------- handlers */

static int h_devices(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Storage *st = ctx;
    Blk *b = malloc(sizeof(*b) * MAX_BLK);
    int n;

    (void)who; (void)argc; (void)argv;
    if (!b)
        return aipc_fail(r, AIPC_E_FAILED, "out of memory");
    n = scan_blk(st, b, MAX_BLK);
    aipc_reply_line(r, "%-14s %-6s %9s %-4s %-3s %s", "NAME", "KIND", "SIZE", "RM", "RO", "MODEL");
    for (int i = 0; i < n; i++) {
        char sz[24];

        hsize(b[i].size, sz, sizeof(sz));
        aipc_reply_line(r, "%-14s %-6s %9s %-4s %-3s %s", b[i].name, b[i].part ? "part" : "disk", sz,
                        b[i].removable ? "yes" : "no", b[i].ro ? "yes" : "no", b[i].part ? b[i].parent : b[i].model);
    }
    if (n == 0)
        aipc_reply_line(r, "(no block devices found)");
    free(b);
    return 0;
}

static int h_filesystems(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Storage *st = ctx;
    Blk *b = malloc(sizeof(*b) * MAX_BLK);
    int n;

    (void)who; (void)argc; (void)argv;
    if (!b)
        return aipc_fail(r, AIPC_E_FAILED, "out of memory");
    n = scan_blk(st, b, MAX_BLK);
    aipc_reply_line(r, "%-14s %-9s %-8s %-18s %s", "NAME", "FSTYPE", "DETAIL", "LABEL", "UUID");
    for (int i = 0; i < n; i++) {
        char p[PATH_MAX], e[160];
        StorageFs fs;

        if (!b[i].part && b[i].nparts > 0)
            continue;                         /* a partitioned disk holds a partition table */
        snprintf(e, sizeof(e), "/dev/%s", b[i].name);
        if (pj(p, sizeof(p), st, e) < 0 || storage_identify(p, &fs, e, sizeof(e)) < 0) {
            aipc_reply_line(r, "%-14s %-9s %-8s %-18s %s", b[i].name, "-", "-", "-", "(no readable device node)");
            continue;
        }
        aipc_reply_line(r, "%-14s %-9s %-8s %-18s %s", b[i].name, fs.fstype, fs.detail[0] ? fs.detail : "-",
                        fs.label[0] ? fs.label : "-", fs.uuid[0] ? fs.uuid : "-");
    }
    free(b);
    return 0;
}

static int pseudo_fs(const char *t)
{
    static const char *const p[] = { "proc", "sysfs", "devtmpfs", "devpts", "cgroup", "cgroup2", "mqueue",
                                     "securityfs", "debugfs", "tracefs", "configfs", "pstore", "bpf",
                                     "autofs", "binfmt_misc", "fusectl", "hugetlbfs", NULL };
    for (int i = 0; p[i]; i++)
        if (strcmp(p[i], t) == 0)
            return 1;
    return 0;
}

static int usage_pct(const Storage *st, const char *target, int *pct, unsigned long long *total, unsigned long long *avail)
{
    struct statvfs sv;

    if (st->root[0] || statvfs(target, &sv) != 0 || sv.f_blocks == 0)
        return -1;
    *total = (unsigned long long)sv.f_blocks * sv.f_frsize;
    *avail = (unsigned long long)sv.f_bavail * sv.f_frsize;
    *pct = (int)(100.0 * (double)(sv.f_blocks - sv.f_bfree) / (double)(sv.f_blocks - sv.f_bfree + sv.f_bavail) + 0.5);
    return 0;
}

static int h_mounts(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Storage *st = ctx;
    StorageMountEnt *m;
    int n, all = argc == 1 && strcmp(argv[0], "all") == 0;

    (void)who;
    if (argc == 1 && !all)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "usage: mounts [all]");
    n = read_mounts(st, &m);
    if (n < 0)
        return aipc_fail(r, AIPC_E_FAILED, "cannot read the mount table");
    aipc_reply_line(r, "%-24s %-22s %-9s %-5s %s", "TARGET", "SOURCE", "FSTYPE", "USE%", "OPTIONS");
    for (int i = 0; i < n; i++) {
        char use[16] = "-";
        int pct;
        unsigned long long t, a;

        if (!all && pseudo_fs(m[i].fstype))
            continue;
        if (usage_pct(st, m[i].target, &pct, &t, &a) == 0)
            snprintf(use, sizeof(use), "%d%%", pct);
        aipc_reply_line(r, "%-24s %-22s %-9s %-5s %s", m[i].target, m[i].source, m[i].fstype, use, m[i].options);
    }
    free(m);
    return 0;
}

static int h_status(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Storage *st = ctx;
    Blk *b = malloc(sizeof(*b) * MAX_BLK);
    DefEntry *defs = malloc(sizeof(*defs) * MAX_DEFS);
    StorageMountEnt *m = NULL;
    int nb, nd, nm, parts = 0, attention = 0, blockmnt = 0;

    (void)who; (void)argc; (void)argv;
    if (!b || !defs) {
        free(b);
        free(defs);
        return aipc_fail(r, AIPC_E_FAILED, "out of memory");
    }
    nb = scan_blk(st, b, MAX_BLK);
    for (int i = 0; i < nb; i++)
        parts += b[i].part;
    nd = load_all_defs(st, defs, MAX_DEFS);
    nm = read_mounts(st, &m);
    aipc_reply_line(r, "block devices: %d (%d disks, %d partitions)", nb, nb - parts, parts);
    if (nm < 0) {
        aipc_reply_line(r, "mount table: unreadable");
        attention++;
        nm = 0;
    }
    for (int i = 0; i < nm; i++) {
        int pct;
        unsigned long long t, a;

        if (strncmp(m[i].source, "/dev/", 5) != 0)
            continue;
        blockmnt++;
        if (usage_pct(st, m[i].target, &pct, &t, &a) == 0) {
            aipc_reply_line(r, "%s %s: %d%% used%s", pct >= 90 ? "WARN" : "ok", m[i].target, pct,
                            pct >= 90 ? " (nearly full)" : "");
            if (pct >= 90)
                attention++;
        } else {
            aipc_reply_line(r, "ok %s: usage not available", m[i].target);
        }
    }
    aipc_reply_line(r, "block-backed mounts: %d", blockmnt);
    aipc_reply_line(r, "mount definitions: %d", nd);
    for (int i = 0; i < nd; i++) {
        const StorageMountEnt *e;

        if (!defs[i].valid) {
            aipc_reply_line(r, "WARN %s: invalid definition (%s)", defs[i].d.name, defs[i].err);
            attention++;
            continue;
        }
        e = find_target(m, nm, defs[i].d.target);
        if (!e) {
            aipc_reply_line(r, "%s %s: defined but not mounted (%s)", defs[i].d.automount ? "WARN" : "note",
                            defs[i].d.name, defs[i].d.target);
            if (defs[i].d.automount)
                attention++;
        } else if (e->ro && !opt_has(defs[i].d.options, "ro")) {
            aipc_reply_line(r, "WARN %s: mounted read-only but the definition requests read-write (possible filesystem error)",
                            defs[i].d.name);
            attention++;
        }
    }
    aipc_reply_line(r, "overall: %s", attention ? "attention needed" : "ok");
    free(m);
    free(b);
    free(defs);
    return 0;
}

static int h_defs(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Storage *st = ctx;
    DefEntry *defs = malloc(sizeof(*defs) * MAX_DEFS);
    StorageMountEnt *m = NULL;
    int nd, nm;

    (void)who; (void)argc; (void)argv;
    if (!defs)
        return aipc_fail(r, AIPC_E_FAILED, "out of memory");
    nd = load_all_defs(st, defs, MAX_DEFS);
    nm = read_mounts(st, &m);
    if (nm < 0)
        nm = 0;
    aipc_reply_line(r, "%-16s %-18s %-20s %-8s %-5s %s", "NAME", "SOURCE", "TARGET", "TYPE", "AUTO", "STATE");
    for (int i = 0; i < nd; i++) {
        if (!defs[i].valid) {
            aipc_reply_line(r, "%-16s invalid: %s", defs[i].d.name, defs[i].err);
            continue;
        }
        aipc_reply_line(r, "%-16s %-18s %-20s %-8s %-5s %s", defs[i].d.name, defs[i].d.source, defs[i].d.target,
                        defs[i].d.type, defs[i].d.automount ? "yes" : "no",
                        find_target(m, nm, defs[i].d.target) ? "mounted" : "unmounted");
    }
    if (nd == 0)
        aipc_reply_line(r, "(no mount definitions)");
    free(m);
    free(defs);
    return 0;
}

static int h_check(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Storage *st = ctx;
    DefEntry *defs = malloc(sizeof(*defs) * MAX_DEFS);
    int nd, bad = 0;

    (void)who; (void)argc; (void)argv;
    if (!defs)
        return aipc_fail(r, AIPC_E_FAILED, "out of memory");
    nd = load_all_defs(st, defs, MAX_DEFS);
    for (int i = 0; i < nd; i++) {
        if (defs[i].valid) {
            aipc_reply_line(r, "ok      %s", defs[i].d.name);
        } else {
            aipc_reply_line(r, "invalid %s: %s", defs[i].d.name, defs[i].err);
            bad++;
        }
    }
    aipc_reply_line(r, "summary: %d ok, %d invalid", nd - bad, bad);
    free(defs);
    return 0;
}

static int h_define(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Storage *st = ctx;
    StorageDef d;
    char err[200], dir[PATH_MAX], rel[128], p[PATH_MAX], text[1024];
    struct stat sb;
    int n;

    (void)who;
    memset(&d, 0, sizeof(d));
    if (strlen(argv[0]) > 32 || strlen(argv[1]) >= sizeof(d.source) || strlen(argv[2]) >= sizeof(d.target) ||
        strlen(argv[3]) >= sizeof(d.type) || (argc > 4 && strlen(argv[4]) >= sizeof(d.options)))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "argument too long");
    scpy(d.name, sizeof(d.name), argv[0]);
    scpy(d.source, sizeof(d.source), argv[1]);
    scpy(d.target, sizeof(d.target), argv[2]);
    scpy(d.type, sizeof(d.type), argv[3]);
    if (argc > 4)
        scpy(d.options, sizeof(d.options), argv[4]);
    if (storage_validate_def(&d, err, sizeof(err)) < 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "%s", err);
    snprintf(rel, sizeof(rel), "/etc/aether/mounts.d/%s.mount", d.name);
    if (pj(dir, sizeof(dir), st, "/etc/aether/mounts.d") < 0 || pj(p, sizeof(p), st, rel) < 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "path too long");
    if (lstat(p, &sb) == 0)
        return aipc_fail(r, AIPC_E_FAILED, "definition %s already exists (undefine it first)", d.name);
    if (lstat(dir, &sb) != 0 && aperm_ensure_dir(dir, 0755, geteuid(), getegid(), err, sizeof(err)) < 0)
        return aipc_fail(r, AIPC_E_FAILED, "cannot create %s: %s", "/etc/aether/mounts.d", err);
    n = snprintf(text, sizeof(text), "# created by 'aether storage define'\nSOURCE=%s\nTARGET=%s\nTYPE=%s\nOPTIONS=%s\nAUTO=no\n",
                 d.source, d.target, d.type, d.options);
    if (n < 0 || (size_t)n >= sizeof(text))
        return aipc_fail(r, AIPC_E_FAILED, "definition too large");
    if (aperm_write_file_atomic(p, text, (size_t)n, 0644, (uid_t)-1, (gid_t)-1, err, sizeof(err)) < 0)
        return aipc_fail(r, AIPC_E_FAILED, "cannot write definition: %s", err);
    aipc_reply_line(r, "defined %s (AUTO=no; edit %s to change)", d.name, "/etc/aether/mounts.d/NAME.mount");
    return 0;
}

static int h_undefine(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Storage *st = ctx;
    StorageDef d;
    StorageMountEnt *m = NULL;
    char err[200], rel[128], p[PATH_MAX];
    int nm, rc;

    (void)who; (void)argc;
    rc = load_def(st, argv[0], &d, err, sizeof(err));
    if (rc == 1)
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no mount definition named %s", argv[0]);
    if (rc == 0) {                      /* an invalid definition may still be removed */
        nm = read_mounts(st, &m);
        if (nm >= 0 && find_target(m, nm, d.target)) {
            free(m);
            return aipc_fail(r, AIPC_E_BUSY, "%s is mounted at %s: unmount it first", d.name, d.target);
        }
        free(m);
    } else if (!valid_defname(argv[0])) {
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid definition name");
    }
    snprintf(rel, sizeof(rel), "/etc/aether/mounts.d/%s.mount", argv[0]);
    if (pj(p, sizeof(p), st, rel) < 0 || unlink(p) != 0)
        return aipc_fail(r, AIPC_E_FAILED, "cannot remove definition: %s", strerror(errno));
    aipc_reply_line(r, "removed definition %s", argv[0]);
    return 0;
}

static int h_mount(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    (void)who; (void)argc;
    return do_mount(ctx, argv[0], r);
}

static int h_umount(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    (void)who; (void)argc;
    return do_umount(ctx, argv[0], r);
}

static const AipcMethod kMethods[] = {
    { "devices",     AIPC_ACL_ANY,  0, 0, h_devices,     "block devices and partitions" },
    { "filesystems", AIPC_ACL_ANY,  0, 0, h_filesystems, "identified filesystems" },
    { "mounts",      AIPC_ACL_ANY,  0, 1, h_mounts,      "current mounts [all]" },
    { "status",      AIPC_ACL_ANY,  0, 0, h_status,      "storage health summary" },
    { "defs",        AIPC_ACL_ANY,  0, 0, h_defs,        "persistent mount definitions" },
    { "check",       AIPC_ACL_ANY,  0, 0, h_check,       "validate all definitions" },
    { "define",      AIPC_ACL_ROOT, 4, 5, h_define,      "define NAME SOURCE TARGET TYPE [OPTIONS]" },
    { "undefine",    AIPC_ACL_ROOT, 1, 1, h_undefine,    "undefine NAME (must be unmounted)" },
    { "mount",       AIPC_ACL_ROOT, 1, 1, h_mount,       "mount a defined filesystem" },
    { "umount",      AIPC_ACL_ROOT, 1, 1, h_umount,      "unmount a defined filesystem" },
};

static const AipcService kService = { "stored", kMethods, sizeof(kMethods) / sizeof(kMethods[0]), 0 };

const AipcService *storage_service(void)
{
    return &kService;
}
