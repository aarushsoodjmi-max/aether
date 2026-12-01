# Aether Core v0.2 - integrated system infrastructure

Describes what is implemented and tested. Items that are not done are listed in "Limitations" and are not described elsewhere as features.

## Architecture

```
kernel -> /init (aether-init, PID 1)
            |- early mounts, config load (system/boot/services/logging.conf)
            |- runtime dirs, boot target selection, boot log + boot-status
            |- init services: console, ass (aether-svcd), heartbeat, network   (/etc/aether/services/*.conf)
            |     \- aether-svcd (ASS) -> ASS services (/etc/aether/ass/services/*.service), e.g. devscan
            \- control socket /run/aether.sock (aetherctl)
aether (CLI) -> reads files directly, talks to /run/aether.sock (init) and the ASS socket
```

Division of responsibility (unchanged, no second init or service manager was added):

| Layer | Owns |
|---|---|
| init | early boot, mounts, boot **target**, boot log and `boot-status`, the few init services, shutdown, zombie reaping |
| ASS | lifecycle, dependencies, restart limits, health and logs of the services it is given |
| `aether` CLI | read/validate/update configuration, query both managers, hardware discovery, diagnostics |

Interface between init and ASS: init writes `/run/aether/boot-target` (one word); `aether-svcd` reads it (system instance only). A missing file means "start every enabled service" (the v0.1 behaviour); an invalid value is reported and treated as `multi-user`.

## Boot lifecycle

Stages recorded in order: `early-mounts`, `config`, `runtime-dirs`, `services-load`, `services-start`, `up`, then `shutdown-poweroff` / `shutdown-reboot`. Each is `ok` or `fail` with a time in ms since init started. A failed stage never stops the boot; it marks the boot **degraded** and the first problem is kept.

`/run/aether/boot-status` (rewritten after every stage, atomic, mode 0644):
```
format=1
target=multi-user
target_source=config          # cmdline | config | default
stage=up
degraded=no
stage.runtime-dirs=ok 12
problems=0
first_problem=...
```
Runtime directories created at boot (mode 0755, an obstruction such as a regular file is reported with its path): `/run/aether`, `/var/log/aether`, `/var/lib/aether`, `/var/lib/aether/ass`.

### Targets

| Target | Level | Starts |
|---|---|---|
| `rescue` | 0 | recovery shell as console, plus the init service named `ass`; ASS itself schedules nothing |
| `multi-user` | 1 | everything with `WANTED_BY=multi-user` (the default for every service) |
| `graphical` | 2 | also services with `WANTED_BY=graphical` (the desktop session) |

Selection precedence: kernel command line `aether.target=` (last occurrence wins; an invalid value is ignored and reported) > `boot.conf TARGET=` > default `multi-user`. `WANTED_BY=rescue` is rejected in both service formats. `GUI=1` images set `boot.target graphical` at build time and `config/gui/session.conf` carries `WANTED_BY=graphical`.

A service skipped by the target shows state `inactive`. Dependencies of a started service that are not part of the target are not started automatically by init; a service whose required service did not start is not started and counted as a start failure.

### Shutdown

`aetherctl poweroff|reboot` or SIGTERM/SIGINT to PID 1: services get SIGTERM in reverse start order, then SIGKILL after the grace period (`services.conf STOP_GRACE_MS`, 100-60000, default 5000; ASS gets grace minus 1000 ms, minimum 500), stray processes are signalled, filesystems synced and unmounted, then `reboot(2)`. The stage and a log line are recorded before the power-off.

## Logging

`src/core/alog.{c,h}`: one line per message, `TIMESTAMP LEVEL  component: text`.

* `2026-11-30T01:50:00Z INFO  init: message` when the wall clock is plausible; `+12.345678 WARN  init: message` (seconds since init started) while the clock is before 2024-01-01 (no RTC at early boot).
* Levels `error warn info debug`; `logging.conf LEVEL` filters. Control characters in text become `?`.
* Files are opened `O_NOFOLLOW`, mode 0640, parent directories created. `alog_rotate(path, max_bytes, keep)` rotates `FILE`, `FILE.1` ... `FILE.keep` (keep 0 truncates).
* Init's boot log: `/var/log/aether/boot.log` (rotated at boot using `logging.conf MAX_SIZE_KB`/`ROTATE_KEEP`). Init services' shared output: `logging.conf FILE`. ASS keeps its own per-service logs (rotation `logging.conf SERVICE_MAX_SIZE_KB`, default 256, 16-65536).

## Configuration

See `core-config.md` for the key tables. Added in v0.2: `boot.conf TARGET`, `logging.conf SERVICE_MAX_SIZE_KB`; `services.conf STOP_GRACE_MS`, `logging.conf FILE/MAX_SIZE_KB/ROTATE_KEEP/LEVEL` are now consumed by init (test builds pin `AETHER_GRACE_MS`).

Safe updates (`aether config set|backup|restore`, `src/core/config_edit.c`; not linked into init):
* A value is validated by the loader's own parser before anything is written; control characters, symlinks, NUL-containing and oversize files are refused.
* Write = temp file, fsync, rename, fsync of the directory. The previous file is kept as `NAME.bak`.
* `backup` copies the four core files to `/var/lib/aether/config-backup` (all sources are read before any backup file is replaced, so a corrupt source cannot damage a good backup).
* `restore --yes` validates every backup file first, keeps the current files as `NAME.pre-restore`, and rolls back if a write fails.
* Corrupt configuration at boot: the bad file or line is skipped, defaults apply, the boot continues and is marked degraded (`stage.config=fail`).

## ASS additions

* `WANTED_BY=multi-user|graphical` (default `multi-user`). ASS reads the target file; services above the target get the event `not scheduled: wanted by X, boot target is Y`.
* `assctl health` / `aether system health`: `health: ok|degraded` - degraded only if an enabled, in-target service is failed or unusable. Lists names needing attention.
* `devscan.service` (oneshot, `/bin/aether device snapshot`) is the first real ASS service in the default image.

## Rootfs

`tools/build-rootfs.sh` requires `aether`, installs it as `/bin/aether`, creates the runtime directories with explicit modes, validates the finished tree with `aether --root ROOT config validate` (the build fails on an invalid tree) and removes `*.bak` files from the `GUI=1` target edit. The initramfs is deterministic: two consecutive builds produced the same sha256 (`6b3bcf0b...`).

## Tests

| Level | Command | Result in this session |
|---|---|---|
| unit | `make unit` | all suites pass (new: `test_alog`, `test_bootstate`, `test_config_edit`, `test_hw`; extended: `test_ass_def`, `test_ass_mgr`, `test_service_load`) |
| integration | `make integration` (new: `tests/integration-core.sh`, 47 checks) | pass |
| QEMU | `make qemu-core-test` (new, 25 checks), `qemu-test`, `qemu-init-test`, `qemu-ass-test` | pass |
| desktop regression | `make gui-headless-test` | 392/392 |

## Limitations

* Non-root users cannot use `aether service ...` (the ASS socket is mode 0600): "permission denied".
* ASS's log backend is separate from `alog`; `ROTATE_KEEP` applies to init-owned logs only.
* Init's four services are not migrated into ASS; `enable`/`disable` work for ASS services only.
* No ASS definition reload (restart `aether-svcd` to pick up new files).
* `devscan` takes a snapshot at boot; there is no hotplug tracking.
* Only the system instance exists; the `--user` ASS mode only has the hooks (no session manager).
* Config defaults for user/session, hardware preferences and network are not part of Core v0.2.
* QEMU results use the stand-in Ubuntu kernel (see `kernel.md`); nothing is hardware-tested.
