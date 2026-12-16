# Display manager, greeter, screen lock and per-user runtime (P2.7, P2.8, P2.10)

## Display manager (`src/dm/dm.c`, `config/gui/dm.service`, `dm-start`, `session-run`)
`aether-dm` runs as root only as a **supervisor**; no compositor, greeter or shell runs as root.
1. It opens a `greeter` session for the unprivileged system user `aether-greeter` (uid 901) via sessiond (`service=dm authenticated=yes seat=seat0 vt=7`) and starts `session-run` as that user: compositor, then the greeter.
2. The greeter (`aether-greeter`, refuses root) sends `login USER PASSWORD` to `/run/aether/dm/greeter.sock` (aipc). The dm accepts only the greeter's uid, requires uid >= 1000, a real shell, and `auth_authenticate` with service `greeter`.
3. On success it closes the greeter session, opens the user's graphical session, and starts `session-run` as that user with `XDG_RUNTIME_DIR`, `AETHER_SESSION`, `XDG_VTNR`, `XDG_SEAT`; privileges are dropped in a forked leader before exec and checked irreversible. The existing compositor, `aether-svcd --user` and `aether-shell` are unchanged.
4. When the user's session ends the greeter returns (restart rate-limited).
`GUI_LEGACY_ROOT=1` in `tools/build-rootfs.sh` keeps the old root desktop **for the existing unattended QEMU GUI tests only**, with a loud warning; it is not the default.

## Runtime directory and user services (P2.8)
sessiond creates `/run/user/UID` (owner UID, **0700**) when a user's first session opens and removes it, after SIGTERM then SIGKILL (3 s) of leftover processes of that user, when the last session ends. The compositor socket lives in it (`$XDG_RUNTIME_DIR/aether-display.sock`, fallback `$AETHER_DISPLAY`, legacy `/run/aether/display.sock`); the compositor refuses any client whose uid is neither its own nor 0. `aether-svcd --user` runs the user's services under ASS in that session. Other users cannot list or connect into the directory (kernel permissions, tested).

## Screen lock (P2.10)
`aether lock` / `aether-lock` (the greeter binary in lock mode) creates a `WK_LOCK` window and calls `session-lock`. While it exists the compositor sends all input to it and draws nothing else, with no hotkeys, workspace switch or task actions. Unlock = `session-unlock ID password=...` -> sessiond -> libauth (service `screenlock`, shared faillock); only success destroys the lock window. A wrong password, another user's password or an active lockout leave it locked. If the lock client dies, the screen stays locked and the compositor respawns `aether-lock --resume` (at most every 2 s). The session, its leader and its id survive lock and unlock. This is the basic lock, **not** the Phase 7 idle lock.

## Evidence
| Item | unit | integration (real kernel, namespaces) | QEMU / hardware |
|---|---|---|---|
| dm flow, greeter uid, root refusal, session as user, cleanup, greeter return | - | yes, with a stub session script (`integration-isolation.sh`) | no |
| runtime dir perms/ownership/cleanup | `test_sessiond` | yes | no |
| lock/unlock/lockout/session preserved | `test_sessiond`; `test_gui_unit` 509 (lock window logic, ~30 checks) | yes (sessiond path) | no |
| compositor/greeter/lock **rendering**, real DRM, a cold boot to the greeter | no | **no** | **no - never run** |
## Limitations
* Same-uid processes are inside the lock's trust boundary: a process of the same user can kill the lock client (the screen stays locked) but the compositor does not re-verify with sessiond. Locking is a UI barrier against someone at the keyboard, not against code running as the user.
* An expired password at the greeter is refused (change it on a console). Cold boot to a graphical greeter is **unverified** (no QEMU here): the exit criterion "cold boot reaches a greeter" is **not demonstrated**.
