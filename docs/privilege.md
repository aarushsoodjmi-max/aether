# Privilege elevation: sudo / su / doas (P2.5)

One setuid-root program, `aether-priv` (`src/priv/`), installed mode **4755** as `/bin/aether-priv` with `sudo`, `su` and `doas` as symlinks (the personality comes from argv[0]). It is the only setuid program. Authentication is libauth (services `sudo`, `su`), the same stacks and the same faillock as login.

## Policy `/etc/aether/priv.conf`
```
permit|deny [nopass] (USER | :GROUP) [as TARGET] [cmd PATH [args ARG...]]
```
Last matching rule wins; **no match = deny** (root is not special: without a rule even root is denied by sudo). Any parse error rejects the **whole** file. The file must be root-owned and not group/other-writable, otherwise everything is denied. The shipped default is `permit :wheel` (password required).
`cmd` is matched on the canonical path (`realpath`); `args` must match exactly. A copy of a permitted program elsewhere does not inherit the rule.

## Behaviour
* sudo: `-u TARGET`, `-n` (never prompt), `-S` (password on stdin), `--`. There is **no** `-E`, `-s`, `-i`, no credential cache.
* The command is resolved against a fixed `SAFE_PATH` (`/bin:/usr/bin:/sbin:/usr/sbin`); relative paths are refused; the caller's `PATH` is ignored.
* The environment is rebuilt from scratch: `PATH HOME SHELL USER LOGNAME TERM` (TERM sanitised) plus `SUDO_USER/UID/GID`. `LD_*`, `IFS` and everything else are dropped. Descriptors above 2 are closed, core dumps disabled, ids set with setgroups/setgid/setuid and verified.
* su: becomes root only for **wheel** members and needs the **target's** password; another user's su needs that user's password. Root needs none. Failures all say "Authentication failure".
* Audit (`audit.log`): `priv: sudo user= uid= tty= target= cmd="..." result=permit|deny reason=...`; denials say "this incident is logged".
* `--root DIR` (test hook) is honoured only when the real uid is 0.

## Evidence
unit-tested: `tests/test_priv.c` (policy parser/decision, 36 checks). integration-tested (real setuid binary, real uids, chroot): the sudo/su section of `tests/integration-isolation.sh` (policy matrix, env scrubbing, planted-PATH program, copy/relative path, writable/broken/foreign-owned/missing policy, lockout, audit lines). Not tested: QEMU, hardware.
## Limitations
No sudoers-style aliases/includes, no per-command environment keep list, no timestamp cache (so repeated sudo asks every time), no `sudoedit`.
