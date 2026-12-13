# `aether install` (Phase 1: P1.7)

Status: **implemented, written tests not yet executed.** First version; image files and loop devices are the intended targets.

    aether install TARGET --firmware bios|uefi|both --rootfs DIR --kernel FILE --initramfs FILE
        [--swap SIZE|0] [--esp SIZE] [--home SIZE] [--serial ttyS0,115200] [--cmdline "PARAMS"]
        [--create-size SIZE] [--execute --confirm TARGET] [--wipe-existing]

* **Dry run by default**: prints the plan (partitions, sizes, filesystems, mount points) and changes nothing, not even creating an image.
* `--execute` needs `--confirm` naming the target exactly as typed. `TARGET` is an absolute image path or `/dev/NAME`; it never "finds" a disk.
* All storage gates apply because the installer calls the same wrappers as `aether storage partition|mkfs`: it refuses the device holding the running root, anything mounted, active swap, read-only or tiny devices, and a target that already has a partition table unless `--wipe-existing`.
* `--create-size` makes a new sparse image file (and refuses an existing one). An existing file/device is used at its size.
* `--rootfs` must look like an Aether root (`usr/bin/aether`); `--kernel` / `--initramfs` are files. `--cmdline` may not set `root=` or other parameters Aether owns.

## Layout (GPT)
| # | what | when | default size |
|---|---|---|---|
| 1 | `bios_grub` (no filesystem) | `--firmware bios` or `both` | 1 MiB |
| 2 | EFI system partition, FAT32 `AETHER-ESP`, `/boot/efi` | `uefi` or `both` | 256 MiB (`--esp`, 100-4096) |
| 3 | swap `aether-swap` | unless `--swap 0` | 512 MiB (`--swap`, 64 MiB-256 GiB) |
| 4 | ext4 root `aether-root`, `/` | always | the rest, or the rest minus `--home` |
| 5 | ext4 `/home` `aether-home` | `--home SIZE` | as given |
(Partition numbers shift down when a partition is absent.)

## Sequence
create image -> partition (wrapper) -> attach loop (`losetup -fP`; partition nodes created from sysfs if udev did not) -> mkfs each -> read UUIDs back -> mount in a scratch dir inside a private mount namespace -> `cp -a --no-preserve=ownership ROOTFS/. /` (files end up root-owned) -> write `/etc/aether/fstab` (non-block lines of the rootfs fstab, then UUID entries for root, ESP, `/home`, swap) and `bootloader.conf` (`ROOT=UUID=<root>`) -> `boot update-kernel` -> `grub-install` per firmware -> unmount -> **verify** -> detach. Cleanup (unmount, detach, remove scratch) runs on every failure path.

## Verification (independent witnesses)
After unmounting, the installer runs `sfdisk -d` (GPT, type GUIDs), `blkid` (filesystem types and UUIDs equal the ones used in fstab/bootloader.conf) and `dumpe2fs -h` (root is a clean ext4). A missing witness tool is a printed **warning**, not a silent pass; a witness that disagrees fails the install.

## Not done
No LUKS/LVM/RAID, no MBR partitioning, no resizing or reuse of existing partitions, no dual-boot handling, no Secure Boot, no interactive prompts, no network install. Installing to a real disk (`/dev/sdX`) uses the same code but has **never been run**; the EliteBook checklist in `docs/evidence/phase1-elitebook-checklist.md` is the first time that would happen.

# Persistent state (P1.8)
`aether state init` (run by `config/aether-svcd-start` before `aether service sync`) creates `/var/lib/aether/state`, `/var/log/aether` and other directories with documented modes, rotates `/var/log/aether/*.log` (1 MiB, 5 copies, via the `alog` rotation), reads and **consumes** the clean-shutdown marker, and populates first-boot defaults from `/usr/share/aether/defaults` (copied by `tools/build-rootfs.sh` from `etc/aether/*.conf`) using `O_CREAT|O_EXCL`: an existing file or a symlink is never overwritten or followed. `/etc`, `/var`, `/home` and logs live on the disk root when booted from disk. At poweroff init stops services (stored unmounts after its dependents), writes `/var/lib/aether/state/clean-shutdown`, then remounts the root read-only; a missing marker at the next boot is reported as an unclean shutdown. `aether state status|rotate-logs [--max-kb N] [--keep N]`.

# Swap and zram (P1.9)
See `docs/swap.md`.
