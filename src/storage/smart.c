#define _GNU_SOURCE
#include "smart.h"
#include "storage_priv.h"
#include "../ipc/aperm.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/nvme_ioctl.h>
#include <scsi/sg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static long long le(const unsigned char *p, int n)
{
    unsigned long long v = 0;

    for (int i = n - 1; i >= 0; i--)
        v = (v << 8) | p[i];
    return (long long)v;
}

static void blank(StorageSmart *o, const char *kind)
{
    memset(o, 0, sizeof(*o));
    snprintf(o->kind, sizeof(o->kind), "%s", kind);
    o->health = -1;
    o->temp_c = -1000;
    o->power_on_hours = o->power_cycles = o->reallocated = o->pending = o->uncorrectable = -1;
    o->percent_used = o->spare_percent = o->critical_warning = -1;
    o->media_errors = o->unsafe_shutdowns = o->bytes_written = -1;
}

/* ATA: bytes 0-1 revision, 2..361 thirty 12-byte attributes, byte 511 = checksum such that the sum of all 512 bytes is 0 mod 256 */
int storage_smart_parse_ata(const unsigned char *d, int ata_status, StorageSmart *o)
{
    unsigned sum = 0;

    blank(o, "ata");
    for (int i = 0; i < 512; i++)
        sum += d[i];
    if ((sum & 0xff) != 0)
        return -1;
    o->health = ata_status;
    for (int i = 0; i < 30; i++) {
        const unsigned char *a = d + 2 + i * 12;
        int id = a[0], value = a[3], worst = a[4];
        long long raw = le(a + 5, 6);

        if (id == 0)
            continue;
        o->attrs[o->nattrs].id = id;
        o->attrs[o->nattrs].value = value;
        o->attrs[o->nattrs].worst = worst;
        o->attrs[o->nattrs].raw = raw;
        o->nattrs++;
        switch (id) {
        case 5: o->reallocated = raw & 0xffffffffLL; break;
        case 9: o->power_on_hours = raw & 0xffffffffLL; break;      /* some drives keep minutes/ms in the upper bytes */
        case 12: o->power_cycles = raw & 0xffffffffLL; break;
        case 190: case 194:
            if (o->temp_c == -1000)
                o->temp_c = (int)(raw & 0xff);                       /* low byte is the current temperature on every vendor */
            break;
        case 197: o->pending = raw & 0xffffffffLL; break;
        case 198: o->uncorrectable = raw & 0xffffffffLL; break;
        case 177: case 231: case 233:                                /* wear levelling / SSD life left / media wearout: normalised value counts down from 100 */
            if (o->percent_used < 0 && value > 0 && value <= 100)
                o->percent_used = 100 - value;
            break;
        default: break;
        }
    }
    return 0;
}

int storage_smart_parse_nvme(const unsigned char *l, StorageSmart *o)
{
    long long k;

    blank(o, "nvme");
    o->critical_warning = l[0];
    k = le(l + 1, 2);                                                 /* composite temperature in kelvin */
    if (k > 0 && k < 1000)
        o->temp_c = (int)(k - 273);
    o->spare_percent = l[3];
    o->percent_used = l[5];
    o->bytes_written = le(l + 48, 8) * 512000LL;                      /* data units of 1000 x 512 bytes */
    o->power_cycles = le(l + 112, 8);
    o->power_on_hours = le(l + 128, 8);
    o->unsafe_shutdowns = le(l + 144, 8);
    o->media_errors = le(l + 160, 8);
    o->health = (l[0] == 0) ? 1 : 0;
    return 0;
}

/* ---------------------------------------------------------------------------------------------- real drives */

static int ata_cmd(int fd, unsigned char feature, unsigned char *buf, int datalen, unsigned char *lba_mid, unsigned char *lba_high)
{
    unsigned char cdb[16], sense[32];
    sg_io_hdr_t h;

    memset(cdb, 0, sizeof(cdb));
    memset(&h, 0, sizeof(h));
    memset(sense, 0, sizeof(sense));
    cdb[0] = 0x85;                                                    /* ATA PASS-THROUGH (16) */
    if (datalen > 0) {
        cdb[1] = 4 << 1;                                              /* PIO data-in */
        cdb[2] = 0x0e;                                                /* T_DIR=in, BYTE_BLOCK=1, T_LENGTH=sector count */
    } else {
        cdb[1] = 3 << 1;                                              /* non-data */
        cdb[2] = 0x20;                                                /* CK_COND: return the register file in sense data */
    }
    cdb[4] = feature;
    cdb[6] = datalen > 0 ? 1 : 0;
    cdb[10] = 0x4f;
    cdb[12] = 0xc2;
    cdb[13] = 0x40;
    cdb[14] = 0xb0;                                                   /* SMART */
    h.interface_id = 'S';
    h.cmd_len = 16;
    h.mx_sb_len = sizeof(sense);
    h.dxfer_direction = datalen > 0 ? SG_DXFER_FROM_DEV : SG_DXFER_NONE;
    h.dxfer_len = (unsigned)datalen;
    h.dxferp = buf;
    h.cmdp = cdb;
    h.sbp = sense;
    h.timeout = 10000;
    if (ioctl(fd, SG_IO, &h) < 0)
        return -1;
    if (datalen > 0 && (h.status != 0 || h.host_status != 0 || h.driver_status & 0x0f))
        return -1;
    if (lba_mid && lba_high) {
        if (sense[0] != 0x72 || sense[7] < 14 || sense[8] != 0x09)
            return -1;
        *lba_mid = sense[17];
        *lba_high = sense[19];
    }
    return 0;
}

int storage_smart_read(const char *node, StorageSmart *out, char *err, size_t errsz)
{
    int fd;
    struct stat st;
    const char *base = strrchr(node, '/');

    base = base ? base + 1 : node;
    if (strncmp(base, "nvme", 4) == 0) {
        unsigned char log[512];
        struct nvme_admin_cmd c;
        char ctl[64];

        /* the admin ioctl works on the controller node (nvme0) and on a namespace node (nvme0n1) */
        snprintf(ctl, sizeof(ctl), "%s", node);
        fd = open(ctl, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            stp_errf(err, errsz, "cannot open %s: %s", node, strerror(errno));
            return -1;
        }
        memset(&c, 0, sizeof(c));
        memset(log, 0, sizeof(log));
        c.opcode = 0x02;                                              /* Get Log Page */
        c.nsid = 0xffffffffu;
        c.addr = (unsigned long long)(uintptr_t)log;
        c.data_len = sizeof(log);
        c.cdw10 = (127u << 16) | 0x02u;                               /* NUMDL = 127 (512 bytes), LID = SMART/Health */
        if (ioctl(fd, NVME_IOCTL_ADMIN_CMD, &c) < 0) {
            stp_errf(err, errsz, "NVMe SMART log refused by %s: %s", node, strerror(errno));
            close(fd);
            return -1;
        }
        close(fd);
        return storage_smart_parse_nvme(log, out);
    }
    fd = open(node, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        stp_errf(err, errsz, "cannot open %s: %s", node, strerror(errno));
        return -1;
    }
    if (fstat(fd, &st) != 0 || !S_ISBLK(st.st_mode)) {
        close(fd);
        stp_errf(err, errsz, "%s is not a block device", node);
        return -1;
    }
    {
        unsigned char data[512];
        unsigned char mid = 0, high = 0;
        int status = -1, rc;

        memset(data, 0, sizeof(data));
        if (ata_cmd(fd, 0xd0, data, 512, NULL, NULL) != 0) {
            stp_errf(err, errsz, "%s does not answer ATA SMART (not an ATA drive, SMART off, or a USB bridge without SAT)", node);
            close(fd);
            return -1;
        }
        if (ata_cmd(fd, 0xda, NULL, 0, &mid, &high) == 0)
            status = (mid == 0x4f && high == 0xc2) ? 1 : (mid == 0xf4 && high == 0x2c) ? 0 : -1;
        close(fd);
        rc = storage_smart_parse_ata(data, status, out);
        if (rc != 0)
            stp_errf(err, errsz, "SMART data from %s failed its checksum", node);
        return rc;
    }
}

int storage_trim_mount(const char *mountpoint, unsigned long long *trimmed, char *err, size_t errsz)
{
    struct fstrim_range r;
    int fd = open(mountpoint, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

    if (fd < 0) {
        stp_errf(err, errsz, "cannot open %s: %s", mountpoint, strerror(errno));
        return -1;
    }
    memset(&r, 0, sizeof(r));
    r.len = ~0ULL;
    if (ioctl(fd, FITRIM, &r) < 0) {
        stp_errf(err, errsz, "%s: %s", mountpoint, errno == EOPNOTSUPP ? "discard not supported here" : strerror(errno));
        close(fd);
        return -1;
    }
    close(fd);
    *trimmed = r.len;
    return 0;
}

/* ----------------------------------------------------------------------------------------- IPC handlers */

static void smart_lines(AipcReply *r, const char *name, const StorageSmart *s)
{
    aipc_reply_line(r, "%s kind=%s health=%s", name, s->kind, s->health == 1 ? "PASSED" : s->health == 0 ? "FAILED" : "unknown");
    if (s->temp_c != -1000)
        aipc_reply_line(r, "temperature_c %d", s->temp_c);
    if (s->power_on_hours >= 0)
        aipc_reply_line(r, "power_on_hours %lld", s->power_on_hours);
    if (s->power_cycles >= 0)
        aipc_reply_line(r, "power_cycles %lld", s->power_cycles);
    if (s->percent_used >= 0)
        aipc_reply_line(r, "wear_percent_used %d", s->percent_used);
    if (s->spare_percent >= 0)
        aipc_reply_line(r, "available_spare_percent %d", s->spare_percent);
    if (s->critical_warning >= 0)
        aipc_reply_line(r, "critical_warning 0x%02x", s->critical_warning);
    if (s->reallocated >= 0)
        aipc_reply_line(r, "reallocated_sectors %lld", s->reallocated);
    if (s->pending >= 0)
        aipc_reply_line(r, "pending_sectors %lld", s->pending);
    if (s->uncorrectable >= 0)
        aipc_reply_line(r, "uncorrectable_sectors %lld", s->uncorrectable);
    if (s->media_errors >= 0)
        aipc_reply_line(r, "media_errors %lld", s->media_errors);
    if (s->unsafe_shutdowns >= 0)
        aipc_reply_line(r, "unsafe_shutdowns %lld", s->unsafe_shutdowns);
    if (s->bytes_written >= 0)
        aipc_reply_line(r, "bytes_written %lld", s->bytes_written);
}

int stp_h_smart(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Storage *st = ctx;
    char node[PATH_MAX], rel[64], err[160];
    StorageSmart s;

    (void)who; (void)argc;
    if (!aperm_valid_devname(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid device name");
    snprintf(rel, sizeof(rel), "/dev/%s", argv[0]);
    if (stp_pj(node, sizeof(node), st, rel) < 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "path too long");
    if (access(node, F_OK) != 0)
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no such device: %s", argv[0]);
    if (storage_smart_read(node, &s, err, sizeof(err)) != 0)
        return aipc_fail(r, AIPC_E_FAILED, "%s", err);
    smart_lines(r, argv[0], &s);
    return 0;
}

typedef void (*TrimEmit)(void *ud, const char *line);

/* Shared by the IPC method and the weekly job. Returns the number of filesystems trimmed; *failed counts the failures. */
static int trim_core(Storage *st, const char *only, TrimEmit emit, void *ud, int *failed, unsigned long long *total_out)
{
    StorageMountEnt *m = NULL;
    int nm = stp_read_mounts(st, &m), done = 0;
    unsigned long long total = 0;

    *failed = 0;
    for (int i = 0; i < nm; i++) {
        char err[160], real[PATH_MAX], disc[PATH_MAX], dev[40], line[700];
        unsigned long long bytes = 0;
        const char *base;
        char rel[160], buf[32];

        if (!(strcmp(m[i].fstype, "ext4") == 0 || strcmp(m[i].fstype, "xfs") == 0 || strcmp(m[i].fstype, "btrfs") == 0 ||
              strcmp(m[i].fstype, "vfat") == 0 || strcmp(m[i].fstype, "f2fs") == 0) || m[i].ro)
            continue;
        if (only && strcmp(only, m[i].target) != 0)
            continue;
        base = strrchr(m[i].source, '/');
        base = base ? base + 1 : m[i].source;
        if (!aperm_valid_devname(base))
            continue;
        snprintf(dev, sizeof(dev), "%.39s", base);
        snprintf(rel, sizeof(rel), "/sys/class/block/%s/queue/discard_max_bytes", dev);
        if (stp_pj(disc, sizeof(disc), st, rel) < 0 || stp_read_small(disc, buf, sizeof(buf)) != 0) {
            snprintf(rel, sizeof(rel), "/sys/class/block/%s/../queue/discard_max_bytes", dev);   /* a partition: its parent has the queue */
            if (stp_pj(disc, sizeof(disc), st, rel) < 0 || stp_read_small(disc, buf, sizeof(buf)) != 0)
                continue;
        }
        if (strtoull(buf, NULL, 10) == 0)
            continue;
        if (stp_pj(real, sizeof(real), st, m[i].target) < 0)
            continue;
        if (storage_trim_mount(real, &bytes, err, sizeof(err)) == 0) {
            snprintf(line, sizeof(line), "trimmed %s: %llu bytes", m[i].target, bytes);
            total += bytes;
            done++;
        } else {
            snprintf(line, sizeof(line), "failed %s", err);
            (*failed)++;
        }
        emit(ud, line);
    }
    free(m);
    *total_out = total;
    return done;
}

static void emit_reply(void *ud, const char *line)
{
    aipc_reply_line((AipcReply *)ud, "%s", line);
}

static void emit_log(void *ud, const char *line)
{
    fprintf((FILE *)ud, "aether-stored: trim: %s\n", line);
}

int stp_h_trim(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    int fail = 0, done;
    unsigned long long total = 0;

    (void)who;
    done = trim_core(ctx, argc > 0 ? argv[0] : NULL, emit_reply, r, &fail, &total);
    if (done == 0 && fail == 0)
        return aipc_fail(r, AIPC_E_NOT_FOUND, "%s", argc > 0 ? "that mount is not a read-write filesystem on a discard-capable disk" : "no mounted filesystem on a discard-capable disk");
    aipc_reply_line(r, "total %llu bytes in %d filesystem(s), %d failed", total, done, fail);
    return fail ? aipc_fail(r, AIPC_E_FAILED, "%d filesystem(s) failed to trim", fail) : 0;
}

/* Weekly TRIM (P3.3): /etc/aether/storage.conf "trim=weekly" (default) or "trim=off"; last run in /var/lib/aether/storage/last-trim. */
void storage_trim_if_due(Storage *st, FILE *log)
{
    char p[PATH_MAX], v[32], *conf;
    time_t now = time(NULL), last = 0;
    int fail = 0;
    unsigned long long total = 0;

    if (stp_pj(p, sizeof(p), st, "/etc/aether/storage.conf") == 0 && (conf = aperm_read_file(p, 4096, NULL, NULL, 0))) {
        int off = strstr(conf, "trim=off") != NULL;

        free(conf);
        if (off)
            return;
    }
    if (stp_pj(p, sizeof(p), st, "/var/lib/aether/storage/last-trim") == 0 && stp_read_small(p, v, sizeof(v)) == 0)
        last = (time_t)strtoll(v, NULL, 10);
    if (last > 0 && now - last < 7 * 24 * 3600 && now >= last)
        return;
    if (trim_core(st, NULL, emit_log, log ? log : stderr, &fail, &total) >= 0) {
        char dir[PATH_MAX], out[32];

        if (stp_pj(dir, sizeof(dir), st, "/var/lib/aether/storage") == 0)
            aperm_ensure_dir(dir, 0755, 0, 0, NULL, 0);
        snprintf(out, sizeof(out), "%lld\n", (long long)now);
        aperm_write_file_atomic(p, out, strlen(out), 0644, 0, 0, NULL, 0);
    }
}
