# Storage, mounts, fsck and partitioning (v0.3 + Phase 1: P1.3, P1.4)

Implemented in `src/storage/`: `storage.c` (library: discovery, definitions, mount pipeline, state, boot pass, shutdown, IPC methods),
`fstab.c` (parser), `fsck.c` (policy), `runner.c` (timeout-bounded program runner), `gpt.c` (GPT reader/verifier), `partition.c`
(partition and mkfs wrappers), `stored.c` (daemon). Evidence labels used below are defined in `STATUS.md`; every claim here that
was run says where, and anything not run says "unverified".

## What it is

`aether-stored` is an ASS service (`config/ass/services/stored.service`) serving the `stored` aipc service. It discovers block
devices and filesystems read-only, mounts and unmounts what the administrator defined (`/etc/aether/fstab`, `/etc/aether/mounts.d`),
decides what a failed fsck means, remembers the result, unmounts in order at shutdown, and wraps the upstream partition/format tools
behind safety gates. It contains **no filesystem, partition-table or fsck code of its own**: `e2fsck`, `mke2fs`, `sfdisk`, `mkswap`
and `mkfs.fat` are unmodified upstream programs (pinned, see below). The one piece of format code it has is a read-only GPT reader
used to detect existing data and to verify what `sfdisk` wrote.

## Discovery (any local user)

* `devices`: `/sys/block` disks and partitions (size, removable, read-only, model). `filesystems`: identification by **reading the superblock magic** (ext2/3/4, vfat, exfat, ntfs, btrfs, xfs, squashfs, iso9660, swap ...) with `O_RDONLY`; no `blkid`.
* `mounts [--all]`: `/proc/self/mountinfo` (now also keeps the `MAJOR:MINOR`), usage via `statvfs`. `status`: health summary; adds `DEGRADED`/`FAILED` lines from the state file and `overall: degraded` (see Degraded state).

## Definitions and fstab

Two sources of mounts, both validated the same way, both handled by the same pipeline:

* **Definitions** `/etc/aether/mounts.d/NAME.mount` (strict KEY=VALUE: `SOURCE TARGET TYPE OPTIONS AUTO PASS`). `PASS=` (0, 1 or 2; default **0**, so existing definitions behave exactly as before) selects fsck before mounting. `TARGET` must be under `/mnt`, `/media` or `/srv`.
* **fstab** `/etc/aether/fstab` (the project's fstab; there is no second `/etc/fstab`): `SOURCE TARGET TYPE [OPTIONS [DUMP [PASS]]]`, the standard six fields. Block-backed entries (`/dev/NAME`, `UUID=`, `LABEL=`) are **managed by aether-stored**; pseudo-filesystems (tmpfs, devpts, ...) remain **init's**. `PARTUUID=` is rejected with a message (not supported yet). The root entry (`/`) is ignored by stored (init/initramfs own the root). Targets under `/proc /sys /dev /run` are refused; other absolute paths are allowed. Options: the definition set plus `defaults noauto nosuid nodev nofail`; `noauto` skips the boot pass; PASS is 0, 1 or 2.
* **init defers block-backed lines.** `init` used to try to mount any fstab line itself; it now skips block-backed ones with `Aether: fstab: TARGET is block-backed; left to aether-stored (fsck policy, read-only fallback)` and accepts the 5th/6th fields. Without that, PID 1 would have mounted them rw with no fsck.
* A world/group-writable fstab or definition file is not trusted (same rule as definitions). `nosuid,nodev` are always applied.

## Mount pipeline and fsck policy

For each spec: resolve the source → identify the superblock → refuse type mismatch, an already-mounted source or target, a symlinked mount point → **fsck (if PASS > 0 and the type is ext2/3/4)** → mount → record state. `e2fsck -p` (preen) is the repair mode: it fixes only what is provably safe and exits 4 on anything needing a human, so an unattended boot never "repairs" a filesystem into something worse.

| e2fsck result | Verdict | Mount |
|---|---|---|
| exit 0 | clean | read-write |
| exit 1 | corrected | read-write |
| exit with bit 2 (2, 3) | corrected, reboot advised | read-write (only the *root* filesystem needs the reboot; stored never owns it) |
| exit with bit 4/8/16/32/128, or killed by a signal | failed | **read-only** |
| not finished within the timeout (default 300 s, `timeout=N` 1..3600 for explicit runs) | timeout (process group killed, SIGTERM then SIGKILL) | **read-only** |
| `e2fsck` not installed while PASS > 0 | no-tool | **read-only** (cannot verify, so do not write) |
| PASS 0, or a type without a checker (vfat ...) | skipped (noted) | as requested |

**Failure policy.** The system must still boot. A failed fsck makes the filesystem mount `ro` and, for ext3/ext4, `noload` (the journal is *not* replayed, because replay writes). If the read-write mount itself fails with an error where read-only can plausibly work (`EROFS EIO EUCLEAN EBADMSG EINVAL`), it is retried once read-only; other errors (`EPERM`, `EBUSY`, `ENOENT` ...) are not retried because read-only would fail identically. If read-only fails too, the entry is `failed` and the boot continues. A missing device is `absent` (not a degradation) when the entry has `nofail`, otherwise `failed`.

**Boot pass** (at daemon start, and `aether storage mount-all`): all fscks first, in PASS order (1 then 2), then mounts in file order, fstab entries then definitions with `AUTO=yes`. One entry failing never stops the others. fsck runs synchronously in the daemon: while it runs, other IPC requests wait (`status` can time out during a long check). ASS has no readiness protocol, so services that `REQUIRES=stored` start after stored's start grace, **not** after the boot pass finished; a service that needs a mount must wait for it (`aether storage fstab`).

**What e2fsck itself may write.** Upstream `e2fsck -p` may update primary-superblock bookkeeping even when it declines to repair: `s_wtime` (offset 48), `s_kbytes_written` (offset 376), and the superblock checksum (offsets 1020..1023). `s_kbytes_written` records writes made by e2fsck itself. The integration and QEMU tests allow changes only within these fields; mounting read-only with journal replay disabled does not write filesystem data.

## Degraded state

`/run/aether/storage-state` (tab separated, rewritten atomically): `TARGET state fsck reason`, state `ok | degraded | failed | absent | unmounted`. It is written by every mount attempt and read by `status`, `degraded` and `fstab`, in both transports. A `degraded` record is only reported while the filesystem is still mounted, so the display follows reality. `aether storage degraded` prints `storage state: ok|degraded` and one line per problem (`degraded`, `failed`, and informational `absent`); exit status is 0 whenever the query worked, so scripts test the first line.

## Orderly shutdown (ordered through ASS)

`aether-stored` handles SIGTERM by `sync()`, then unmounting everything it manages in **reverse mount order**; a busy filesystem is retried (4 rounds, ~0.2 s apart) and then remounted read-only; this is logged. ASS stops services in reverse dependency order, so a service declaring `REQUIRES=stored` is stopped *before* stored receives SIGTERM, and stored unmounts after its dependents are gone. `aether storage umount-all` runs the same code on demand. `init` then closes its own boot log and remounts the **root** filesystem read-only (new; previously a disk root was always left with `needs_recovery` set), logging `Aether: root filesystem remounted read-only` or the reason it could not.

## Partition and format wrappers (P1.4)

```
aether storage partition DEVICE [--esp SIZE] [--swap SIZE] [--execute --confirm DEVICE] [--wipe-existing]
aether storage mkfs ext4|esp|swap DEVICE [--label NAME] [--execute --confirm DEVICE] [--wipe-existing]
```
`partition` writes a **new GPT** (via `sfdisk` with an explicit script, no shell): optional ESP (`C12A7328-F81F-11D2-BA4B-00A0C93EC93B`, 100M..4G), optional swap (`0657FD6D-A4AB-43C4-84E5-0933C84B4F4F`, 64M..256G), then one Linux-filesystem partition (`0FC63DAF-8483-4772-8E79-3D69D8477DE4`) with the rest (at least 64 MiB), 1 MiB aligned. `mkfs ext4` runs `mke2fs -t ext4 -F -q -L LABEL`, `mkfs esp` runs `mkfs.fat -F 32 -n LABEL` (device at least 33 MiB), `mkfs swap` runs `mkswap -L LABEL`. Sizes need an `M`/`G` suffix. Both methods are root-only over IPC, **even for a dry run**.

Safety gates, all of which apply to every call:

| Gate | Behaviour |
|---|---|
| Named explicitly | exactly one `/dev/NAME` that exists in `/sys/block` with a device node (block device), or an absolute path to a regular image file (not a symlink, not under `/dev /proc /sys`). No default, no wildcard, no "all". |
| Root device | refused if the device, a partition of it, or the disk holding any of its partitions backs `/` (`/dev/root` is resolved through `major:minor`). |
| Mounted | refused if the device, any of its partitions (for a disk), or a loop device backed by the image file is mounted. |
| Swap, read-only, size | refused if in `/proc/swaps`; if the device is read-only; if under 4 MiB. |
| Dry run by default | prints the plan, the tool, and what would be destroyed; changes nothing. |
| Explicit confirmation | execution needs `execute` **and** `confirm=<the device spelled exactly as named>`. A prefix, another device or an empty value is refused. |
| Existing data | an existing filesystem, GPT (valid or damaged) or MBR with partitions additionally needs `wipe-existing`; the dry run lists it. |
| Verified result | after the tool exits 0 the result is checked independently: the GPT is re-read and compared with the plan (count, type GUIDs, 1 MiB alignment, sizes) by `gpt.c`; a filesystem is re-identified from its superblock. A tool that "succeeds" without writing is reported as a failure. |

## Tools, pins and packaging

`tools/build-storage-tools.sh` (`make storage-tools`) builds static `e2fsck mke2fs` (e2fsprogs 1.47.0), `sfdisk mkswap` (util-linux 2.39.3) and `mkfs.fat` (dosfstools 4.2) from tarballs pinned in `checksums/sources.sha256` / `config/source-urls.lock` and fetched by `tools/fetch-sources.sh`; `tools/build-rootfs.sh` installs them into `/usr/sbin` (`STORAGE_TOOLS=1` makes their absence an error; otherwise a note). The sha256 values were verified against the signed Ubuntu `Sources` index for the corresponding source packages; the URLs are Ubuntu archive "orig" tarballs (unmodified upstream release tarballs). Upstream signatures (e.g. Theodore Ts'o's for e2fsprogs) were **not** verified.

## IPC methods

| Method | ACL | Notes |
|---|---|---|
| `devices filesystems mounts status defs check` | any | unchanged; `status` gains state lines |
| `fstab` | any | entries, owner (init vs stored), pass, mount state |
| `degraded` | any | see Degraded state |
| `define undefine mount umount` | root | `mount`/`umount` also accept `/TARGET` of an fstab entry or definition |
| `mount-all` `umount-all` | root | boot pass / orderly unmount on demand |
| `fsck NAME|/TARGET|/dev/X [force] [no-repair] [timeout=SEC]` | root | refuses a mounted filesystem (a read-only mount may be checked with `no-repair`); fails (exit 1) unless the verdict allows rw |
| `partition`, `mkfs` | root | gates above; the CLI waits up to 15 minutes for these and `fsck`/`mount-all`/`umount-all` |

## Evidence (this patch)

See `STATUS.md` for counts. In short: unit-tested (ASan+UBSan, `-Werror`): 256 new checks in `tests/test_storage_p1.c` + the original 135; integration-tested on **real mounts and real loop devices** with the real pinned tools: `tests/integration-storage.sh` (prior sandbox run: 78 checks, 2 documented skips; owner-host rerun: 80/80, no skips); QEMU-tested on both kernels: `tests/qemu-storage-test.sh` (42 on the stand-in and 42 on Aether's own kernel), plus the root-device gate and clean-root-unmount checks in `tests/qemu-disk-test.sh` (13/13 on the own kernel). The pinned own kernel was built and its 64 config-fragment options verified. **Not** tested: hardware (no record in `docs/evidence/`), timeouts of 300 s on a real slow disk, ext4 filesystems larger than a few hundred MiB, devices that fail mid-operation.

## Part 3 additions
`partition` accepts the words `bios-grub` (1 MiB, type `21686148-6449-6e6f-744e-656564454649`) and `home=SIZE` (up to five partitions; defaults unchanged); fstab type `swap` is valid and unmanaged by stored (owned by `aether swap`, `swap.md`). `aether install` (`install.md`) drives these wrappers, so every gate here applies to it. Written, not yet executed as tests.

## Limitations

No LVM/RAID/crypto, no udev-style hotplug automount, no network filesystems, no per-user mounts, no quota, no resize, no `fsck` for non-ext filesystems, no `PARTUUID=`, no MBR partitioning, no bootloader in stored itself (see `boot.md`). fsck runs in the daemon's thread (see Boot pass). The partition wrapper only creates a fresh table (it never edits an existing one). Image-file mode partitions the file; its partitions have no device nodes (attach with `losetup -P` on a kernel that scans GPT).

## Phase 3 additions (P3.3, P3.10)
- `aether storage smart DEVICE`: SATA via ATA SMART over SG_IO (READ DATA, RETURN STATUS), NVMe via the SMART/Health log page. Prints the drive's own verdict plus temperature, hours, cycles, reallocated/pending/uncorrectable sectors, wear, media errors, bytes written where the drive reports them. USB bridges without SAT, and drives with SMART off, answer with an error, not a guess. The parsers are unit-tested on fixtures; the ioctls have never run on a real drive.
- `aether storage trim [MOUNTPOINT]` (root): `FITRIM` on mounted read-write ext4/xfs/btrfs/vfat/f2fs filesystems whose disk advertises discard. stored runs it itself at most weekly (`/etc/aether/storage.conf`: `trim = weekly|off`, last run in `/var/lib/aether/storage/last-trim`).
- `aether storage removable`, `aether usb ...`: see `hotplug.md`.
