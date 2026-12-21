# Current Stage

## Current evidence snapshot (2026-12-21)

The authoritative dependency-ordered roadmap is `DEV_STAGES.md`. Evidence is recorded in
`docs/STATUS.md`; implementation is not equivalent to QEMU or hardware verification.

### Phase 0 - baseline hardening

The repository contains the pinning, mirror, offline-build, CI and reproducibility tooling.
The current evidence and remaining CI/remote-CI caveats are recorded in `docs/STATUS.md`.
Do not infer that every CI job is green merely because the local build or unit tests pass.

### Phase 1 - persistent system

The project owner has declared Phase 1 complete. The repository contains the own-kernel
path, disk-root handoff, storage management, partition/format wrappers, bootloader and
install/recovery/swap work. The level of evidence differs by item: the disk-root and
storage paths have QEMU evidence; the later install/bootloader/recovery paths have
separate integration/QEMU tests and must be judged by their latest actual run. See
`docs/STATUS.md` and `docs/install.md`. Do not silently equate the owner-declared phase
status with the M1 exit criteria or hardware verification.

### Phase 2 - authentication and privilege

Authentication, password hashing, session lifecycle, privilege policy, seat handling,
display manager, greeter, per-user runtime and basic lock code exist. The serial login
path has QEMU evidence. The full graphical display-manager cold boot, authenticated
non-root desktop path, isolated privilege separation, lock/unlock rendering and actual
device revocation still need their dedicated end-to-end evidence. Phase 2 exit criteria
are not demonstrated; see `docs/STATUS.md` and `docs/greeter-lock-runtime.md`.

### Phase 3 - EliteBook hardware bring-up

P3.1-P3.12 have an implementation and unit-test coverage. The Linux 7.2.10 kernel had previously been built. The later correction to the kernel
fragment verifier was config-checked against the 7.2.10 source; a full rebuild with that
final corrected fragment is not yet evidenced. A 2026-12-20 QEMU smoke boot observed `powerd`, `audiod`,
`hotplugd`, `stored`, `sessiond`, `netd` and `swap` running under ASS; selected hardware,
power, hotplug, USB and display CLI queries responded. This proves daemon startup and
command plumbing only. It does not prove battery, backlight, physical USB, sound output,
SMART/TRIM, suspend/resume, touchpad, i915 or other laptop hardware behaviour.

**M2 is not reached. No Phase 3 hardware test has been recorded.** QEMU follow-up work
should use an emulated Intel HDA device and removable USB disk, then the remaining
hardware-specific checks must be performed on the EliteBook. See `docs/hardware.md`,
`docs/audio.md`, `docs/hotplug.md`, `docs/power.md` and `docs/hardware-compat.md`.

### QEMU entry points

- `aqemu`: authenticated graphical session through Aether's display manager.
- `aqemu text`: serial/text boot.
- `aqemu usb`: graphical session with a virtual removable USB disk.
- `aether-test`: automated build, unit, integration, compatibility and QEMU regression suites.

See `docs/qemu-testing.md` for manual smoke commands and QEMU limitations.
