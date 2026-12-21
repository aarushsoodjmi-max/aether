/*
 * removable - USB and other removable mass storage: mount, unmount and safe removal (Phase 3, P3.10). docs/storage.md.
 *
 * Policy (all enforced here, not by the caller):
 *   - only a device that is removable or sits behind USB may be handled; the system disk can never be mounted this way;
 *   - the filesystem type must be on the allow-list and is identified from the device itself (no caller-supplied type);
 *   - always nosuid,nodev,noexec; read-only for optical filesystems;
 *   - the mount point is /media/<sanitised label>, created here and removed again on unmount;
 *   - FAT-family filesystems are mounted owned by the user at the keyboard with mode 0600/0700 (they have no ownership of their own).
 * `aether-hotplugd` calls usb-mount as root when a partition appears; a user (the active session only) may call it or usb-umount
 * from the file manager.
 */
#define _GNU_SOURCE
#include "storage_priv.h"
#include "../hwd/hwd_common.h"
#include "../ipc/aperm.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

int stp_removable_label(const char *label, const char *devname, char *out, size_t sz)
{
    size_t o = 0;

    if (sz < 8)
        return -1;
    for (const char *p = label ? label : ""; *p && o < 32 && o + 1 < sz; p++) {
        unsigned char c = (unsigned char)*p;

        if (isalnum(c) || c == '_' || c == '-')
            out[o++] = (char)c;
        else if ((c == '.' || c == ' ') && o > 0 && out[o - 1] != '_')
            out[o++] = '_';
    }
    while (o > 0 && out[o - 1] == '_')
        o--;
    out[o] = '\0';
    if (o == 0)
        snprintf(out, sz, "usb-%.20s", devname && devname[0] ? devname : "disk");
    return 0;
}

int stp_removable_opts(const char *fstype, unsigned uid, unsigned gid, unsigned long *flags, char *data, size_t dsz,
                       const char **mount_type)
{
    *flags = MS_NOSUID | MS_NODEV | MS_NOEXEC;
    data[0] = '\0';
    *mount_type = fstype;
    if (strcmp(fstype, "vfat") == 0) {
        snprintf(data, dsz, "uid=%u,gid=%u,umask=077,flush,iocharset=utf8,shortname=mixed", uid, gid);
    } else if (strcmp(fstype, "exfat") == 0) {
        snprintf(data, dsz, "uid=%u,gid=%u,umask=077,iocharset=utf8", uid, gid);
    } else if (strcmp(fstype, "ntfs") == 0 || strcmp(fstype, "ntfs3") == 0) {
        *mount_type = "ntfs3";
        snprintf(data, dsz, "uid=%u,gid=%u,umask=077,iocharset=utf8", uid, gid);
    } else if (strcmp(fstype, "ext2") == 0 || strcmp(fstype, "ext3") == 0 || strcmp(fstype, "ext4") == 0) {
        /* native permissions: the files keep their own owners */
    } else if (strcmp(fstype, "iso9660") == 0 || strcmp(fstype, "udf") == 0) {
        *flags |= MS_RDONLY;
    } else {
        return -1;
    }
    return 0;
}

/* Is `name` (a partition or whole disk) removable media? Sets *disk to the whole-disk name. */
static int is_removable(const Storage *st, const StorageBlk *b, int nb, const StorageBlk *me, char *disk, size_t dsz)
{
    const StorageBlk *d = me;
    char rel[128], p[PATH_MAX], t[PATH_MAX];
    ssize_t n;

    if (me->part) {
        d = NULL;
        for (int i = 0; i < nb; i++)
            if (!b[i].part && strcmp(b[i].name, me->parent) == 0)
                d = &b[i];
        if (!d)
            return 0;
    }
    stp_scpy(disk, dsz, d->name);
    if (d->removable)
        return 1;
    snprintf(rel, sizeof(rel), "/sys/block/%.40s", d->name);
    if (stp_pj(p, sizeof(p), st, rel) == 0 && (n = readlink(p, t, sizeof(t) - 1)) > 0) {
        t[n] = '\0';
        if (strstr(t, "/usb"))
            return 1;                                   /* USB disks report removable=0 but are hot-pluggable all the same */
    }
    return 0;
}

static const StorageBlk *find_blk(const StorageBlk *b, int n, const char *name)
{
    for (int i = 0; i < n; i++)
        if (strcmp(b[i].name, name) == 0)
            return &b[i];
    return NULL;
}

static int already_mounted(const Storage *st, const char *node_logical, char *target, size_t tsz)
{
    StorageMountEnt *m = NULL;
    int nm = stp_read_mounts(st, &m), hit = 0;

    for (int i = 0; i < nm; i++)
        if (strcmp(m[i].source, node_logical) == 0) {
            stp_scpy(target, tsz, m[i].target);
            hit = 1;
            break;
        }
    free(m);
    return hit;
}

int stp_h_usb_mount(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Storage *st = ctx;
    StorageBlk *b = malloc(sizeof(*b) * STP_MAX_BLK);
    const StorageBlk *me;
    char disk[40], node[PATH_MAX], logical[64], err[160], mntdir[80], target_l[160], target[PATH_MAX], data[160], existing[256];
    const char *mtype;
    unsigned long flags;
    StorageFs fs;
    uid_t uid = 0;
    gid_t gid = 0;
    int nb, rc = 0;

    (void)argc;
    if (!b)
        return aipc_fail(r, AIPC_E_FAILED, "out of memory");
    if (!aperm_valid_devname(argv[0])) {
        free(b);
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid device name");
    }
    if (who->uid != 0 && !hwd_uid_is_active_user(st->root, who->uid)) {
        free(b);
        return aipc_fail(r, AIPC_E_DENIED, "only root or the user at the keyboard may mount removable media");
    }
    nb = stp_scan_blk(st, b, STP_MAX_BLK);
    me = find_blk(b, nb, argv[0]);
    if (!me) {
        free(b);
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no such block device: %s", argv[0]);
    }
    if (!is_removable(st, b, nb, me, disk, sizeof(disk))) {
        free(b);
        return aipc_fail(r, AIPC_E_DENIED, "%s is not removable or USB-attached media; it cannot be mounted this way", argv[0]);
    }
    if (!me->part && me->nparts > 0) {
        free(b);
        return aipc_fail(r, AIPC_E_INVALID_ARG, "%s has partitions: mount one of them", argv[0]);
    }
    snprintf(logical, sizeof(logical), "/dev/%s", argv[0]);
    if (already_mounted(st, logical, existing, sizeof(existing))) {
        aipc_reply_line(r, "already mounted on %s", existing);
        free(b);
        return 0;
    }
    if (stp_pj(node, sizeof(node), st, logical) < 0 || storage_identify(node, &fs, err, sizeof(err)) != 0) {
        free(b);
        return aipc_fail(r, AIPC_E_FAILED, "cannot read %s: %s", argv[0], err);
    }
    if (hwd_active_session(st->root, &uid, &gid) != 0) {
        uid = who->uid;
        gid = who->gid;
    }
    if (stp_removable_opts(fs.fstype, (unsigned)uid, (unsigned)gid, &flags, data, sizeof(data), &mtype) != 0) {
        free(b);
        return aipc_fail(r, AIPC_E_FAILED, "filesystem '%s' on %s is not supported for removable media", fs.fstype, argv[0]);
    }
    stp_removable_label(fs.label, argv[0], mntdir, sizeof(mntdir));
    snprintf(target_l, sizeof(target_l), "/media/%s", mntdir);
    {
        StorageMountEnt *m = NULL;
        int nm = stp_read_mounts(st, &m);

        if (nm > 0 && stp_find_target(m, nm, target_l))                 /* two sticks with the same label */
            snprintf(target_l, sizeof(target_l), "/media/%.40s-%.20s", mntdir, argv[0]);
        free(m);
    }
    if (stp_pj(target, sizeof(target), st, "/media") < 0) {
        free(b);
        return aipc_fail(r, AIPC_E_FAILED, "path too long");
    }
    if (mkdir(target, 0755) != 0 && errno != EEXIST) {
        free(b);
        return aipc_fail(r, AIPC_E_FAILED, "cannot create /media: %s", strerror(errno));
    }
    if (stp_pj(target, sizeof(target), st, target_l) < 0 || (mkdir(target, 0755) != 0 && errno != EEXIST)) {
        free(b);
        return aipc_fail(r, AIPC_E_FAILED, "cannot create %s: %s", target_l, strerror(errno));
    }
    if (st->ops.mount(node, target, mtype, flags, data[0] ? data : NULL) != 0) {
        int e = errno;

        /* a dirty or half-supported filesystem: one retry read-only, so the files can at least be copied off */
        if (!(flags & MS_RDONLY) && st->ops.mount(node, target, mtype, flags | MS_RDONLY, data[0] ? data : NULL) == 0) {
            aipc_reply_line(r, "mounted %s on %s (%s) READ-ONLY: the read-write mount failed (%s)", logical, target_l, mtype, strerror(e));
            free(b);
            return 0;
        }
        rmdir(target);
        free(b);
        return aipc_fail(r, AIPC_E_FAILED, "mount of %s failed: %s", argv[0], strerror(e));
    }
    aipc_reply_line(r, "mounted %s on %s (%s)%s", logical, target_l, mtype, flags & MS_RDONLY ? " read-only" : "");
    free(b);
    return rc;
}

/* usb-umount DEVICE|MOUNTPOINT [eject] */
int stp_h_usb_umount(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Storage *st = ctx;
    StorageMountEnt *m = NULL;
    int nm, found = 0, eject = argc > 1 && strcmp(argv[1], "eject") == 0;
    char devname[40] = "";

    if (argc > 1 && !eject)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "second argument must be 'eject'");
    if (who->uid != 0 && !hwd_uid_is_active_user(st->root, who->uid))
        return aipc_fail(r, AIPC_E_DENIED, "only root or the user at the keyboard may unmount removable media");
    nm = stp_read_mounts(st, &m);
    for (int i = 0; i < nm; i++) {
        char target_real[PATH_MAX];
        const char *base;

        if (strncmp(m[i].target, "/media/", 7) != 0)
            continue;                                              /* only what this module mounts */
        base = strrchr(m[i].source, '/');
        base = base ? base + 1 : m[i].source;
        if (strcmp(m[i].source, argv[0]) != 0 && strcmp(m[i].target, argv[0]) != 0 && strcmp(base, argv[0]) != 0)
            continue;
        found = 1;
        stp_scpy(devname, sizeof(devname), base);
        if (stp_pj(target_real, sizeof(target_real), st, m[i].target) < 0)
            continue;
        sync();
        if (st->ops.umount(target_real) != 0) {
            int e = errno;

            free(m);
            return aipc_fail(r, e == EBUSY ? AIPC_E_BUSY : AIPC_E_FAILED, "cannot unmount %s: %s", m[i].target, strerror(e));
        }
        rmdir(target_real);
        aipc_reply_line(r, "unmounted %s", m[i].target);
    }
    free(m);
    if (!found)
        return aipc_fail(r, AIPC_E_NOT_FOUND, "%s is not mounted under /media", argv[0]);
    if (eject && aperm_valid_devname(devname)) {
        StorageBlk *b = malloc(sizeof(*b) * STP_MAX_BLK);
        const StorageBlk *me;
        char disk[40], rel[128], p[PATH_MAX];
        int nb;

        if (!b)
            return 0;
        nb = stp_scan_blk(st, b, STP_MAX_BLK);
        me = find_blk(b, nb, devname);
        if (me && is_removable(st, b, nb, me, disk, sizeof(disk))) {
            snprintf(rel, sizeof(rel), "/sys/block/%.40s/device/delete", disk);
            if (stp_pj(p, sizeof(p), st, rel) == 0 && hwd_write_str(p, "1") == 0)
                aipc_reply_line(r, "%s powered down: safe to remove", disk);
            else
                aipc_reply_line(r, "unmounted; the device could not be detached by software (%s)", strerror(errno));
        }
        free(b);
    }
    return 0;
}

int stp_h_removable(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Storage *st = ctx;
    StorageBlk *b = malloc(sizeof(*b) * STP_MAX_BLK);
    int nb, n = 0;

    (void)who; (void)argc; (void)argv;
    if (!b)
        return aipc_fail(r, AIPC_E_FAILED, "out of memory");
    nb = stp_scan_blk(st, b, STP_MAX_BLK);
    for (int i = 0; i < nb; i++) {
        char disk[40], existing[256], logical[64];

        if (b[i].part == 0 && b[i].nparts > 0)
            continue;
        if (!is_removable(st, b, nb, &b[i], disk, sizeof(disk)))
            continue;
        snprintf(logical, sizeof(logical), "/dev/%s", b[i].name);
        aipc_reply_line(r, "%s disk=%s size=%llu mounted=%s", b[i].name, disk, b[i].size,
                        already_mounted(st, logical, existing, sizeof(existing)) ? existing : "-");
        n++;
    }
    free(b);
    if (n == 0)
        aipc_reply_line(r, "no removable media");
    return 0;
}

/* Shutdown: unmount everything this module mounted (every mount under /media), newest first. */
int storage_removable_shutdown(Storage *st, FILE *log)
{
    StorageMountEnt *m = NULL;
    int nm = stp_read_mounts(st, &m), n = 0;

    sync();
    for (int i = nm - 1; i >= 0; i--) {
        char real[PATH_MAX];

        if (strncmp(m[i].target, "/media/", 7) != 0 || stp_pj(real, sizeof(real), st, m[i].target) < 0)
            continue;
        if (st->ops.umount(real) == 0) {
            rmdir(real);
            n++;
        } else if (log) {
            fprintf(log, "stored: cannot unmount %s: %s\n", m[i].target, strerror(errno));
        }
    }
    free(m);
    return n;
}
