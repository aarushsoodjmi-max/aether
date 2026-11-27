# Aether External Dependency Registry (AEDR)

**Document ID:** AEDR-001  
**Version:** 1.0  
**Status:** Proposed baseline  
**Last updated:** 2026-11-27  
**Applies to:** Aether OS, its build system, userspace, desktop, SDK, installer, and distribution infrastructure

---

## 1. Purpose

This registry records third-party software and infrastructure that Aether may use.

Aether follows a **hybrid infrastructure strategy**:

- Aether owns its architecture, system interfaces, integration policies, and first-party components.
- Mature external projects may provide implementations where adopting them is safer or more practical than rebuilding them.
- External dependencies should be isolated behind stable Aether-owned interfaces wherever practical.
- A dependency listed here is not automatically approved, integrated, or required. Its status must be confirmed before it is added to a build or release.

This document is a planning registry, not a software bill of materials (SBOM), lockfile, or legal license opinion.

## 2. Architectural principles

1. **Own the architecture.** Aether defines its system architecture and the contracts between its subsystems.
2. **Reuse mature infrastructure.** Do not reinvent compilers, cryptographic primitives, hardware drivers, or complex compatibility infrastructure without a compelling reason.
3. **Keep dependencies replaceable.** Avoid exposing third-party implementation details across Aether subsystem boundaries.
4. **Prefer explicit dependencies.** Every dependency must have an owner, purpose, scope, version policy, license review, and integration boundary.
5. **Separate build-time and runtime dependencies.** Development tools should not become installed-system requirements without a reason.
6. **Minimize the base system.** Optional capabilities should not become mandatory dependencies of the core OS.
7. **Verify upstream licensing.** License information below is indicative. The exact license must be checked against the selected upstream release, included files, linked components, and distribution obligations.
8. **Track provenance and security.** Pin sources, verify signatures or checksums, monitor advisories, and record patches.
9. **Do not confuse compatibility with ownership.** Aether may support external application ecosystems without making their internal architecture Aether's own.
10. **Avoid irreversible coupling.** Aether components should communicate through documented APIs, protocols, and service contracts.

## 3. Status definitions

| Status | Meaning |
|---|---|
| Proposed | Candidate for the architecture; not yet approved or integrated |
| Approved | Accepted for a defined purpose after technical and license review |
| Integrated | Present in a maintained Aether build |
| Required | Necessary for a defined build profile or system capability |
| Optional | Used only when a feature or profile requires it |
| Transitional | Temporary dependency intended to be replaced or reduced |
| Rejected | Evaluated and deliberately not adopted |
| Deprecated | Previously used; scheduled for removal |

**Current registry status:** Entries below are proposals unless explicitly marked otherwise. The Linux kernel and the existing BusyBox-based prototype are part of the current project foundation; this does not mean every other listed component is integrated.

## 4. Aether-owned components

The following are intended to remain first-party Aether projects. They are not external dependencies.

| Aether component | Responsibility |
|---|---|
| Aether Init | System startup and handoff |
| Aether Service Manager | Service definitions, dependencies, lifecycle, restart policy, and status |
| Aether System Configuration | System-wide configuration interfaces and policy |
| Aether Shell | Interactive command interpreter and scripting environment |
| Aether Core Utilities | Aether-maintained essential userland commands |
| Aether Session Manager | User login sessions and session lifecycle |
| Aether User/Permission Integration | Aether's user, privilege, and policy integration |
| Aether Package Manager | Package installation, removal, upgrades, and dependency resolution |
| Aether Package Format | Aether package metadata and archive conventions |
| Aether Repository Infrastructure | Repository metadata, publication, and distribution |
| Aether Compositor and Window Manager | Aether graphical display and window-management architecture |
| Aether Desktop Shell | Panel, launcher, desktop, workspaces, and desktop interaction |
| Aether Settings | User-facing configuration application |
| Aether GUI/Application Interfaces | Stable interfaces for Aether applications |
| Aether SDK | APIs, headers, templates, and development guidance |
| Aether Build/Release Orchestration | Aether-specific build and release workflows |
| Aether Installer and Recovery | Installation, first boot, and recovery experience |
| Aether Native Applications | First-party applications |

Aether-owned does not mean every low-level implementation must be written from scratch. For example, Aether's compositor may use external graphics and input libraries while retaining ownership of its compositor architecture.

## 5. External dependency registry

### 5.1 Kernel, boot, and hardware foundation

| Dependency | Intended purpose | Typical upstream license* | Scope | Proposed status | Integration boundary / notes |
|---|---|---|---|---|---|
| Linux kernel | Kernel, process/memory management, device drivers, filesystems, networking | GPL-2.0-only, with documented exceptions and separately licensed components | Runtime + build | Required | Kernel ABI and system-call interface; Aether owns userspace and system policy |
| linux-firmware | Firmware blobs for supported hardware | Mixed; review each file | Runtime, hardware-dependent | Optional | Firmware loading; include only files permitted for redistribution |
| GRUB | Bootloader | GPL-3.0-or-later, with component-specific exceptions/licenses | Boot-time | Proposed | Boot handoff; evaluate alternatives and UEFI requirements before commitment |
| efibootmgr | Manage UEFI boot entries | GPL-2.0-or-later | Administration/build image | Optional | Installer and recovery tooling; only relevant on UEFI systems |
| UEFI specifications/interfaces | Firmware boot and runtime services | Specification terms, not a single software license | Boot-time | Required where applicable | Firmware interface; implementation depends on platform firmware |

### 5.2 Compiler and build toolchain

These are primarily build-host or SDK dependencies. They should not automatically be installed in the minimal target system.

| Dependency | Intended purpose | Typical upstream license* | Scope | Proposed status | Integration boundary / notes |
|---|---|---|---|---|---|
| GCC | C/C++ compiler | GPL-3.0-or-later; runtime libraries have separate licenses/exceptions | Build-time | Proposed | Compiler toolchain |
| LLVM/Clang | Alternative compiler, assembler/tooling, analysis | Apache-2.0 with LLVM exceptions; subprojects may differ | Build-time | Optional | Alternative toolchain; avoid maintaining two toolchains in the base build unless needed |
| GNU Binutils | Assembler, linker, object/binary tools | GPL-3.0-or-later, with component exceptions | Build-time | Proposed | Toolchain |
| GNU Make | Build automation | GPL-3.0-or-later | Build-time | Optional | Used by projects that provide Makefiles |
| CMake | Build configuration | BSD-3-Clause | Build-time | Optional | Build-system support |
| Meson | Build configuration | Apache-2.0 | Build-time | Optional | Build-system support |
| Ninja | Build execution | Apache-2.0 | Build-time | Optional | Build-system support |
| pkg-config / pkgconf | Build dependency discovery | Implementation-dependent; pkgconf is ISC | Build-time | Optional | Build metadata discovery; select one implementation |
| GDB | Debugging | GPL-3.0-or-later | Development | Optional | Developer/debug images |
| Git | Source version control | GPL-2.0-or-later | Development/build infrastructure | Proposed | Source management and reproducible build inputs |

### 5.3 C library and foundational libraries

| Dependency | Intended purpose | Typical upstream license* | Scope | Proposed status | Integration boundary / notes |
|---|---|---|---|---|---|
| glibc | C library and Linux userspace compatibility | LGPL-2.1-or-later; some files under other licenses | Runtime + build | Proposed | Current preferred C library candidate; confirm ABI, footprint, and toolchain integration |
| musl | Alternative C library | MIT | Runtime + build | Alternative | Evaluate against glibc; do not select both as the default system C library |
| zlib | Compression library | Zlib license | Runtime/build | Proposed | Compression API |
| OpenSSL | TLS and cryptographic library | Apache-2.0 for OpenSSL 3.x; older releases differ | Runtime/build | Proposed | Cryptographic/TLS API; use supported releases and approved algorithms |
| libarchive | Archive reading/writing | BSD-2-Clause | Runtime/build | Optional | Archive API |
| SQLite | Embedded relational database | Public domain dedication | Runtime/build | Proposed | Local metadata and application storage where a database is justified |
| PCRE2 | Regular-expression engine | BSD-3-Clause | Runtime/build | Optional | Regex functionality; avoid making it a core dependency without need |

**C library decision:** glibc is the current preferred candidate for broad Linux compatibility. musl remains an alternative for evaluation, not an additional default dependency. The final choice requires a tested toolchain, boot, application, and package build.

### 5.4 Core utilities and system administration tools

| Dependency | Intended purpose | Typical upstream license* | Scope | Proposed status | Integration boundary / notes |
|---|---|---|---|---|---|
| BusyBox | Minimal initial userland | GPL-2.0-only | Runtime/build | Transitional | Existing prototype foundation; reduce reliance as Aether utilities become available |
| GNU Coreutils | Standard file/text utilities | GPL-3.0-or-later | Runtime/build | Optional | Compatibility utilities; replace selectively with Aether implementations |
| util-linux | Mounting, partitions, login/session and system utilities | Mixed, commonly GPL-2.0-or-later and LGPL components | Runtime/build | Proposed | Select utilities individually; do not treat the entire suite as one indivisible dependency |
| iproute2 | Network interface and route administration | GPL-2.0-or-later | Runtime | Proposed | Network administration tools |
| e2fsprogs | ext2/3/4 filesystem tools | GPL-2.0-or-later and component-specific licenses | Runtime/recovery | Optional | Required only for supported ext filesystems and recovery workflows |
| dosfstools | FAT filesystem tools | GPL-3.0-or-later | Runtime/recovery | Optional | EFI System Partition and FAT maintenance |
| procps-ng | Process and system monitoring utilities | GPL-2.0-or-later and component-specific licenses | Runtime | Optional | Process visibility tools |
| kmod | Kernel module loading and management | LGPL-2.1-or-later for library; tools have their own licensing | Runtime | Proposed | Kernel module interface |
| GNU tar | Archive utility | GPL-3.0-or-later | Runtime/build | Optional | Archive handling |
| curl | URL transfer library and command-line tool | curl license | Runtime/build | Proposed | Network transfers; use library or CLI as appropriate |

### 5.5 Graphics, input, fonts, and desktop support

Aether retains ownership of its compositor, window manager, desktop shell, panel, launcher, settings application, and native GUI/application interfaces.

| Dependency | Intended purpose | Typical upstream license* | Scope | Proposed status | Integration boundary / notes |
|---|---|---|---|---|---|
| Mesa | Open graphics drivers and APIs | Primarily MIT; components/drivers may have different terms | Runtime | Proposed | Graphics API/driver stack |
| libdrm | Direct Rendering Manager userspace interface | MIT | Runtime/build | Proposed | Kernel DRM interface |
| libinput | Keyboard, pointer, touchpad, and other input handling | MIT | Runtime/build | Proposed | Input-device abstraction; Aether owns event policy and desktop behavior |
| FreeType | Font rasterization | FTL or GPL-2.0-or-later, depending on configuration/licensing | Runtime/build | Proposed | Font rasterization |
| HarfBuzz | Text shaping | MIT | Runtime/build | Proposed | Text shaping |
| Fontconfig | Font discovery and configuration | MIT | Runtime/build | Proposed | Font matching and configuration |
| Pixman | Pixel manipulation and software compositing primitives | MIT | Runtime/build | Optional | Use if it fits compositor/rendering requirements |
| Vulkan loader | Vulkan API dispatch | Apache-2.0 | Runtime | Optional | Only if Aether supports Vulkan applications |
| Wayland libraries/protocols | Interoperability with Wayland clients | MIT | Runtime/build | Optional | Compatibility layer only if Aether chooses to support Wayland clients; not a requirement to replace Aether's compositor |

### 5.6 Audio, networking, Bluetooth, and device access

| Dependency | Intended purpose | Typical upstream license* | Scope | Proposed status | Integration boundary / notes |
|---|---|---|---|---|---|
| ALSA (kernel/userspace components) | Linux audio interface and utilities/libraries | Mixed; kernel code GPL-2.0-only, userspace components commonly LGPL-2.1-or-later | Runtime | Proposed | Hardware audio interface |
| PipeWire | Audio/video graph and media infrastructure | MIT | Runtime | Proposed | Media service interface |
| WirePlumber | PipeWire session/policy manager | MIT | Runtime | Optional | Session policy for PipeWire; evaluate whether Aether needs it or will provide its own policy manager |
| NetworkManager | Network connection management | GPL-2.0-or-later | Runtime | Proposed | Network service interface; Aether UI and policy should not depend on its internals |
| wpa_supplicant | Wi-Fi authentication | BSD-style; verify exact source/license notices | Runtime | Optional | Wi-Fi security backend where required |
| BlueZ | Bluetooth protocol stack and services | GPL-2.0-or-later for much of the project; component review required | Runtime | Optional | Bluetooth service interface |
| libusb | Userspace USB access | LGPL-2.1-or-later | Runtime/build | Optional | Application/device access; not a replacement for kernel USB drivers |

### 5.7 Security and cryptography

| Dependency | Intended purpose | Typical upstream license* | Scope | Proposed status | Integration boundary / notes |
|---|---|---|---|---|---|
| Linux PAM | Pluggable authentication framework | BSD-style and component-specific terms | Runtime | Optional | Evaluate against Aether's session/authentication design; not a mandatory architectural choice |
| libcap | Linux capabilities library/tools | BSD-3-Clause | Runtime/build | Proposed | Capability management |
| libseccomp | System-call filtering | LGPL-2.1-or-later | Runtime/build | Optional | Sandboxing integration |
| cryptsetup | Disk encryption management | GPL-2.0-or-later and component-specific licenses | Runtime/recovery | Optional | Encrypted storage setup and unlock |
| LUKS | Disk encryption metadata format/specification | Specification; implementation licenses vary | Storage format | Optional | Adopt as a compatibility format if encrypted volumes are supported |
| Argon2 | Password-hashing algorithm/reference implementation | CC0 and/or Apache-2.0 depending on implementation/distribution | Runtime/build | Proposed | Use a vetted implementation and documented parameters; do not invent password hashing |
| AppArmor | Mandatory access-control framework | GPL-2.0-only for kernel component; userspace components vary | Runtime | Optional | Security policy framework; requires kernel and userspace integration |
| audit userspace tools | Linux audit event collection and administration | GPL-2.0-or-later and component-specific licenses | Runtime | Optional | Security audit integration |

### 5.8 Filesystem and storage administration

| Dependency | Intended purpose | Typical upstream license* | Scope | Proposed status | Integration boundary / notes |
|---|---|---|---|---|---|
| e2fsprogs | ext filesystem creation/checking/repair | GPL-2.0-or-later and component-specific licenses | Runtime/recovery | Optional | Include for ext filesystem support |
| btrfs-progs | Btrfs administration and repair | GPL-2.0-or-later | Runtime/recovery | Optional | Include if Btrfs is a supported filesystem |
| dosfstools | FAT filesystem creation/checking | GPL-3.0-or-later | Runtime/recovery | Optional | EFI and removable media support |
| parted | Partition table management | GPL-3.0-or-later | Installer/recovery | Optional | Partitioning backend |
| smartmontools | Storage health monitoring | GPL-2.0-or-later | Runtime/administration | Optional | Disk health diagnostics |

### 5.9 Application compatibility and multimedia

These are optional capabilities, not requirements for the minimal OS.

| Dependency | Intended purpose | Typical upstream license* | Scope | Proposed status | Integration boundary / notes |
|---|---|---|---|---|---|
| GTK | Run/build GTK applications | LGPL-2.1-or-later | Optional runtime/SDK | Optional | Compatibility toolkit; decide supported versions and display backend |
| Qt | Run/build Qt applications | LGPL/GPL/commercial options, module-dependent | Optional runtime/SDK | Optional | Compatibility toolkit; review each module and deployment model |
| Chromium | Browser engine/browser | BSD-style and many third-party licenses | Optional runtime | Optional | Consider only if Aether chooses to ship a Chromium-based browser; large maintenance/security burden |
| FFmpeg | Audio/video codecs and media processing | LGPL/GPL depending on build configuration and enabled components | Optional runtime/build | Optional | Carefully control codec/build configuration and licensing |
| Poppler | PDF rendering and processing | GPL-2.0-or-later | Optional runtime/build | Optional | PDF application/library support |

### 5.10 Packaging, repository, and release infrastructure

The package manager, package format, repository design, dependency resolver, and installation policy are Aether-owned. The tools below provide supporting primitives.

| Dependency | Intended purpose | Typical upstream license* | Scope | Proposed status | Integration boundary / notes |
|---|---|---|---|---|---|
| GnuPG / OpenPGP tooling | Signing and verification workflows | GPL-3.0-or-later for GnuPG; libraries/components vary | Build/repository administration | Proposed | Signing implementation; Aether defines key and trust policy |
| zstd | Compression | BSD-3-Clause and GPL-2.0-or-later dual licensing for upstream project components | Build/runtime | Proposed | Package/repository compression |
| xz / liblzma | Compression | GPL-2.0-or-later for tools; library licensing and files require release-specific review | Build/runtime | Optional | Select only if needed by package formats or upstream archives |
| cURL | Network transfers | curl license | Build/runtime | Proposed | Repository downloads and metadata transport |
| SQLite | Package metadata database, if selected | Public domain dedication | Runtime/build | Proposed | Storage engine only; package database schema remains Aether-owned |
| tar | Archive handling | GPL-3.0-or-later | Build/runtime | Optional | Source/package archive handling |

## 6. Provisional baseline selections

These are working preferences for planning, not final approvals.

| Area | Preferred candidate | Alternatives / caveats |
|---|---|---|
| Kernel | Linux | Required project foundation |
| C library | glibc | musl remains an alternative; choose one default |
| Compiler | GCC | Clang/LLVM as alternative or additional toolchain |
| Linker and binary tools | GNU Binutils | LLVM tools may be evaluated |
| Bootloader | GRUB | Final choice depends on BIOS/UEFI support and boot design |
| Graphics | Mesa + libdrm | Hardware and driver support varies |
| Input | libinput | Aether retains desktop input policy |
| Fonts | FreeType + HarfBuzz + Fontconfig | Verify licensing/build configuration |
| Audio | ALSA + PipeWire | WirePlumber is a policy choice, not automatically mandatory |
| Networking | NetworkManager | Aether should isolate its service integration |
| Wi-Fi authentication | wpa_supplicant | Hardware and regulatory requirements apply |
| Bluetooth | BlueZ | Optional feature |
| Cryptography/TLS | OpenSSL | Evaluate supported alternatives only with a clear requirement |
| Local database | SQLite | Use only where a database is justified |
| Compression | zstd | xz/zlib for compatibility or specific formats |
| Security | libcap; evaluate seccomp and AppArmor | Policy and kernel configuration remain Aether responsibilities |
| Filesystems | ext4 initially; evaluate Btrfs | Include matching administration tools |

## 7. Integration rules

Every external dependency integrated into Aether must follow these rules.

### 7.1 Dependency record

Before integration, add or update a record containing:

- Upstream project and canonical source location.
- Exact version or source commit.
- Download source and integrity-verification method.
- License identifier(s) and license-file location.
- Required notices, attribution, source-offer, or corresponding-source obligations.
- Build-time, host-tool, target-runtime, installer, or optional scope.
- Direct and transitive dependencies.
- Aether subsystem owner.
- Configuration options and enabled features.
- Local patches and reasons for maintaining them.
- Security-advisory monitoring source.
- Upgrade and rollback procedure.
- Replacement strategy.

### 7.2 Interface isolation

- Aether subsystems should depend on documented Aether interfaces wherever practical.
- Do not expose third-party private structures or implementation-specific behavior as Aether public APIs.
- Prefer narrow adapters over direct dependencies throughout the codebase.
- Keep third-party code and local patches identifiable.
- A replacement should require changing an adapter or backend, not redesigning unrelated Aether subsystems.

### 7.3 Build and release controls

- Pin dependency versions for reproducible builds.
- Verify source archives, signatures, and checksums.
- Record compiler versions and build flags.
- Keep build-host tools separate from target-system packages.
- Produce an SBOM for release artifacts.
- Scan dependencies for known vulnerabilities.
- Review license changes and new transitive dependencies before upgrades.
- Preserve the exact source and patch set used for each release.

### 7.4 Security-sensitive dependencies

Cryptography, authentication, privilege management, boot, storage encryption, and network-facing services require explicit security review. A dependency being widely used is not by itself sufficient approval.

## 8. Dependencies that must not become accidental architecture

The following are specifically not to be treated as Aether's own architecture:

- BusyBox: transitional bootstrap/userland aid, not Aether's permanent system design.
- GNU Coreutils and util-linux: useful external utilities, not a substitute for defining Aether's command and system interfaces.
- NetworkManager: a possible network backend, not Aether's network policy or UI.
- PipeWire/WirePlumber: media infrastructure, not Aether's desktop architecture.
- GTK/Qt: application compatibility toolkits, not Aether's native GUI architecture.
- GRUB: a proposed bootloader, not Aether's boot policy or installer design.
- glibc: a selected compatibility foundation if adopted, not Aether's public system architecture.
- Mesa/libdrm/libinput: hardware and graphics infrastructure, not Aether's compositor/window-manager design.

## 9. Decisions still open

The following require explicit engineering decisions before a production dependency set is frozen:

1. Final C library choice: glibc or musl.
2. Bootloader support matrix: GRUB or another solution; BIOS and UEFI requirements.
3. Whether Aether will support Wayland client compatibility.
4. Whether the desktop will use PipeWire with WirePlumber or an Aether-owned policy service.
5. Network service choice and how Aether abstracts it.
6. Authentication/session architecture and whether PAM is appropriate.
7. Initial filesystem support and default filesystem.
8. Security framework selection and threat model.
9. GTK/Qt compatibility goals.
10. Browser and multimedia shipping policy.
11. Package archive format and compression algorithm.
12. Repository signing, key rotation, and trust model.

## 10. Immediate implementation priorities

The registry does not change the next engineering direction. The next major work is Aether userspace and system infrastructure.

Recommended sequence:

1. **Dependency inventory against the current repository:** identify what is already used, its exact version, license, and build/runtime scope.
2. **Aether service architecture:** define service manifests, lifecycle, dependencies, logging, restart behavior, and interfaces.
3. **Aether shell and core utilities:** define command execution, environment, filesystem/process/system commands, and scripting scope.
4. **User and session architecture:** establish users, permissions, login/session lifecycle, and privilege boundaries.
5. **Aether package architecture:** define package metadata, format, repositories, dependency resolution, signing, and transactions.
6. **Desktop integration:** connect the existing Aether Desktop to stable system and session interfaces.
7. **SDK and native applications:** publish stable APIs and application packaging conventions.

Desktop hardening should continue as targeted maintenance and regression testing, not remain the primary development track.

## 11. Change management

Changes to this registry should be reviewed when:

- A dependency is added, removed, replaced, or promoted from optional to required.
- A dependency changes license or licensing configuration.
- A new transitive dependency is introduced.
- A dependency crosses a subsystem boundary.
- A security-sensitive component or build option changes.
- A release changes the supported version or configuration.

For meaningful changes, record the decision, rationale, date, reviewer, and affected Aether release.

---

## Appendix A — License verification note

The license labels in this document describe common upstream licensing patterns and are provided for planning only. Large projects often contain files, drivers, plugins, codecs, generated artifacts, or optional components under different licenses. The exact source release and exact build configuration must be reviewed before redistribution.

Aether releases should preserve required copyright notices and license texts, comply with applicable source-distribution and relinking obligations, and obtain legal review where the obligations are unclear.

## Appendix B — Registry maintenance template

Use this template for every newly proposed external dependency:

| Field | Value |
|---|---|
| Project name | |
| Upstream URL | |
| Exact version / commit | |
| Purpose | |
| Aether subsystem owner | |
| License identifier(s) | |
| License evidence reviewed | |
| Scope (host/build/runtime/installer/optional) | |
| Mandatory or optional | |
| Direct/transitive dependencies | |
| Integration boundary | |
| Configuration/features enabled | |
| Source verification method | |
| Security advisory source | |
| Local patches | |
| Upgrade/rollback plan | |
| Replacement strategy | |
| Approval status and date | |

**End of document.**
