# Current Stage

## Phase 3 - EliteBook hardware bring-up (code complete for a first pass; nothing hardware-verified)

- All twelve tasks have code (`docs/hardware.md` maps task -> files). Evidence: compiled, **171** new unit checks plus the existing suites pass (`make unit`); no integration, QEMU, kernel-build or hardware run. Phase 2 is treated as deferred, as instructed.
- Before anything else on the laptop: `make firmware`, then `make kernel` and read the verifier: the fragment grew 70 -> 156 options and has never been built against 7.2.10.
- Known gaps: no libinput (own touchpad engine), no sound server, laptop's Wi-Fi adapter unknown, hibernate only evaluated. Procedure for the hardware run: `docs/evidence/phase3-elitebook-checklist.md`.

## Phase 1 - Persistent system (project-owner status: complete)

The project owner has declared Phase 1 complete. The evidence inventory below records the repository's test claims and remaining unverified hardware evidence; it does not revoke that project decision. No EliteBook hardware evidence is present in the repository.

- Part 3 (P1.5 bootloader, P1.6 recovery entries, P1.7 `aether install`, P1.8 persistent state, P1.9 swap/zram) is **implemented and compiled; its test suites are written but have not been executed** (`docs/STATUS.md`). Do not read this as M1 reached.
- Historical evidence checklist: `make grub`, `make unit unit-san`, `sudo make integration`, `sudo KERNEL_FLAVOR=standin make qemu-install-test` (and with the own kernel), and EliteBook hardware evidence (`docs/evidence/phase1-elitebook-checklist.md`, procedure only). The owner-declared completion and technical evidence are tracked separately.
- Docs: `docs/boot.md`, `docs/install.md`, `docs/swap.md`.

## Phase 1 - earlier parts (Part 1 and Part 2)

- Status: **Part 1 (disk root handoff) and Part 2 (P1.1 own-kernel default, P1.3 real storage management, P1.4 partition/format wrappers) implemented and own-kernel QEMU-tested**; Phase 1 is not complete.
- Part 1 (QEMU-tested): initramfs -> `switch_root` to an ext4 disk root (`root=`, `rootfstype=`, UUID/LABEL/PARTUUID), `tools/mk-disk-image.sh`, `run-qemu.sh DISK=`. `tests/qemu-disk-test.sh` passes **13/13** on the own kernel; the image builder now normalizes filesystem ownership to root so ASS accepts its service definitions.
- Part 2:
  - P1.1: `tools/kernel-path.sh` makes the own kernel (`make kernel`) the default for all QEMU tests/tools; stand-in only via `KERNEL_FLAVOR=standin`; `config/kernel.fragment` builds the needed drivers in. The pinned 7.2.10 kernel built successfully; all 64 fragment options verified; own-kernel base boot passed 6/6. The module workaround is kept until the GUI suites run on the own kernel.
  - P1.3: fstab/definition mounts with fsck by PASS, read-only fallback, degraded state (`aether storage degraded`), orderly unmount at shutdown ordered through ASS; init also remounts the disk root read-only at poweroff. Unit 256 (+135), real-mount integration 80/0/0, own-kernel QEMU 42.
  - P1.4: `aether storage partition` / `mkfs` with dry-run default, explicit confirmation, root/mounted/swap/unnamed refusals, verified results; upstream tools pinned and built static.
- Evidence gaps recorded in the roadmap: bootloader (UEFI+BIOS), recovery boot entry, install-to-disk flow, persistent `/etc`/`/var`/`/home` layout, swap/zram activation, EliteBook hardware evidence (no record in `docs/evidence/`), GUI/compat suites re-run on this patch. Refer to `docs/STATUS.md` for current test evidence.
