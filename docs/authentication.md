# Authentication, passwords, getty and login (Phase 2: P2.1-P2.4)

One framework, no competing implementations. `src/auth/auth.[ch]` (libauth) is linked into every program that checks a secret:
`aether-login`, `aether-dm`, `aether-priv` (sudo/su/doas) and `aether-sessiond` (for lock-screen unlock and `aether user passwd`).
The lock screen and the greeter never see a hash: they ask sessiond / the dm, which call libauth.

## Password storage (P2.2)
* `/etc/shadow`, root:root **0600**. Hashes are **Argon2id** from the pinned upstream **libsodium** (`crypto_pwhash_str`, interactive limits). There is no home-made crypto; Aether only does the file handling and policy.
* Verification is constant-work: an unknown user is verified against a dummy hash, so timing and message do not reveal whether an account exists.
* Policy: minimum length 8 (`password required unix minlen=8`), the current password must be given by a non-root user changing their own password, root may reset any password. The password is read from the terminal (or `--stdin`), never from argv.
* Aging/expiry fields (`aether user aging|expire`) are honoured at login (`account required expiry`); an expired password forces a change before the shell starts.
* Lockout: `faillock` (default **5** consecutive failures -> **600 s** lockout, applied to root too, shared by every service). Records are in `/var/lib/aether/faillock` (0700). `aether user failreset NAME` clears it; a correct password does not bypass an active lockout.

## Stacks (P2.4)
`/etc/aether/auth.d/SERVICE` (`config/auth.d/*`), lines `TYPE CONTROL MODULE [args]` with types `auth account password`, controls `required requisite sufficient optional`, modules `unix faillock expiry deny`.
Services: `login su sudo screenlock greeter passwd sessiond`. A missing stack uses the same built-in default. The framework **fails closed**: a stack file that is not root-owned, or is group/other-writable, or that has a parse error, denies everything for that service. Every result is written to `/var/log/aether/auth.log`, and security events to `audit.log` (user names are sanitised, passwords are never logged).

## getty and login (P2.1)
* `aether-getty /dev/ttyN|ttySN|ttyAMAN|hvcN` (ASS services `getty-tty1`, `getty-tty2`, `getty-ttyS0`, `RESTART=always`). It only accepts real terminal names, becomes a session leader, takes the tty (`vhangup`), prints the banner and reads the **user name only**, then execs `aether-login`. It never reads a password. It refuses to run unprivileged.
* `aether-login` (root) authenticates in-process (service `login`, 3 tries, 2 s delay after each failure, one message "Login incorrect" for an unknown user, a wrong password and a locked account), honours `/etc/nologin` for non-root, handles expired passwords, registers the session with sessiond (`session-open ... authenticated=yes`; a non-root user is **refused when sessiond is down** so there are no untracked sessions; root keeps a recovery login), chowns the tty to the user (0600), forks a child that sets groups, gid and uid (all three ids, verified irreversible), builds a clean environment (`HOME SHELL USER LOGNAME PATH TERM XDG_RUNTIME_DIR AETHER_SESSION`) and execs the shell as a login shell. The parent then closes the session and restores the tty to root.

## Trust model
Root programs authenticate in-process and then tell sessiond `authenticated=yes` (only root may say that). Unprivileged callers (lock screen, `aether user passwd`) go through sessiond, which authenticates with libauth. Nothing unprivileged can claim a session is authenticated.

## Evidence
| Level | Result |
|---|---|
| unit-tested | `tests/test_auth.c` 86 checks (stacks, modules, lockout, expiry, fail-closed, logging); `test_sessiond.c` 62 |
| integration-tested | `tests/integration-isolation.sh` 169 checks, including real pty logins (good/bad/unknown/locked/expired/nologin/sessiond down/cleanup), real uid drops, real sudo/su against real setuid binaries |
| QEMU / hardware | Own-kernel Linux 7.2.10 normal boot was attempted with `python3 tests/qemu-login-test.py`: init reached multi-user and printed `Aether OS (x86_64) ttyS0`, but the test **failed** because no usable `aether login:` prompt appeared. VT/UART credential handling and hardware remain unverified. |

## Limitations
* The rescue console (root shell on `/dev/console`) remains an **unauthenticated** root path. Normal multi-user boot no longer starts the legacy root console shell, but the explicit rescue target still does. This is not a secure recovery design.
* No password history, no complexity classes beyond length, no PAM-compatible plug-in ABI (modules are compiled in).
* Build-time `AETHER_ROOT_PASSWORD` / `AETHER_FIRST_USER` / `AETHER_FIRST_USER_PASSWORD` exist for dev/test images only; they put a hash in the image. **The build must run as root** (`sudo env AETHER_ROOT_PASSWORD=... AETHER_FIRST_USER=... AETHER_FIRST_USER_PASSWORD=... make rootfs initramfs`): the offline account tool refuses a normal user, and `build-rootfs.sh` now says so instead of failing with "no password given".
