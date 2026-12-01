# `aether` management CLI (`src/cli/aether.c`)

```
aether [--root DIR] [--json] COMMAND
```
Global options go **before** the command. `--root DIR` operates on an offline tree (files only; no sockets). `--json` switches `device list` to JSON (`device snapshot` always writes JSON).

| Command | Does |
|---|---|
| `system info` | hostname, OS name, kernel, uptime, CPU, memory, rootfs |
| `system status` | boot state (target, source, stage, degraded), service counts, attention list |
| `system health` | checks boot, ASS, memory, rootfs; exit 0 healthy, 1 degraded, 4 critical, 3 unknown |
| `system diag [-o FILE]` | text bundle: identity, status, boot-status, services, devices, last 20 boot-log warnings/errors. With `-o` the file is created mode 0600 |
| `service list` | ASS and init services, columns NAME MGR STATE PID ENABLED RESTARTS |
| `service status\|start\|stop\|restart NAME` | ASS first, then init |
| `service enable\|disable NAME` | ASS only (init services report "init-managed") |
| `config show` | effective core configuration as `section.key=value` |
| `config validate` | core config, init services, ASS definitions and dependency graph; exit 1 on problems |
| `config set KEY VALUE` | e.g. `logging.level debug`; validated, atomic, keeps `.bak` |
| `config backup` / `restore --yes` | see `core-v0.2.md` |
| `log boot [-n N]` | tail of `/var/log/aether/boot.log` |
| `log service NAME [-n N]` | ASS log via the socket, else the service's file, else init's shared log |
| `device list [class] [--all]` | classes `block net input graphics pci`; `--all` includes loop/ram/zram |
| `device info DEVICE` | all properties of one device |
| `device snapshot` | writes `/run/aether/devices.json` atomically |

Exit codes: 0 ok, 1 failed, 2 usage error, 3 manager unreachable. Service names must match `[A-Za-z0-9_-]{1,63}` and are rejected before any request is sent. Needs root for the manager sockets.
