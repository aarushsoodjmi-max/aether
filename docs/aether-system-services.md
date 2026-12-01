# Aether System Services (ASS) v0.1

ASS is the native service manager for Aether: `aether-svcd` (daemon) and `assctl` (client).
It manages *system services* after boot. It is deliberately separate from the other layers:

| Layer | Responsibility |
|---|---|
| `/init` (PID 1, `src/core/init.c`) | early boot, mounts, supervising a handful of boot services (including `aether-svcd`), shutdown |
| **ASS** (`src/svc/`) | lifecycle, dependencies, restart policy, logs of the services it is given |
| Shell / Desktop | future; they can talk to ASS through the control socket, nothing in ASS depends on them |

Existing init-managed services (`/etc/aether/services/*.conf`) are **not** migrated. Init starts
`aether-svcd` like any other service (`config/services/ass.conf`, `RESTART=always`); if ASS is absent or
fails, boot and poweroff are unaffected (tested).

## Definition files

`/etc/aether/ass/services/NAME.service` (sources: `config/ass/services/`, examples in
`config/ass/examples/`). `KEY=VALUE` per line, `#` comments. The file name must equal `NAME`.
Unknown keys, duplicate keys (except `ARG`/`ENV`), over-long lines or bad values reject that file only.
Files must be owned by root (or the manager's uid) and not group/world writable.

| Key | Default | Meaning |
|---|---|---|
| `NAME` | required | `[A-Za-z0-9_-]`, unique |
| `DESCRIPTION` | - | free text |
| `EXEC` | required | absolute path |
| `ARG` | - | repeatable; one argument each (no empty arguments) |
| `ENV` | - | repeatable `KEY=VALUE`; the environment is otherwise cleared (`PATH`, `AETHER_SERVICE` are set) |
| `WORKDIR`, `USER`, `GROUP` | - | chdir; privileges dropped via setgroups/setgid/setuid (own `/etc/passwd` parser, no NSS) |
| `TYPE` | `simple` | `simple`: Running after `START_GRACE_MS`; `oneshot`: exit 0 = Exited, satisfies dependents |
| `WANTED_BY` | `multi-user` | `multi-user` or `graphical`: the lowest boot target that starts it (`rescue` is rejected) |
| `ENABLED` | `yes` | start with the manager; overridden persistently by `assctl enable/disable` |
| `REQUIRES` | - | comma-separated service names |
| `RESTART` | `on-failure` | `never`, `on-failure`, `always` |
| `MAX_RESTARTS`, `RESTART_DELAY_MS`, `STABLE_MS` | 5, 1000, 60000 | exponential backoff capped at 30 s; budget resets after `STABLE_MS` of uptime |
| `STOP_TIMEOUT_MS`, `START_GRACE_MS`, `START_TIMEOUT_MS` | 3000, 100, 30000 | SIGTERM→SIGKILL delay, grace, oneshot timeout |

Services must run in the foreground.

## States

`inactive`, `starting`, `running`, `stopping`, `failed`, `exited` (oneshot success). All changes go through one
transition table (`ass_state_transition_allowed`); an invalid transition is refused and logged. A service in
`starting` with no pid is pending (waiting for a dependency or restart delay).

## Dependencies

Topological order (deterministic). Per service the graph reports OK, missing dependency, cycle (with the path,
e.g. `a -> b -> a`) or bad dependency (requires an unusable service). Unusable services are never started; the rest run.
Starting a service starts its dependencies first; stopping one stops its dependents first; shutdown is reverse order.
A service is not started while a required dependency is failed.

## Processes

Each service runs in its own session/process group. Stop = SIGTERM to the group, SIGKILL after `STOP_TIMEOUT_MS`;
leftovers in the group are killed when the main process exits. Exec failures (missing file, bad user, bad workdir)
are reported through a CLOEXEC pipe and are permanent (`failed`, no restart loop). The daemon is a child subreaper.
Duplicates are prevented by an `flock` on `run/ass.lock` and per-service pid files (`pid starttime`, defeats pid reuse).
At manager start, orphans of a crashed manager are killed (not adopted).

## Logs

`/var/log/aether/ass/ass.log` (lifecycle events) and `NAME.log` (stdout+stderr), UTC timestamps, control characters
sanitised, rotated to `.1` at 256 KiB. State overrides live in `/var/lib/aether/ass`, runtime files in `/run/aether/ass`,
all separate from definitions. `assctl logs NAME`, `assctl events` read in-memory rings (32 output lines, 64 events).

## assctl

`assctl list | status NAME | start|stop|restart NAME [--no-wait] | enable NAME | disable NAME | logs NAME | events | check [DIR]`.
Options `--run DIR` / `$AETHER_ASS_RUN` select the socket. `check` is offline validation (used by `tools/build-rootfs.sh`,
which fails the build on invalid definitions). Exit status 1 on error. Protocol: one text request per connection on
`run/ass.sock` (mode 0600, `SO_PEERCRED`: uid 0 or the manager's uid); errors start with `error:`.

## Privilege model

The system instance runs as root because early-boot services need to bind low ports, mount, or `setuid`. Services that
do not need root should set `USER=`/`GROUP=`. `aether-svcd --user --defs D --state S --run R --log L` runs an unprivileged
instance on user-owned directories (the basis for future per-session managers). Not provided: supplementary groups,
`no_new_privs`, capabilities, cgroups, namespaces.

## Init integration and shutdown

Init sends SIGTERM to `aether-svcd`; ASS stops everything within 4000 ms (`--shutdown-ms`), under init's 5 s grace.
A second SIGTERM forces SIGKILL.

## Build and test

```
make                    # builds aether-svcd and assctl
make ass-unit           # test_ass_def, test_ass_graph, test_ass_mgr
make unit               # includes the ASS unit suites
make integration        # includes tests/integration-ass.sh (needs root + unshare/chroot; exits 77 to skip otherwise)
make qemu-ass-test      # real kernel in QEMU (needs QEMU and a kernel)
```

## Known limitations

* No reload command; edit definitions and restart the manager.
* Dependents are not stopped if a dependency later fails permanently.
* No cgroups: a service that double-`setsid`s escapes group cleanup.
* Pid file is written just after fork; a tiny race window exists.
* If the manager dies, service output pipes break (EPIPE); a restarted manager kills orphans instead of adopting them.
* One log rotation generation; empty `ARG` not allowed.

## Security considerations

Definition owner/mode check; 0600 socket plus `SO_PEERCRED`; cleared environment; sanitised logs; privilege drop via
`USER`/`GROUP`; no NSS. Root-by-default for the system instance; any root-owned definition runs as root.

## Boot targets and health (Core v0.2)

`aether-svcd` reads `/run/aether/boot-target` (override: `--target`, `--target-file`). A service whose `WANTED_BY` is above the target is not scheduled (event `not scheduled: ...`); no file means everything enabled starts. `assctl health` prints `health: ok|degraded`, the target, state counts and `attention:` names (enabled, in-target services that are failed or unusable). In the system instance, shutdown grace and per-service log size come from the core configuration. See `core-v0.2.md`.
