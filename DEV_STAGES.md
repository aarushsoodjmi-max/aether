# Aether OS - Development Stages

This document defines every phase between the current state of the repository and a
daily-use, independently installable Aether OS. Each phase lists exactly what is built,
what proves it is done, and what it depends on.

Phases are ordered by dependency. Work inside a phase can be reordered; work across
phases should not be, except where a dependency note says otherwise.

---

## Ground rules (apply to every phase)

**Evidence levels** (from `docs/STATUS.md`): implemented -> compiled (`-Werror`) ->
unit-tested -> integration-tested -> QEMU-tested -> hardware-tested. A feature is
never reported at a level whose test did not actually run. `STATUS.md` is updated in
the same change as the feature.

**Definition of done for any item**
1. Code builds clean under `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror`.
2. Unit tests exist; new C code runs under ASan + UBSan.
3. Integration or QEMU test covers the end-to-end behavior.
4. Documented in `docs/` with limits stated.
5. Hardware-tested on the EliteBook where the item touches hardware.
6. No existing test is deleted or weakened.

**Working rules**
- The Arch host is never modified. All risky work happens in QEMU, namespaces or disk images.
- Security-sensitive code (auth, sandboxing, crypto, package verification) uses vetted
  upstream libraries. Aether does not write its own cryptography.
- Linux kernel, glibc, Mesa, DRM/KMS, libinput, firmware and a bootloader stay upstream.
- Every phase ends with a regression run of all earlier phases' tests.

**Milestones**
| Milestone | Reached at end of | Meaning |
|---|---|---|
| M1 - Installable | Phase 1 | Installs to disk and boots from it |
| M2 - Real laptop | Phase 3 | Runs on the EliteBook with working input, display, storage, power |
| M3 - Connected | Phase 4 | Online with Wi-Fi, DNS, time, TLS package updates |
| M4 - Daily-use gate | Phase 5 | Firefox, GTK and Qt apps run |
| M5 - Daily driver | Phase 8 | Complete everyday desktop and application set |
| M6 - Release candidate | Phase 11 | Installable from an ISO, updatable, recoverable |

---

## Phase 0 - Baseline hardening

**Goal:** a hermetic, reproducible, honest starting point.

- P0.1 Pin and vendor all fetched dependencies (libsodium, glibc runtime, BusyBox, kernel) with checksums so `make all`, `make unit` and `make test` work offline.
- P0.2 Fetch BusyBox and kernel sources at build time instead of committing them; fix `.gitignore` accordingly.
- P0.3 Remove stray files from the repository root (`qemu-0.0.0a1-py3-none-any.whl`).
- P0.4 Mirror the pinned upstream archives (glibc runtime, libsodium) so builds do not depend on a third-party host being reachable.
- P0.5 Record the hardware evidence you already have (full test suite and `make kernel` on the EliteBook) in `STATUS.md`, with kernel version, date and exact commands.
- P0.6 Reconcile `STATUS.md` and `CHANGES.md` (conflicting test counts, stale "never run" statements).
- P0.7 Add CI: build, unit, integration and QEMU suites on every change; sanitizer builds for all new code.
- P0.8 Retire the legacy `aether-pkg` once `aether-pm` covers its tests.
- P0.9 Reproducible build check: two clean builds produce identical initramfs and package artifacts.

**Exit criteria:** fresh clone + no network (after the mirror is populated) builds and passes all suites; CI is green; `STATUS.md` matches reality.

---

## Phase 1 - Persistent system  (Milestone M1)

**Goal:** Aether lives on a disk, not only in RAM.

- P1.1 Own-kernel configuration: GPU, input, storage, filesystem and network drivers built in or staged as modules by a single documented mechanism; remove the stand-in kernel path from tests.
- P1.2 `switch_root` from initramfs to an ext4 root filesystem; root device selection via kernel cmdline, UUID and label.
- P1.3 `aether-stored` performs real mounts and unmounts, honors `fstab` and mount definitions, handles fsck policy and read-only fallback.
- P1.4 Partitioning and formatting tools wrapped by `aether storage` (GPT, EFI system partition, ext4, swap) with confirmation gates.
- P1.5 Bootloader integration (GRUB or equivalent): UEFI and BIOS, kernel + initramfs entries, cmdline management by `aether`.
- P1.6 Recovery boot entry: rescue target, previous-kernel fallback, read-only root option.
- P1.7 Install-to-disk, first version, in QEMU: partition, copy rootfs, install bootloader, first boot.
- P1.8 Persistent state layout: `/etc`, `/var`, `/home`, logs on disk with rotation; clean shutdown and unmount ordering through ASS.
- P1.9 Swap and zram support.

**Exit criteria:** a disk image installed by Aether boots in QEMU under UEFI and BIOS, survives reboot with state intact, and the recovery entry boots. Verified on the EliteBook from a real disk.

**Depends on:** Phase 0.

---

## Phase 2 - Authentication and privilege

**Goal:** real users, real login, no desktop running as root.

- P2.1 `getty` on virtual consoles and serial; `login` program.
- P2.2 Password hashing with a vetted library (yescrypt or argon2); `/etc/shadow` management; password change, expiry, lockout after repeated failures.
- P2.3 `sessiond` authenticates users and owns the session lifecycle (create, lock, unlock, terminate); `aether user` can set passwords.
- P2.4 Authentication framework (PAM or an Aether equivalent with a defined module interface) used by login, lock screen, `su` and privilege prompts.
- P2.5 Privilege elevation (`sudo`/`doas`-class tool) with policy file and audit log.
- P2.6 Seat management: device access (DRM master, input, audio) granted to the active session without root; VT switching.
- P2.7 Compositor and desktop shell run as the logged-in user; display manager / greeter with user selection.
- P2.8 Per-user runtime directories (`XDG_RUNTIME_DIR`), environment setup, user services under ASS.
- P2.9 Proper isolated privilege-separation test (the one `STATUS.md` marks as still to be written).
- P2.10 Basic screen lock.

**Exit criteria:** cold boot -> greeter -> authenticated user session with no root processes in the desktop path; failed logins are rejected and logged; privilege tests pass in isolation.

**Depends on:** Phase 1.

---

## Phase 3 - EliteBook hardware bring-up  (Milestone M2)

**Goal:** everything on the target laptop works. Each item is tested on hardware.

- P3.1 Intel HD 520 (i915): firmware packaging, module/firmware loading, KMS modesetting, correct resolution and refresh, brightness control.
- P3.2 Keyboard (including media and function keys) and touchpad via i2c-hid / libinput with tap, scroll, palm rejection and gestures.
- P3.3 Storage: SATA/NVMe detection, TRIM, SMART health in `aether storage`.
- P3.4 Wi-Fi hardware: driver and firmware loading for the laptop's adapter; rfkill.
- P3.5 Power: ACPI battery and AC state, lid switch, power button, charge thresholds if supported.
- P3.6 Suspend to RAM and resume, hibernate evaluation, lid-close policy.
- P3.7 Audio: ALSA drivers, mixer, a sound server, headphone jack detection, speaker/mic routing.
- P3.8 Thermal and battery tuning: CPU frequency governor, thermal throttling, power profiles.
- P3.9 Webcam (UVC) support.
- P3.10 USB: hotplug, mass-storage automount through `stored`, USB-C docking and external displays (hotplug, mirror/extend).
- P3.11 Hardware discovery extended to cover all of the above; `aether hw` shows device and driver status.
- P3.12 Hardware compatibility notes: record every device ID tested and the result.

**Exit criteria:** a full day of ordinary laptop use with no missing hardware function; suspend/resume 50 consecutive cycles without failure; battery and thermal readings correct.

**Depends on:** Phases 1 and 2.

---

## Phase 4 - Live networking and connectivity  (Milestone M3)

**Goal:** Aether is online and keeps correct time.

- P4.1 `aether-netd` applies configuration: addresses, routes, link state, with rollback on failure.
- P4.2 DHCP client and static configuration profiles, IPv4 and IPv6.
- P4.3 DNS resolver with caching and per-interface servers.
- P4.4 Wi-Fi management: WPA2/WPA3 personal, enterprise (802.1X), saved networks, scanning, roaming.
- P4.5 TLS and certificate store; HTTPS transport for `aether-pm` repositories, tested end to end (currently untested per `STATUS.md`).
- P4.6 NTP time synchronization, time zones, RTC handling.
- P4.7 SSH server and client with key management and hardened defaults.
- P4.8 VPN: WireGuard and OpenVPN profiles managed by netd.
- P4.9 Firewall (nftables-based) with default-deny inbound policy, managed by `aether network firewall`.
- P4.10 Network CLI and status integration (`aether network ...`), connectivity checks, captive-portal detection.

**Exit criteria:** laptop joins Wi-Fi, resolves names, syncs time, installs a package over HTTPS, accepts an SSH login, and brings up a VPN, all on hardware.

**Depends on:** Phase 3 (Wi-Fi hardware), Phase 2 (privilege).

---

## Phase 5 - Application compatibility  (Milestone M4: daily-use gate)

**Goal:** real Linux desktop applications run on the Aether desktop.

- P5.1 Wayland server implementation in the Aether compositor: core protocol, `xdg-shell`, `wl_seat`, `wl_shm`, `wl_output`, `wl_data_device` (clipboard and drag-and-drop), `linux-dmabuf`, popups, subsurfaces, cursor shapes, text-input and input-method protocols.
- P5.2 Mesa integration: software rendering (llvmpipe) first, then i915 hardware acceleration via DRM/GBM and EGL.
- P5.3 libinput integration for all input handling.
- P5.4 XWayland for X11 applications.
- P5.5 Font stack: fontconfig, FreeType, HarfBuzz, system fonts including emoji and CJK coverage.
- P5.6 Toolkit runtimes: GTK and Qt packaged and running on the compositor.
- P5.7 Firefox packaged and working: browsing, video playback, file download, clipboard, window management.
- P5.8 Existing Aether native apps (Settings, Files, Terminal) ported to the new window and input stack; the custom protocol is kept only if still needed.
- P5.9 Application launcher reads standard `.desktop` entries alongside `.app` metadata.
- P5.10 Compatibility test suite: a defined list of applications with pass/fail results per release.

**Exit criteria:** Firefox, one GTK application and one Qt application start, render, accept keyboard and mouse input, and exit cleanly on the EliteBook.

**Depends on:** Phases 2, 3 (graphics and input), 4 (to download things).

---

## Phase 6 - Native packaging, toolchain and update security

**Goal:** Aether builds and ships its own software and can update it safely.

- P6.1 Build glibc from source into native `.aether` packages; loader-cache trigger.
- P6.2 Native toolchain: binutils, GCC, make and related build tools packaged, so Aether can build packages on itself.
- P6.3 Package build recipes (a defined recipe format), sandboxed build environment, reproducible output.
- P6.4 Repository infrastructure: signing server procedure, index generation, mirror layout, channels (stable, testing).
- P6.5 `aether-pm` completion: maintainer scripts and triggers (designed, not ad hoc), config-file preservation, compression, key revocation, index expiry, per-repo key pinning.
- P6.6 Dependency management features: virtual packages, conflicts, replaces, optional dependencies.
- P6.7 Package the full software set built so far (Phases 3 to 5 components) as native packages.
- P6.8 Security-update process: advisory format, update notification, severity handling, emergency update path.
- P6.9 License compliance: license metadata in every package, third-party notice generation, source-offer mechanism.
- P6.10 Developer toolchain for users: compilers, debuggers, common languages available as packages.

**Exit criteria:** the base system and desktop rebuild from source into signed packages; a security update flows from recipe to repository to installed machine with verification.

**Depends on:** Phases 4 and 5.

---

## Phase 7 - Desktop completeness

**Goal:** the desktop is comfortable for all-day use.

- P7.1 Text-entry widget and full text editing in native applications.
- P7.2 Lock screen integrated with the authentication framework; idle lock and suspend policy.
- P7.3 Clipboard manager and drag-and-drop between all application types.
- P7.4 Multi-monitor layout, per-monitor scaling, HiDPI, night light.
- P7.5 Settings application complete: Wi-Fi, Bluetooth, display, sound, power, keyboard and touchpad, users, date and time, language, default applications, privacy, about.
- P7.6 Locale and translation infrastructure; time zone selection; language packs; keyboard layouts.
- P7.7 Input methods (CJK and other complex scripts) and on-screen keyboard.
- P7.8 Accessibility: screen reader, magnifier, high contrast, large text, sticky/slow keys, keyboard navigation everywhere.
- P7.9 Notification system with history and do-not-disturb.
- P7.10 Screenshots and screen recording.
- P7.11 First-run setup wizard (language, network, account, privacy choices).
- P7.12 Log viewer and system monitor applications.
- P7.13 Crash reporting: core capture, symbolized report, user-controlled submission.
- P7.14 Application permission prompts (camera, microphone, screen capture, location) driven by the portal layer.
- P7.15 Window management polish: snapping, tiling options, workspaces, animations without tearing, vsync and damage tracking.
- P7.16 Theme, icon and cursor consistency across Aether apps and third-party toolkits.

**Exit criteria:** a non-technical user can set up and use the machine without a terminal.

**Depends on:** Phases 2 to 5.

---

## Phase 8 - Core applications and media  (Milestone M5)

**Goal:** the standard everyday application set.

- P8.1 Text editor.
- P8.2 PDF viewer and image viewer.
- P8.3 Archive manager.
- P8.4 Calculator.
- P8.5 Office suite or, at minimum, a document and spreadsheet viewer/editor.
- P8.6 Media codecs and a media player (audio and video, hardware decode where available).
- P8.7 Software center: graphical install, update, remove, with package metadata and screenshots.
- P8.8 Printing stack (CUPS-class) with driverless IPP and a settings page.
- P8.9 Keyring and password store integrated with login; browser and app credential storage.
- P8.10 Bluetooth stack: pairing, audio, input devices, file transfer, settings page.
- P8.11 Webcam application and camera portal.
- P8.12 Cloud storage sync client.
- P8.13 Phone integration: MTP file transfer, USB tethering.
- P8.14 Files application complete: search, trash, network locations, archive integration, thumbnails, removable media handling.
- P8.15 Terminal application completeness: tabs, profiles, scrollback, copy/paste.

**Exit criteria:** a week of daily work on the EliteBook without needing another computer.

**Depends on:** Phases 5 to 7.

---

## Phase 9 - Security and data protection

**Goal:** the system protects the user's data and isolates untrusted software.

- P9.1 Full-disk encryption (LUKS2) with installer integration and recovery key.
- P9.2 Secure Boot: signed bootloader and kernel, key enrollment, documented trust chain.
- P9.3 TPM-backed unlock where hardware supports it.
- P9.4 Application sandboxing: namespaces, seccomp and filesystem confinement with per-application profiles; portals for file access, camera, screen and clipboard.
- P9.5 Firewall management UI and per-application network policy.
- P9.6 Fingerprint login (libfprint-class support) integrated with the authentication framework.
- P9.7 Snapshots and rollback of system and home data (filesystem-level snapshots) with a scheduled policy.
- P9.8 Backup tool: local and remote targets, encryption, restore verification, graphical front end.
- P9.9 Security hardening pass: default kernel hardening options, ASLR and stack protector verification, minimal default services, `aether system audit` extended.
- P9.10 Compositor privilege review and fuzzing of all parsers (Wayland, IPC, package format).
- P9.11 External security review and threat model document.

**Exit criteria:** encrypted install with Secure Boot boots on the EliteBook; a sandboxed application cannot read files outside its grants; rollback of a bad update works.

**Depends on:** Phases 1, 2, 5, 6.

---

## Phase 10 - Developer and power-user platform

**Goal:** Aether is a good system to develop on and to run demanding workloads.

- P10.1 Containers: OCI-compatible runtime, image tooling, rootless operation, integration with ASS.
- P10.2 Virtualization: KVM, QEMU/libvirt-class management, virtual machine manager UI.
- P10.3 Vulkan support and GPU acceleration for graphics-heavy applications and games; compatibility layers for games.
- P10.4 Aether SDK: headers, libraries, project templates, `aether-sdk` CLI, native application framework with documented stable APIs.
- P10.5 Developer documentation and API reference, published and versioned.
- P10.6 Packaging guide and recipe tutorials for third-party maintainers.
- P10.7 IDE and language support packaged: editors, language servers, debuggers, profilers.
- P10.8 Application distribution format with signing and sandbox manifest for third-party apps.

**Exit criteria:** a third party can build, package and publish a native Aether application using only public documentation.

**Depends on:** Phases 5, 6, 9.

---

## Phase 11 - Distribution layer  (Milestone M6)

**Goal:** anyone can install, update, recover and trust Aether.

- P11.1 Graphical installer: language, keyboard, disk selection, encryption, user creation, time zone, progress and error handling.
- P11.2 Dual-boot support: detect Windows and other systems, resize partitions safely, bootloader entries, backup warnings.
- P11.3 Bootable live ISO and USB writer; hybrid UEFI/BIOS images; installer and live session.
- P11.4 Atomic upgrades: staged update, health check on first boot, automatic rollback.
- P11.5 Firmware updates (fwupd-class) integrated with the software center.
- P11.6 Recovery environment and factory reset.
- P11.7 Reproducible release builds with published checksums and signatures.
- P11.8 Release process: versioning, channels, changelogs, release notes, support policy.
- P11.9 Hardware compatibility list beyond the EliteBook; test matrix across several laptops and desktops, including AMD and NVIDIA GPUs and other Wi-Fi chipsets.
- P11.10 Project website, documentation site, download page, bug tracker and security contact.
- P11.11 Telemetry policy: none by default; opt-in crash reports only.
- P11.12 Public beta program, feedback loop and bug triage.
- P11.13 Long soak testing: multi-week continuous use on several machines.

**Exit criteria:** a stranger downloads the ISO, installs alongside another OS, uses it for a month, receives and applies updates, and can recover from a broken update.

**Depends on:** all earlier phases.

---

## Phase 12 - Long-term ownership

**Goal:** replace borrowed userspace with Aether-owned components, where the benefit justifies the cost. Not required for a usable system.

- P12.1 Aether shell and core utilities replacing BusyBox, with compatibility mode and a test suite against POSIX behavior.
- P12.2 Evaluate an Aether-native loader and libc against glibc; proceed only if a clear benefit is shown.
- P12.3 Native Aether compositor features beyond the Wayland baseline (own protocols for deep desktop integration).
- P12.4 Native Aether applications replacing upstream defaults where quality matches.
- P12.5 Own service and logging backend unification (ASS and `alog`), ASS definition reload and hotplug tracking (deferred items from v0.2).

**Depends on:** Phase 11 stable.

---

## Dependency overview

```
P0 -> P1 -> P2 -> P3 -> P4 -> P5 -> P6 -> P7 -> P8 -> P11
                    \________\_____ P9 (needs 1,2,5,6)
                                    P10 (needs 5,6,9)
                                    P12 (after 11)
```

## Scope checklist (everything agreed to date)

| Item | Phase |
|---|---|
| Persistent system, switch_root, stored real mounts, bootloader, install-to-disk, recovery | 1 |
| Getty/login, password hash, sessiond auth, non-root compositor, seat handling | 2 |
| EliteBook bring-up: i915, input, SSD, Wi-Fi, battery, brightness, suspend, audio | 3 |
| Thermal and battery tuning, webcam, USB automount, docking and external displays | 3 |
| Live networking: DHCP, DNS, Wi-Fi, TLS repos | 4 |
| NTP, time zones, SSH, VPN, firewall (base) | 4 |
| Wayland, Mesa, XWayland, Firefox/GTK/Qt | 5 |
| Native packaging, glibc and toolchain from source, repo infrastructure, revocation | 6 |
| Security-update process, license compliance, dev toolchain | 6 |
| Desktop completeness: text entry, lock, clipboard, multi-monitor, HiDPI, Settings | 7 |
| Locales, translations, emoji fonts, input methods, accessibility | 7 |
| Screenshots/recording, first-run wizard, log viewer, crash reporting, permission prompts | 7 |
| Core apps: editor, PDF/image viewer, archive manager, calculator, office | 8 |
| Media codecs and player, software center, printing, keyring, cloud sync, MTP | 8 |
| Bluetooth | 8 |
| Disk encryption, Secure Boot, app sandboxing, firewall UI | 9 |
| Fingerprint login, snapshots and backup | 9 |
| Containers, KVM virtualization, Vulkan/GPU acceleration, SDK and developer docs | 10 |
| Installer, Windows dual-boot, ISO/images, atomic upgrades, rollback, fwupd | 11 |
| Reproducible builds, hardware compatibility list, website, beta program | 11 |
| Aether shell and coreutils replacing BusyBox | 12 |

## How we work through a phase

1. Break the phase into tasks (one per `P#.#` item or a coherent group).
2. Implement against the repository, never against assumptions in this document.
3. Test at every evidence level that applies; report passed, failed and untested honestly.
4. Hand back a patch; you apply and test on hardware where required.
5. Update `STATUS.md`, `CHANGES.md` and the relevant `docs/` file.
6. Run the full regression suite before the phase is closed.