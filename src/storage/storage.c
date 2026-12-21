/* storage - discovery, identification, mount definitions and safe mount/umount. See storage.h. */
#define _GNU_SOURCE
#include "storage_priv.h"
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


/* ------------------------------------------------------------------ small helpers */

void stp_scpy(char *d, size_t n, const char *s)
{
    size_t l = strlen(s);

    if (n == 0)
        return;
    if (l >= n)
        l = n - 1;
    memcpy(d, s, l);
    d[l] = '\0';
}

int stp_pj(char *out, size_t n, const Storage *st, const char *rel)
{
    int w = snprintf(out, n, "%s%s", st->root, rel);

    return (w < 0 || (size_t)w >= n) ? -1 : 0;
}

void stp_errf(char *err, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void stp_errf(char *err, size_t n, const char *fmt, ...)
{
    va_list ap;

    if (!err || n == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(err, n, fmt, ap);
    va_end(ap);
}

/* sysfs attributes report st_size 4096; read what is there. */
int stp_read_small(const char *path, char *buf, size_t sz)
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
char *stp_slurp(const char *path, size_t max)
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
    stp_scpy(fs->fstype, sizeof(fs->fstype), "unknown");
    if (has(b, len, 0, "LUKS\xba\xbe", 6)) {
        stp_scpy(fs->fstype, sizeof(fs->fstype), "luks");
    } else if (has(b, len, 4086, "SWAPSPACE2", 10) || has(b, len, 4086, "SWAP-SPACE", 10)) {
        stp_scpy(fs->fstype, sizeof(fs->fstype), "swap");
        if (has(b, len, 4086, "SWAPSPACE2", 10) && len >= 1024 + 0x40 + 16) {
            set_uuid16(fs->uuid, sizeof(fs->uuid), b + 1036);
            set_label(fs->label, sizeof(fs->label), b + 1052, 16);
        }
    } else if (has(b, len, 0, "XFSB", 4)) {
        stp_scpy(fs->fstype, sizeof(fs->fstype), "xfs");
        if (len >= 120) {
            set_uuid16(fs->uuid, sizeof(fs->uuid), b + 32);
            set_label(fs->label, sizeof(fs->label), b + 108, 12);
        }
    } else if (has(b, len, 0, "hsqs", 4)) {
        stp_scpy(fs->fstype, sizeof(fs->fstype), "squashfs");
    } else if (has(b, len, 65600, "_BHRfS_M", 8)) {
        stp_scpy(fs->fstype, sizeof(fs->fstype), "btrfs");
        if (len >= 65536 + 0x20 + 16)
            set_uuid16(fs->uuid, sizeof(fs->uuid), b + 65536 + 0x20);
    } else if (len >= 1028 && le32(b + 1024) == 0xF2F52010UL) {
        stp_scpy(fs->fstype, sizeof(fs->fstype), "f2fs");
    } else if (has(b, len, 3, "EXFAT   ", 8)) {
        stp_scpy(fs->fstype, sizeof(fs->fstype), "exfat");
    } else if (has(b, len, 3, "NTFS    ", 8)) {
        stp_scpy(fs->fstype, sizeof(fs->fstype), "ntfs");
    } else if (len >= 1082 && le16(b + 1080) == 0xEF53) {
        unsigned long compat = le32(b + 1116), incompat = le32(b + 1120);

        if (incompat & (0x40UL | 0x80UL | 0x200UL))
            stp_scpy(fs->fstype, sizeof(fs->fstype), "ext4");
        else if (compat & 0x4UL)
            stp_scpy(fs->fstype, sizeof(fs->fstype), "ext3");
        else
            stp_scpy(fs->fstype, sizeof(fs->fstype), "ext2");
        set_uuid16(fs->uuid, sizeof(fs->uuid), b + 1128);
        set_label(fs->label, sizeof(fs->label), b + 1144, 16);
    } else if (has(b, len, 32769, "CD001", 5)) {
        stp_scpy(fs->fstype, sizeof(fs->fstype), "iso9660");
        if (len >= 32808 + 32)
            set_label(fs->label, sizeof(fs->label), b + 32808, 32);
    } else if (len >= 512 && b[510] == 0x55 && b[511] == 0xAA &&
               (has(b, len, 82, "FAT32   ", 8) || has(b, len, 54, "FAT", 3))) {
        int fat32 = has(b, len, 82, "FAT32   ", 8);
        size_t so = fat32 ? 67 : 39, lo = fat32 ? 71 : 43;

        stp_scpy(fs->fstype, sizeof(fs->fstype), "vfat");
        stp_scpy(fs->detail, sizeof(fs->detail),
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
    stp_scpy(fs->fstype, sizeof(fs->fstype), "unknown");
    fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) {
        stp_errf(err, errsz, "%s: %s", path, strerror(errno));
        return -1;
    }
    if (fstat(fd, &st) < 0 || !(S_ISBLK(st.st_mode) || S_ISREG(st.st_mode))) {
        stp_errf(err, errsz, "%s: not a block device or image file", path);
        close(fd);
        return -1;
    }
    buf = calloc(1, IDENT_LEN);
    if (!buf) {
        stp_errf(err, errsz, "out of memory");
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

static int read_ull(const char *path, unsigned long long *v)
{
    char b[64], *end;

    if (stp_read_small(path, b, sizeof(b)) < 0 || !b[0])
        return -1;
    errno = 0;
    *v = strtoull(b, &end, 10);
    return (*end || errno) ? -1 : 0;
}

int stp_list_dir(const char *path, char (*names)[40], int max)
{
    DIR *d = opendir(path);
    struct dirent *de;
    int n = 0;

    if (!d)
        return -1;
    while ((de = readdir(d)) != NULL && n < max) {
        if (de->d_name[0] == '.' || strlen(de->d_name) > 39)
            continue;
        stp_scpy(names[n++], 40, de->d_name);
    }
    closedir(d);
    qsort(names, (size_t)n, 40, cmp_str);
    return n;
}

static void fill_blk(const Storage *st, const char *disk_rel, StorageBlk *b)
{
    char p[PATH_MAX], v[96];
    unsigned long long x;

    if (stp_pj(p, sizeof(p), st, disk_rel) < 0)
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
            (void)stp_read_small(q, vendor, sizeof(vendor));
            snprintf(q, sizeof(q), "%s/device/model", p);
            (void)stp_read_small(q, model, sizeof(model));
            snprintf(v, sizeof(v), "%s%s%s", vendor, vendor[0] && model[0] ? " " : "", model);
            stp_scpy(b->model, sizeof(b->model), v);
        }
    }
}

/* Disks followed by their partitions. Returns the count. */
int stp_scan_blk(const Storage *st, StorageBlk *out, int max)
{
    char (*disks)[40] = malloc((size_t)MAX_BLK * 40), base[PATH_MAX];
    int n = 0, nd;

    if (!disks || stp_pj(base, sizeof(base), st, "/sys/block") < 0) {
        free(disks);
        return 0;
    }
    nd = stp_list_dir(base, disks, MAX_BLK);
    for (int i = 0; i < nd && n < max; i++) {
        const char *dn = disks[i];
        char rel[128], dp[PATH_MAX], (*subs)[40];
        StorageBlk *b = &out[n];
        int ns, first = n;

        if (!aperm_valid_devname(dn) || strncmp(dn, "ram", 3) == 0)
            continue;
        memset(b, 0, sizeof(*b));
        stp_scpy(b->name, sizeof(b->name), dn);
        snprintf(rel, sizeof(rel), "/sys/block/%s", dn);
        fill_blk(st, rel, b);
        if (strncmp(dn, "loop", 4) == 0 && b->size == 0)
            continue;
        n++;
        if (stp_pj(dp, sizeof(dp), st, rel) < 0)
            continue;
        subs = malloc((size_t)MAX_BLK * 40);
        if (!subs)
            continue;
        ns = stp_list_dir(dp, subs, MAX_BLK);
        for (int j = 0; j < ns && n < max; j++) {
            char pp[PATH_MAX + 80];
            struct stat sb;

            if (strncmp(subs[j], dn, strlen(dn)) != 0 || !aperm_valid_devname(subs[j]))
                continue;
            snprintf(pp, sizeof(pp), "%s/%s/partition", dp, subs[j]);
            if (stat(pp, &sb) != 0)
                continue;
            memset(&out[n], 0, sizeof(out[n]));
            stp_scpy(out[n].name, sizeof(out[n].name), subs[j]);
            stp_scpy(out[n].parent, sizeof(out[n].parent), dn);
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

int stp_blk_has(const StorageBlk *b, int n, const char *name)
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

int stp_opt_has(const char *opts, const char *want)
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
        stp_scpy(e->target, sizeof(e->target), tok[4]);
        stp_scpy(e->options, sizeof(e->options), tok[5]);
        stp_scpy(e->fstype, sizeof(e->fstype), tok[dash + 1]);
        stp_scpy(e->source, sizeof(e->source), tok[dash + 2]);
        stp_scpy(e->majmin, sizeof(e->majmin), tok[2]);
        e->ro = stp_opt_has(tok[5], "ro") || (dash + 3 < nt && stp_opt_has(tok[dash + 3], "ro"));
        n++;
    }
    free(copy);
    return n;
}

int stp_read_mounts(const Storage *st, StorageMountEnt **out)
{
    char p[PATH_MAX], *txt;
    int n;

    *out = NULL;
    if (stp_pj(p, sizeof(p), st, "/proc/self/mountinfo") < 0)
        return -1;
    txt = stp_slurp(p, 1 << 20);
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

const StorageMountEnt *stp_find_target(const StorageMountEnt *m, int n, const char *target)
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

int stp_valid_defname(const char *s)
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

int stp_validate_source(const char *src, char *err, size_t errsz)
{
    if (strncmp(src, "/dev/", 5) == 0) {
        if (!aperm_valid_devname(src + 5)) {
            stp_errf(err, errsz, "SOURCE: invalid device name");
            return -1;
        }
    } else if (strncmp(src, "UUID=", 5) == 0) {
        if (!valid_tag(src + 5, 40, 0)) {
            stp_errf(err, errsz, "SOURCE: invalid UUID");
            return -1;
        }
    } else if (strncmp(src, "LABEL=", 6) == 0) {
        if (!valid_tag(src + 6, 32, 1)) {
            stp_errf(err, errsz, "SOURCE: invalid label");
            return -1;
        }
    } else {
        stp_errf(err, errsz, "SOURCE must be /dev/NAME, UUID=... or LABEL=...");
        return -1;
    }
    return 0;
}

/* Type allow-list + option allow-list + contradictions; reports which of ro/rw/exec/noexec were seen. */
int stp_validate_type_opts(const char *type, const char *options, int *ro, int *rw, int *ex, int *nex, char *err, size_t errsz)
{
    *ro = *rw = *ex = *nex = 0;
    if (!in_list(kTypes, type, strlen(type))) {
        stp_errf(err, errsz, "TYPE '%.16s' is not allowed", type);
        return -1;
    }
    for (const char *p = options; *p;) {
        const char *e = strchr(p, ',');
        size_t n = e ? (size_t)(e - p) : strlen(p);

        if (n == 0 || !in_list(kOpts, p, n)) {
            stp_errf(err, errsz, "OPTIONS: '%.*s' is not allowed", (int)(n > 20 ? 20 : n), p);
            return -1;
        }
        if (n == 2 && strncmp(p, "ro", 2) == 0) *ro = 1;
        if (n == 2 && strncmp(p, "rw", 2) == 0) *rw = 1;
        if (n == 6 && strncmp(p, "noexec", 6) == 0) *nex = 1;
        if (n == 4 && strncmp(p, "exec", 4) == 0) *ex = 1;
        if (!e)
            break;
        p = e + 1;
        if (!*p) {
            stp_errf(err, errsz, "OPTIONS: trailing comma");
            return -1;
        }
    }
    return 0;
}

int storage_validate_def(const StorageDef *d, char *err, size_t errsz)
{
    int ro = 0, rw = 0, ex = 0, nex = 0;
    const char *src = d->source;

    if (!stp_valid_defname(d->name)) {
        stp_errf(err, errsz, "invalid definition name");
        return -1;
    }
    if (stp_validate_source(src, err, errsz) < 0)
        return -1;
    if (!aperm_valid_abs_path(d->target, 255)) {
        stp_errf(err, errsz, "TARGET: not a valid absolute path");
        return -1;
    }
    {
        int ok = 0;

        for (const char *const *p = kPrefix; *p; p++)
            if (strncmp(d->target, *p, strlen(*p)) == 0 && d->target[strlen(*p)] != '\0')
                ok = 1;
        if (!ok) {
            stp_errf(err, errsz, "TARGET must be below /mnt, /media or /srv");
            return -1;
        }
    }
    if (stp_validate_type_opts(d->type, d->options, &ro, &rw, &ex, &nex, err, errsz) < 0)
        return -1;
    if ((ro && rw) || (ex && nex)) {
        stp_errf(err, errsz, "OPTIONS: contradictory options");
        return -1;
    }
    return 0;
}

unsigned long storage_def_flags_opts(const char *opts)
{
    unsigned long f = MS_NOSUID | MS_NODEV;

    if (stp_opt_has(opts, "ro")) f |= MS_RDONLY;
    if (stp_opt_has(opts, "noexec")) f |= MS_NOEXEC;
    if (stp_opt_has(opts, "noatime")) f |= MS_NOATIME;
    if (stp_opt_has(opts, "relatime")) f |= MS_RELATIME;
    if (stp_opt_has(opts, "nodiratime")) f |= MS_NODIRATIME;
    if (stp_opt_has(opts, "sync")) f |= MS_SYNCHRONOUS;
    return f;
}

unsigned long storage_def_flags(const StorageDef *d)
{
    return storage_def_flags_opts(d->options);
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
    int seen_src = 0, seen_tgt = 0, seen_type = 0, seen_opt = 0, seen_auto = 0, seen_pass = 0, lineno = 0;

    memset(d, 0, sizeof(*d));
    if (!stp_valid_defname(name) || strlen(name) > 32) {
        stp_errf(err, errsz, "invalid definition name");
        return -1;
    }
    stp_scpy(d->name, sizeof(d->name), name);
    if (!text || strlen(text) > DEF_MAX) {
        stp_errf(err, errsz, "definition missing or larger than %d bytes", DEF_MAX);
        return -1;
    }
    if (strchr(text, '\r')) {
        stp_errf(err, errsz, "carriage return in definition (use Unix line endings)");
        return -1;
    }
    copy = strdup(text);
    if (!copy) {
        stp_errf(err, errsz, "out of memory");
        return -1;
    }
    /* iterate lines manually so empty lines keep numbering */
    for (line = copy; line && *line; ) {
        char *nl = strchr(line, '\n'), *eq, *k, *v;

        if (nl)
            *nl = '\0';
        lineno++;
        if (strlen(line) > LINE_MAX_) {
            stp_errf(err, errsz, "line %d longer than %d bytes", lineno, LINE_MAX_);
            goto bad;
        }
        k = trim(line);
        if (*k && *k != '#') {
            eq = strchr(k, '=');
            if (!eq) {
                stp_errf(err, errsz, "line %d: expected KEY=VALUE", lineno);
                goto bad;
            }
            *eq = '\0';
            v = trim(eq + 1);
            k = trim(k);
            if (strcmp(k, "SOURCE") == 0 && !seen_src++) {
                if (strlen(v) >= sizeof(d->source)) { stp_errf(err, errsz, "line %d: SOURCE too long", lineno); goto bad; }
                stp_scpy(d->source, sizeof(d->source), v);
            } else if (strcmp(k, "TARGET") == 0 && !seen_tgt++) {
                if (strlen(v) >= sizeof(d->target)) { stp_errf(err, errsz, "line %d: TARGET too long", lineno); goto bad; }
                stp_scpy(d->target, sizeof(d->target), v);
            } else if (strcmp(k, "TYPE") == 0 && !seen_type++) {
                if (strlen(v) >= sizeof(d->type)) { stp_errf(err, errsz, "line %d: TYPE too long", lineno); goto bad; }
                stp_scpy(d->type, sizeof(d->type), v);
            } else if (strcmp(k, "OPTIONS") == 0 && !seen_opt++) {
                if (strlen(v) >= sizeof(d->options)) { stp_errf(err, errsz, "line %d: OPTIONS too long", lineno); goto bad; }
                stp_scpy(d->options, sizeof(d->options), v);
            } else if (strcmp(k, "AUTO") == 0 && !seen_auto++) {
                if (strcmp(v, "yes") == 0) d->automount = 1;
                else if (strcmp(v, "no") == 0) d->automount = 0;
                else { stp_errf(err, errsz, "line %d: AUTO must be yes or no", lineno); goto bad; }
            } else if (strcmp(k, "PASS") == 0 && !seen_pass++) {
                if (strcmp(v, "0") == 0 || strcmp(v, "1") == 0 || strcmp(v, "2") == 0) d->pass = v[0] - '0';
                else { stp_errf(err, errsz, "line %d: PASS must be 0, 1 or 2", lineno); goto bad; }
            } else {
                stp_errf(err, errsz, "line %d: unknown or duplicate key '%.20s'", lineno, k);
                goto bad;
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    free(copy);
    if (!seen_src || !seen_tgt || !seen_type) {
        stp_errf(err, errsz, "SOURCE, TARGET and TYPE are required");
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
int stp_load_def(const Storage *st, const char *name, StorageDef *d, char *err, size_t errsz)
{
    char rel[128], p[PATH_MAX], *txt;
    struct stat sb;
    int rc;

    if (!stp_valid_defname(name)) {
        stp_errf(err, errsz, "invalid definition name");
        return -1;
    }
    snprintf(rel, sizeof(rel), "/etc/aether/mounts.d/%s.mount", name);
    if (stp_pj(p, sizeof(p), st, rel) < 0)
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

int stp_load_all_defs(const Storage *st, StorageDefEntry *out, int max)
{
    char dir[PATH_MAX], (*names)[40] = malloc((size_t)MAX_DEFS * 40);
    int n = 0, nn;

    if (!names || stp_pj(dir, sizeof(dir), st, "/etc/aether/mounts.d") < 0) {
        free(names);
        return 0;
    }
    nn = stp_list_dir(dir, names, MAX_DEFS);
    for (int i = 0; i < nn && n < max; i++) {
        size_t l = strlen(names[i]);
        char nm[40], e[160] = "";
        int rc;

        if (l < 7 || strcmp(names[i] + l - 6, ".mount") != 0)
            continue;
        memcpy(nm, names[i], l - 6);
        nm[l - 6] = '\0';
        if (!stp_valid_defname(nm))
            continue;
        memset(&out[n], 0, sizeof(out[n]));
        rc = stp_load_def(st, nm, &out[n].d, e, sizeof(e));
        out[n].valid = rc == 0;
        if (rc != 0) {
            stp_scpy(out[n].d.name, sizeof(out[n].d.name), nm);
            stp_scpy(out[n].err, sizeof(out[n].err), rc == 1 ? "disappeared" : e);
        }
        n++;
    }
    free(names);
    return n;
}

/* ----------------------------------------------------------------- source resolution */

/* Resolve a definition source to a logical "/dev/NAME". 0 ok; -1 not found; -2 ambiguous/other (err set). */
int stp_resolve_source(const Storage *st, const char *source, char *node, size_t nsz, char *err, size_t errsz)
{
    StorageBlk *b = malloc(sizeof(*b) * MAX_BLK);
    int nb, found = 0, rc = -1;
    char match[40] = "";

    if (!b)
        return -2;
    nb = stp_scan_blk(st, b, MAX_BLK);
    if (strncmp(source, "/dev/", 5) == 0) {
        if (stp_blk_has(b, nb, source + 5)) {
            stp_scpy(node, nsz, source);
            rc = 0;
        } else {
            stp_errf(err, errsz, "%s is not a known block device", source);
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
        if (stp_pj(p, sizeof(p), st, e) < 0 || storage_identify(p, &fs, NULL, 0) < 0)
            continue;
        if ((strncmp(source, "UUID=", 5) == 0 && fs.uuid[0] && strcasecmp(fs.uuid, source + 5) == 0) ||
            (strncmp(source, "LABEL=", 6) == 0 && fs.label[0] && strcmp(fs.label, source + 6) == 0)) {
            found++;
            stp_scpy(match, sizeof(match), b[i].name);
        }
    }
    free(b);
    if (found == 1) {
        snprintf(node, nsz, "/dev/%s", match);
        return 0;
    }
    if (found > 1) {
        stp_errf(err, errsz, "%s matches %d devices (ambiguous)", source, found);
        return -2;
    }
    stp_errf(err, errsz, "no device matches %s", source);
    return -1;
}

int stp_type_matches(const char *def_type, const char *ident)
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
    st->ops.run = ops ? ops->run : NULL;            /* NULL = storage_run_program */
    return st;
}

void storage_free(Storage *st)
{
    free(st);
}

/* ------------------------------------------------------------------- mount / umount */

/* ---------------------------------------------------------------- mount specs (definitions + fstab) */

typedef struct {
    char name[40];                       /* definition name, "" for an fstab entry */
    char source[128], target[256], type[32], options[128];
    int  pass;                           /* 0 = no fsck, 1 / 2 = fsck before mounting (ext2/3/4) */
    int  boot;                           /* mount at boot (AUTO=yes / not noauto) */
    int  nofail;                         /* a missing device is "absent", not "failed" */
    int  from_fstab;
} StorageSpec;

#define STATE_REL "/run/aether/storage-state"
#define STATE_MAX 64

static void spec_from_def(StorageSpec *sp, const StorageDef *d)
{
    memset(sp, 0, sizeof(*sp));
    stp_scpy(sp->name, sizeof(sp->name), d->name);
    stp_scpy(sp->source, sizeof(sp->source), d->source);
    stp_scpy(sp->target, sizeof(sp->target), d->target);
    stp_scpy(sp->type, sizeof(sp->type), d->type);
    stp_scpy(sp->options, sizeof(sp->options), d->options);
    sp->pass = d->pass;
    sp->boot = d->automount;
    sp->nofail = stp_opt_has(d->options, "nofail");
}

static void spec_from_fstab(StorageSpec *sp, const StorageFstabEnt *e)
{
    memset(sp, 0, sizeof(*sp));
    stp_scpy(sp->source, sizeof(sp->source), e->source);
    stp_scpy(sp->target, sizeof(sp->target), e->target);
    stp_scpy(sp->type, sizeof(sp->type), e->type);
    stp_scpy(sp->options, sizeof(sp->options), e->options);
    sp->pass = e->pass;
    sp->boot = !stp_opt_has(e->options, "noauto");
    sp->nofail = stp_opt_has(e->options, "nofail");
    sp->from_fstab = 1;
}

static int fsck_timeout(const Storage *st)
{
    const char *e = st->root[0] ? getenv("AETHER_FSCK_TIMEOUT") : NULL;    /* test trees only */
    int v = e ? atoi(e) : 0;

    return v > 0 ? v : STORAGE_FSCK_DEFAULT_TIMEOUT_S;
}

/* Returns the number of entries, 0 if there is no fstab, -1 (err) if it is unsafe to trust. */
static int fstab_load(const Storage *st, StorageFstabEnt *out, int max, char *err, size_t errsz)
{
    char p[PATH_MAX], *txt;
    struct stat sb;
    int n;

    if (stp_pj(p, sizeof(p), st, "/etc/aether/fstab") < 0)
        return -1;
    if (lstat(p, &sb) != 0 && errno == ENOENT)
        return 0;
    if (owner_check_needed(st) && aperm_check_file(p, (uid_t)-1, 022, err, errsz) < 0)
        return -1;
    txt = aperm_read_file(p, 16384, NULL, err, errsz);
    if (!txt)
        return -1;
    n = storage_parse_fstab(txt, out, max);
    free(txt);
    return n;
}

/* All specs stored manages: valid managed fstab entries first (file order), then valid definitions whose target is not
 * already taken. Caller frees. Invalid entries are reported through *ninvalid (and logged by the boot pass). */
static StorageSpec *specs_load(const Storage *st, int *n, int *ninvalid, char (*bad)[160], int maxbad)
{
    StorageFstabEnt *fe = malloc(sizeof(*fe) * STP_MAX_FSTAB);
    StorageDefEntry *de = malloc(sizeof(*de) * STP_MAX_DEFS);
    StorageSpec *sp = malloc(sizeof(*sp) * (STP_MAX_FSTAB + STP_MAX_DEFS));
    char err[200];
    int nf, nd, k = 0, nbad = 0;

    *n = 0;
    if (ninvalid) *ninvalid = 0;
    if (!fe || !de || !sp) {
        free(fe); free(de); free(sp);
        return NULL;
    }
    nf = fstab_load(st, fe, STP_MAX_FSTAB, err, sizeof(err));
    if (nf < 0) {
        if (bad && nbad < maxbad) snprintf(bad[nbad], 160, "/etc/aether/fstab: %.120s", err);
        nbad++;
        nf = 0;
    }
    for (int i = 0; i < nf; i++) {
        if (!fe[i].managed && fe[i].valid)
            continue;
        if (!fe[i].valid) {
            if (bad && nbad < maxbad) snprintf(bad[nbad], 160, "fstab line %d: %.120s", fe[i].line, fe[i].err);
            nbad++;
            continue;
        }
        spec_from_fstab(&sp[k++], &fe[i]);
    }
    nd = stp_load_all_defs(st, de, STP_MAX_DEFS);
    for (int i = 0; i < nd; i++) {
        int dup = 0;

        if (!de[i].valid) {
            if (bad && nbad < maxbad) snprintf(bad[nbad], 160, "%.32s: %.120s", de[i].d.name, de[i].err);
            nbad++;
            continue;
        }
        for (int j = 0; j < k; j++)
            if (strcmp(sp[j].target, de[i].d.target) == 0) dup = 1;
        if (!dup)
            spec_from_def(&sp[k++], &de[i].d);
    }
    free(fe);
    free(de);
    *n = k;
    if (ninvalid) *ninvalid = nbad;
    return sp;
}

/* 0 found, 1 not found, -1 invalid (err). "/path" matches an fstab/definition target; "name" a definition name. */
static int spec_lookup(const Storage *st, const char *arg, StorageSpec *out, char *err, size_t errsz)
{
    if (arg[0] == '/') {
        StorageSpec *sp;
        int n, found = 1;

        sp = specs_load(st, &n, NULL, NULL, 0);
        if (!sp) { stp_errf(err, errsz, "out of memory"); return -1; }
        for (int i = 0; i < n; i++)
            if (strcmp(sp[i].target, arg) == 0) { *out = sp[i]; found = 0; break; }
        free(sp);
        return found;
    } else {
        StorageDef d;
        int rc = stp_load_def(st, arg, &d, err, errsz);

        if (rc == 0) spec_from_def(out, &d);
        return rc;
    }
}

/* ------------------------------------------------------------------------------- persistent state */

static void sanitize(char *s)
{
    for (; *s; s++)
        if (*s == '\t' || *s == '\n' || *s == '\r') *s = ' ';
}

int storage_state_read(const Storage *st, StorageStateEnt *out, int max)
{
    char p[PATH_MAX], *txt, *line, *save = NULL;
    int n = 0;

    if (stp_pj(p, sizeof(p), st, STATE_REL) < 0 || !(txt = stp_slurp(p, 65536)))
        return 0;
    for (line = strtok_r(txt, "\n", &save); line && n < max; line = strtok_r(NULL, "\n", &save)) {
        char *f[4], *c = line;
        int nf = 0;

        if (*line == '#') continue;
        f[nf++] = c;
        while (nf < 4 && (c = strchr(c, '\t'))) { *c++ = '\0'; f[nf++] = c; }
        if (nf < 4 || f[0][0] != '/') continue;
        stp_scpy(out[n].target, sizeof(out[n].target), f[0]);
        stp_scpy(out[n].state, sizeof(out[n].state), f[1]);
        stp_scpy(out[n].fsck, sizeof(out[n].fsck), f[2]);
        stp_scpy(out[n].reason, sizeof(out[n].reason), f[3]);
        n++;
    }
    free(txt);
    return n;
}

void stp_state_record(Storage *st, const char *target, const char *state, const char *fsck, const char *reason)
{
    StorageStateEnt *e = malloc(sizeof(*e) * (STATE_MAX + 1));
    char p[PATH_MAX], dir[PATH_MAX], err[200], *buf, *slash;
    size_t len = 0, cap = (size_t)(STATE_MAX + 1) * 512 + 64;
    int n, found = 0;

    if (!e)
        return;
    n = storage_state_read(st, e, STATE_MAX);
    for (int i = 0; i < n; i++)
        if (strcmp(e[i].target, target) == 0) {
            found = 1;
            stp_scpy(e[i].state, sizeof(e[i].state), state);
            stp_scpy(e[i].fsck, sizeof(e[i].fsck), fsck);
            stp_scpy(e[i].reason, sizeof(e[i].reason), reason);
        }
    if (!found && n < STATE_MAX) {
        stp_scpy(e[n].target, sizeof(e[n].target), target);
        stp_scpy(e[n].state, sizeof(e[n].state), state);
        stp_scpy(e[n].fsck, sizeof(e[n].fsck), fsck);
        stp_scpy(e[n].reason, sizeof(e[n].reason), reason);
        n++;
    }
    buf = malloc(cap);
    if (!buf || stp_pj(p, sizeof(p), st, STATE_REL) < 0) {
        free(buf);
        free(e);
        return;
    }
    len = (size_t)snprintf(buf, cap, "# aether storage state v1: target<TAB>state<TAB>fsck<TAB>reason\n");
    for (int i = 0; i < n && len + 600 < cap; i++) {
        sanitize(e[i].reason); sanitize(e[i].state); sanitize(e[i].fsck);
        len += (size_t)snprintf(buf + len, cap - len, "%s\t%s\t%s\t%s\n", e[i].target, e[i].state, e[i].fsck, e[i].reason);
    }
    stp_scpy(dir, sizeof(dir), p);
    slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        (void)aperm_ensure_dir(dir, 0755, geteuid(), getegid(), err, sizeof(err));
    }
    (void)aperm_write_file_atomic(p, buf, len, 0644, (uid_t)-1, (gid_t)-1, err, sizeof(err));
    free(buf);
    free(e);
}

/* ------------------------------------------------------------------------------------ mounting */

#define MFAIL(code, ...) do { \
        char why_[512]; \
        snprintf(why_, sizeof(why_), __VA_ARGS__); \
        stp_state_record(st, sp->target, (code) == AIPC_E_NOT_FOUND && sp->nofail ? "absent" : "failed", "-", why_); \
        return aipc_fail(r, (code), "%s", why_); \
    } while (0)

/* Fall back to read-only only for failures where read-only can plausibly succeed (write-protected device, I/O or
 * metadata trouble, rw-only feature flags). EPERM, EBUSY, ENOENT, ENOMEM ... would fail identically read-only. */
static int ro_may_help(int e)
{
    return e == EROFS || e == EIO || e == EUCLEAN || e == EBADMSG || e == EINVAL;
}

static int mount_spec(Storage *st, const StorageSpec *sp, const StorageFsckResult *pre, AipcReply *r)
{
    StorageMountEnt *m = NULL;
    StorageFs fs;
    StorageFsckResult fr;
    char err[200], node[64], jsrc[PATH_MAX], jtgt[PATH_MAX], rp[PATH_MAX], rr[PATH_MAX], want[PATH_MAX * 2], reason[200] = "";
    const char *label = sp->name[0] ? sp->name : sp->target, *data = NULL;
    unsigned long flags;
    struct stat sb;
    int nm, rc, degraded = 0, ext34;

    rc = stp_resolve_source(st, sp->source, node, sizeof(node), err, sizeof(err));
    if (rc != 0)
        MFAIL(rc == -1 ? AIPC_E_NOT_FOUND : AIPC_E_FAILED, "%s", err);
    if (stp_pj(jsrc, sizeof(jsrc), st, node) < 0 || stp_pj(jtgt, sizeof(jtgt), st, sp->target) < 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "path too long");
    if (storage_identify(jsrc, &fs, err, sizeof(err)) < 0)
        MFAIL(AIPC_E_FAILED, "cannot identify %s: %s", node, err);
    if (!stp_type_matches(sp->type, fs.fstype))
        MFAIL(AIPC_E_FAILED, "refusing: %s holds '%s' but the definition says %s", node, fs.fstype, sp->type);
    nm = stp_read_mounts(st, &m);
    if (nm < 0)
        return aipc_fail(r, AIPC_E_FAILED, "cannot read the mount table");
    if (stp_find_target(m, nm, sp->target)) {
        free(m);
        return aipc_fail(r, AIPC_E_BUSY, "something is already mounted at %s", sp->target);
    }
    for (int i = 0; i < nm; i++)
        if (strcmp(m[i].source, node) == 0) {
            char at[64];

            stp_scpy(at, sizeof(at), m[i].target);
            free(m);
            return aipc_fail(r, AIPC_E_BUSY, "%s is already mounted at %s", node, at);
        }
    free(m);
    if (lstat(jtgt, &sb) != 0) {
        if (errno != ENOENT)
            MFAIL(AIPC_E_FAILED, "%s: %s", sp->target, strerror(errno));
        if (aperm_ensure_dir(jtgt, 0755, geteuid(), getegid(), err, sizeof(err)) < 0)
            MFAIL(AIPC_E_FAILED, "cannot create mount point: %s", err);
    } else if (!S_ISDIR(sb.st_mode)) {
        MFAIL(AIPC_E_FAILED, "%s exists and is not a directory", sp->target);
    }
    if (!realpath(jtgt, rp) || !realpath(st->root[0] ? st->root : "/", rr))
        MFAIL(AIPC_E_FAILED, "cannot resolve %s", sp->target);
    snprintf(want, sizeof(want), "%s%s", strcmp(rr, "/") == 0 ? "" : rr, sp->target);
    if (strcmp(rp, want) != 0)
        MFAIL(AIPC_E_FAILED, "refusing: mount point path contains a symbolic link");

    /* ---- fsck policy: see fsck.c. Only ext2/3/4 have a checker; PASS=0 means "never". ---- */
    memset(&fr, 0, sizeof(fr));
    fr.verdict = STORAGE_FSCK_SKIPPED;
    fr.exit_code = -1;
    if (sp->pass > 0) {
        if (!storage_fsck_supported(sp->type)) {
            aipc_reply_line(r, "note %s: PASS=%d ignored, there is no checker for %s", label, sp->pass, sp->type);
        } else if (pre) {
            fr = *pre;
        } else {
            stp_fsck_run(st, jsrc, 0, fsck_timeout(st), &fr);
        }
    }
    if (fr.verdict != STORAGE_FSCK_SKIPPED)
        aipc_reply_line(r, "fsck %s: %s (%s)", node, storage_fsck_verdict_name(fr.verdict), fr.note);

    flags = storage_def_flags_opts(sp->options);
    ext34 = strcmp(sp->type, "ext3") == 0 || strcmp(sp->type, "ext4") == 0;
    if (!storage_fsck_allows_rw(fr.verdict)) {
        /* Not trusted for writing: read-only, and (ext3/4) without replaying the journal, which would write. */
        flags |= MS_RDONLY;
        if (ext34) data = "noload";
        degraded = 1;
        snprintf(reason, sizeof(reason), "fsck %s (%.100s): mounted read-only", storage_fsck_verdict_name(fr.verdict), fr.note);
    }
    if (st->ops.mount(jsrc, jtgt, sp->type, flags, data) != 0) {
        int e1 = errno;

        if (!(flags & MS_RDONLY) && ro_may_help(e1) && st->ops.mount(jsrc, jtgt, sp->type, flags | MS_RDONLY, NULL) == 0) {
            degraded = 1;
            snprintf(reason, sizeof(reason), "read-write mount failed (%.60s): mounted read-only", strerror(e1));
        } else {
            MFAIL(AIPC_E_FAILED, "mount failed: %s%s", strerror(e1),
                  degraded ? " (read-only fallback after a failed fsck did not work either)" : "");
        }
    }
    aipc_reply_line(r, "mounted %s: %s -> %s (%s, nosuid,nodev%s%s)", label, node, sp->target, sp->type,
                    sp->options[0] ? "," : "", sp->options);
    if (degraded) {
        aipc_reply_line(r, "DEGRADED %s: %s", sp->target, reason);
        stp_state_record(st, sp->target, "degraded", storage_fsck_verdict_name(fr.verdict), reason);
    } else {
        stp_state_record(st, sp->target, "ok", fr.verdict == STORAGE_FSCK_SKIPPED ? "-" : storage_fsck_verdict_name(fr.verdict), "");
    }
    return 0;
}

static int do_mount(Storage *st, const char *name, AipcReply *r)
{
    StorageSpec sp;
    char err[200];
    int rc = spec_lookup(st, name, &sp, err, sizeof(err));

    if (rc == 1)
        return aipc_fail(r, AIPC_E_NOT_FOUND, name[0] == '/' ? "nothing in fstab or the definitions has target %s"
                                                              : "no mount definition named %s", name);
    if (rc < 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "definition %s: %s", name, err);
    return mount_spec(st, &sp, NULL, r);
}

static int do_umount(Storage *st, const char *name, AipcReply *r)
{
    StorageSpec sp;
    StorageMountEnt *m = NULL;
    const StorageMountEnt *e;
    char err[200], node[64], jtgt[PATH_MAX];
    const char *label;
    int nm, rc;

    rc = spec_lookup(st, name, &sp, err, sizeof(err));
    if (rc == 1)
        return aipc_fail(r, AIPC_E_NOT_FOUND, name[0] == '/' ? "nothing in fstab or the definitions has target %s"
                                                              : "no mount definition named %s", name);
    if (rc < 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "definition %s: %s", name, err);
    label = sp.name[0] ? sp.name : sp.target;
    nm = stp_read_mounts(st, &m);
    if (nm < 0)
        return aipc_fail(r, AIPC_E_FAILED, "cannot read the mount table");
    e = stp_find_target(m, nm, sp.target);
    if (!e) {
        free(m);
        return aipc_fail(r, AIPC_E_FAILED, "%s is not mounted at %s", label, sp.target);
    }
    if (stp_resolve_source(st, sp.source, node, sizeof(node), err, sizeof(err)) != 0 || strcmp(e->source, node) != 0) {
        free(m);
        return aipc_fail(r, AIPC_E_FAILED, "refusing: what is mounted at %s was not mounted from this definition's source", sp.target);
    }
    free(m);
    if (stp_pj(jtgt, sizeof(jtgt), st, sp.target) < 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "path too long");
    sync();
    if (st->ops.umount(jtgt) != 0) {
        int e2 = errno;

        return aipc_fail(r, e2 == EBUSY ? AIPC_E_BUSY : AIPC_E_FAILED, "umount failed: %s",
                         e2 == EBUSY ? "target is busy (files or processes are using it)" : strerror(e2));
    }
    stp_state_record(st, sp.target, "unmounted", "-", "");
    aipc_reply_line(r, "unmounted %s from %s", label, sp.target);
    return 0;
}

/* Emit the lines of a finished per-entry reply into the log and/or the caller's reply. */
static void emit_text(FILE *log, AipcReply *out, const char *text, const char *prefix)
{
    char *copy = strdup(text), *save = NULL, *l;

    if (!copy)
        return;
    for (l = strtok_r(copy, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        if (l[0] == 'd' && l[1] == ' ')        /* strip the aipc line framing ("d <text>") */
            l += 2;
        else if (strcmp(l, ".") == 0 || strncmp(l, "aipc1 ", 6) == 0)
            continue;
        if (log && strncmp(l, "mounted ", 8) != 0) fprintf(log, "stored: %s%s\n", prefix, l);
        if (out) aipc_reply_line(out, "%s%s", prefix, l);
    }
    free(copy);
}

/* The boot / mount-all pass. fsck runs first, in PASS order (1 then 2), then entries are mounted in file order. A failure of
 * one entry never stops the others and never fails the pass: the system must boot and report what is degraded. */
static int boot_pass(Storage *st, FILE *log, AipcReply *out, int *ndeg_out)
{
    StorageSpec *sp;
    StorageFsckResult *pre;
    char (*bad)[160] = malloc(160 * 16);
    int n, nbad = 0, ok = 0, ndeg = 0;

    sp = specs_load(st, &n, &nbad, bad, 16);
    pre = sp && n > 0 ? calloc((size_t)n, sizeof(*pre)) : NULL;
    if (!sp || (n > 0 && !pre) || !bad) {
        free(sp); free(pre); free(bad);
        return 0;
    }
    for (int i = 0; i < nbad && i < 16; i++)
        emit_text(log, out, bad[i], "skipping ");
    for (int pass = 1; pass <= 2; pass++)
        for (int i = 0; i < n; i++) {
            StorageMountEnt *m = NULL;
            char err[200], node[64], jsrc[PATH_MAX];
            StorageFs fs;
            int nm, mounted = 0;

            if (sp[i].pass != pass || !sp[i].boot || !storage_fsck_supported(sp[i].type))
                continue;
            if (stp_resolve_source(st, sp[i].source, node, sizeof(node), err, sizeof(err)) != 0)
                continue;                                 /* mount_spec reports the missing device */
            nm = stp_read_mounts(st, &m);
            for (int k = 0; k < nm; k++)
                if (strcmp(m[k].target, sp[i].target) == 0 || strcmp(m[k].source, node) == 0) mounted = 1;
            free(m);
            if (mounted || stp_pj(jsrc, sizeof(jsrc), st, node) < 0 || storage_identify(jsrc, &fs, err, sizeof(err)) < 0 ||
                !stp_type_matches(sp[i].type, fs.fstype))
                continue;
            stp_fsck_run(st, jsrc, 0, fsck_timeout(st), &pre[i]);
        }
    for (int i = 0; i < n; i++) {
        char buf[2048];
        AipcReply tr;
        StorageMountEnt *m = NULL;
        int nm, rc, there = 0;

        if (!sp[i].boot)
            continue;
        nm = stp_read_mounts(st, &m);
        if (nm >= 0 && stp_find_target(m, nm, sp[i].target)) there = 1;
        free(m);
        if (there) {
            if (log) fprintf(log, "stored: %s already mounted\n", sp[i].target);
            continue;
        }
        memset(&tr, 0, sizeof(tr));
        tr.buf = buf;
        tr.sz = sizeof(buf);
        buf[0] = '\0';
        rc = mount_spec(st, &sp[i], pre[i].verdict != STORAGE_FSCK_SKIPPED || pre[i].exit_code != 0 ? &pre[i] : NULL, &tr);
        if (rc == 0) {
            ok++;
            if (strstr(buf, "DEGRADED ")) ndeg++;
            if (log) fprintf(log, "stored: automounted %s at %s\n", sp[i].name[0] ? sp[i].name : sp[i].target, sp[i].target);
            emit_text(log, out, buf, "");
        } else if (rc == AIPC_E_NOT_FOUND && sp[i].nofail) {
            /* An optional device that is not there is a normal condition (state "absent"), not a degradation. */
            if (log) fprintf(log, "stored: %s absent (nofail): %s\n", sp[i].target, tr.msg);
            if (out) aipc_reply_line(out, "absent %s: %s", sp[i].target, tr.msg);
        } else {
            ndeg++;
            if (log) fprintf(log, "stored: automount of %s failed: %s\n", sp[i].name[0] ? sp[i].name : sp[i].target, tr.msg);
            if (out) aipc_reply_line(out, "FAILED %s: %s", sp[i].target, tr.msg);
        }
    }
    free(sp);
    free(pre);
    free(bad);
    if (ndeg_out) *ndeg_out = ndeg;
    return ok;
}

int storage_automount(Storage *st, FILE *log)
{
    return boot_pass(st, log, NULL, NULL);
}

/* Orderly shutdown: sync, unmount what stored manages in reverse mount order, remount busy ones read-only. */
int storage_shutdown(Storage *st, FILE *log)
{
    StorageSpec *sp;
    char (*done)[256];
    int n, clean = 0, ndone = 0;

    sp = specs_load(st, &n, NULL, NULL, 0);
    done = calloc(STP_MAX_MNT, sizeof(*done));
    if (!sp || !done) {
        free(sp); free(done);
        return 0;
    }
    sync();
    for (int attempt = 0; attempt < 4; attempt++) {
        StorageMountEnt *m = NULL;
        int nm = stp_read_mounts(st, &m), pending = 0;

        if (nm < 0)
            break;
        for (int i = nm - 1; i >= 0; i--) {
            int mine = 0, was_done = 0;
            char jt[PATH_MAX];

            for (int k = 0; k < n; k++)
                if (strcmp(sp[k].target, m[i].target) == 0) mine = 1;
            for (int k = 0; k < ndone; k++)
                if (strcmp(done[k], m[i].target) == 0) was_done = 1;
            if (!mine || was_done)
                continue;
            if (stp_pj(jt, sizeof(jt), st, m[i].target) < 0)
                continue;
            if (st->ops.umount(jt) == 0) {
                if (ndone < STP_MAX_MNT) stp_scpy(done[ndone++], sizeof(done[0]), m[i].target);
                clean++;
                if (log) fprintf(log, "stored: unmounted %s\n", m[i].target);
                stp_state_record(st, m[i].target, "unmounted", "-", "orderly shutdown");
            } else if (errno == EBUSY) {
                pending++;
                if (attempt == 3) {
                    if (ndone < STP_MAX_MNT) stp_scpy(done[ndone++], sizeof(done[0]), m[i].target);
                    if (st->ops.mount(NULL, jt, NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0) {
                        if (log) fprintf(log, "stored: %s is busy; remounted read-only instead\n", m[i].target);
                    } else if (log) {
                        fprintf(log, "stored: %s is busy and could not be remounted read-only: %s\n", m[i].target, strerror(errno));
                    }
                }
            } else if (log) {
                fprintf(log, "stored: cannot unmount %s: %s\n", m[i].target, strerror(errno));
            }
        }
        free(m);
        if (!pending)
            break;
        sync();
        usleep(200000);
    }
    free(sp);
    free(done);
    return clean;
}



/* --------------------------------------------------------------------------- handlers */

static int h_devices(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Storage *st = ctx;
    StorageBlk *b = malloc(sizeof(*b) * MAX_BLK);
    int n;

    (void)who; (void)argc; (void)argv;
    if (!b)
        return aipc_fail(r, AIPC_E_FAILED, "out of memory");
    n = stp_scan_blk(st, b, MAX_BLK);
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
    StorageBlk *b = malloc(sizeof(*b) * MAX_BLK);
    int n;

    (void)who; (void)argc; (void)argv;
    if (!b)
        return aipc_fail(r, AIPC_E_FAILED, "out of memory");
    n = stp_scan_blk(st, b, MAX_BLK);
    aipc_reply_line(r, "%-14s %-9s %-8s %-18s %s", "NAME", "FSTYPE", "DETAIL", "LABEL", "UUID");
    for (int i = 0; i < n; i++) {
        char p[PATH_MAX], e[160];
        StorageFs fs;

        if (!b[i].part && b[i].nparts > 0)
            continue;                         /* a partitioned disk holds a partition table */
        snprintf(e, sizeof(e), "/dev/%s", b[i].name);
        if (stp_pj(p, sizeof(p), st, e) < 0 || storage_identify(p, &fs, e, sizeof(e)) < 0) {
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
    n = stp_read_mounts(st, &m);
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
    StorageBlk *b = malloc(sizeof(*b) * MAX_BLK);
    StorageDefEntry *defs = malloc(sizeof(*defs) * MAX_DEFS);
    StorageMountEnt *m = NULL;
    int nb, nd, nm, parts = 0, attention = 0, blockmnt = 0, degraded = 0;

    (void)who; (void)argc; (void)argv;
    if (!b || !defs) {
        free(b);
        free(defs);
        return aipc_fail(r, AIPC_E_FAILED, "out of memory");
    }
    nb = stp_scan_blk(st, b, MAX_BLK);
    for (int i = 0; i < nb; i++)
        parts += b[i].part;
    nd = stp_load_all_defs(st, defs, MAX_DEFS);
    nm = stp_read_mounts(st, &m);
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
        e = stp_find_target(m, nm, defs[i].d.target);
        if (!e) {
            aipc_reply_line(r, "%s %s: defined but not mounted (%s)", defs[i].d.automount ? "WARN" : "note",
                            defs[i].d.name, defs[i].d.target);
            if (defs[i].d.automount)
                attention++;
        } else if (e->ro && !stp_opt_has(defs[i].d.options, "ro")) {
            aipc_reply_line(r, "WARN %s: mounted read-only but the definition requests read-write (possible filesystem error)",
                            defs[i].d.name);
            attention++;
        }
    }
    {
        StorageStateEnt *se = malloc(sizeof(*se) * STATE_MAX);
        int ns = se ? storage_state_read(st, se, STATE_MAX) : 0;

        for (int i = 0; i < ns; i++) {
            const StorageMountEnt *e = stp_find_target(m, nm, se[i].target);

            if (strcmp(se[i].state, "degraded") == 0 && e) {
                aipc_reply_line(r, "DEGRADED %s: %s (fsck: %s)", se[i].target, se[i].reason, se[i].fsck);
                degraded++;
            } else if (strcmp(se[i].state, "failed") == 0) {
                aipc_reply_line(r, "FAILED %s: %s", se[i].target, se[i].reason);
                degraded++;
            } else if (strcmp(se[i].state, "absent") == 0) {
                aipc_reply_line(r, "note %s: device absent (%s)", se[i].target, se[i].reason);
            }
        }
        free(se);
    }
    aipc_reply_line(r, "overall: %s", degraded ? "degraded" : attention ? "attention needed" : "ok");
    free(m);
    free(b);
    free(defs);
    return 0;
}

static int h_defs(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Storage *st = ctx;
    StorageDefEntry *defs = malloc(sizeof(*defs) * MAX_DEFS);
    StorageMountEnt *m = NULL;
    int nd, nm;

    (void)who; (void)argc; (void)argv;
    if (!defs)
        return aipc_fail(r, AIPC_E_FAILED, "out of memory");
    nd = stp_load_all_defs(st, defs, MAX_DEFS);
    nm = stp_read_mounts(st, &m);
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
                        stp_find_target(m, nm, defs[i].d.target) ? "mounted" : "unmounted");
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
    StorageDefEntry *defs = malloc(sizeof(*defs) * MAX_DEFS);
    int nd, bad = 0;

    (void)who; (void)argc; (void)argv;
    if (!defs)
        return aipc_fail(r, AIPC_E_FAILED, "out of memory");
    nd = stp_load_all_defs(st, defs, MAX_DEFS);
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
    stp_scpy(d.name, sizeof(d.name), argv[0]);
    stp_scpy(d.source, sizeof(d.source), argv[1]);
    stp_scpy(d.target, sizeof(d.target), argv[2]);
    stp_scpy(d.type, sizeof(d.type), argv[3]);
    if (argc > 4)
        stp_scpy(d.options, sizeof(d.options), argv[4]);
    if (storage_validate_def(&d, err, sizeof(err)) < 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "%s", err);
    snprintf(rel, sizeof(rel), "/etc/aether/mounts.d/%s.mount", d.name);
    if (stp_pj(dir, sizeof(dir), st, "/etc/aether/mounts.d") < 0 || stp_pj(p, sizeof(p), st, rel) < 0)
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
    rc = stp_load_def(st, argv[0], &d, err, sizeof(err));
    if (rc == 1)
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no mount definition named %s", argv[0]);
    if (rc == 0) {                      /* an invalid definition may still be removed */
        nm = stp_read_mounts(st, &m);
        if (nm >= 0 && stp_find_target(m, nm, d.target)) {
            free(m);
            return aipc_fail(r, AIPC_E_BUSY, "%s is mounted at %s: unmount it first", d.name, d.target);
        }
        free(m);
    } else if (!stp_valid_defname(argv[0])) {
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid definition name");
    }
    snprintf(rel, sizeof(rel), "/etc/aether/mounts.d/%s.mount", argv[0]);
    if (stp_pj(p, sizeof(p), st, rel) < 0 || unlink(p) != 0)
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

/* -------------------------------------------------------------------- P1.3 / P1.4 methods */

static int h_fstab(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Storage *st = ctx;
    StorageFstabEnt *fe = malloc(sizeof(*fe) * STP_MAX_FSTAB);
    StorageStateEnt *se = malloc(sizeof(*se) * STATE_MAX);
    StorageMountEnt *m = NULL;
    char err[200];
    int nf, ns, nm, managed = 0;

    (void)who; (void)argc; (void)argv;
    if (!fe || !se) {
        free(fe); free(se);
        return aipc_fail(r, AIPC_E_FAILED, "out of memory");
    }
    nf = fstab_load(st, fe, STP_MAX_FSTAB, err, sizeof(err));
    if (nf < 0) {
        free(fe); free(se);
        return aipc_fail(r, AIPC_E_FAILED, "/etc/aether/fstab: %s", err);
    }
    ns = storage_state_read(st, se, STATE_MAX);
    nm = stp_read_mounts(st, &m);
    for (int i = 0; i < nf; i++)
        managed += fe[i].managed;
    aipc_reply_line(r, "fstab: %d entr%s (%d managed by aether-stored, the rest belong to init)", nf, nf == 1 ? "y" : "ies", managed);
    for (int i = 0; i < nf; i++) {
        const StorageMountEnt *e = nm > 0 ? stp_find_target(m, nm, fe[i].target) : NULL;
        const char *state = "not mounted";

        if (!fe[i].valid) {
            aipc_reply_line(r, "line %d: INVALID (%s)", fe[i].line, fe[i].err);
            continue;
        }
        if (!fe[i].managed) {
            aipc_reply_line(r, "%s %s %s: init", fe[i].target, fe[i].source, fe[i].type);
            continue;
        }
        if (e) state = e->ro ? "mounted read-only" : "mounted read-write";
        for (int k = 0; k < ns; k++)
            if (strcmp(se[k].target, fe[i].target) == 0 && strcmp(se[k].state, "degraded") == 0 && e)
                state = "mounted read-only (DEGRADED)";
        aipc_reply_line(r, "%s %s %s pass=%d%s%s: %s", fe[i].target, fe[i].source, fe[i].type, fe[i].pass,
                        stp_opt_has(fe[i].options, "noauto") ? " noauto" : "", stp_opt_has(fe[i].options, "nofail") ? " nofail" : "", state);
    }
    free(m); free(fe); free(se);
    return 0;
}

static int h_degraded(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Storage *st = ctx;
    StorageStateEnt *se = malloc(sizeof(*se) * STATE_MAX);
    StorageMountEnt *m = NULL;
    int ns, nm, bad = 0;

    (void)who; (void)argc; (void)argv;
    if (!se)
        return aipc_fail(r, AIPC_E_FAILED, "out of memory");
    ns = storage_state_read(st, se, STATE_MAX);
    nm = stp_read_mounts(st, &m);
    for (int i = 0; i < ns; i++) {
        const StorageMountEnt *e = nm > 0 ? stp_find_target(m, nm, se[i].target) : NULL;

        /* The record is only trusted while it still describes reality. */
        if (strcmp(se[i].state, "degraded") == 0 && e)
            bad++;
        else if (strcmp(se[i].state, "failed") == 0)
            bad++;
    }
    aipc_reply_line(r, "storage state: %s", bad ? "degraded" : "ok");
    for (int i = 0; i < ns; i++) {
        const StorageMountEnt *e = nm > 0 ? stp_find_target(m, nm, se[i].target) : NULL;

        if (strcmp(se[i].state, "degraded") == 0 && e)
            aipc_reply_line(r, "degraded %s: %s (fsck: %s)", se[i].target, se[i].reason, se[i].fsck);
        else if (strcmp(se[i].state, "failed") == 0)
            aipc_reply_line(r, "failed %s: %s", se[i].target, se[i].reason);
        else if (strcmp(se[i].state, "absent") == 0)
            aipc_reply_line(r, "absent %s: %s", se[i].target, se[i].reason);
    }
    free(m); free(se);
    return 0;
}

static int h_mount_all(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    int ndeg = 0, ok;

    (void)who; (void)argc; (void)argv;
    ok = boot_pass(ctx, NULL, r, &ndeg);
    aipc_reply_line(r, "mount-all: %d mounted, %d degraded or failed", ok, ndeg);
    return 0;
}

static int h_umount_all(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    char *mem = NULL;
    size_t memlen = 0;
    FILE *f = open_memstream(&mem, &memlen);
    int n;

    (void)who; (void)argc; (void)argv;
    if (!f)
        return aipc_fail(r, AIPC_E_FAILED, "out of memory");
    n = storage_shutdown(ctx, f);
    fclose(f);
    if (mem && *mem)
        emit_text(NULL, r, mem, "");
    free(mem);
    aipc_reply_line(r, "umount-all: %d unmounted", n);
    return 0;
}

static int h_fsck(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Storage *st = ctx;
    StorageSpec sp;
    StorageMountEnt *m = NULL;
    StorageFsckResult fr;
    StorageFs fs;
    char err[200], node[64], jsrc[PATH_MAX], fstype[32];
    int flags = 0, timeout_s = 0, nm, rc;

    (void)who;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "force") == 0) flags |= 1;
        else if (strcmp(argv[i], "no-repair") == 0) flags |= 2;
        else if (strncmp(argv[i], "timeout=", 8) == 0) {
            timeout_s = atoi(argv[i] + 8);
            if (timeout_s < 1 || timeout_s > 3600)
                return aipc_fail(r, AIPC_E_INVALID_ARG, "timeout= must be 1..3600 seconds");
        } else {
            return aipc_fail(r, AIPC_E_INVALID_ARG, "unknown option '%.30s' (force, no-repair, timeout=SEC)", argv[i]);
        }
    }
    if (strncmp(argv[0], "/dev/", 5) == 0) {
        StorageBlk *b = malloc(sizeof(*b) * STP_MAX_BLK);
        int nb = b ? stp_scan_blk(st, b, STP_MAX_BLK) : 0, known = b && aperm_valid_devname(argv[0] + 5) && stp_blk_has(b, nb, argv[0] + 5);

        free(b);
        if (!known)
            return aipc_fail(r, AIPC_E_NOT_FOUND, "%s is not a known block device", argv[0]);
        stp_scpy(node, sizeof(node), argv[0]);
        fstype[0] = '\0';
    } else {
        rc = spec_lookup(st, argv[0], &sp, err, sizeof(err));
        if (rc == 1)
            return aipc_fail(r, AIPC_E_NOT_FOUND, "nothing in fstab or the definitions matches %s", argv[0]);
        if (rc < 0)
            return aipc_fail(r, AIPC_E_INVALID_ARG, "%s", err);
        rc = stp_resolve_source(st, sp.source, node, sizeof(node), err, sizeof(err));
        if (rc != 0)
            return aipc_fail(r, rc == -1 ? AIPC_E_NOT_FOUND : AIPC_E_FAILED, "%s", err);
        stp_scpy(fstype, sizeof(fstype), sp.type);
    }
    if (stp_pj(jsrc, sizeof(jsrc), st, node) < 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "path too long");
    if (storage_identify(jsrc, &fs, err, sizeof(err)) < 0)
        return aipc_fail(r, AIPC_E_FAILED, "cannot identify %s: %s", node, err);
    if (!storage_fsck_supported(fs.fstype))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "%s holds '%s': only ext2/ext3/ext4 can be checked", node, fs.fstype);
    if (fstype[0] && !stp_type_matches(fstype, fs.fstype))
        return aipc_fail(r, AIPC_E_FAILED, "refusing: %s holds '%s' but the definition says %s", node, fs.fstype, fstype);
    nm = stp_read_mounts(st, &m);
    if (nm < 0)
        return aipc_fail(r, AIPC_E_FAILED, "cannot read the mount table");
    for (int i = 0; i < nm; i++)
        if (strcmp(m[i].source, node) == 0 && !((flags & 2) && m[i].ro)) {
            char at[64];

            stp_scpy(at, sizeof(at), m[i].target);
            free(m);
            return aipc_fail(r, AIPC_E_BUSY, "refusing: %s is mounted at %s; unmount it first (a read-only mount may be checked with no-repair)", node, at);
        }
    free(m);
    stp_fsck_run(st, jsrc, flags, timeout_s, &fr);
    aipc_reply_line(r, "fsck %s: %s (%s)", node, storage_fsck_verdict_name(fr.verdict), fr.note);
    if (!storage_fsck_allows_rw(fr.verdict))
        return aipc_fail(r, AIPC_E_FAILED, "fsck %s: %s (%s)", node, storage_fsck_verdict_name(fr.verdict), fr.note);
    return 0;
}

static int h_partition(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    (void)who;
    return stp_partition_method(ctx, argc, argv, r);
}

static int h_mkfs(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    (void)who;
    return stp_mkfs_method(ctx, argc, argv, r);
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
    { "fstab",       AIPC_ACL_ANY,  0, 0, h_fstab,       "fstab entries and their state" },
    { "degraded",    AIPC_ACL_ANY,  0, 0, h_degraded,    "storage that is degraded (read-only fallback, failed mounts)" },
    { "mount-all",   AIPC_ACL_ROOT, 0, 0, h_mount_all,   "run the boot mount pass (fsck by PASS, read-only fallback)" },
    { "umount-all",  AIPC_ACL_ROOT, 0, 0, h_umount_all,  "orderly unmount of everything stored mounted" },
    { "fsck",        AIPC_ACL_ROOT, 1, 4, h_fsck,        "fsck TARGET|NAME|/dev/X [force] [no-repair] [timeout=SEC]" },
    { "partition",   AIPC_ACL_ROOT, 1, 8, h_partition,   "partition DEVICE [esp=SIZE] [swap=SIZE] [execute confirm=DEVICE] [wipe-existing] (dry run by default)" },
    { "mkfs",        AIPC_ACL_ROOT, 2, 7, h_mkfs,        "mkfs ext4|esp|swap DEVICE [label=NAME] [execute confirm=DEVICE] [wipe-existing] (dry run by default)" },
    /* Phase 3 (P3.3, P3.10): drive health, TRIM, removable media */
    { "smart",       AIPC_ACL_ANY,  1, 1, stp_h_smart,   "smart DEVICE: SMART health (SATA/NVMe)" },
    { "trim",        AIPC_ACL_ROOT, 0, 1, stp_h_trim,    "trim [MOUNTPOINT]: discard free blocks of mounted read-write filesystems on SSDs" },
    { "removable",   AIPC_ACL_ANY,  0, 0, stp_h_removable, "removable/USB media and where they are mounted" },
    { "usb-mount",   AIPC_ACL_ANY,  1, 1, stp_h_usb_mount, "usb-mount DEVICE: mount removable media under /media (root or the active user)" },
    { "usb-umount",  AIPC_ACL_ANY,  1, 2, stp_h_usb_umount, "usb-umount DEVICE|MOUNTPOINT [eject]: unmount (and power down) removable media" },
};

static const AipcService kService = { "stored", kMethods, sizeof(kMethods) / sizeof(kMethods[0]), 0 };

const AipcService *storage_service(void)
{
    return &kService;
}
