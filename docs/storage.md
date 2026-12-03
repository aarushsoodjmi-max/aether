# Storage and mounts (v0.3)

Implemented in `src/storage/` (`storage.c` library, `stored.c` daemon). Tests: `tests/test_storage.c` (135 checks), `tests/integration-sys.sh`.

## What it is

`aether-stored` is an ASS service (`config/ass/services/stored.service`) serving the `stored` aipc service. It discovers block devices and filesystems **read-only**, parses the mount table,
and mounts/unmounts only filesystems that an administrator has explicitly **defined**. It never formats, partitions, repairs or erases anything, and never mounts a device that has no definition.

## Discovery (any local user)

* `devices`: `/sys/block` disks and partitions (size, removable, read-only, model). `filesystems`: identification by **reading the superblock magic** (the set in `storage_identify`: ext2/3/4, vfat, exfat, ntfs, btrfs, xfs, squashfs, iso9660 ...) with `O_RDONLY`; no `blkid`, no helper program.
* `mounts [all]`: `/proc/self/mountinfo` (pseudo filesystems hidden unless `all`), with usage via `statvfs`. `status`: health summary (usage >= 90 % warns, defined-but-not-mounted, mounted read-only against the definition's request).

## Definitions

`/etc/aether/mounts.d/NAME.mount` (strict KEY=VALUE: `SOURCE`, `TARGET`, `TYPE`, `OPTIONS`, `AUTO`). Validation:

* `SOURCE` is `/dev/NAME` (a validated block-device name), `UUID=...` or `LABEL=...`; `TARGET` must be under `/mnt`, `/media` or `/srv`, with no `..`, and not the mount root itself;
* `TYPE` is one of ext2 ext3 ext4 vfat exfat xfs btrfs f2fs iso9660 squashfs ntfs3; options are only `ro rw noexec exec noatime relatime nodiratime sync nofail`; `nosuid` and `nodev` are **always** applied; `suid`, `dev` and anything else are refused (contradictory pairs such as `ro,rw` are refused too);
* `define` writes `AUTO=no`; edit the file to set `AUTO=yes` (that choice stays with the administrator). `check` validates every definition; invalid files are listed, never mounted.

`mount NAME` / `umount NAME` (root) use `mount(2)`/`umount2(…, 0)` directly (never `MNT_FORCE`, never a shell), and create the target directory (0755, through the symlink-safe `aperm_ensure_dir`) if absent.
`undefine NAME` refuses while the filesystem is mounted. `aether-stored` mounts `AUTO=yes` definitions once at start (`--no-automount` disables that).

## CLI

```
aether storage devices | filesystems | mounts [--all] | status | defs | check
aether storage define NAME SOURCE TARGET TYPE [OPTIONS] | undefine NAME | mount NAME | umount NAME
```

## Limitations and evidence

No formatting, partitioning, LVM/RAID/crypto, no fsck, no udev-style hotplug automount, no network filesystems, no per-user mounts, no quota. The real `mount(2)` path is **not exercised on this sandbox** (the unit tests inject fake mount operations; the real-mount test is SKIPPED here because mounting is not permitted); it is **not tested in QEMU or on hardware**.
