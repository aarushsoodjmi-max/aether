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
* Not closed/verified: CI green on remote is not verified from this environment. P0.5 EliteBook hardware evidence remains owner-reported/unrecorded (no `docs/evidence/` record) — do not treat hardware as tested. *(The sentence "Phase 1 work not started" that stood here was already stale: Phase 1 Part 1, the initramfs-to-disk root handoff, existed, and Phase 1 Part 2 is recorded in the next section.)*

## Phase 3 - EliteBook hardware bring-up (P3.1-P3.12): implemented, compiled, unit-tested; QEMU service-start smoke-tested; NOT hardware-tested
Written in one session; the owner asked for code first and testing later. Detail and limits: `hardware.md`, `power.md`, `audio.md`, `hotplug.md`, `input.md`, `hardware-compat.md`.
* **Measured in this session** (x86-64 container, gcc, no KVM, no hardware): the new/changed C files build clean under `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror` through the real Makefile
  (`aether`, `aether-powerd`, `aether-audiod`, `aether-hotplugd`, `aether-stored`, `aether-compositor`, `aether-terminal`, `aether-files`); `tests/test_phase3.c` (new, ASan+UBSan): **171 checks pass**
  (fixture sysfs for the seven new discovery classes, battery/ETA/health, thresholds, profiles, thermal, backlight, rfkill, policy parsing, sleep verdicts, suspend write, audio conversions and routing table, uevent parsing and policy,
  ATA/NVMe SMART parsers, removable-media policy, touchpad gestures on synthetic events, display layout planner, hotkey map, firmware-failure scan); `make unit` exits 0 including the existing suites (GUI unit 509/509);
  `tools/check-pins.sh`: OK, 112 pins (12 new: the firmware lock; files downloaded and SHA-256 verified by `tools/stage-firmware.sh`); `tests/test_kernel_config.sh` 40/0 (the stand-in name check was **skipped**: no stand-in config staged);
  `tests/test_fetch.sh` 36/0. The `aether hw`, `power status`, `rfkill`, `audio cards` read commands were run once on this container's /sys (nothing useful there: no battery, backlight, sound or radios).
* **QEMU evidence (2026-12-20):** the own-kernel guest booted with an authenticated account; `powerd`, `audiod`, `hotplugd`, `stored`, `sessiond`, `netd` and `swap` were observed running under ASS with zero restarts. Their sockets/runtime state were present, and the guest `aether hw`, `power status`, `hotplug status/events`, `usb list` and `display status` commands responded. This is a service-start/CLI smoke test, **not** end-to-end proof of the hardware operations. The guest had no emulated audio or removable USB device in that run.
* **Still unverified:** QEMU end-to-end tests for audio with an emulated HDA device and removable USB storage; actual battery/backlight/rfkill/touchpad/suspend/resume, SMART/TRIM and ALSA codec behaviour on the EliteBook; real DRM/i915 and external-display paths. The later test runs below record kernel build and test outcomes; do not use the older “not run” list as current status.
* **Hardware-tested:** nothing. `docs/hardware-compat.md` is an empty template; `docs/evidence/phase3-elitebook-checklist.md` is a procedure. M2 is not reached.
* **Deviations from DEV_STAGES.md:** no libinput (own gesture engine, fewer gestures); no sound server (ALSA control daemon only); the Wi-Fi adapter of the laptop is unknown, so the pinned Wi-Fi firmware is a guess.
* **Second test run (owner's log, 2026-12-19, on the EliteBook Folio 1040 G3 host running Arch):** `make all`, `make unit`, `make unit-san` (after a one-line fix: my state-file test only worked as root), pins, kernel-config, fetch, firmware all PASS; `make kernel` (full build, ~22 min) PASSED with the 156-option fragment; the QEMU guest reached the login prompt. Host read-only commands ran on the real machine and **found three bugs in my code, now fixed**: `audio cards` and the `/proc` reads of the sleep check returned nothing because `aperm_read_file` trusts `st_size`, which is 0 on procfs (fixture tests could not see this); a firmware placeholder thermal zone (127 C) produced a false CRITICAL; the LPC bridge and PMC were reported as "no driver". `tools/ci.sh qemu` and `make integration` failed for reasons not in Phase 3 (the Phase 2 login-prompt check; host `mkfs.fat` missing). The daemons have still not been seen running.
* **Third test run (2026-12-19):** the three fixes are confirmed on the real laptop (`audio cards` lists `card0`; the 127 C / 0 C placeholder zones show "no valid reading" and the hottest zone is a real 49 C; zero unbound devices). `make unit` and `make unit-san` PASS, `make integration` passes every suite and exits 77 only because pinned GRUB is not built (`make grub`), `tools/ci.sh qemu`: qemu-boot, qemu-login (4/4) and qemu-init pass, `qemu-ass-test` FAILS (its commands are typed at the serial console, which since Phase 2 is a login prompt; very likely pre-existing and unrelated, unconfirmed against the unpatched tree). `make rootfs` with the password variables failed because the offline account tool is root-only (Phase 2 behaviour, now reported clearly by `build-rootfs.sh`). The kernel fragment gained `MOUSE_PS2_ALPS X86_PLATFORM_DEVICES HP_WMI` (a fourth, `HP_WIRELESS`, was added and removed again: the stand-in name check in the fourth test run rejected it as an unknown symbol) (149 -> 156 options) after the log showed this laptop uses them; those four have not been built yet.
* **Fourth test run (2026-12-20):** `qemu-ass-test` FAILS ON THE UNPATCHED TREE too (checked with `git stash`), so it is not caused by Phase 3 (it types commands at a console that is now a login prompt). `make grub` builds. The kernel build with the extra options exited 0. `make rootfs` with passwords needs both passwords of at least 8 characters (the root password `aarush` was refused as too short). The stand-in name check failed on `CONFIG_HP_WIRELESS`; the option is removed. Note for the owner: the test script printed the passwords on the log's `RUNNING:` line.
* **Fifth/sixth test runs (2026-12-20):** the image with login accounts builds. `make integration` runs further than before; its remaining failures are 8 checks in `integration-install.sh` (a 768 MiB test image is smaller than the installer's own layout minimum: Phase 1, newly reachable because `make grub` now builds; unconfirmed whether it also fails unpatched). **A real defect was found in `tools/build-kernel.sh`: the fragment verifier ran inside a `{ ... } || ...` group where `set -e` is off, so a dropped kernel option never failed the build.** Every earlier "make kernel PASS", including mine, therefore proved only that a kernel compiled, not that the fragment survived. Checked against the real linux 7.2.10 source (config step only, not a build): three Phase 3 options had been silently dropped for missing prerequisites (`I2C_DESIGNWARE_PLATFORM`, `PINCTRL_SUNRISEPOINT`, `HP_WMI`); the first two would have broken the laptop's I2C/touchpad path. Fixed by adding `I2C_DESIGNWARE_CORE`, `PINCTRL`, `X86_PLATFORM_DRIVERS_HP`, `ACPI_WMI`; the verifier now reports all 156 fragment options honoured against 7.2.10, and `build-kernel.sh` fails when it does not. The config check used a GitHub tarball of the v7.2.10 tag, not the pinned kernel.org archive; a full kernel rebuild with the new fragment has not been done.
* **First guest boot with the Phase 3 services (QEMU, owner's log of 2026-12-20):** the image with accounts boots, login works, and **`powerd`, `audiod`, `hotplugd` (and `stored`, `sessiond`, `netd`, `swap`) are `running` under ASS with 0 restarts**; their sockets exist; `/run/aether/power/state` and `/run/aether/hotplug/*` are published; `aether hw` (6 PCI, 1 block, 2 net, 1 graphics `bochs-drm`, 0 unbound), `power status`, `hotplug status|events`, `usb list`, `display status` answer. QEMU has no battery, sound card, backlight or USB, so none of the real-hardware paths ran. Three defects of mine seen there and fixed: `aether audio status` returned "bad error code from service" when no card exists (audiod used a transport-only error code); powerd reported `docked=1` for a VM's virtual display (now requires a built-in panel plus an external output); hotplugd counted an empty CD drive (`sr0`) as a mount failure. Also in that boot, not Phase 3: `network` exits and hits its restart limit (existing behaviour).
* **Test-environment notes:** `tools/fetch-build-deps.sh` and `tools/stage-firmware.sh` downloaded from the network in this session (`dl/`, `build/` are git-ignored).

## Phase 1, Part 3 (P1.5 bootloader, P1.6 recovery, P1.7 install, P1.8 persistent state, P1.9 swap/zram)
**Written by an author who could not run the test suites; nothing in this section has been executed as a test.** Read it as "what exists", not "what passes".

| Item | Evidence level reached | Notes |
|---|---|---|
| P1.5 `aether boot` + pinned GRUB build | **implemented**; C sources **compiled** (`make all`, full flags, clean) | GRUB 2.12 itself was built once by `tools/build-grub.sh` in the authoring sandbox (that build completed); `grub-install` was not run |
| P1.6 rescue / previous-kernel / read-only entries | **implemented**, rendering compiled | no entry has been booted |
| P1.7 `aether install` | **implemented**, compiled | never run against an image or device |
| P1.8 `aether state`, shutdown marker | **implemented**, compiled | init change compiled; not booted |
| P1.9 `aether swap`, zram, kernel fragment (+6 options, 70 total) | **implemented**, compiled | `tests/test_kernel_config.sh` extended, not run |

Test suites **written, not executed** (no pass counts exist): `tests/test_boot.c`, `test_install.c`, `test_swap.c`, `test_state.c` (unit; built with ASan/UBSan flags and `-Werror` but **not run**), `integration-boot.sh`, `integration-install.sh`, `integration-swap-state.sh`, `qemu-install-test.sh`, the extended `test_kernel_config.sh`. Golden files under `tests/golden/` were written by hand, never produced by running the code.

Checks that were actually run (build/syntax only): `make all`; compile of the four new unit binaries; `bash -n` and `shellcheck -S warning` on new scripts; `tools/check-pins.sh` (OK, 105 pins); `tools/check-test-wiring.sh` (OK, 23 C unit tests). Not run: `make unit`, `make unit-san`, any integration or QEMU suite.

Open items: UEFI + GRUB 2.12 vs the 7.2 kernel EFI entry (`boot.md`), real zram, `grub-install` behaviour on loop devices, own-kernel behaviour of the six new fragment options (the 70-option fragment was not rebuilt), P1.x hardware evidence (`docs/evidence/phase1-elitebook-checklist.md`, procedure only). New pins: GRUB 2.12 tarball (sha256 computed from the downloaded file, equal to Ubuntu's archive index) and OVMF `2024.02-2ubuntu0.10` (sha512 from the archive index); GPG signatures not verified.

## Phase 1, Part 2 (P1.1 own-kernel default, P1.3 stored storage management, P1.4 partition/format wrappers)
* Scope: exactly those three items. No bootloader, recovery entry, install-to-disk, swap/zram or later-phase work. `DEV_STAGES.md` was **not in the supplied ZIP** (the task named it; `tools/check-pins.sh` expects it at the root), so the task text, `current_stage.md` and this file were the only specification used; the P1.x numbering was taken from the task, not from that file.
* Host: x86-64 Linux container (kernel 6.18, Firecracker), root, 1 CPU, **no KVM**, gcc 13.3.0, no hardware. QEMU 8.2.2 with the stand-in kernel Ubuntu `7.0.0-44-generic`. BusyBox was **not** the pinned build: `busybox.net`/buildroot are unreachable here, so Ubuntu `busybox-static 1.36.1` (sha256 `944b2728...e0ed`) stood in; it lacks the `blkid` applet and is the likely cause of the one pre-existing failure below. The test-env lock was regenerated into `/tmp` with `tools/resolve-test-env-lock.sh` because the committed `libzstd1` pin is no longer served; **no committed lock was changed**. The pinned libsodium and the three new storage-tool tarballs were fetched through the project's own mechanism.
* **Own kernel was not built** (kernel.org unreachable). Every QEMU number below ran on the stand-in via `KERNEL_FLAVOR=standin`, which is exactly the situation the new selection logic labels explicitly.

### Results (all measured in this session; counts are PASS lines)
| Item | Evidence level reached | Result |
|---|---|---|
| Build `make all` under `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wstrict-prototypes -Werror` | compiled | clean |
| `make unit` (baseline in this sandbox before the change: 1565 PASS, 0 FAIL) | unit-tested | **1821 PASS, 0 FAIL** (+256 = the new suite) |
| `make unit-san` (ASan + UBSan, `halt_on_error=1`, leak detection) | unit-tested | 1821 PASS, 0 FAIL, no sanitizer report |
| `tests/test_storage.c` (the original suite, **unchanged**) | unit-tested | 135 PASS (+1 SKIPPED: real `mount(2)`, now covered by the integration test) |
| `tests/test_storage_p1.c` (new: runner, fstab parser, GPT reader, fsck classification, mount/fsck/fallback/state/boot-pass/shutdown pipeline with fake ops, every partition/mkfs gate) | unit-tested | **256 PASS, 0 FAIL** |
| `tests/test_kernel_config.sh` (fragment verifier, built-in policy, symbol names vs the stand-in's config) | integration-tested (shell) | 36/36 |
| `tests/test_kernel_select.sh` (own default, explicit stand-in, no silent fallback, `run-qemu.sh` boots the selected file, Python GUI resolver, no hardcoded kernel path) | integration-tested (shell) | 43/43 |
| `tests/integration-storage.sh`: real aether-stored/CLI/ASS/init(test build), **real kernel mounts, real loop devices, real pinned e2fsck/mke2fs/sfdisk/mkswap/mkfs.fat**, independent witnesses (`sfdisk -d`, `blkid`, `dumpe2fs`, `debugfs`, `e2fsck -fn`) | integration-tested | **78 PASS, 0 FAIL, 2 documented skips**; 8 consecutive runs identical after the fixes, and it passed again in later runs (an earlier run was flaky because of a test race plus an over-strong assertion; both fixed, see findings 5-6) |
| `tests/qemu-storage-test.sh`: real init + ASS + stored on a real kernel, real virtio disks, real GPT re-read (`/dev/vdb1..3`), ESP/swap/ext4 formatting, gates, orderly unmount via ASS, damaged-disk boot | QEMU-tested (stand-in kernel) | **42 PASS, 0 FAIL** (two runs) |
| **Disk boot** `tests/qemu-disk-test.sh` (initramfs -> `switch_root` to ext4 disk root -> poweroff -> reboot, state persists) | QEMU-tested (stand-in kernel) | **13/13**: the 8 original checks + 5 added in this patch (root device refused by `aether storage partition/mkfs` on a real disk-root system, init remounts the root read-only at poweroff, host `dumpe2fs` shows no `needs_recovery` afterwards) |
| `qemu-boot-test` / `qemu-init-test` / `qemu-ass-test` / `qemu-core-test` (existing, kernel selection plumbing + init change) | QEMU-tested (stand-in) | 6/6, 17/17, 14/14, 25/25 |
| Other integration: `integration-init` 62, `integration-core` 47, `integration-sys` 93, `integration-daemons` 28, `test_fetch` 36, `test_config_cli` 23, `test_mkinitramfs` 9, `test_net` 29 | integration-tested | all pass |
| `tools/check-pins.sh` (103 pins), `tools/check-test-wiring.sh` | - | OK |

**Pre-existing failure, not caused by this patch:** `tests/integration-ass.sh` fails 1 check (`duplicates (before=0 after=0)`, 31 pass) in this sandbox. The identical failure occurs on the pristine ZIP built the same way. (`make integration` stops at that script, so the scripts after it were run individually; the numbers above are from those runs.)
**Also pre-existing:** `tools/check-pins.sh` failed on the pristine ZIP (`unexpected entry in repository root: current_stage.md`); `current_stage.md` is now allowed in its root allow-list.

### Follow-up validation (2026-12-12, GCC 16.2.1)
* `make storage-tools` now builds all five static tools. The C23 `bool` issue is fixed by pinning `-std=gnu17`; util-linux no longer links unavailable static ncurses, and its script reconfigures object trees created with the old options.
* `make kernel` built the pinned Linux 7.2.10 kernel; the final `.config` passed all 64 fragment checks. Own-kernel QEMU results: base boot **6/6**, storage **42/42**, persistent disk boot **13/13**. Disk-image builds normalize inode ownership to root; two independently generated images compared byte-identically.
* `make unit-san` completed without ASan/UBSan reports. The stand-in storage QEMU suite also passed **42/42** with the rebuilt tools.
* The first owner-host `sudo tests/integration-storage.sh` run had **79 PASS, 1 FAIL, 0 SKIP** because a fixture assumed `/dev/sda` had a device node. The fixture now uses a unique unlisted `/dev/aether-unlisted-PID` path; rerun passed **80 PASS, 0 FAIL, 0 SKIP**.

### Not run / unverified
* **Compilers/storage tools:** the original report was measured with GCC 13.3; a follow-up here used GCC 16.2.1. `make storage-tools` now builds all five static tools successfully with GCC 16: e2fsprogs is pinned to `-std=gnu17` (avoids the C23 `bool` keyword conflict), and util-linux is configured with both ncurses variants disabled (no static ncurses dependency). Its script also reconfigures an existing util-linux object tree made with the old options. `KERNEL_FLAVOR=standin tests/qemu-storage-test.sh` passed 42/42 with these tools.
* Own kernel built and boot-tested as above. The module-`insmod` workaround (`tools/stage-gui-modules.sh`, `aether-session`) is **kept** until GUI QEMU suites pass on the own kernel.
* GUI QEMU suites (`gui-qemu-test`, `gui-interactive-test`), `compat-*`, `pm-test`, `repro-check`, `tools/ci.sh offline`, and the CI workflow on real runners: **not run** (the GUI/compat initramfs needs the pinned glibc `2.39-0ubuntu8.9`, no longer served; the others were out of scope or too slow). The GUI Python tests' kernel resolution was unit-checked through `test_kernel_select.sh` and the scripts were seen to SKIP cleanly, but they did not boot.
* `tools/repro-check.sh` was not run with the new tools; reproducibility of the storage-tool builds is **unverified**.
* **Hardware: no record in `docs/evidence/`; nothing is hardware-tested.** The EliteBook commands are in the final report.
* fsck of large or slow filesystems, the 300 s default timeout on real slow media, and failures of a device in the middle of an operation were not exercised (timeouts are tested with fake and real sleeping programs).

### Findings made while doing this work
Items 1-4 were bugs in the first drafts of the *new* code, caught by the new tests before this patch; they are listed so the evidence is honest about what the tests caught, not because the previous release had them. Items 5-7 concern the existing system or its environment.
1. `STORAGE_GUID_LINUX` was mistyped (`...477DEF`, the real value ends `...477DE4`): found by the unit test and confirmed against `sfdisk -d` in the integration test, before it could be written to a disk.
2. The first fake-ops test run was silently using the **real** runner (the injected `run` op was not copied by `storage_new`), found because a fake `e2fsck` unexpectedly "ran".
3. Tool discovery fell back to the host's `/usr/sbin/e2fsck` in test trees; the override now replaces the system directories.
4. The shutdown unmount loop did not record which targets it had already handled, so every retry round repeated them.
5. A disk root was **never cleanly unmounted** at poweroff: init's own boot log kept it busy (`needs_recovery` stayed set; the earlier "Filesystem state: clean" is not a valid indicator and was removed from my checks). Init now closes its log and remounts the root read-only (verified on a real boot).
6. `e2fsck -p` can update the primary superblock's `s_wtime`, `s_kbytes_written`, and checksum even when it refuses to repair. Tests allow only these bookkeeping-field offsets; read-only mount with journal replay disabled does not modify filesystem data.
7. The original sandbox kernel had `CONFIG_EFI_PARTITION` unset, so loop devices exposed no partitions; the integration test used offset loop devices there, while QEMU covered real partition nodes.
8. The disk-image builder preserved the build user's UID on files in the ext4 image; ASS then correctly rejected system service definitions as untrusted. `tools/mk-disk-image.sh` now normalizes image inode ownership to root, and the own-kernel persistent disk test passes.

## Test totals (measured, Phase 0 run; see the Phase 1 Part 2 section above for the current additions)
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
| Aether's own kernel build (`make kernel`) and `config/kernel.fragment` (drivers built in; verified against the final `.config` by `tools/check-kernel-config.sh`) | yes | yes | verifier: 64 fragment options | - | base 6/6, storage 42/42, disk 13/13 | no |
| Own-kernel-by-default selection for all QEMU tests/tools (`tools/kernel-path.sh`, stand-in only via `KERNEL_FLAVOR=standin`) | yes | n/a | 41 PASS + 2 cases skipped when own kernel is present | yes | base, storage and disk suites use the own kernel by default | no |
| Storage management (Phase 1): fstab + definitions, fsck by PASS, read-only fallback, degraded state, orderly unmount via ASS, `aether storage fsck/mount-all/umount-all/fstab/degraded` | yes | yes | 256 + 135 | prior sandbox: 78 PASS + 2 skips; owner-host: 80 PASS, 0 FAIL, 0 SKIP | 42 own + 42 stand-in; disk test 13 own | no |
| Partition/format wrappers (`aether storage partition/mkfs`: GPT, ESP, ext4, swap; dry-run default, confirmation, root/mounted/swap gates, verified result) | yes | yes | in the 256 | yes (loop devices, image files) | yes (real virtio disk, real GPT re-read) | no |
| Pinned storage tools (e2fsprogs 1.47.0, util-linux 2.39.3, dosfstools 4.2), static, in the image | yes | n/a | - | built and used by the integration test | used by the QEMU test | no; upstream signatures not verified; reproducibility not checked |
| Dependency pinning, fetch, mirror, offline build (Phase 0) | yes | n/a (shell) | 36 hermetic checks | offline build proven | - | - |
| Reproducible build check (Phase 0) | yes | n/a (shell) | self-test | 39 artifacts identical | - | - |

## Not implemented (do not assume)
- Installation to disk, bootloader (UEFI/BIOS), recovery boot entry, swap/zram. (A disk root via `switch_root` and the storage manager exist: QEMU-tested; not hardware-tested.)
- Running **existing Linux GUI applications**: no X11 or Wayland compatibility layer. See `compat.md`.
- Real GPU drivers: the session only loads `bochs` and `virtio-gpu`.
- Touchpads/I2C-HID, USB input beyond the QEMU tablets, audio, networking beyond static config, power management.
- Password login/PAM, live network configuration. LVM/RAID/crypto, MBR partitioning, in-place partition editing, resize.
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

**v0.3:** `aipc` IPC, `aperm`, daemon loop; `sessiond` (users/groups/sessions, no login); `netd` (observation + profiles, no live changes); `stored` (devices/mount definitions; real `mount(2)` was the one SKIPPED unit check, now covered by `integration-storage.sh`); package-provided services; CLI extensions and `system audit`. The `integration-sys` privilege-separation checks pass here (the earlier "BLOCKED by host" was a property of another host's expired `nobody` account); the isolated privilege-separation test (P2.9) now exists: `tests/integration-isolation.sh` (see Phase 2 below).

## Phase 2 - authentication and privilege (P2.1-P2.10) — INCOMPLETE, DEFERRED
Docs: `authentication.md`, `privilege.md`, `seat.md`, `greeter-lock-runtime.md`, `users-sessions.md`, `security.md`. Tested in the x86-64 development environment with QEMU and Aether's own Linux 7.2.10 kernel. No EliteBook hardware evidence exists. This phase is deferred by the project owner; the outstanding exit criteria below remain open.

| Item | implemented | compiled | unit-tested | integration-tested | QEMU | hardware |
|---|---|---|---|---|---|---|
| P2.1 getty/login | yes | yes | shared auth/session tests | pty integration | QEMU normal boot/login later passed (4/4 on 2026-12-19; earlier attempt failed) | no |
| P2.2 passwords (Argon2id, aging, lockout) | yes | yes | `test_auth` | isolated integration suite not run (root access unavailable) | no | no |
| P2.3 sessiond lifecycle, `aether user/session` | yes | yes | `test_sessiond`, `test_users` | prior integration evidence in docs; not rerun root-isolated here | rescue boot only | no |
| P2.4 auth framework | yes | yes | `test_auth` | isolated integration suite not run | no | no |
| P2.5 sudo/su/doas | yes | yes | `test_priv` | root-isolated setuid checks not run here | no | no |
| P2.6 seat | yes | yes | `test_seat` uses fake devices | test doubles only; no real device revocation | no | no |
| P2.7 dm/greeter | yes | yes | GUI unit suite | DM QEMU image build blocked at root-required test-account creation; no display test run | no | no |
| P2.8 runtime dir, user services | yes | yes | `test_sessiond` | partial unit/previous integration evidence; graphical per-user service not verified | no | no |
| P2.9 privilege-separation tests | yes | n/a | n/a | `tests/integration-isolation.sh` not run: sudo password input unavailable to command session | no | no |
| P2.10 screen lock | yes | yes | GUI unit suite (509 checks) | screen rendering and unlock flow not verified | no | no |

Verified during this audit: `make all` passed; `make unit` and `make unit-san` passed; `make integration` passed its fetch (36/36), kernel-config (43/43), kernel-select (41/41), configuration and static network checks, then stopped at root-required `integration-init.sh`; `tests/qemu-boot-test.sh` passed on the own kernel (rescue target); `tests/qemu-init-test.sh` passed new-init rescue and legacy-fallback checks. `tests/qemu-login-test.py` failed: normal multi-user boot printed the Aether banner but no login prompt. `make gui-headless-test` failed two 1024x768 layout checks and then its harness crashed. `make gui-dm-qemu-test` did not reach QEMU: image construction requires root to create the disposable test user. QEMU uses `tests/gui/qemu_session.py` with `-display none`, serial stdio, QMP input; no DM QEMU results exist. Root-only isolation and real DRM/evdev/VT checks remain unrun.

**Phase 2 exit criteria are not demonstrated. Do not mark complete.** The supported graphical cold boot/login flow, non-root compositor/session identity, failed-auth audit, policy elevation audit, per-user service runtime, lock/unlock, actual device revocation and isolated privilege-separation suite remain open. Tests run used the own kernel `build/kernel/bzImage` (Linux 7.2.10); QEMU boot tests used the repository's QEMU runner, and GUI harness uses TCG. No hardware-tested claim is made.
Known risks/limitations: the rescue console is still an unauthenticated root path; `GUI_LEGACY_ROOT=1` is a test-only root-desktop path; ALSA is not revocable; screen lock cannot isolate hostile same-UID processes.

### Bugs found by running real-kernel tests (fixed)
1. `/proc/PID/stat` was read with a size-based reader and always failed (procfs reports size 0), so `session-open pid=` never worked on a real system.
2. sessiond handlers cast the daemon context to the wrong type (SIGSEGV in the optimised static build).
3. `session-terminate` signalled its own caller.

### CI findings fixed (pre-existing, found while fixing CI)
* grub.cfg header comment contained a backtick and `;`, which the generator's own validator rejects, so **every regeneration failed** (`test_boot` crashed on a NULL after that). Header reworded, goldens updated; the validator now also rejects any line the generator never writes (a test asserted this and it was not true).
* `install_check_dumpe2fs` accepted "not clean"; the sfdisk witness counted `#` lines as partitions. Fixed in `install_plan.c`.
* `test_install.c`: stale fstab count and a fake that logged `detach` without the device.
* Not fixed / environment: `integration-swap-state.sh` 3 checks fail here (the sandbox kernel does not list the loop swap device in `/proc/swaps`); `integration-core/storage/daemons` skip without busybox/e2fsck; QEMU, offline, repro, lint and mirror jobs were **not run** here (see CI notes in `CHANGES.md`).

## Development-host QEMU/test tooling corrections (2026-12-21)

- Restored the authoritative `DEV_STAGES.md` roadmap at the repository root. The previous
  GitHub ZIP did not contain it, even though the pin-check documentation and status notes
  refer to it.
- `aqemu` now launches a dedicated display-manager image (`gui-dm-initramfs`) rather than
  the `GUI_LEGACY_ROOT=1` image used by the old root-desktop regression tests. The first
  launch creates a non-root test/development account; subsequent launches reuse that image.
- The GUI QEMU runner can attach an emulated Intel HDA device and a raw removable USB disk.
  This enables guest-side audio-device enumeration and USB-storage hotplug/automount checks;
  it does not emulate laptop battery, i915, touchpad, Wi-Fi or suspend hardware.
- The integration installer fixture's default-layout image sizes were increased from 768 MiB
  to 1280 MiB. The installer reserves the default 256 MiB ESP and 512 MiB swap plus a 256 MiB
  minimum root filesystem, so 768 MiB (and even 1024 MiB) is too small for the default-layout
  gate cases.
- `qemu-ass-test` now supplies a random temporary root password to its disposable initramfs
  and authenticates at the serial login prompt before issuing ASS commands. The password is
  not written to the test log. It must be run with root privileges for image construction.
- `tools/aether-test.sh` runs the existing Makefile build, lint, unit, sanitizer, integration,
  package, reproducibility, GUI, compatibility and QEMU targets; it reports exit 77 as SKIP
  only when a test itself returns 77. `tools/aqemu.sh` and the shell helper installer are the
  supported interactive entry points. `docs/qemu-testing.md` documents their scope.

These changes passed shell syntax checks, `make lint` (112 source pins; 28 C unit tests
sanitized and wired), Makefile-target existence checks and a QEMU-runner argument smoke test
using a stub QEMU executable. A full build/test run was **not** completed in this environment:
`make all` stopped because the pinned `libsodium-dev` archive could not be obtained from the
configured cache or upstream. The QEMU, integration and hardware results above therefore
remain subject to running `aether-test` on the user's development host.
