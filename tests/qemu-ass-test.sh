#!/bin/bash
# QEMU test of Aether System Services on a real kernel: init (PID 1) supervises
# aether-svcd, which starts/stops/restarts real services. Builds a private
# initramfs with test service definitions (nothing under config/ is changed).
# Exits 77 (skip) without QEMU or a kernel.
set -uo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
command -v qemu-system-x86_64 >/dev/null || { echo "SKIP: qemu-system-x86_64 not installed"; exit 77; }
KERNEL="$("$PROJECT/tools/kernel-path.sh" --require)" || exit $?     # own kernel by default; KERNEL_FLAVOR=standin / KERNEL=... to override
echo "kernel: $("$PROJECT/tools/kernel-path.sh" --describe)"

TMP="$(mktemp -d /tmp/aether-qemu-ass-XXXXXX)"; LOG="$TMP/qemu.log"
trap 'rm -rf -- "$TMP"' EXIT
mkdir -p "$TMP/defs"
cat > "$TMP/defs/db.service" <<'D'
NAME=db
DESCRIPTION=test database
EXEC=/bin/sh
ARG=-c
ARG=echo db-listening; exec sleep 4711
START_GRACE_MS=100
RESTART_DELAY_MS=300
D
cat > "$TMP/defs/web.service" <<'D'
NAME=web
EXEC=/bin/sh
ARG=-c
ARG=echo web-serving; trap 'echo web-stopping; exit 0' TERM; sleep 4711 & wait
REQUIRES=db
START_GRACE_MS=100
D
cat > "$TMP/defs/broken.service" <<'D'
NAME=broken
EXEC=/bin/no-such-program
ENABLED=no
D
# These definitions replace the shipped ones, so bring the serial login (and the session daemon) along.
cp "$PROJECT/config/ass/services/getty-ttyS0.service" "$PROJECT/config/ass/services/sessiond.service" "$TMP/defs/"
# The normal image now starts getty/login on ttyS0. Give this disposable test
# image a random root password and authenticate before sending ASS commands.
ROOT_PASS="$(od -An -N16 -tx1 /dev/urandom | tr -d ' \n')"
AETHER_ROOT_PASSWORD="$ROOT_PASS" IMAGE="$TMP/ass.cpio.gz" ROOT="$TMP/rootfs" ASS_SERVICES_DIR="$TMP/defs" "$PROJECT/tools/build-rootfs.sh" >/dev/null \
    || { unset ROOT_PASS; echo "FAIL: image build"; exit 1; }

wait_for() { local i; for ((i = 0; i < 90; i++)); do grep -q -- "$1" "$LOG" 2>/dev/null && return 0; sleep 1; done; return 1; }
( wait_for "login:"; sleep 1
  echo root; wait_for "Password:"; sleep 1
  echo "$ROOT_PASS"; sleep 8
  echo "assctl list"; sleep 1
  echo "assctl status web"; sleep 1
  echo "assctl stop db"; sleep 2
  echo "assctl list"; sleep 1
  echo "assctl start web"; sleep 2
  echo "assctl start broken"; sleep 1
  echo "echo OLD=\$(cut -d' ' -f1 /run/aether/ass/db.pid)"; sleep 1
  echo "kill -9 \$(cut -d' ' -f1 /run/aether/ass/db.pid)"; sleep 3
  echo "echo NEW=\$(cut -d' ' -f1 /run/aether/ass/db.pid)"; sleep 1
  echo "assctl status db"; sleep 1
  echo "assctl events"; sleep 1
  echo "assctl check /etc/aether/ass/services"; sleep 1
  echo "poweroff"; sleep 20 ) |
    KERNEL="$KERNEL" INITRD="$TMP/ass.cpio.gz" timeout 200 "$PROJECT/tools/run-qemu.sh" >"$LOG" 2>&1
rc=$?
unset ROOT_PASS
[[ -n ${ASS_QEMU_LOG:-} ]] && cp "$LOG" "$ASS_QEMU_LOG"
fail=0
expect() { grep -qF -- "$1" "$LOG" && echo "PASS: $2" || { echo "FAIL: $2 (missing '$1')"; fail=1; }; }
expect "Aether: started ass"                 "init started aether-svcd"
expect "db running pid="                     "db started"
expect "web running pid="                    "web started after its dependency"
expect "db-listening"                        "service output captured (status shows it)"
expect "db inactive pid=0"                   "stop db"
expect "web inactive pid=0"                  "stopping db stopped its dependent web first"
expect "web-stopping"                        "dependent received SIGTERM (graceful stop)"
expect "broken: failed"                       "missing executable -> failed"
expect "unexpected termination of pid"       "SIGKILL of a service detected"
expect "killed by signal 9 (SIGKILL)"        "diagnostic names the signal"
expect "restarts: 1/5"                        "restart policy applied"
old="$(grep -o 'OLD=[0-9]*' "$LOG" | tail -1 | cut -d= -f2)"; new="$(grep -o 'NEW=[0-9]*' "$LOG" | tail -1 | cut -d= -f2)"
[[ -n $old && -n $new && $old != "$new" ]] && echo "PASS: service restarted under a new pid" || { echo "FAIL: pid ($old/$new)"; fail=1; }
expect "Aether: powering off"                "clean poweroff"
[[ $rc -ne 124 ]] && echo "PASS: QEMU exited after poweroff" || { echo "FAIL: timed out"; fail=1; }
grep -q "CRITICAL" "$LOG" && { echo "FAIL: CRITICAL message"; fail=1; }
[[ $fail -eq 0 ]] || { echo "---- log tail"; tail -n 60 "$LOG"; }
exit $fail
