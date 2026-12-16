# Seat management (P2.6)

Implemented inside `aether-sessiond` (`src/seat/`), socket `/run/aether/seat.sock` (SOCK_SEQPACKET, mode 0666 - the policy is the peer's identity). Clients (`src/seat/seat_client.c`, used by the compositor through `src/gui/devopen.c`) ask: `open PATH` -> `ok ID` + the fd via SCM_RIGHTS, `close ID`, `switch N`, `disabled`; the seat sends `enable` / `disable`.

## Policy
* The peer is identified by `SO_PEERCRED` pid, walked up the parent chain to a registered **session leader** whose uid matches. A process in no session (including root) is refused.
* Only the **active** session on the seat gets devices. Allowed paths are an allow-list of DRM `card*`, `input/event*` and `snd/*` nodes; everything else, and any `..` traversal, is refused.
* A VT switch or `session activate` sends `disable` to the old session; it must close/ack, and **after a grace period (~500 ms) the seat revokes anyway**: `EVIOCREVOKE` for input, `DRM_IOCTL_DROP_MASTER` (and SET_MASTER for the new owner), so an inactive session cannot keep reading input or driving the display. An inactive session asking again is refused.
* With a seat present the compositor has **no fallback to plain open()**. Ctrl+Alt+F1..F12 is handled in the compositor and sent as `switch N`.
* Closing/terminating the session releases its devices.

## Evidence
unit-tested with a fake kernel: `tests/test_seat.c` 38 checks. integration-tested with `--seat-test-devices` (a test double: `/dev/aether-test/NAME` yields a socketpair, revocation is `shutdown()`): active/inactive/no-session/root clients, path allow-list and traversal, switch + disable + revoke + no-ack revoke, re-open refusal, release on close (`integration-isolation.sh`). The **real** `EVIOCREVOKE`, DRM master and VT ioctls were **never run** (no DRM/evdev/VT in the sandbox, no QEMU, no hardware).
## Limitations
ALSA has no kernel revocation: an audio fd opened while active stays valid after a switch (the seat only controls who may *open* one). Single seat (`seat0`). No logind-style `TakeControl` API; no hot-plug policy beyond the allow-list.
