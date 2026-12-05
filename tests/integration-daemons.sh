#!/bin/bash
# Integration tests: the v0.3 daemons (sessiond, netd, stored) under real Aether Init + ASS. The test build of aether-init is PID 1 of a fresh
# PID+mount namespace chrooted into a generated rootfs, supervising aether-svcd; the `aether` CLI then
# talks to the real init and ASS sockets. Same safety model as tests/integration-init.sh: nothing outside
# the temp directory and the namespaces is touched. Needs root and BusyBox; skips with 77 otherwise.
set -uo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$PROJECT/build/bin"
INIT_TEST="$PROJECT/build/test/aether-init-test"
INIT_RESCUE="$PROJECT/build/test/aether-init-test-rescue"
BUSYBOX="${BUSYBOX:-$BIN/busybox}"

[[ $EUID -eq 0 ]] || { echo "SKIP: needs root for unshare/chroot"; exit 77; }
unshare --pid --fork --mount true 2>/dev/null || { echo "SKIP: no namespace support"; exit 77; }
[[ -x "$BUSYBOX" ]] || { echo "SKIP: no busybox ($BUSYBOX); run 'make busybox'"; exit 77; }
for f in "$INIT_TEST" "$INIT_RESCUE" "$BIN/aether" "$BIN/aether-svcd"; do
    [[ -x "$f" ]] || { echo "FAIL: build first ($f)"; exit 1; }
done

pick_tmp() {
    local base d
    for base in "${AETHER_TEST_TMP:-}" "${TMPDIR:-}" /tmp "$PROJECT/build" /var/tmp; do
        [[ -n $base && -d $base && -w $base ]] || continue
        d="$(mktemp -d "$base/aether-dmn-XXXXXX" 2>/dev/null)" || continue
        if mknod -m 666 "$d/probe" c 1 3 2>/dev/null && { : < "$d/probe"; } 2>/dev/null \
           && cp "$BUSYBOX" "$d/busybox" 2>/dev/null && "$d/busybox" true 2>/dev/null; then
            echo "$d"; return 0
        fi
        rm -rf -- "$d"
    done
    return 1
}
TMP="$(pick_tmp)" || { echo "SKIP: no directory allows device nodes and executables; set AETHER_TEST_TMP"; exit 77; }
[[ -n "${KEEP:-}" ]] && echo "KEEP $TMP" || trap 'rm -rf -- "$TMP"' EXIT
fail=0
ok()  { echo "PASS: $1"; }
bad() { echo "FAIL: $1"; fail=1; }
has() { grep -qF -- "$2" <<<"$1"; }
# sec NAME : the console output between "T:NAME" and the next "T:" marker
sec() { awk -v n="T:$1" '$0==n{on=1;next} /^T:/{on=0} on' <<<"$OUT"; }

# ---- definitions: the SHIPPED daemon definitions, unmodified ------------------
DEFS="$TMP/assdefs"; mkdir -p "$DEFS"
for n in sessiond netd stored; do cp "$PROJECT/config/ass/services/$n.service" "$DEFS/"; done
mkdir -p "$TMP/base"
printf 'NAME=console\nEXEC=/bin/sh\n' > "$TMP/base/console.conf"

R="$TMP/r"
ROOT="$R" SERVICES_DIR="$TMP/base" ASS_SERVICES_DIR="$DEFS" INIT_BIN="$INIT_TEST" BUSYBOX="$BUSYBOX" \
    NO_IMAGE=1 "$PROJECT/tools/build-rootfs.sh" >/dev/null || { echo "FAIL: rootfs build"; exit 1; }
mknod -m 666 "$R/dev/null" c 1 3
mknod -m 600 "$R/dev/console" c 5 1
rm -f "$R"/etc/aether/services/*.conf
printf 'NAME=ass\nEXEC=/bin/aether-svcd-start\nRESTART=always\nMAX_RESTARTS=5\n' > "$R/etc/aether/services/ass.conf"
printf 'NAME=console\nEXEC=/bin/console-dmn\n' > "$R/etc/aether/services/console.conf"
# fake hardware so netd/stored have something to report without touching the host
mkdir -p "$R/sys/class/net"
cat > "$R/bin/console-dmn" <<'S'
#!/bin/sh
sleep 4
pidof_d() { cut -d' ' -f1 /run/aether/ass/$1.pid 2>/dev/null; }
echo "T:list";      aether service list | grep -E '^(sessiond|netd|stored) '
echo "T:ipc";       aether ipc list; for s in sessiond netd stored; do aether ipc ping $s; echo "RC=$?"; done
echo "T:socks";     ls -l /run/aether/ipc | grep -c 'srw-rw-rw-'
echo "T:user";      aether user list 2>&1 | head -3; echo "RC=$?"
echo "T:net";       aether network status 2>&1; echo "RC=$?"
echo "T:stor";      aether storage devices 2>&1 | head -3; aether storage defs 2>&1; echo "RC=$?"
echo "T:users-ro";  aether user create mallory 2>&1; echo "RC=$?"
echo "T:logs";      ls /var/log/aether/ 2>&1
# --- a daemon is killed: ASS restarts it, others keep serving, client reconnects
echo "T:kill-netd"; old=$(pidof_d netd); echo "OLDPID=$old"; kill -9 "$old"
aether ipc ping sessiond; echo "SESSIOND-WHILE-NETD-DOWN-RC=$?"
sleep 3
new=$(pidof_d netd); [ -n "$new" ] && [ "$new" != "$old" ] && echo "NETD-RESTARTED"
aether ipc ping netd; echo "NETD-AFTER-RESTART-RC=$?"
aether network status >/dev/null 2>/tmp/err; echo "NETD-CLI-RC=$?"; grep -q 'reading directly' /tmp/err && echo "NETD-FELL-BACK" || echo "NETD-VIA-DAEMON"
# --- a daemon is stopped by the operator: socket removed; mutating call reports unavailable (3)
echo "T:stop-stored"; aether service stop stored; echo "RC=$?"
sleep 1; [ -S /run/aether/ipc/stored.sock ] && echo "STORED-SOCK-LEFT" || echo "STORED-SOCK-GONE"
aether storage define x /dev/sdz1 /mnt/x ext4 >/dev/null 2>&1; echo "STORED-DEFINE-DOWN-RC=$?"
aether ipc ping stored >/dev/null 2>&1; echo "STORED-PING-DOWN-RC=$?"
aether ipc ping sessiond >/dev/null 2>&1; echo "SESSIOND-STILL-UP-RC=$?"
aether service start stored; echo "RC=$?"; sleep 1
aether ipc ping stored; echo "STORED-BACK-RC=$?"
# --- repeated crashes of sessiond must not take the others down
echo "T:crash-loop"
for i in 1 2 3; do p=$(pidof_d sessiond); [ -n "$p" ] && kill -9 "$p"; sleep 2; done
aether ipc ping netd >/dev/null; echo "NETD-UP-RC=$?"; aether ipc ping stored >/dev/null; echo "STORED-UP-RC=$?"
aether service list | grep -E '^(sessiond|netd|stored) '
echo "T:done"
aetherctl poweroff
sleep 30
S
chmod +x "$R/bin/console-dmn"
rm -rf "$R/run/aether"; : > "$R/var/log/aether.log"
timeout 90 unshare --pid --fork --kill-child --mount --uts --net --mount-proc="$R/proc" chroot "$R" /init >"$R/out.txt" 2>&1 </dev/null
RC=$?
OUT="$(cat "$R/out.txt")"; LOG="$(cat "$R/var/log/aether.log" 2>/dev/null || true)"
sec() { awk -v n="T:$1" '$0==n{on=1;next} /^T:/{on=0} on' <<<"$OUT"; }

[[ $RC -eq 0 ]] && has "$OUT" "AETHER-TEST: poweroff" && ok "boot, control session and poweroff complete" || { bad "run (rc=$RC)"; echo "$OUT" | tail -40; }
s=$(sec list)
for n in sessiond netd stored; do grep -qE "^$n +ass +running" <<<"$s" && ok "$n started by ASS from the shipped definition" || { bad "$n not running"; echo "$s"; }; done
s=$(sec ipc)
for n in sessiond netd stored; do has "$s" "$n" && ok "ipc list shows $n"; done
[[ $(grep -c '^RC=0' <<<"$s") -eq 3 ]] && ok "all three daemons answer ping" || { bad "ping"; echo "$s"; }
[[ $(sec socks) -eq 3 ]] && ok "three world-connectable sockets (ACL, not file mode, gates methods)" || bad "socket modes"
has "$(sec user)" "root" && ok "user list over IPC" || bad "user list"
has "$(sec net)" "state:" && ok "network status over IPC" || bad "network status"
[[ -n "$(sec stor)" ]] && ok "storage queries over IPC" || bad "storage"
has "$(sec users-ro)" "account is LOCKED" && ok "user created over IPC is LOCKED (no password auth in v0.3)" || bad "created account not locked: $(sec users-ro | tr '\n' ' ')"
has "$OUT" "NETD-RESTARTED" && ok "kill -9 netd: ASS restarted it under a new pid" || bad "netd not restarted"
has "$OUT" "SESSIOND-WHILE-NETD-DOWN-RC=0" && ok "sessiond kept serving while netd was down" || bad "sessiond affected by netd crash"
has "$OUT" "NETD-AFTER-RESTART-RC=0" && ok "client reconnects to the restarted netd" || bad "no reconnect"
has "$OUT" "NETD-VIA-DAEMON" && ok "CLI used the restarted daemon, not the fallback" || bad "CLI fell back after restart"
has "$OUT" "STORED-SOCK-GONE" && ok "clean stop removes the socket" || bad "socket left after stop"
has "$OUT" "STORED-DEFINE-DOWN-RC=3" && ok "mutating call with stored down: exit 3 (unreachable), no fake success" || bad "define while stored down: $(grep STORED-DEFINE "$R/out.txt")"
has "$OUT" "STORED-PING-DOWN-RC=3" && ok "ping of a stopped service: exit 3" || bad "ping stopped service"
has "$OUT" "SESSIOND-STILL-UP-RC=0" && ok "stopping stored did not affect sessiond" || bad "sessiond affected"
has "$OUT" "STORED-BACK-RC=0" && ok "stored restarted by the operator is reachable again" || bad "stored not back"
has "$OUT" "NETD-UP-RC=0" && has "$OUT" "STORED-UP-RC=0" && ok "three sessiond crashes did not disturb netd or stored" || bad "collateral damage from sessiond crashes"
has "$LOG" "aether-svcd: shutdown complete" && ok "ASS shutdown completed" || bad "ASS shutdown"
! has "$LOG" "forced shutdown" && ok "daemons stopped on SIGTERM (no SIGKILL escalation)" || bad "daemons needed SIGKILL"
for n in sessiond netd stored; do has "$LOG" "$n: stopping (signal 15)" || has "$(cat "$R"/var/log/aether/ass/$n.log 2>/dev/null)" "stopping (signal 15)" && ok "$n logged a clean SIGTERM stop" || bad "$n clean stop not logged"; done
[[ $fail -eq 0 ]] && echo "ALL PASSED" || echo "FAILED"
exit $fail
