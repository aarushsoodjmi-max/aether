#!/bin/bash
# aether-netctl: argument validation (unprivileged-safe) and the captive-portal check against a local server.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$ROOT/build/bin/aether-netctl"
[[ -x "$BIN" ]] || { echo "missing $BIN" >&2; exit 1; }
fail=0
expect() { local want="$1" desc="$2"; shift 2; "$BIN" "$@" >/dev/null 2>&1; local rc=$?
    if [[ $rc -eq $want ]]; then echo "PASS: $desc"; else echo "FAIL: $desc (exit $rc, want $want)"; fail=1; fi; }
expect 2 "missing subcommand"
expect 2 "unknown command" bogus
expect 2 "wifi missing operation" wifi
expect 2 "wifi profile path traversal" wifi connect wlan0 ../x
expect 2 "wireguard missing profile" wireguard up
expect 2 "certificate missing operation" cert
expect 2 "SSH option injection rejected" ssh connect -oProxyCommand=id
expect 2 "time zone missing value" time zone set
expect 1 "captive: unreachable server" captive 127.0.0.1 9
command -v python3 >/dev/null || { echo "SKIP: captive server cases need python3"; exit $fail; }
for code in 204 302; do
    PF="$(mktemp)"
    python3 - "$code" "$PF" <<'PY' &
import socket, sys
s = socket.socket(); s.bind(("127.0.0.1", 0)); s.listen(1); s.settimeout(10)
open(sys.argv[2], "w").write("%d\n" % s.getsockname()[1])
c, _ = s.accept(); c.recv(1000)
c.sendall(("HTTP/1.1 %s X\r\nContent-Length: 0\r\nConnection: close\r\n\r\n" % sys.argv[1]).encode()); c.close()
PY
    for _ in $(seq 50); do [[ -s "$PF" ]] && break; sleep 0.1; done
    if [[ $code == 204 ]]; then expect 0 "captive: 204 means open internet" captive 127.0.0.1 "$(cat "$PF")"
    else expect 1 "captive: redirect means portal" captive 127.0.0.1 "$(cat "$PF")"; fi
    wait; rm -f "$PF"
done
exit $fail
