# Users, groups and sessions (v0.3)

Implemented in `src/users/` (`users.c` library, `sessiond.c` daemon). Tests: `tests/test_users.c` (70), `tests/test_sessiond.c` (62), `tests/integration-sys.sh`, `tests/integration-isolation.sh`.

## What it is

An identity and session **foundation**. `aether-sessiond` is an ASS service (`config/ass/services/sessiond.service`) that serves the `sessiond`
aipc service on `/run/aether/ipc/sessiond.sock` (mode 0666; the per-method ACL is the protection, see `ipc.md`).

## Authentication (superseded: Phase 2)
Since Phase 2 there **is** authentication: passwords (Argon2id via libsodium), `getty`/`login`, `su`/`sudo`, a greeter and a screen lock, all through one framework. See `authentication.md`, `privilege.md`, `seat.md`, `greeter-lock-runtime.md`. New accounts are still created locked (`!`) until a password is set with `aether user passwd`. `session-open ... authenticated=yes` is root-only.

## Identity storage

Standard Linux files, so every existing tool and a future login stack agree: `/etc/passwd`, `/etc/group`, `/etc/shadow`.

* UIDs/GIDs `1000..59999` for users Aether creates (`uid=N` / `gid=N` may pick a value in range; a taken or out-of-range value is refused).
* `user-create NAME` adds a passwd line (locked, default shell `/bin/sh` unless `shell=PATH` is an absolute path), a **private group** of the same name, a shadow line with `!`, and the home directory `/home/NAME` with mode **0700**.
* Names: `[a-z_][a-z0-9_-]{0,31}`. The comment may not contain `:` or control characters (max 64 bytes). An existing `/home/NAME` is never adopted: creation fails instead. Nothing is passed to a shell.
* Every rewrite is serialized with `flock` on `/etc/.aether-users.lock` and replaced atomically (temp file, fsync, rename), (passwd/group keep their mode; shadow is written 0600). A failed multi-file update is rolled back.
* `user-delete NAME confirm=yes [remove-home]` refuses system accounts (uid below 1000, including root) and a user with an active session, and removes the private group; the home directory is kept unless `remove-home` is given, and then only when the account's home is exactly `/home/NAME`.
* `group-delete NAME confirm=yes` refuses a system group (gid below 1000) and a group that is some user's primary group. `group-add`/`group-remove` edit supplementary membership.
* The CLI refuses `delete` without `--yes` (exit 2) before sending anything.

## Sessions

Records in `/run/aether/sessions/sN.session` (tmpfs: gone at reboot by design). Types: `graphical`, `console`, `service`, `greeter`. A record stores user, uid, type, leader pid, the
leader's start time (`/proc/PID/stat` field 22, so a recycled pid does not keep a session alive) and the open time. At most 64 sessions. `sessiond` forgets
sessions whose leader has exited (every 5 s); `session-close` removes one explicitly. `session-open USER TYPE [pid=N]` without a pid records no leader (it stays until closed).
Mutations are root-only; reads are open to any local user.

Phase 2 additions: `session-lock|unlock|terminate|activate`, a per-user `/run/user/UID` (0700) created with the first session and removed with the last, leftover-process sweep at the end of a user's last session, and the seat (`seat.md`). The desktop is started by the display manager as the authenticated user (`greeter-lock-runtime.md`), not as root.

## CLI

```
aether user list | show NAME | create NAME [uid=N] [shell=PATH] [comment=TEXT] | delete NAME --yes [--remove-home]
aether group list | show NAME | create NAME [gid=N] | delete NAME --yes | add USER GROUP | remove USER GROUP
aether session list | status [ID] | open USER graphical|console|service|greeter [pid=N] [vt=N] [tty=T] | close ID
aether session lock [ID] | unlock ID [--stdin] | terminate ID | activate ID
aether user passwd NAME [--stdin] | lock | unlock | aging NAME ... | expire NAME | failreset NAME
aether lock
```
Read commands work even if `sessiond` is down (the CLI reads the files directly and says so on stderr). Mutating commands need the daemon and root (exit 3 if the daemon is down, "denied" if not root).

## Limitations
* Supplementary groups are not part of IPC authorization (only the caller's primary gid is checked for group ACLs). No quota, no per-user home skeleton, no `/etc/login.defs`.
* Evidence: `test_users.c` 70, `test_sessiond.c` 62, `integration-sys.sh` 93, `integration-isolation.sh` 169. Not tested: QEMU, hardware, a multi-user graphical desktop.
