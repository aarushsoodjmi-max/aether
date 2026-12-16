# Aether security model (v0.3 + Phase 2)

This document states what is **implemented** and what is **not**. Aether v0.3 is a set of security *foundations*, not a complete security system.

## Principles

1. Use kernel mechanisms: uid/gid, file modes, `SO_PEERCRED`, `openat`/`O_NOFOLLOW`. No homemade authentication or cryptography.
2. Allow-list validation of every external value (names, paths, device identifiers, argument counts) before use.
3. Never build a shell command from input. Programs are started with an argument vector (`execve`), never `system()`/`popen()`.
4. Least privilege: unprivileged reads where information is not sensitive, root only for changes; services that do not need root set `USER=`/`GROUP=` in their ASS definition.
5. Refuse rather than guess: ambiguous or unsafe input is an error, not a fallback.

## What exists today

| Mechanism | State |
|---|---|
| Init control socket `/run/aether.sock` | root only (`SO_PEERCRED`, mode 0600). Unchanged. |
| ASS socket `/run/aether/ass/ass.sock` | root or the manager's uid (mode 0600). Unchanged. Non-root `aether service ...` is refused. |
| ASS definition files | must be owned by root (or the manager's uid) and not group/world writable; environment is cleared; `USER`/`GROUP` drop privileges. |
| Package manager | signed packages (Ed25519), journaled transactions, `openat`/`O_NOFOLLOW`, setuid/setgid/sticky modes rejected. See `aether-package-manager.md`. |
| Config edits (`aether config set`) | validated, atomic, refuses symlinks and oversize files. |
| `aipc` IPC (`sessiond`, `netd`, `stored`) | per-method ACL (any / group / root) decided on `SO_PEERCRED`; request/reply bounds; 500 ms per-connection deadline. Unit- and integration-tested (an unprivileged caller is denied the mutating methods listed below). See `ipc.md`. |
| `aperm` helpers | allow-list validators and symlink-safe file/dir helpers, used by all new modules. |
| Accounts | created locked (`!`), private group, home 0700. Passwords: Argon2id (libsodium) in `/etc/shadow` 0600. See `users-sessions.md`, `authentication.md`. |
| Authentication (Phase 2) | one framework (`src/auth`, stacks in `/etc/aether/auth.d`), fail-closed, faillock 5/600 s, audit + auth logs. Used by login, greeter, lock, su, sudo, passwd. `authentication.md` |
| Elevation (Phase 2) | `aether-priv` (only setuid program), policy file, default deny, rebuilt environment, audit. `privilege.md` |
| Seat (Phase 2) | devices only to the active session; revocation on switch. `seat.md` |
| Desktop (Phase 2) | dm supervisor as root, greeter and user session as unprivileged users, per-user `/run/user/UID` 0700, lock screen. `greeter-lock-runtime.md` |
| Mount definitions | targets only under `/mnt`, `/media`, `/srv`; `nosuid,nodev` always; allow-listed types and options; only defined filesystems are mounted. See `storage.md`. |
| Package services | only files owned by an installed package, hash-checked against its manifest, registered **disabled**; never replaces an unmanaged definition. See `package-services.md`. |
| `aether system audit` | read-only report: ownership/mode of identity files, `/etc/aether` state directories and IPC/session directories; accounts with a password hash; unhealthy package-service registrations. |

## `aperm` conventions (`src/ipc/aperm.{c,h}`)

Validators (all allow-lists): user/group names `[a-z_][a-z0-9_-]{0,31}`; absolute paths (printable ASCII, no empty/`.`/`..` components, no trailing slash);
block device names `[a-z][a-z0-9_-]{0,31}`; filesystem types `[a-z0-9]{1,16}`; interface names (1-15 bytes, no `/`, `:`, space, control).

Checks: `aperm_check_file`/`aperm_check_dir` use `lstat` and require a regular file or directory (never a symlink), owned by root or an explicitly named uid,
with none of the forbidden mode bits set (typically `022`). `aperm_ensure_dir` creates a directory with an exact mode and owner through a
`O_NOFOLLOW|O_DIRECTORY` descriptor and `fchmod`/`fchown`, so a symlink or a race cannot redirect it.

Modes used by Aether state: configuration `0644` root-owned; secrets `0600`; state directories `0755`; root-only directories `0700`; runtime directories `0755`.

## Privileged and unprivileged operations (convention)

*Read* operations that reveal system state but no secret (`network status`, `storage devices`, `session list` ...) are ACL `any`.
*Change* operations (create/delete a user, bring an interface up, mount/unmount, register a service) are ACL `root`.
(No v0.3 method is currently "own session only"; session open/close are root-only.) The ACL split is enforced in the daemons; `tests/integration-sys.sh` checks it with an unprivileged caller for `user create`, `session open`, `storage define`, `network profile set`, `network probe` and `service register`.

## Known limitations
* **Rescue console:** the pre-existing root shell on `/dev/console` is unauthenticated physical-console root access. Unchanged by Phase 2.
* `GUI_LEGACY_ROOT=1` images (test-only, for the unattended QEMU GUI tests) still run a root desktop; the default image does not.
* Screen lock is cooperative with respect to code running as the same user; ALSA has no revocation; the real DRM/evdev/VT revocation paths and a cold boot to the greeter were never run (no QEMU/hardware).
* The IPC sockets are mode 0666 (the ACL is the protection); no per-user rate limit on a daemon's connection slots.
* `stored` mounts with the real `mount(2)`; a mount definition lets root mount a device the administrator named, nothing more.
* No `no_new_privs`, capabilities bounding, namespaces or cgroups for services. Supplementary groups are not part of IPC authorization.
* Nothing is hardware-tested; QEMU-level evidence for Phase 2 does not exist.
