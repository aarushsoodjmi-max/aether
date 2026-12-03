# Users, groups and sessions (v0.3)

Implemented in `src/users/` (`users.c` library, `sessiond.c` daemon). Tests: `tests/test_users.c` (70 checks), `tests/integration-sys.sh`.

## What it is

An identity and session **foundation**. `aether-sessiond` is an ASS service (`config/ass/services/sessiond.service`) that serves the `sessiond`
aipc service on `/run/aether/ipc/sessiond.sock` (mode 0666; the per-method ACL is the protection, see `ipc.md`).

## What it is not: there is no login

**v0.3 has no password-based login, no PAM and no authentication of any kind.** Every account Aether creates is *locked*: `!` in `/etc/shadow`.
Aether never reads, writes, hashes or stores a password. Nobody can "log in" as a created user; the boot console and the desktop session are still
root processes (pre-existing). A session record is a *bookkeeping fact* ("this user has a graphical session whose leader is pid N"), not proof that anyone
authenticated. A real login (PAM or an equivalent, with a vetted password hashing library) is future work and is deliberately not faked here.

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

Records in `/run/aether/sessions/sN.session` (tmpfs: gone at reboot by design). Types: `graphical`, `console`, `service`. A record stores user, uid, type, leader pid, the
leader's start time (`/proc/PID/stat` field 22, so a recycled pid does not keep a session alive) and the open time. At most 64 sessions. `sessiond` forgets
sessions whose leader has exited (every 5 s); `session-close` removes one explicitly. `session-open USER TYPE [pid=N]` without a pid records no leader (it stays until closed).
Mutations are root-only; reads are open to any local user.

Desktop: `config/gui/aether-session` opens a `graphical` session for `root` with the compositor as leader and closes it when the compositor exits. This is **best effort**:
if `sessiond` is not running nothing changes and the desktop starts exactly as before.

## CLI

```
aether user list | show NAME | create NAME [uid=N] [shell=PATH] [comment=TEXT] | delete NAME --yes [--remove-home]
aether group list | show NAME | create NAME [gid=N] | delete NAME --yes | add USER GROUP | remove USER GROUP
aether session list | status [ID] | open USER graphical|console|service [pid=N] | close ID
```
Read commands work even if `sessiond` is down (the CLI reads the files directly and says so on stderr). Mutating commands need the daemon and root (exit 3 if the daemon is down, "denied" if not root).

## Limitations

* No authentication, no PAM, no `su`/`sudo`, no screen locking, no per-user desktop or home skeleton, no quota. Supplementary groups are not part of IPC authorization (only the caller's primary gid is checked for group ACLs).
* Password aging, account expiry and `/etc/login.defs` are not implemented.
* The `shadow` file is created (0600) if absent.
* Not tested: any real login stack, multi-user desktop, QEMU, hardware.
