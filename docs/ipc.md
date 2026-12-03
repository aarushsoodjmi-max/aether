# Aether IPC (`aipc` v1)

Implemented in `src/ipc/aipc.{c,h}` (protocol), `src/ipc/aipc_daemon.{c,h}` (shared daemon loop) and `src/ipc/aperm.{c,h}` (validation and file-permission helpers);
tests in `tests/test_ipc.c` (110 checks, `make unit`). The three v0.3 daemons use it: `sessiond` (`users-sessions.md`), `netd` (`networking.md`), `stored` (`storage.md`).
The existing init (`/run/aether.sock`) and ASS (`/run/aether/ass/ass.sock`) sockets are **unchanged** and do not use aipc.
`aether ipc list | ping SERVICE | methods SERVICE` inspects running services.

## Why this shape

* UNIX stream sockets: the kernel reports the caller's uid/gid/pid with `SO_PEERCRED`, which a client cannot forge, so no credentials
  or cryptography are invented. Access control is a decision on that identity.
* One request and one reply per connection (the convention init and ASS already use), so there is no session state, no framing across
  requests and no connection to leak. A daemon handles a call inside its normal `poll` loop.
* A line-oriented text format: debuggable with `nc -U`, trivial to parse safely, no allocator-driven decoder.

## Wire format

```
request:  aipc1 METHOD [ARG ...]\n
reply:    aipc1 ok\n   d LINE\n  ...  .\n          success, zero or more data lines
          aipc1 err CODE MESSAGE\n  .\n            failure
```

* Request limit 4096 bytes (without `\n`). Reply limit 65536 bytes. At most 16 arguments. Single spaces only; empty, leading or trailing
  tokens are rejected, and so is any byte outside printable ASCII.
* `METHOD` is `[a-z0-9._-]{1,32}`. Arguments are percent-escaped: bytes outside `[A-Za-z0-9._/:@=+,-]` are sent as `%XX`. On decode,
  `%00`, control characters (`< 0x20`, `0x7f`) and malformed escapes are refused, so an argument can never smuggle a newline. An empty argument
  cannot be expressed (same rule as ASS `ARG=`).
* Data lines start with `d `. A handler's text is one line: control characters become `?`, so a handler cannot forge `.` or `d ` framing.
* The client requires the header, only `d ` lines and the final `.`; anything else, or a reply cut short, is `protocol` and returns no data.
  A reply whose end marker is missing is therefore never mistaken for a complete one.
* `MESSAGE` is percent-escaped; the client decodes it.

### Result codes

| Code | Sent by server | Meaning | CLI exit |
|---|---|---|---|
| `ok` | - | success | 0 |
| `bad-request` | yes | malformed line, wrong protocol tag, bad escape, too many arguments | 2 |
| `unknown-method` | yes | | 1 |
| `denied` | yes | caller not allowed (ACL) | 1 |
| `invalid-arg` | yes | wrong argument count or a value failed validation | 2 |
| `not-found` | yes | named object does not exist | 1 |
| `busy` | yes | | 1 |
| `failed` | yes | the operation was attempted and failed | 1 |
| `too-large` | yes | request or reply over the limit | 1 |
| `unavailable` | client only | socket missing / refused: service not running | 3 |
| `timeout` | client only | no complete reply in time | 3 |
| `protocol` | client only | reply is not valid aipc1 | 1 |

A server that sends a client-only code is treated as a protocol violation. Exit codes extend the existing `aether` convention
(0 ok, 1 failed, 2 usage, 3 component unreachable).

## Authorization

Every method declares an ACL level; the library enforces it before the handler runs.

| Level | Allowed |
|---|---|
| `any` | every local user |
| `group` | uid 0, or a caller whose **primary** gid equals the service's configured group |
| `root` | uid 0 |

uid 0 passes every level. Supplementary groups are not consulted (they are not part of `SO_PEERCRED`; reading `/proc/PID/status` would be racy).
An unidentifiable peer is dropped without a reply. Socket file permissions are a second layer: a service that has only root methods
should create its socket `0600`; services with public read methods create it `0666` and rely on the ACL.

## Built-in methods (ACL `any`)

`ping` replies `pong`. `methods` lists `NAME ACL HELP` for every method, so a client can discover what a service offers and what it needs.

## Service discovery

A service named `NAME` listens on `/run/aether/ipc/NAME.sock` (directory override: `$AETHER_IPC_DIR`; same style as `$AETHER_ASS_RUN`).
Names are `[a-z0-9_-]{1,32}`; `aipc_socket_path` rejects anything else, so a name cannot traverse out of the directory.
`aipc_discover` lists the sockets that are present; presence is not liveness, so call `ping`.

## Timeouts and failure behaviour

| Situation | Behaviour |
|---|---|
| Service not running | `connect` fails: `unavailable` immediately |
| Listen backlog full | `busy` |
| Client stalls before sending a newline | server answers `err timeout` after 500 ms and closes; other callers are served after at most that delay |
| Client connects and closes | no reply, no effect |
| Server never answers | client returns `timeout` at the call deadline (default 5 s, never blocks forever) |
| Oversized request | `too-large`; the connection is closed without executing anything |
| Oversized reply | the whole call fails with `too-large` (never truncated) |
| Handler returns an invalid code | `failed` |

`aipc_serve_one` is the only server entry point a daemon needs: `poll` on the listener and call it when readable. A daemon is single-threaded,
so a slow handler delays other clients; handlers must be short and non-blocking.

## API summary (`src/ipc/aipc.h`)

* Server: `aipc_listen(path, mode)`, `aipc_serve_one(lfd, &AipcService, ctx, timeout)`, `aipc_handle_request` (transport-independent, used by the unit tests), `aipc_reply_line`, `aipc_fail`.
* Client: `aipc_call(sockpath, method, args, nargs, timeout_ms, out, outsz, &result)`.
* Helpers: `aipc_escape/unescape`, `aipc_request_format/parse`, `aipc_authorize`, `aipc_socket_path`, `aipc_discover`, `aipc_code_name/parse`, `aipc_exit_status`.

`aipc_listen` replaces a stale socket only when nothing answers on it, and never touches a path that is not a socket. It binds under umask
`0777` and then applies the requested mode, so the socket is never briefly open.

## Verified (host, ASan + UBSan, `tests/test_ipc.c`, 99 checks)

Escaping and parsing edge cases; the authorization policy; dispatch without sockets (framing, errors, argument counts, oversized reply, forged framing,
invalid return codes, built-ins); a real forked server (round trips, the kernel-reported uid, a process running as uid 65534 being denied a root method and
allowed a public one, a stalled client, an oversized request, a connect-and-close client, stale/live/non-socket paths); and a client against deliberately
broken servers (silent, truncated, non-aipc, data after the end marker, forbidden error code, empty, unprefixed lines). Run as root and as `nobody`
(root-only checks report SKIPPED). Not tested: QEMU, concurrency under load, abstract sockets (not used).

## Limitations

* The library is not yet used by any Aether daemon or by the `aether` CLI, and the ASS/init sockets still use their own copies of the pattern.
* No supplementary-group ACLs, no per-call authentication beyond the kernel peer identity, no multiplexing and no streaming or event subscription.
* Handlers run in the daemon's main thread.
