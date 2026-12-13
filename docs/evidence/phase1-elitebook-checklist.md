# Phase 1 hardware checklist: HP EliteBook (UEFI)

**This file is a procedure, not a result.** No step below has been run by the author of this patch; there is no hardware evidence for Phase 1.
Each command writes a record under `docs/evidence/` through `tools/record-hw-evidence.sh` (it records command, exit status, kernel, DMI, tree state).
**Use a spare USB stick or an external disk you can lose.** Replace `/dev/sdX` after checking with `lsblk -o NAME,SIZE,MODEL,TRANSPORT,MOUNTPOINTS`;
`aether install` refuses the running root, mounted and swap devices, but it cannot know which disk you care about.

Prerequisites: a built tree (`make all grub disk-rootfs initramfs`, own kernel from `make kernel`), run as root from the repository root.

1. Dry-run the plan (changes nothing):
   `sudo tools/record-hw-evidence.sh install-dryrun -- build/bin/aether install /dev/sdX --firmware uefi --rootfs build/rootfs-disk --kernel build/kernel/bzImage --initramfs build/aether-initramfs.cpio.gz`
2. Install for real (destroys the disk; add `--wipe-existing` only if it already has a table):
   `sudo tools/record-hw-evidence.sh install-uefi -- build/bin/aether install /dev/sdX --firmware uefi --rootfs build/rootfs-disk --kernel build/kernel/bzImage --initramfs build/aether-initramfs.cpio.gz --execute --confirm /dev/sdX --wipe-existing`
3. Independent look at the result:
   `sudo tools/record-hw-evidence.sh install-witness -- sh -c 'sfdisk -d /dev/sdX; blkid /dev/sdX*; dumpe2fs -h /dev/sdX3 | head -30'` (adjust the root partition number to the printed plan)
4. Reboot, choose the USB/disk in the firmware boot menu (Secure Boot must be **off**: GRUB is unsigned). Note whether the GRUB menu, the kernel and the login prompt appear. On the booted system:
   `tools/record-hw-evidence.sh boot-normal -- sh -c 'cat /proc/cmdline; ls /sys/firmware/efi >/dev/null && echo EFI; grep " / " /proc/mounts; aether state status; aether boot status'`
5. Persistence: `echo hw-persist > /var/lib/aether/hw-proof`, `poweroff`, boot again, then:
   `tools/record-hw-evidence.sh persist -- sh -c 'cat /var/lib/aether/hw-proof; aether state status'` (expect the marker and "previous shutdown: clean")
6. Recovery entry: in GRUB pick "Aether (rescue shell)"; then
   `tools/record-hw-evidence.sh rescue -- sh -c 'cat /proc/cmdline'` (expect `aether.entry=aether-rescue aether.target=rescue`)
7. Read-only root: pick "Aether (read-only root)"; `tools/record-hw-evidence.sh readonly -- sh -c 'grep " / " /proc/mounts; touch /x && echo WRITABLE || echo denied'`
8. Previous kernel: after `aether boot update-kernel NEWKERNEL INITRD`, reboot and pick "Aether (previous kernel)"; record `cat /proc/cmdline`.
9. Swap/zram: `tools/record-hw-evidence.sh swap -- sh -c 'cat /proc/swaps; aether swap status; cat /sys/block/zram0/disksize'`
10. Commit the generated `docs/evidence/*.md` records, and only then change `STATUS.md` to say hardware-tested for the items that actually passed. Record failures as they are.

Not covered by any step: BIOS/legacy boot on this machine, Secure Boot, suspend/resume, Wi-Fi/GPU (Phase 2+).
