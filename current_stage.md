# Current Stage

## Phase 1 — Persistent system (in progress)

- Status: **Part 1 implemented (QEMU-verified foundation)**; Phase 1 not complete.
- Implemented:
  - Initramfs-to-disk root handoff (`root=`, `rootfstype=`, `rootflags=`, `init=`, UUID/LABEL/PARTUUID resolution, `switch_root` to persistent root).
  - Persistent ext4 disk image build (`tools/mk-disk-image.sh`) and QEMU disk boot wiring (`run-qemu.sh` `DISK=`).
  - QEMU persistence proof: boot from initramfs -> switch_root to disk -> reboot -> state persists (`tests/qemu-disk-test.sh` PASS).
- Not done yet (Phase 1 remaining): own-kernel default path for tests, complete stored/fsck/fstab/read-only fallback, partition/format wrappers, bootloader (UEFI+BIOS), recovery boot entry, install-to-disk flow, swap/zram, EliteBook real-disk hardware evidence.
- Exit criteria not met: not yet installable/bootable as a full installed system on UEFI+BIOS with recovery on real hardware.
