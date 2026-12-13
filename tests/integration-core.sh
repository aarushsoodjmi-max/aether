#!/bin/bash
# Integration tests: Aether Core v0.2 lifecycle. The test build of aether-init is PID 1 of a fresh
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
        d="$(mktemp -d "$base/aether-core-XXXXXX" 2>/dev/null)" || continue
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

# ---- definitions ----------------------------------------------------------
DEFS="$TMP/assdefs"; mkdir -p "$DEFS"
cp "$PROJECT/config/ass/services/devscan.service" "$DEFS/"          # the shipped essential service
printf 'NAME=okd\nEXEC=/bin/okd\nSTART_GRACE_MS=50\nRESTART_DELAY_MS=100\n' > "$DEFS/okd.service"
printf 'NAME=gui-only\nEXEC=/bin/okd\nWANTED_BY=graphical\nSTART_GRACE_MS=50\n' > "$DEFS/gui-only.service"
printf 'NAME=crashy\nEXEC=/bin/sh\nARG=-c\nARG=echo crashy-boom; exit 1\nRESTART=never\nSTART_GRACE_MS=50\n' > "$DEFS/crashy.service"
printf 'NAME=needy\nEXEC=/bin/okd\nREQUIRES=crashy\nSTART_GRACE_MS=50\n' > "$DEFS/needy.service"
mkdir -p "$TMP/base"
printf 'NAME=console\nEXEC=/bin/sh\n' > "$TMP/base/console.conf"

build_root() { # ROOT
    local R="$1"
    ROOT="$R" SERVICES_DIR="$TMP/base" ASS_SERVICES_DIR="$DEFS" INIT_BIN="$INIT_TEST" BUSYBOX="$BUSYBOX" \
        NO_IMAGE=1 "$PROJECT/tools/build-rootfs.sh" >/dev/null || return 1
    mknod -m 666 "$R/dev/null" c 1 3
    mknod -m 600 "$R/dev/console" c 5 1
    rm -f "$R"/etc/aether/services/*.conf
    printf 'NAME=ass\nEXEC=/bin/aether-svcd\nRESTART=always\nMAX_RESTARTS=5\n' > "$R/etc/aether/services/ass.conf"
    printf 'NAME=heartbeat\nEXEC=/bin/aether-heartbeat\n' > "$R/etc/aether/services/heartbeat.conf"
    printf 'NAME=gfx\nEXEC=/bin/okd\nWANTED_BY=graphical\n' > "$R/etc/aether/services/gfx.conf"
    local b="$R/bin"
    printf '#!/bin/sh\ntrap '"'"'echo okd-down >> /var/log/order; exit 0'"'"' TERM\necho okd-up >> /var/log/order\nsleep 4711 & wait\n' > "$b/okd"
    cat > "$b/console-core" <<'S'
#!/bin/sh
sleep 3
echo "T:status"; aether system status
echo "T:list"; aether service list
echo "T:health"; aether system health; echo "RC=$?"
echo "T:info"; aether system info
echo "T:ass-stop"; aether service stop okd; echo "RC=$?"
echo "T:ass-start"; aether service start okd; echo "RC=$?"
echo "T:ass-restart"; aether service restart okd; echo "RC=$?"
echo "T:ass-disable"; aether service disable okd; echo "RC=$?"; aether service list | grep '^okd'; ls /var/lib/aether/ass
echo "T:ass-enable"; aether service enable okd; echo "RC=$?"
echo "T:init-stop"; aether service stop heartbeat; echo "RC=$?"
echo "T:init-start"; aether service start heartbeat; echo "RC=$?"
echo "T:init-enable"; aether service enable heartbeat; echo "RC=$?"
echo "T:unknown"; aether service start nosuch; echo "RC=$?"
echo "T:badname"; aether service start '../x'; echo "RC=$?"
echo "T:logsvc"; aether log service crashy -n 5; echo "RC=$?"
echo "T:logboot"; aether log boot -n 100
echo "T:cfg-validate"; aether config validate; echo "RC=$?"
echo "T:cfg-set"; aether config set logging.level debug; echo "RC=$?"
echo "T:cfg-set-bad"; aether config set boot.target nope; echo "RC=$?"
echo "T:cfg-backup"; aether config backup; echo "RC=$?"
echo "T:cfg-corrupt"; printf 'LEVEL=\0\0' > /etc/aether/logging.conf; aether config validate; echo "RC=$?"
echo "T:cfg-restore-noyes"; aether config restore; echo "RC=$?"
echo "T:cfg-restore"; aether config restore --yes; echo "RC=$?"
echo "T:cfg-validate2"; aether config validate; echo "RC=$?"
echo "T:dev"; aether device list block; aether device info nosuch; echo "RC=$?"
echo "T:diag"; aether system diag -o /run/diag.txt; echo "RC=$?"; cat /run/diag.txt
echo "T:usage"; aether; echo "RC=$?"; aether service; echo "RC=$?"
echo "T:done"
aetherctl poweroff
sleep 30
S
    cat > "$b/console-list" <<'S'
#!/bin/sh
sleep 3
echo "T:status"; aether system status
echo "T:list"; aether service list
echo "T:health"; aether system health; echo "RC=$?"
aetherctl poweroff
sleep 30
S
    cat > "$b/rescue-shell" <<'S'
#!/bin/sh
sleep 3
echo "T:status"; aether system status
echo "T:list"; aether service list
echo "T:health"; aether system health; echo "RC=$?"
kill -TERM 1
sleep 30
S
    chmod +x "$b"/console-* "$b"/okd "$b"/rescue-shell
}

ctl_use() { # ROOT CONSOLE : make CONSOLE the console service
    printf 'NAME=console\nEXEC=/bin/%s\n' "$2" > "$1/etc/aether/services/console.conf"
}

# run ROOT [INIT] : boot init in a PID namespace; sets RC, OUT, LOG
run() {
    local root="$1"
    rm -rf "$root/run/aether" "$root/var/log/aether" "$root/var/log/order" "$root/run/aether.sock"
    : > "$root/var/log/aether.log"
    timeout "${TMO:-60}" unshare --pid --fork --kill-child --mount --uts --net \
        --mount-proc="$root/proc" chroot "$root" "${2:-/init}" >"$root/out.txt" 2>&1 </dev/null
    RC=$?
    OUT="$(cat "$root/out.txt")"
    LOG="$(cat "$root/var/log/aether.log" 2>/dev/null || true)"
    BOOTLOG="$(cat "$root/var/log/aether/boot.log" 2>/dev/null || true)"
    STATUS="$(cat "$root/run/aether/boot-status" 2>/dev/null || true)"
    ORDER="$(cat "$root/var/log/order" 2>/dev/null || true)"
}

R="$TMP/r"; build_root "$R" || { echo "FAIL: rootfs build"; exit 1; }

# ===== 1. default boot (multi-user): lifecycle files, ASS, CLI against live components =====
ctl_use "$R" console-core
run "$R"
[[ $RC -eq 0 ]] && has "$OUT" "AETHER-TEST: poweroff" && ok "boot, CLI session, poweroff" || { bad "default boot (rc=$RC)"; echo "$OUT" | tail -30; }
has "$OUT" "Aether: boot target: multi-user (config)" && ok "target multi-user selected from installed boot.conf" || bad "default target"
[[ "$(cat "$R/run/aether/boot-target")" == "multi-user" ]] && ok "/run/aether/boot-target written" || bad "boot-target file"
has "$STATUS" "stage.runtime-dirs=ok" && has "$STATUS" "stage.services-start=ok" && has "$STATUS" "degraded=no" \
    && ok "boot-status lists the stages, not degraded" || { bad "boot-status"; echo "$STATUS"; }
[[ -d "$R/var/lib/aether/ass" && -d "$R/var/log/aether" ]] && ok "runtime directories exist" || bad "runtime dirs"
has "$BOOTLOG" "INFO  init: boot target multi-user" && has "$BOOTLOG" "stage up" && ok "init boot log written with levels" || { bad "boot log"; echo "$BOOTLOG" | head; }
has "$STATUS" "stage=shutdown-poweroff" && has "$BOOTLOG" "poweroff requested" && ok "shutdown recorded in boot-status and boot log" || { bad "shutdown record"; echo "$STATUS"; }
has "$(sec status)" "boot:     target multi-user (from config), stage up, degraded: no" && ok "system status reports the boot state" || { bad "system status"; sec status; }
l="$(sec list)"
has "$l" "devscan" && has "$l" "okd" && has "$l" "heartbeat" && has "$l" "console" && ok "service list shows ASS and init services" || { bad "service list"; echo "$l"; }
echo "$l" | grep -q '^gui-only .*ass .*inactive' && ok "graphical-only ASS service not started in multi-user" || { bad "gui-only inactive"; echo "$l"; }
echo "$l" | grep -q '^gfx .*init .*inactive' && ok "graphical-only init service not started in multi-user" || { bad "gfx inactive"; echo "$l"; }
echo "$l" | grep -q '^okd .*ass .*running' && echo "$l" | grep -q '^heartbeat .*init .*running' && ok "essential services running under their managers" || bad "running states"
[[ -s "$R/run/aether/devices.json" ]] && grep -q '"devices"' "$R/run/aether/devices.json" && ok "devscan oneshot ran at boot and wrote devices.json" || bad "devscan output"
h="$(sec health)"
has "$h" "[warn] ASS: degraded" && has "$h" "crashy" && has "$h" "health: degraded" && has "$h" "RC=1" && ok "health: failed enabled service => degraded, exit 1" || { bad "health"; echo "$h"; }
for t in ass-stop ass-start ass-restart; do :; done
[[ "$(sec ass-stop)" == *"RC=0"* && "$(sec ass-start)" == *"RC=0"* && "$(sec ass-restart)" == *"RC=0"* ]] && ok "service stop/start/restart through the CLI (ASS)" || { bad "ass control"; sec ass-stop; sec ass-start; sec ass-restart; }
[[ "$(grep -c '^okd-up' <<<"$ORDER")" -ge 3 && "$(grep -c '^okd-down' <<<"$ORDER")" -ge 3 ]] && ok "the processes really started and received SIGTERM" || { bad "okd lifecycle"; echo "$ORDER"; }
sec ass-disable | grep -q 'RC=0' && sec ass-disable | grep -q '^okd .*no' && ok "disable persists (ENABLED column)" || { bad "disable"; sec ass-disable; }
has "$(sec ass-disable)" "okd.state" && ok "disable written under /var/lib/aether/ass" || bad "disable state file"
[[ "$(sec ass-enable)" == *"RC=0"* ]] && ok "enable through the CLI" || bad "enable"
[[ "$(sec init-stop)" == *"RC=0"* && "$(sec init-start)" == *"RC=0"* ]] && ok "init-managed service stop/start routed to init" || { bad "init routing"; sec init-stop; sec init-start; }
[[ "$(sec init-enable)" == *"RC=1"* ]] && has "$(sec init-enable)" "init-managed" || bad "enable of init service must explain itself"
[[ "$(sec unknown)" == *"RC=1"* ]] && ok "unknown service => exit 1" || { bad "unknown service rc"; sec unknown; }
[[ "$(sec badname)" == *"RC=2"* ]] && ok "invalid service name rejected before any request (exit 2)" || { bad "badname"; sec badname; }
has "$(sec logsvc)" "crashy-boom" && ok "log service shows the service's own output" || { bad "log service"; sec logsvc; }
has "$(sec logboot)" "boot target multi-user" && ok "log boot" || bad "log boot"
[[ "$(sec cfg-validate)" == *"RC=0"* ]] && has "$(sec cfg-validate)" "core configuration: ok" && ok "config validate on a good system" || { bad "validate"; sec cfg-validate; }
[[ "$(sec cfg-set)" == *"RC=0"* ]] && grep -q '^LEVEL=debug' "$R/etc/aether/logging.conf" && ok "config set updates the file" || bad "config set"
[[ "$(sec cfg-set-bad)" == *"RC=1"* ]] && ok "config set rejects an invalid value" || bad "config set invalid"
[[ "$(sec cfg-backup)" == *"RC=0"* ]] && ok "config backup" || bad "backup"
[[ "$(sec cfg-corrupt)" == *"RC=1"* ]] && has "$(sec cfg-corrupt)" "core configuration: PROBLEMS" && ok "corrupted configuration is detected by validate" || { bad "corrupt detect"; sec cfg-corrupt; }
[[ "$(sec cfg-restore-noyes)" == *"RC=2"* ]] && ok "restore refuses without --yes" || bad "restore confirm"
[[ "$(sec cfg-restore)" == *"RC=0"* && "$(sec cfg-validate2)" == *"RC=0"* ]] && ok "restore repairs the corruption" || { bad "restore"; sec cfg-restore; sec cfg-validate2; }
ls "$R/etc/aether/" | grep -q 'logging.conf.pre-restore' && ok "corrupt file kept as .pre-restore" || bad "pre-restore"
[[ "$(sec dev)" == *"RC=1"* ]] && ok "device info of a missing device => exit 1" || { bad "device"; sec dev; }
has "$(sec diag)" "== identity ==" && has "$(sec diag)" "== devices ==" && has "$(sec diag)" "crashy" && has "$(sec diag)" "boot log: warnings" && ok "diagnostics export contains identity, services, devices, errors" || { bad "diag"; sec diag | head -40; }
[[ "$(stat -c %a "$R/run/diag.txt" 2>/dev/null)" == "600" ]] && ok "diagnostics file is 0600" || bad "diag mode"
[[ "$(sec usage)" == *"RC=2"*"RC=2"* ]] && ok "usage errors exit 2" || { bad "usage rc"; sec usage; }

# ===== 2. graphical target from configuration =====
"$BIN/aether" --root "$R" config set boot.target graphical >/dev/null
ctl_use "$R" console-list
run "$R"
has "$OUT" "Aether: boot target: graphical (config)" && ok "graphical target selected from boot.conf" || { bad "graphical select"; echo "$OUT" | head; }
l="$(sec list)"
echo "$l" | grep -q '^gfx .*init .*running' && echo "$l" | grep -q '^gui-only .*ass .*running' && ok "graphical target starts graphical services (init and ASS)" || { bad "graphical services"; echo "$l"; }

# ===== 3. rescue target from the kernel command line (beats the configuration) =====
export AETHER_TEST_CMDLINE="console=ttyS0 aether.target=rescue"
cp "$INIT_RESCUE" "$R/init-rescue"; chmod +x "$R/init-rescue"
run "$R" /init-rescue
unset AETHER_TEST_CMDLINE
has "$OUT" "Aether: boot target: rescue (cmdline)" && has "$OUT" "starting recovery shell" && ok "kernel option aether.target=rescue selected rescue" || { bad "rescue select"; echo "$OUT" | head -20; }
has "$OUT" "not starting heartbeat" && ! has "$OUT" "started heartbeat" && ok "rescue starts no init services except the manager" || bad "rescue heartbeat"
l="$(sec list)"
echo "$l" | grep -q '^okd .*ass .*inactive' && echo "$l" | grep -q '^devscan .*ass .*inactive' && ok "rescue: ASS reachable, nothing scheduled" || { bad "rescue ASS"; echo "$l"; echo "$OUT" | tail -25; echo "$BOOTLOG" | tail; }
has "$(sec status)" "target rescue (from cmdline)" && has "$(sec health)" "health: healthy" && ok "rescue: status and health usable" || { bad "rescue status"; sec status; sec health; }
[[ $RC -eq 0 ]] && ok "rescue shell exit => clean poweroff" || bad "rescue shutdown rc=$RC"

# ===== 4. invalid kernel option ignored =====
"$BIN/aether" --root "$R" config set boot.target multi-user >/dev/null
ctl_use "$R" console-list
AETHER_TEST_CMDLINE="aether.target=bogus" run "$R"
has "$OUT" "ignoring invalid kernel option aether.target" && has "$OUT" "boot target: multi-user (config)" && ok "invalid aether.target ignored, configured target used" || { bad "invalid cmdline"; echo "$OUT" | head; }

# ===== 5. corrupted boot configuration: boot continues, degraded and reported =====
printf 'TARGET=graphical\0junk' > "$R/etc/aether/boot.conf"
run "$R"
[[ $RC -eq 0 ]] && has "$STATUS" "stage.config=fail" && has "$STATUS" "degraded=yes" && has "$STATUS" "first_problem=config" \
    && has "$OUT" "defaults kept" && has "$(sec list)" "ass" && ok "corrupted boot.conf: defaults used, boot completes, marked degraded" || { bad "corrupt config boot"; echo "$STATUS"; echo "$OUT" | head -20; }
has "$(sec health)" "[warn] boot: degraded" && has "$(sec health)" "first problem: config" && ok "health reports the degraded boot with its first problem" || { bad "health degraded boot"; sec health; }

# ===== 6. runtime directory failure: reported, boot continues =====
rm -f "$R/etc/aether/boot.conf"; rm -rf "$R/var/lib/aether"; printf x > "$R/var/lib/aether"
run "$R"
[[ $RC -eq 0 ]] && has "$STATUS" "stage.runtime-dirs=fail" && has "$STATUS" "first_problem=runtime-dirs: /var/lib/aether" && has "$OUT" "AETHER-TEST: poweroff" \
    && ok "runtime directory failure: path reported, boot not blocked, clean poweroff" || { bad "runtime dir failure"; echo "$STATUS"; echo "$OUT" | head; }

[[ $fail -eq 0 ]] && echo "ALL PASSED" || echo "FAILED"
exit $fail
