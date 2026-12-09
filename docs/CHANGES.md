# Change report

> Counts quoted in the older sections below are snapshots from when each section was written. `docs/STATUS.md` is the single
> authority on current test totals and evidence levels.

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
