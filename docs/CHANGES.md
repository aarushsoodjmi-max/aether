# Change report

> Counts quoted in the older sections below are snapshots from when each section was written. `docs/STATUS.md` is the single
> authority on current test totals and evidence levels.

## Phase 3 - EliteBook hardware bring-up (P3.1-P3.12)
Evidence and limits: `STATUS.md` ("Phase 3"). Detail: `hardware.md`, `power.md`, `audio.md`, `hotplug.md`, `input.md`, `hardware-compat.md`, `storage.md`.

| Task | Change |
|---|---|
| P3.1 | `src/gui/display.c` multi-head KMS (preferred mode per connector, CRTC assignment, atomic-ish reconfigure), `display_layout.{c,h}` planner, backlight in `src/power`; fragment +i915 fbdev ACPI video backlight; `config/firmware.lock` + `tools/stage-firmware.sh` (i915 DMC/GuC/HuC); `firmware` pin kind in `tools/lib/pins.sh` |
| P3.2 | `src/gui/touchpad.{c,h}` gesture engine wired into `input.c` (`DEV_TOUCHPAD`), `hotkeys.{c,h}`, `config/input.conf`; fragment +i2c-hid LPSS pinctrl Synaptics Elan RMI4 multitouch |
| P3.3 | `src/storage/smart.{c,h}` (SATA SG_IO, NVMe log page, FITRIM, weekly job in stored), transport/trim properties in `hw.c`; `aether storage smart|trim|removable` |
| P3.4 | rfkill in `src/power`; `aether rfkill`; fragment +cfg80211 mac80211 iwlwifi iwlmvm e1000e; iwlwifi 8000C/8265 firmware pinned |
| P3.5, P3.6, P3.8 | `src/power/power.{c,h}` + `powerd.c` (`aether-powerd`, `powerd.service`, `config/power.conf`); `aether power|thermal`; fragment +ACPI battery/AC/button/fan, thermal, cpufreq, pstate, idle, RAPL, suspend, hibernation |
| P3.7 | `src/audio/audio.{c,h}` + `audiod.c` (`aether-audiod`, `audiod.service`); `aether audio`; fragment +HD-audio, codecs, USB audio |
| P3.9 | fragment +UVC; video4linux class in discovery |
| P3.10 | `src/hotplug` + `aether-hotplugd`, `src/storage/removable.c` (`usb-mount`, `usb-umount`, `removable`), shutdown unmount of `/media`, `aether usb|hotplug`; fragment +USB storage/UAS, MMC/RTSX, exFAT, NTFS3, ISO9660, UDF, USB Ethernet |
| P3.11 | `hw.c`: power thermal backlight rfkill sound video usb classes, `hw_driver_status`; `aether hw [status|report|firmware]` (`src/cli/aether_hwctl.c`) |
| P3.12 | `docs/hardware-compat.md` (empty template), `docs/evidence/phase3-elitebook-checklist.md` |
| Common | `src/hwd/hwd_common.{c,h}`; Makefile targets; `tests/test_phase3.c`; kernel fragment 70 -> 156 options (`tests/test_kernel_config.sh` count updated, not weakened) |

## Phase 2 - authentication and privilege (P2.1-P2.10)
Evidence and limits: `STATUS.md` ("Phase 2"). Detail: `authentication.md`, `privilege.md`, `seat.md`, `greeter-lock-runtime.md`.

| Task | Change |
|---|---|
| P2.1 | `src/login/getty.c`, `login.c`, `logincommon.c`; ASS `getty-tty1|tty2|ttyS0`; `aether-getty`, `aether-login` |
| P2.2 | libsodium Argon2id in `src/auth`, `/etc/shadow` handling, aging/expiry, faillock; `aether user passwd|lock|unlock|aging|expire|failreset` |
| P2.3 | `sessiond` lock/unlock/terminate/activate, greeter type, runtime dir, leftover sweep; three real-kernel bugs fixed (see STATUS) |
| P2.4 | `src/auth/auth.[ch]`, `config/auth.d/*` (login su sudo screenlock greeter passwd sessiond) |
| P2.5 | `src/priv/*` (`aether-priv`: sudo/su/doas), `config/priv.conf` |
| P2.6 | `src/seat/*` in sessiond; compositor `devopen.c`, VT hotkeys, revoke/restore |
| P2.7 | `src/dm/dm.c`, `src/gui/greeter.c`, `config/gui/dm.service|dm-start|session-run`; `build-rootfs.sh` accounts/groups, `GUI_LEGACY_ROOT=1` (test only) |
| P2.8 | `/run/user/UID`, `XDG_RUNTIME_DIR` display socket, peer-uid check in the compositor |
| P2.9 | `tests/integration-isolation.sh` + `tests/iso/*` (169 checks), wired into `make integration` |
| P2.10 | `WK_LOCK` window kind, `aether-lock`, compositor lock mode and respawn |

Tests added: `test_auth.c` (86), `test_sessiond.c` (62), `test_seat.c` (38), `test_priv.c` (36), `test_wm_lock` in `test_gui_unit.c`, `integration-isolation.sh` (169). One stale assertion in `test_users.c` was updated to the new behaviour (not weakened).
Other: `aipc_daemon` gained `svc_ctx`; `make all` still does not build the GUI binaries (use `make gui`; pre-existing).

CI fixes: grub.cfg header (backtick/`;`) and a validator line allow-list; `install_plan.c` dumpe2fs/sfdisk checks; `test_install.c` and `test_boot.c` test bugs. Jobs not reproducible here: qemu, offline, repro, lint (shellcheck absent), mirror-health.

## Phase 1, Part 3 - bootloader, recovery, install, persistent state, swap/zram (P1.5-P1.9)
**Written without running any test suite**; see `STATUS.md` ("Phase 1, Part 3") for what was and was not checked. Detail: `boot.md`, `install.md`, `swap.md`.

| Task | Change |
|---|---|
| P1.5 | `src/boot/*`, `aether boot ...`; `tools/build-grub.sh` / `make grub` build pinned GRUB 2.12 (i386-pc + x86_64-efi) from source; `bootloader.conf` rendered deterministically to `grub.cfg` (atomic write, `.bak`, validation before replace); `grub-install` with `--removable --no-nvram` for UEFI; post-install checks |
| P1.6 | entries `aether`, `aether-previous` (N-1 kernel retention + GC), `aether-rescue` (`aether.target=rescue`), `aether-readonly` (`rootflags=ro`); default entry rendered into grub.cfg so tests select entries offline; GRUB `fallback` to the previous kernel |
| P1.7 | `src/install/*`, `aether install`: GPT (bios_grub, ESP, swap, root, optional /home), dry run default, `--execute --confirm`, storage gates reused, UUID fstab and `root=UUID=`, independent verification (`sfdisk -d`, `blkid`, `dumpe2fs`); `storage partition` gained `bios-grub` and `home=SIZE` words |
| P1.8 | `src/state/*`, `aether state init|status|rotate-logs`; first-boot defaults without clobbering; init writes a clean-shutdown marker before the read-only remount; `build-rootfs.sh` ships defaults under `/usr/share/aether/defaults` |
| P1.9 | `src/storage/swap.c`, `swap.service`, `config/zram.conf`; swap fstab lines are unmanaged by stored and skipped by init; fragment +`ZRAM ZSMALLOC ZRAM_BACKEND_LZO CRYPTO_LZO EFI EFI_STUB` (70 options); `check-kernel-config.sh --expect-count` |

Tests written (not run): `test_boot.c`, `test_install.c`, `test_swap.c`, `test_state.c`, `integration-boot.sh`, `integration-install.sh`, `integration-swap-state.sh`, `qemu-install-test.sh` (+ `tools/run-qemu-disk.sh`), extra checks in `test_kernel_config.sh`. CI: `integration` builds GRUB; `qemu` and `kernel` jobs run `qemu-install-test`. Pins added: `grub2_2.12.orig.tar.xz`, OVMF (test-env lock).

## Phase 1, Part 2 - own-kernel default, real storage management, partition/format wrappers (P1.1, P1.3, P1.4)
Counts and evidence levels: `STATUS.md` ("Phase 1, Part 2"). Detail: `storage.md`, `kernel.md`.

| Task | Change |
|---|---|
| P1.1 | `tools/kernel-path.sh` is the single place that picks the guest kernel: Aether's own (`build/kernel/bzImage`) by default, the Ubuntu stand-in only via `KERNEL_FLAVOR=standin`, any file via `KERNEL=`; no silent fallback. All QEMU tests (`tests/*qemu*`, `tests/pm-qemu-test.sh`, `tests/compat/qemu-test.sh`, `tests/gui/*.py`) and `tools/run-qemu*.sh` use it. `tools/setup-test-env.sh` installs the stand-in under `build/kernel/standin/` (it used to write the path `make kernel` writes). `config/kernel.fragment` now builds virtio-blk, ext4, FAT, GPT/MSDOS partition parsing, SATA/NVMe, bochs/virtio-gpu, input/HID/USB-HID/virtio-input built in; `tools/build-kernel.sh` fails if the final `.config` does not honour every fragment line (`tools/check-kernel-config.sh`). The own kernel built and passed base boot (6/6), storage (42/42) and disk (13/13) QEMU suites. The module `insmod` workaround is **kept** until own-kernel GUI tests pass. |
| P1.3 | `aether-stored`: `/etc/aether/fstab` (standard six fields; block-backed entries are stored's, `init` now leaves them alone and accepts DUMP/PASS) and definitions (`PASS=`) share one pipeline: fsck by PASS before mounting ext2/3/4 (`e2fsck -p`, timeout, documented exit-code policy), read-only (and `noload`) fallback when fsck fails or a rw mount fails for a recoverable reason, boot pass (all fscks by PASS, then mounts) that never fails the boot, persistent degraded state in `/run/aether/storage-state`, SIGTERM handler that unmounts in reverse mount order (ordered after dependents by ASS) and remounts busy filesystems read-only, `init` closes its log and remounts the root read-only at poweroff. CLI/IPC: `aether storage fstab degraded mount-all umount-all fsck`, `mount`/`umount` accept `/TARGET`, `status` reports `overall: degraded`. |
| P1.4 | `aether storage partition` (new GPT: ESP, swap, Linux filesystem) and `aether storage mkfs ext4|esp|swap` wrapping `sfdisk`, `mke2fs`, `mkfs.fat`, `mkswap`: dry run by default; execute needs `execute` + `confirm=<device>`; refuses the root device, mounted devices/partitions/image-backing loop devices, active swap, read-only and tiny devices, anything not spelled out as `/dev/NAME` or an image file; existing data needs `wipe-existing`; the result is verified independently (own GPT reader with CRC checks, superblock re-identification). Upstream tools pinned (3 new source pins, 103 total), built static by `tools/build-storage-tools.sh`, installed by `build-rootfs.sh`. |

Other changes: `AipcDaemon.stopping` hook; `tools/run-qemu.sh` `DISK2`/`DISK3`; `tools/build-rootfs.sh` `FSTAB` and `STORAGE_TOOLS`; `tools/mk-disk-image.sh` makes every image inode root-owned (mke2fs otherwise preserves the builder's uid); Makefile targets `storage-tools`, `qemu-storage-test`, `kernel-check`; `tools/ci.sh` jobs `qemu` (now also disk + storage, states when it uses the stand-in) and `kernel`; `tools/check-pins.sh` allows `current_stage.md` at the root.

Tests added: `test_storage_p1.c` (256), `test_kernel_config.sh` (36), `test_kernel_select.sh` (43), `integration-storage.sh` (78 + 2 skips), `qemu-storage-test.sh` (42), 5 checks in `qemu-disk-test.sh`. No existing test was removed or weakened; `test_storage.c` (135) is unchanged and passes.

Defects found by the new tests, all fixed: mistyped Linux-filesystem GUID, injected `run` op dropped by `storage_new`, host tool leakage into test trees, shutdown loop re-handling targets, **disk root never cleanly unmounted at poweroff** (init's own log kept it busy).

Found after delivery and fixed: `make storage-tools` first failed under GCC's C23 default (`e2fsprogs` defines `bool` as a typedef), then failed because util-linux's `--without-ncurses` did not disable its wide-ncurses probe. The build pins `-std=gnu17`, disables both ncurses variants, and reconfigures stale util-linux object trees. Verified on GCC 16.2.1: all five tools built static; stand-in and own-kernel QEMU storage suites passed 42/42.

Known limits: GUI/compat/pm/repro/offline suites not run here; `integration-ass.sh` has one failure in the original sandbox that the pristine ZIP shows too; hardware evidence none. The owner-host `integration-storage.sh` rerun passes 80/80 after replacing its `/dev/sda` fixture.

## Phase 0 - Baseline hardening (P0.1-P0.9)
| Task | Change |
|---|---|
| P0.1 | libsodium, glibc runtime, BusyBox, kernel and the QEMU test environment are all pinned with checksums (`config/*.lock`, `config/sources.sha256`, `config/source-urls.lock`); one verified-fetch library (`tools/lib/fetch.sh`, `pins.sh`). See `dependencies.md`. The test-env resolver was fixed to use an isolated empty dpkg status and the test-env lock was completed with the full QEMU runtime dependency closure (including missing `libsasl2-2`/`libnettle8t64`/`libhogweed6t64`/`libfuse3-3`); setup is self-contained (extracted ld-linux + project-local lib path) and has narrow recovery for stale root-owned generated dirs. |
| P0.2 | BusyBox and kernel sources are fetched at build time (`tools/fetch-sources.sh`) instead of committed; `src/packages/busybox-*` removed; `.gitignore` rewritten. |
| P0.3 | `qemu-0.0.0a1-py3-none-any.whl` and stray `__pycache__` removed; `tools/check-pins.sh` enforces a root-directory allowlist. |
| P0.4 | `tools/mirror.sh` (`populate`, `import`, `verify`, `status`); resolution order cache, seed dirs, `AETHER_MIRROR`, upstream; `AETHER_OFFLINE=1` forbids network. |
| P0.5 | Hardware claims are recorded as owner-reported/unrecorded; `tools/record-hw-evidence.sh` and `docs/evidence/README.md` define how to close this. |
| P0.6 | `STATUS.md` rewritten from measured values; conflicting counts and stale statements removed (table in STATUS). |
| P0.7 | `tools/ci.sh` + `.github/workflows/ci.yml` (lint, build-unit, integration, qemu, repro, offline, nightly mirror-health). All unit tests now run with ASan+UBSan; `make unit-san` makes UBSan fatal; `tools/check-test-wiring.sh` fails if a test is not wired in. |
| P0.8 | `aether-pkg` retired after `tests/test_pm_legacy_parity.sh` (36 checks) mapped all 34 of its checks onto `aether-pm`; mapping in `legacy-aether-pkg-retirement.md`. `tests/test_pkg.sh` was deleted as part of that retirement (not weakened in place); tag the last commit containing it before merging. |
| P0.9 | `tools/repro-check.sh`: two clean builds in different dirs/TZ/locale/`-j` give identical initramfs, compat repo and binaries (39 artifacts). |

Defects found and fixed by this work:
1. `aether-pm install ./local.aether` failed with `internal: local package not found` when no repository offered the same name=version (compared pointers instead of paths). `src/pm/main.c`.
2. `order_services()` kept `name`/`program` pointers into a dead stack array (stack-use-after-return), found by ASan after `test_service_order`, `test_service_load` and `test_config` were built sanitized. `src/core/service_order.c`.
3. Three sources of build non-determinism: checkout path in compat test binaries, `ldconfig` `aux-cache` in the image, wall-clock index timestamp (now `AETHER_INDEX_TIMESTAMP`).
4. The pinned glibc 2.39-0ubuntu8.9 debs are no longer served by Ubuntu, and the QEMU stand-in kernel had drifted to 7.0.0-44. Mirror and pinned test environment added.

Known limits: upstream BusyBox/kernel URLs and the pinned kernel build were not exercisable from the development sandbox; the GitHub workflow has not run on real runners; hardware evidence is still to be recorded. See `STATUS.md`.

Starting point: the supplied `aether-updated` project (init/service manager, legacy `.apkg` manager, static BusyBox initramfs). Its baseline was
reproduced first: clean `-Werror` build, 157 passing checks, and (new) a first real QEMU boot.

## What was added
| Area | New |
|---|---|
| Test environment | `tools/setup-test-env.sh` (QEMU, kernel, modules, zstd/kmod, all project-local), `tests/qemu-boot-test.sh` now actually runs |
| ELF compatibility | usr-merged rootfs layout; pinned glibc 2.39 runtime (`config/compat-runtime.lock`, `tools/fetch-compat-runtime.sh`); `tools/aether-import`; `tools/build-compat-repo.sh`; 14 test programs + runner (`tests/compat/`); `docs/compat.md` |
| Package manager | `src/pm/` (9 modules, ~2.1 kLOC): format v1, signed index, resolver, journaled transactions, DB; `tests/test_pm_unit.c`, `tests/test_pm.sh`, `tests/pm-qemu-test.sh`; `docs/aether-package-manager.md` |
| GUI | `src/gui/` (compositor, WM, display, input, toolkit, shell, settings, notify, app metadata); `tests/test_gui_unit.c`, `tests/gui/qemu_gui_test.py`; `docs/gui.md`, screenshots |
| Build | Makefile targets `pm-test gui gui-initramfs gui-qemu-test compat-*`; `tools/build-rootfs.sh` options `COMPAT=1`, `GUI=1`; pinned `config/build-deps.lock` (libsodium) |
| Docs | `STATUS.md` (rewritten, evidence matrix), `architecture-v2.md`, `compat.md`, `aether-package-manager.md`, `gui.md`, `kernel.md`, `BUILDING.md` |

Existing behaviour preserved: base image still boots (6/6 QEMU checks), all 157 original checks pass. The base `/bin`, `/sbin` are now symlinks to `/usr/*` (usr-merge) - the only layout change.

## Defects found by the tests and fixed (not hypothetical)
1. Package DB stored one directory per package; removal left an empty directory that the loader called corrupt (found by integration tests + crash injection). Now `db/NAME.meta`.
2. Directory removal inside a transaction could not succeed (backups still in the directory) -> emptied directories leaked. Now journaled post-commit removal, replayed by roll-forward.
3. UBSan: NULL `memcpy`/`qsort` on empty sets in the resolver. Fixed.
4. LeakSanitizer / ASan found test-fixture leaks and a lifetime rule (a `Plan` borrows from its `Universe`); documented in `resolve.h`.
5. `waitfor` helper returned failure right after success (harness bug) - fixed; QEMU tests were not trustworthy before that.
6. Screen stayed black: `bochs-drm` needs `DRM_IOCTL_MODE_DIRTYFB` after writing a dumb buffer.
7. No mouse: Ubuntu builds `psmouse` as a module -> session loads it; and it probes after the compositor starts -> compositor now hot-plugs input devices.
8. GUI test harness: busybox image has no `dd` symlink; services' stdout is not on the console (session now redirects to `/dev/console`).

## Open items, in priority order
1. **Run `make kernel` and boot the project's own kernel** (and build GPU/input drivers in). Nothing here is hardware-evidence.
2. **Real-hardware bring-up on the HD 520 laptop**: i915 + firmware, touchpad/keyboard drivers, storage; then disk root + `switch_root`.
3. Wayland (or X11) compatibility layer so existing Linux GUI applications can draw; then try representative apps (the compat claim is still limited to small CLI-style programs).
4. Build glibc from source into native `.aether` packages; add a loader-cache trigger. (Mirroring the pinned archives: done in Phase 0.)
5. Package manager: maintainer-script/trigger design, config-file handling, key revocation + index expiry + per-repo key binding, HTTP(S) transport tests. (`aether-pkg` retired in Phase 0.)
6. Compositor: privilege separation (not root), damage tracking/vsync, resize, text-entry widget, more input layouts.

## Aether Aurora desktop (GUI redesign)
Replaced the plain gradient+panel desktop with the designed Aurora desktop: design tokens (`theme.h`), anti-aliased Poppins text, original icon family, procedural wallpaper,
desktop-surface client with shortcuts, 38 px panel with task chips, launcher with search/grid/keyboard/Super, rounded shadowed windows with minimize/maximize/close,
resizable Settings with five pages, level-styled notifications with fades, cursor-only redraw fast path, `--headless` compositor mode and a pixel-checked end-to-end test.
Fixed along the way: notification stacking assumed equal heights (overlap), now stacked by real height with reflow. Existing GUI unit checks all kept (two colour literals now reference theme tokens).
Details, limits and test status: `docs/gui.md`.


## Interactive desktop pass (mouse, terminal, file manager)
- **Input**: `src/gui/input.{h,c}` rewritten (relative + absolute devices, frame semantics, hotplug, SYN_DROPPED); `wm.c` gained `wm_pointer_to`, buttons 1-3, wheel, click counting, Alt+Tab, Caps Lock, Ctrl+Alt+T, workspace leave/enter fixes; `compositor.c` dispatches the new events and logs window/focus state; `config/gui/aether-session` + `tools/stage-gui-modules.sh` load/stage `hid usbhid hid-generic virtio_input`.
- **Apps**: `aether-terminal` (`terminal.c`, `term_vt.c`), `aether-files` (`files.c`, `fm_core.c`), `config/apps/{terminal,files}.app`, launcher running-indicator (resolved `/proc/PID/exe`), `config/fstab` devpts.
- **Build/test**: Makefile (`gui-interactive-test`, `qemu-gui`), `tools/run-qemu-gui.sh`, `tests/gui/qemu_session.py`, `tests/gui/qemu_interactive_test.py`, 223 new GUI unit checks. Existing tests kept; only `qemu_gui_test.py` expectations were adapted (3 launcher apps instead of 1).

## Aether System Services v0.1
New `src/svc/` (`aether-svcd`, `assctl`), `config/services/ass.conf`, `config/ass/examples/`, tests `test_ass_*`, `integration-ass.sh`, `qemu-ass-test.sh`, Makefile and `build-rootfs.sh` changes, `docs/aether-system-services.md`. Existing init behaviour unchanged.

## Aether Core v0.2 - integrated system infrastructure
Details and limitations: `core-v0.2.md`, `cli.md`, `device-discovery.md`.

**Added**: boot targets (`rescue`/`multi-user`/`graphical`; cmdline > `boot.conf` > default) and `WANTED_BY` in both service formats; boot stages with `/run/aether/boot-status`, init boot log; runtime directory creation; `alog` logging library (timestamps with pre-clock fallback, levels, rotation); `boot.TARGET` and `logging.SERVICE_MAX_SIZE_KB` settings, `STOP_GRACE_MS` and the logging keys consumed by init; safe config `set`/`backup`/`restore`; ASS `health`; hardware discovery (`src/hw`); the `aether` CLI (`src/cli`); `devscan.service`; rootfs validation gate; tests `test_alog`, `test_bootstate`, `test_config_edit`, `test_hw`, `integration-core.sh`, `qemu-core-test.sh`.

**Defects found by the new tests and fixed**: `config backup` could overwrite a good backup when a later source file was corrupt (now two-phase); `service_order` kept a stale console index when the recovery shell replaced the console (wrong service treated as console); rescue target skipped the service manager; a planned rescue was reported as a degraded boot; a clean one-shot exit was logged at ERROR; `tools/build-busybox.sh` failed on a clean checkout because the checksum file also lists the kernel tarball (now verifies the BusyBox line only).

**Existing tests**: none deleted or weakened. `tests/integration-init.sh` got two `sleep 1` after `start`/`restart` of the control session (a race: the service could receive SIGTERM before it installed its trap, giving a spurious `service lifecycle` failure that appeared in 2 of the runs) and diagnostic output on failure.

## Aether v0.3 - System Integration & Userland Foundations
Details: `ipc.md`, `security.md`, `users-sessions.md`, `networking.md`, `storage.md`, `package-services.md`, `cli.md`, `STATUS.md` (evidence).

**Added**
* `src/ipc/`: `aipc` v1 (UNIX-socket request/reply, `SO_PEERCRED` ACLs, bounded sizes and deadlines, discovery), `aperm` (validators, owner/mode checks, symlink-safe dir and atomic file helpers), `aipc_daemon` (shared poll loop).
* Three ASS services, each a separate daemon: `aether-sessiond` (`src/users`), `aether-netd` (`src/netmgr`), `aether-stored` (`src/storage`); definitions in `config/ass/services/`.
* `src/svcreg/` and `aether service available|register|unregister|check|sync`: package-provided services through `usr/lib/aether/services/NAME.service` with explicit registration (no package-format change). `config/aether-svcd-start` (runs `sync` before ASS).
* CLI: `user`, `group`, `session`, `network`, `storage`, `ipc`, `system audit` (`src/cli/aether_sys.c`); one session line in `system status`.
* Desktop: `aether-session` records a graphical session with sessiond (best effort, never required).
* Tests: `test_ipc`, `test_users`, `test_netmgr`, `test_storage`, `test_svcreg` (in `make unit`), `integration-sys.sh` (in `make integration`).
* `tools/build-rootfs.sh` installs the new binaries, wrapper and state directories.

**Integration pass (runtime verification)**
* Fixed: `src/core/init.c` signalled a service with `kill(-pid)` and then `kill(pid)`. For a process-group leader such as ASS that is two SIGTERMs, and ASS treats a second TERM as "force", so an ordered shutdown was intermittently turned into SIGKILL of every service (no `*-down`, wrong order; `integration-ass` failed about 50% of runs). New `ainit_signal_service()` (`src/core/initlib.c`) delivers once: to the group if the target leads one, else to the pid. Tests: `test_initlib` (9 new checks), `integration-ass` asserts no `forced shutdown` on a normal poweroff.
* Added `tests/integration-daemons.sh` (in `make integration`): sessiond/netd/stored from the shipped definitions under real init + ASS.
* `tests/integration-sys.sh`: privilege-separation checks report BLOCKED BY HOST TEST ENVIRONMENT when `su nobody` is unusable.
* Not changed: any desktop component.

**Changed (existing files)**: `src/cli/aether.c` (dispatch, usage, `service` hook, `system audit`/`status` hook), `config/services/ass.conf` (`EXEC=/bin/aether-svcd-start`), `config/gui/aether-session`, `Makefile`, `tools/build-rootfs.sh`, docs. Nothing removed; no existing test deleted or weakened.

**Not done / limits**: no password login (accounts are locked), no live network configuration, no formatting/partitioning, no QEMU or hardware evidence. See `STATUS.md`.

## Phase 4 networking (partial), 2026-12-24

Added central environment detection, IPv6 (static, DHCPv6, SLAAC, observation), DNS forwarder, NTP service,
`netd` apply, capability and rfkill inventory, `aether-netctl`, verified-HTTPS repository transport and kernel
options for IPv6/TUN/WireGuard/nftables. Wi-Fi, firewall, VPN and SSH userland is not packaged. Details and
limits: `docs/networking.md`; evidence: `docs/networking-validation.md`. Exit criteria for Phase 4 are not met.
