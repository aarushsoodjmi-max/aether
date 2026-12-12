# Current Stage

## Phase 1 - Persistent system (in progress)

- Status: **Part 1 (disk root handoff) and Part 2 (P1.1 own-kernel default, P1.3 real storage management, P1.4 partition/format wrappers) implemented and own-kernel QEMU-tested**; Phase 1 is not complete.
- Part 1 (QEMU-tested): initramfs -> `switch_root` to an ext4 disk root (`root=`, `rootfstype=`, UUID/LABEL/PARTUUID), `tools/mk-disk-image.sh`, `run-qemu.sh DISK=`. `tests/qemu-disk-test.sh` passes **13/13** on the own kernel; the image builder now normalizes filesystem ownership to root so ASS accepts its service definitions.
- Part 2:
  - P1.1: `tools/kernel-path.sh` makes the own kernel (`make kernel`) the default for all QEMU tests/tools; stand-in only via `KERNEL_FLAVOR=standin`; `config/kernel.fragment` builds the needed drivers in. The pinned 7.2.10 kernel built successfully; all 64 fragment options verified; own-kernel base boot passed 6/6. The module workaround is kept until the GUI suites run on the own kernel.
  - P1.3: fstab/definition mounts with fsck by PASS, read-only fallback, degraded state (`aether storage degraded`), orderly unmount at shutdown ordered through ASS; init also remounts the disk root read-only at poweroff. Unit 256 (+135), real-mount integration 80/0/0, own-kernel QEMU 42.
  - P1.4: `aether storage partition` / `mkfs` with dry-run default, explicit confirmation, root/mounted/swap/unnamed refusals, verified results; upstream tools pinned and built static.
- Not done (Phase 1 remaining): bootloader (UEFI+BIOS), recovery boot entry, install-to-disk flow, persistent `/etc`/`/var`/`/home` layout, swap/zram activation, EliteBook hardware evidence (no record in `docs/evidence/`), GUI/compat suites re-run on this patch.
- Exit criteria not met: not yet installable/bootable as a full installed system on UEFI+BIOS with recovery on real hardware.
