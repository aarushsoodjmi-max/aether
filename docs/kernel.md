# Kernel: what is used, and how a test picks one (Phase 1, P1.1)

## Which kernel boots

Aether's **own kernel** is the default guest kernel of every QEMU test and of `tools/run-qemu.sh` / `tools/run-qemu-gui.sh`: the output of `make kernel`, `build/kernel/bzImage`. The Ubuntu stand-in is a **fallback that must be selected explicitly**:

| Selection | Kernel |
|---|---|
| (nothing set) | `build/kernel/bzImage`, Aether's own |
| `KERNEL_FLAVOR=standin` | `build/kernel/standin/bzImage`, the pinned Ubuntu `7.0.0-44-generic` from `tools/setup-test-env.sh` |
| `KERNEL=/path/to/bzImage` | that file (wins over the flavor) |

The decision lives in one script, `tools/kernel-path.sh` (`--describe` prints `own|standin|explicit PATH`, `--require` exits 77 with an actionable message when the file is missing); shell tests call it, the Python GUI tests call it as a subprocess. **There is no silent fallback**: with only the stand-in present, the default refuses (test SKIP, exit 77) and says `run 'make kernel', or KERNEL_FLAVOR=standin`. `tests/test_kernel_select.sh` (43 checks) proves this, proves `run-qemu.sh` boots the selected file, and fails if any test or tool hardcodes `build/kernel/bzImage` again. `tools/setup-test-env.sh` now installs the stand-in under `build/kernel/standin/` (it used to write `build/kernel/bzImage`, the same path `make kernel` writes, and could overwrite or delete the own kernel). CI (`tools/ci.sh qemu`) says in its log when it falls back to the stand-in because no own kernel is built; `tools/ci.sh kernel` builds the own kernel and runs the boot/disk/storage suites on it.

## `config/kernel.fragment`

Everything Aether needs is built **in** (`=y`): virtio-blk and virtio-pci, SATA/AHCI, NVMe, SCSI disk, EFI (GPT) and MSDOS partition parsing, ext4 (also for ext2), FAT/VFAT with NLS, swap, loop, devtmpfs, DRM + bochs + virtio-gpu, input/evdev, PS/2 keyboard and mouse, i8042, HID + HID-generic + USB-HID, xHCI/EHCI/OHCI/UHCI, virtio-input. i915 is deliberately not included yet (firmware and further dependencies).

`merge_config` + `olddefconfig` silently **drop** an option whose dependencies are unmet or whose name does not exist, so a fragment line proves nothing until compared with the final `.config`. `tools/build-kernel.sh` now runs `tools/check-kernel-config.sh config/kernel.fragment build/kernel-obj/.config` and fails the build on any mismatch. `tests/test_kernel_config.sh` (36 checks) tests the verifier and checks that every fragment symbol exists in the stand-in's real config (typo guard). Against the stand-in's config the verifier reports exactly the options Ubuntu builds as modules (NVMe, AHCI, bochs, virtio-gpu, virtio-input, PS/2, HID ...): that is the gap an own kernel closes.

## Status: what is and is not proven

* **Own kernel built and boot-tested (2026-12-12).** `make kernel` built the pinned Linux 7.2.10 source with GCC 16.2.1; `tools/check-kernel-config.sh` verified all 64 fragment options (the fragment now has 70: Part 3 added ZRAM, ZSMALLOC, ZRAM_BACKEND_LZO, CRYPTO_LZO, EFI, EFI_STUB; the own kernel has **not** been rebuilt with them, and `tools/build-kernel.sh` will verify them when it is). Own-kernel QEMU results: base boot 6/6, storage 42/42, persistent disk boot 13/13. No hardware evidence is implied.
* **Module workaround kept.** `tools/stage-gui-modules.sh` and the `insmod` loop in `config/gui/aether-session` remain because the GUI suites have not yet been run on the own kernel. On that kernel staged modules do not match its version and are skipped harmlessly; on the stand-in they are still required. Revisit removal after `make gui-qemu-test` and the interactive suite pass on the own kernel.
* Ubuntu `7.0.0-44-generic` remains the explicitly selected stand-in for comparisons. It has `EFI_PARTITION=y`, built-in virtio-blk and ext4; its FAT/VFAT is a module (not needed: Aether's checks read the superblock directly).
* The earlier sandbox host had **no GPT/MSDOS partition parsing** (`CONFIG_EFI_PARTITION` unset), so its loop devices had no partition nodes. The latest host integration run exposed real partition nodes; the QEMU tests cover them independently.
* QEMU runs without KVM (TCG), so timings are meaningless for the laptop.
