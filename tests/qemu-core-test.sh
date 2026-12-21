#!/bin/bash
# QEMU test of Aether Core v0.2 on a real kernel: boot lifecycle and targets, ASS essential/failed services,
# hardware discovery from the real /sys and /proc, the `aether` CLI, rescue target (kernel option) and clean
# shutdown. Builds a private initramfs (nothing under config/ is changed). Exits 77 without QEMU or a kernel.
set -uo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
command -v qemu-system-x86_64 >/dev/null || { echo "SKIP: qemu-system-x86_64 not installed"; exit 77; }
KERNEL="$("$PROJECT/tools/kernel-path.sh" --require)" || exit $?     # own kernel by default; KERNEL_FLAVOR=standin / KERNEL=... to override
echo "kernel: $("$PROJECT/tools/kernel-path.sh" --describe)"

TMP="$(mktemp -d /tmp/aether-qemu-core-XXXXXX)"
trap 'rm -rf -- "$TMP"' EXIT
mkdir -p "$TMP/defs"
cp "$PROJECT/config/ass/services/devscan.service" "$TMP/defs/"
printf 'NAME=worker\nEXEC=/bin/sh\nARG=-c\nARG=echo worker-up; exec sleep 4711\nSTART_GRACE_MS=100\n' > "$TMP/defs/worker.service"
printf 'NAME=gui-only\nEXEC=/bin/sleep\nARG=4711\nWANTED_BY=graphical\nSTART_GRACE_MS=100\n' > "$TMP/defs/gui-only.service"
printf 'NAME=crashy\nEXEC=/bin/sh\nARG=-c\nARG=echo crashy-boom; exit 1\nRESTART=never\nSTART_GRACE_MS=100\n' > "$TMP/defs/crashy.service"
# Boot 1 runs commands in a shell, which now needs a serial login: bring getty and sessiond, and set a one-off password.
cp "$PROJECT/config/ass/services/getty-ttyS0.service" "$PROJECT/config/ass/services/sessiond.service" "$TMP/defs/"
ROOT_PASS="$(od -An -N16 -tx1 /dev/urandom | tr -d ' \n')"
AETHER_ROOT_PASSWORD="$ROOT_PASS" IMAGE="$TMP/core.cpio.gz" ROOT="$TMP/rootfs" ASS_SERVICES_DIR="$TMP/defs" "$PROJECT/tools/build-rootfs.sh" >/dev/null \
    || { echo "FAIL: image build"; exit 1; }

fail=0
expect() { grep -qF -- "$1" "$2" && echo "PASS: $3" || { echo "FAIL: $3 (missing '$1')"; fail=1; }; }
refute() { grep -qF -- "$1" "$2" && { echo "FAIL: $3 (found '$1')"; fail=1; } || echo "PASS: $3"; }

# ---- boot 1: default target ------------------------------------------------
LOG1="$TMP/boot1.log"
wait_for() { local i; for ((i = 0; i < 90; i++)); do grep -q -- "$1" "$LOG1" 2>/dev/null && return 0; sleep 1; done; return 1; }
( wait_for "login:"; sleep 1
  echo root; wait_for "Password:"; sleep 1
  echo "$ROOT_PASS"; sleep 8
  echo "echo M:target; cat /run/aether/boot-target"; sleep 1
  echo "echo M:status; cat /run/aether/boot-status"; sleep 1
  echo "echo M:sysstatus; aether system status"; sleep 1
  echo "echo M:list; aether service list"; sleep 1
  echo "echo M:health; aether system health; echo HRC=\$?"; sleep 1
  echo "echo M:dev; aether device list; aether --json device list block"; sleep 1
  echo "echo M:snap; ls -l /run/aether/devices.json; grep -c devices /run/aether/devices.json; echo JSONOK=\$(grep -c \"class\" /run/aether/devices.json)"; sleep 1
  echo "echo M:cfg; aether config validate; echo CRC=\$?"; sleep 1
  echo "echo M:logsvc; aether log service crashy; aether log boot -n 40"; sleep 1
  echo "echo M:ctl; aether service stop worker; aether service start worker; aether service list | grep worker"; sleep 2
  echo "echo M:diag; aether system diag -o /run/d.txt; echo DRC=\$?; wc -l /run/d.txt"; sleep 1
  echo "poweroff"; sleep 20 ) |
    KERNEL="$KERNEL" INITRD="$TMP/core.cpio.gz" timeout 220 "$PROJECT/tools/run-qemu.sh" >"$LOG1" 2>&1
rc1=$?
expect "Aether: boot target: multi-user (config)" "$LOG1" "boot target selected and reported"
expect "stage.services-start=" "$LOG1" "boot-status written with stages"
expect "stage.runtime-dirs=ok" "$LOG1" "runtime directories created"
expect "target multi-user (from config), stage up" "$LOG1" "system status reports the boot state"
expect "worker" "$LOG1" "ASS service present in the service list"
grep -E '^worker +ass +running' "$LOG1" >/dev/null && echo "PASS: essential ASS service running" || { echo "FAIL: worker not running"; fail=1; }
grep -E '^gui-only +ass +inactive' "$LOG1" >/dev/null && echo "PASS: graphical-only service not started in multi-user" || { echo "FAIL: gui-only"; fail=1; }
grep -E '^crashy +ass +failed' "$LOG1" >/dev/null && echo "PASS: failing service reported failed" || { echo "FAIL: crashy state"; fail=1; }
expect "health: degraded" "$LOG1" "health reports the failed service"
expect "HRC=1" "$LOG1" "health exit code 1 when degraded"
expect "crashy-boom" "$LOG1" "failed service output visible through log service"
expect "cpu" "$LOG1" "device list shows the CPU from /proc"
expect '"block"' "$LOG1" "device list --json emits structured block devices"
grep -E 'JSONOK=[1-9]' "$LOG1" >/dev/null && echo "PASS: devscan service wrote /run/aether/devices.json" || { echo "FAIL: devices.json"; fail=1; }
expect "core configuration: ok" "$LOG1" "config validate on the booted image"
expect "DRC=0" "$LOG1" "diagnostics export succeeded"
expect "Aether: powering off" "$LOG1" "clean poweroff"
[[ $rc1 -ne 124 ]] && echo "PASS: QEMU exited after poweroff" || { echo "FAIL: boot 1 timed out"; fail=1; }
refute "CRITICAL" "$LOG1" "no CRITICAL message"

# ---- boot 2: rescue via kernel command line --------------------------------
LOG2="$TMP/boot2.log"
( sleep 12
  echo "echo M:status; aether system status"; sleep 1
  echo "echo M:list; aether service list"; sleep 1
  echo "echo M:ps; ps | grep -c '[s]leep 4711'"; sleep 1
  echo "poweroff"; sleep 20 ) |
    EXTRA="aether.target=rescue" KERNEL="$KERNEL" INITRD="$TMP/core.cpio.gz" timeout 150 "$PROJECT/tools/run-qemu.sh" >"$LOG2" 2>&1
rc2=$?
expect "Aether: boot target: rescue (cmdline)" "$LOG2" "kernel option aether.target=rescue selected rescue"
expect "starting recovery shell" "$LOG2" "recovery shell started"
refute "Aether: started heartbeat" "$LOG2" "rescue starts no regular init service"
grep -E '^worker +ass +inactive' "$LOG2" >/dev/null && echo "PASS: rescue: ASS reachable, nothing scheduled" || { echo "FAIL: rescue ASS state"; fail=1; }
expect "Aether: powering off" "$LOG2" "rescue: clean poweroff"
[[ $rc2 -ne 124 ]] && echo "PASS: QEMU exited after poweroff (rescue)" || { echo "FAIL: boot 2 timed out"; fail=1; }

if [[ $fail -ne 0 ]]; then echo "---- boot1 tail"; tail -n 80 "$LOG1"; echo "---- boot2 tail"; tail -n 50 "$LOG2"; fi
[[ $fail -eq 0 ]] && echo "ALL PASSED"
exit $fail
