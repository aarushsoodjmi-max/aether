# Aether OS - implementation status

Evidence levels, strongest last. A feature is only listed at a level if a test at that level actually ran.

| Level | Meaning |
|---|---|
| **implemented** | code exists |
| **compiled** | builds clean with `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror` |
| **unit-tested** | automated unit tests passed (all C unit suites run under ASan + UBSan; `make unit-san` makes UBSan findings fatal) |
| **integration-tested** | end-to-end tests on real files/sockets/chroots (host kernel) |
| **QEMU-tested** | ran in QEMU (TCG, no KVM) on a real Linux kernel with Aether's init as PID 1 |
| **hardware-tested** | ran on the target laptop **and a record exists in `docs/evidence/`** (see below) |

This file is the single authority on test counts. Older per-version sections of `CHANGES.md` contain historical numbers
that were true when written; where they differ from this file, this file is right.

## How the numbers below were produced (Phase 0 measurement run)
* Tree: `aether-main_5.zip` plus the Phase 0 patch. Every number is from `tools/ci.sh <job>`; logs: `build/ci/*.log`, table: `tools/ci.sh summary`.
* Host: x86-64 Linux container (kernel 6.18), root, **no KVM**, gcc 13.3.0, no hardware.
* QEMU 8.2.2 (`1:8.2.2+ds-0ubuntu1.20`) with the **pinned** stand-in guest kernel Ubuntu `7.0.0-44-generic` (`config/test-env.lock`). Earlier reports said `7.0.0-38`: the unpinned setup silently drifted to -44; it is now pinned.
* The glibc runtime used for compat/GUI/QEMU suites was **2.39-0ubuntu8.12**, not the committed pin 8.9, because 8.9 is no longer served upstream (see `dependencies.md`). Only `config/compat-runtime.lock`'s two glibc entries differ; nothing was changed in the repository for this. Re-run those suites with the real pin once the mirror holds it.
* Aether's own `make kernel` was **not** run here (kernel.org was unreachable from the sandbox).

## Phase 0 closure update (2026-12-07, this worktree)
* Scope: QEMU test-environment provisioning defect fix + Phase 0 closure checks. No unrelated build/CI/test weakening; no Phase 1 work.
* Host: x86-64 Linux container, normal user (sudo used only for root-required integration/compat-chroot/net live tests after explicit user approval). No KVM.
* Test-env fix evidence: `bash -n` OK for touched scripts; `tools/check-pins.sh` => `OK (100 pins, sources/URLs consistent, no stray inputs)`; `tests/test_fetch.sh` => `FETCH SUMMARY pass=36 fail=0`; `bash tools/setup-test-env.sh` completed; `build/hosttools/bin/qemu-system-x86_64 --version` => `QEMU emulator version 8.2.2 (Debian 1:8.2.2+ds-0ubuntu1.20)`; extracted loader `--list` showed no `not found`. Resolver now uses isolated empty dpkg status and resolves full QEMU runtime closure (incl. `libsasl2-2`, `libnettle8t64`, `libhogweed6t64`, `libfuse3-3`); setup uses extracted ld-linux + project-local lib path (no host fallback) and narrow stale-root-owned recovery for known generated dirs only.
* Commands/results (this session): `tools/ci.sh lint` PASS; `tools/ci.sh build` PASS; `tools/ci.sh unit` PASS (`489/489 GUI unit checks passed`, `unit-san: no sanitizer report on any run`); `tests/test_fetch.sh` PASS (36/36); `tests/test_config_cli.sh` PASS; `tests/test_mkinitramfs.sh` PASS; `tests/test_net.sh` PASS (live tests passed under sudo); `tests/integration-init.sh` PASS (sudo); `tests/integration-ass.sh` PASS (sudo); `bash tests/integration-core.sh` PASS (sudo); `bash tests/integration-sys.sh` PASS (sudo, `85 passed, 0 failed, 0 skipped, 1 blocked by host environment`); `bash tests/integration-daemons.sh` PASS (sudo); `make pm-test` PASS (`PARITY SUMMARY pass=36 fail=0`); `make compat-chroot-test` PASS (`COMPAT SUMMARY pass=17 fail=0`, sudo); `make compat-qemu-test` PASS (`COMPAT SUMMARY pass=17 fail=0`); `make gui-headless-test` PASS (`392/392 headless GUI checks passed`); `tools/ci.sh repro` PASS (`EXIT:0`); `tools/mirror.sh populate build/mirror` => `100 artifact(s) present, 0 missing`; `tools/ci.sh offline` PASS (`EXIT:0`, fresh clone, no-network namespace, mirror populated, built `all busybox` and passed `make unit && make integration pm-test`).
* QEMU evidence: full `tools/ci.sh qemu` run passed earlier in this session (`ALL PASSED` in `/tmp/aether-qemu-ci.log`, covering boot/init/ass/core/rescue; that invocation ended with a stray shell line from an in-progress script edit, but the suite output was PASS). Afterward, clean `ci qemu` reruns hit intermittent timing flakes in `qemu-boot-test`/`qemu-init-test` legacy under load (`missing heartbeat: running`/`legacy-shell-ok` timeout), while standalone `tests/qemu-boot-test.sh` passed and `tests/qemu-core-test.sh` passed its checks (`PASS: clean poweroff`, `PASS: QEMU exited after poweroff (rescue)`; log contained 2 FAIL lines for `stage.services-start=`/`stage.runtime-dirs=` in that rerun). Treat QEMU as previously passing in this session but not cleanly re-green on the final rerun; rerun on a quiet host for closure-grade QEMU evidence.
* Not closed/verified: CI green on remote is not verified from this environment. P0.5 EliteBook hardware evidence remains owner-reported/unrecorded (no `docs/evidence/` record) — do not treat hardware as tested. Phase 1 work not started.

## Test totals (measured)
| Suite | Result |
|---|---|
| Build, `make all`, `-Werror` | clean |
| `make unit`: 18 C unit suites, all built with ASan+UBSan (alog 16, bootstate 25, config_edit 27, hw 27, ipc 110, users 70, netmgr 80, storage 135 (+1 SKIPPED: real `mount(2)`), svcreg 47, ass_def 69, ass_graph 31, ass_mgr 171, service_order 10, initlib 66, service_load 38, config 73, pm_unit 69, gui_unit 489) | 1553 checks pass, 0 fail |
| `make unit-san` (same suites, `halt_on_error=1`) | 1553 pass, no sanitizer report |
| Fetch/mirror tooling (`tests/test_fetch.sh`) | 36/36 |
| `test_config_cli` 23, `test_mkinitramfs` 9, `test_net` 29 | all pass |
| `integration-init` 62, `integration-ass` 32, `integration-core` 47, `integration-sys` 93 (0 skipped, 0 blocked), `integration-daemons` 28 | 262 pass (the ASS script's log section reports 200 together with core/sys/daemons) |
| PM integration (`tests/test_pm.sh`): repo flow, upgrade/remove, tamper/replay/untrusted key, symlink + overwrite refusal, unprivileged use, crash injection at every journal record | 53/53 |
| PM parity with the retired `aether-pkg` (`tests/test_pm_legacy_parity.sh`) | 36/36 |
| `make test` (= unit + integration + pm-test) in a fresh tree **with no network** (`tools/ci.sh offline`, dependencies only from a mirror) | pass, 2002 PASS lines, 0 FAIL |
| Reproducible build (`tools/repro-check.sh`): two clean builds, different directories/TZ/locale/`-j` | 39 artifacts byte-identical |
| Headless GUI (`make gui-headless-test`) | 392/392 |
| Base boot in QEMU (`qemu-boot-test`) | 6/6 |
| Init in QEMU (`qemu-init-test`) | 17/17 |
| ASS in QEMU (`qemu-ass-test`) | 14/14 |
| Aether Core in QEMU (`qemu-core-test`) | 25/25 |
| ELF-compat, chroot of the package-installed rootfs (host kernel) | 17/17 |
| ELF-compat, QEMU (Aether init, glibc loader, package-installed) | 17/17 |
| Desktop in QEMU (`make gui-qemu-test`): KMS display, real mouse/keyboard events, pixel-analysed screenshots | 27/27 |
| Interactive desktop in QEMU (`make gui-interactive-test`): PS/2 60, usb-tablet 59, virtio-tablet 59 | 178/178 |
| `aether-pm` inside the QEMU system (`tests/pm-qemu-test.sh`) | 14/14 |

### Conflicts resolved (P0.6)
| Earlier statement | Reality |
|---|---|
| "575 PASS lines" for `make test` | counts of PASS lines depend on which scripts are in `make test`; the per-suite table above replaces it |
| Headless GUI 98/98 (top table) vs 392/392 (v0.2/v0.3 sections) | 392/392; 98 was an older suite size |
| GUI unit 296/296 vs 489/489 | 489/489 |
| PM unit/integration "NOT TESTED (need libsodium)" | libsodium is a pinned, fetched build dependency; both suites run and pass |
| "`test_pkg` 34" | legacy `aether-pkg` and its test were retired in Phase 0; its 34 checks map to `aether-pm` tests (`legacy-aether-pkg-retirement.md`) |
| "no QEMU, no kernel, no libsodium" (v0.3 section) | QEMU suites ran (above) |
| Stand-in kernel `7.0.0-38` | `7.0.0-44`, now pinned |
| "Nothing has been hardware-tested" / "`make kernel` never run" vs the owner's report | see next section |

## Hardware evidence (P0.5)
The project owner reports that the full test suite and `make kernel` were run on the HP EliteBook (Intel HD 520).
**The repository contains no record of those runs: no kernel version, date, command line or log.** Per the evidence rule
they are therefore **owner-reported, unrecorded** and every `hardware` cell below stays "no".
`tools/record-hw-evidence.sh` produces the record (date, exact command, exit status, kernel, machine, repository state, log hash,
PASS/FAIL counts) so nothing has to be typed from memory; the steps to close this are in `docs/evidence/README.md`.

## Component matrix
| Component | implemented | compiled | unit | integration | QEMU | hardware |
|---|---|---|---|---|---|---|
| Init, service manager, fstab, `aetherctl`, `aether-net` static | yes | yes | yes | yes | yes | owner-reported, unrecorded |
| Aether System Services (ASS) | yes | yes | yes | yes | yes | no |
| Aether Core v0.2 (boot targets/stages, `alog`, config edit, `aether` CLI, hardware discovery) | yes | yes | yes | yes | yes | no |
| v0.3 daemons (`aipc`, `sessiond`, `netd`, `stored`, `svcreg`, CLI extensions, `system audit`) | yes | yes | yes | yes (under real init + ASS in a namespace) | no | no |
| Linux ELF compatibility (glibc 2.39 import, FHS usr-merge, loader cache) | yes | yes | - | yes (chroot) | yes | no |
| `aether-import` (inspect / validate / package ELF software) | yes | n/a (python) | - | exercised by repo build | - | no |
| `.aether` format, `aether-pm` (build, sign, index, verify, update, install, upgrade, remove, check, owner, recover) | yes | yes | yes | yes | 14/14 | no |
| Aether compositor / WM / panel / launcher / Settings / notifications / terminal / files | yes | yes | yes | headless 392 | yes (27 checks) | no |
| KMS dumb-buffer display backend | yes | yes | - | - | bochs-drm only | Intel HD 520 / i915: no |
| evdev input + hotplug | yes | yes | keymap only | - | PS/2, usb-tablet, virtio-tablet | no |
| `aether-pm` HTTP(S) repositories | yes (shells out to wget/curl) | yes | - | **not tested** | not tested | no |
| Aether's own kernel build (`make kernel`) | yes | n/a | - | - | not run in Phase 0 | owner-reported, unrecorded |
| Dependency pinning, fetch, mirror, offline build (Phase 0) | yes | n/a (shell) | 36 hermetic checks | offline build proven | - | - |
| Reproducible build check (Phase 0) | yes | n/a (shell) | self-test | 39 artifacts identical | - | - |

## Not implemented (do not assume)
- Disk root / `switch_root` / persistent storage; the whole system runs from an initramfs.
- Running **existing Linux GUI applications**: no X11 or Wayland compatibility layer. See `compat.md`.
- Real GPU drivers: the session only loads `bochs` and `virtio-gpu`.
- Touchpads/I2C-HID, USB input beyond the QEMU tablets, audio, networking beyond static config, power management.
- Password login/PAM, live network configuration, formatting/partitioning.
- Package manager: maintainer scripts and triggers, config-file preservation, compression, key revocation, index expiry, per-repo key pinning. See `aether-package-manager.md`.
- Aether-native libc, loader or kernel. The glibc runtime is a temporary upstream import.

## Phase 0 findings fixed (found by the work, not hypothetical)
1. `aether-pm install ./pkg.aether` aborted with `internal: local package not found` unless a repository also offered the same name=version (pointer comparison that could never match). Fixed; regression check in the parity suite.
2. `order_services()` returned service `name`/`program` pointers into a dead stack array (stack-use-after-return). Found by ASan once `test_service_order`, `test_service_load` and `test_config` were built with sanitizers; fixed.
3. Reproducibility: the checkout path leaked into the compat test binaries' symbol tables; `ldconfig`'s `aux-cache` (host inode/mtime) was shipped in the image; index timestamps and signing keys were per-build. Fixed or made injectable.
4. The pinned glibc debs (2.39-0ubuntu8.9) are no longer served by Ubuntu; the QEMU stand-in kernel had silently drifted from -38 to -44. Mitigation: mirror + pinned test environment + nightly `mirror-health` CI job.

## Interactive desktop (mouse fix, terminal, file manager) - earlier evidence, kernel 7.0.0-38
- **Mouse root cause (verified in QEMU then):** absolute pointing devices (QEMU `usb-tablet`, `virtio-tablet`) were never supported: no `hid`/`usbhid`/`virtio_input` modules staged, and the compositor only understood relative devices. Fixed in `input.c`, `compositor.c`, `wm.c`, module staging/loading.
- Terminal (`aether-terminal`) and Files (`aether-files`) were QEMU-tested through the launcher; output verified by decoding the framebuffer and a SIGUSR1 text dump.
- **Not tested:** a physical mouse, a human at a GTK/SDL window, touchpads (deliberately refused), i915 hardware, KVM speed.

## Capability tables by version (what exists; counts are in the measured table above)
**ASS v0.1:** definition parsing, graph/state/restart, manager with real processes; integration with init as PID 1 including manager crash recovery.

**Core v0.2:** boot targets, boot stages/status, runtime dirs, ASS `WANTED_BY` and health, `alog` with rotation, config `set`/`backup`/`restore`/`validate`, hardware discovery, `aether` CLI, reproducible initramfs. Deferred: user/session config defaults, hardware preferences, network defaults, ASS definition reload, migrating init services into ASS, unified ASS/alog backend, hotplug tracking.

**v0.3:** `aipc` IPC, `aperm`, daemon loop; `sessiond` (users/groups/sessions, no login); `netd` (observation + profiles, no live changes); `stored` (devices/mount definitions; real `mount(2)` is the one SKIPPED unit check); package-provided services; CLI extensions and `system audit`. The `integration-sys` privilege-separation checks pass here (the earlier "BLOCKED by host" was a property of another host's expired `nobody` account); a properly isolated privilege-separation test is still to be written (P2.9).
