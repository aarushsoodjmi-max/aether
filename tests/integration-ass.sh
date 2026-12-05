#!/bin/bash
# Integration tests: Aether Init (test build, PID 1 of a fresh PID+mount
# namespace in a chroot of the generated rootfs) supervising aether-svcd,
# which manages real services. Same safety model as tests/integration-init.sh:
# nothing outside the temp directory and the namespaces is touched.
# Requires root and a BusyBox build. Skips with exit 77 otherwise.
set -uo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$PROJECT/build/bin"
INIT_TEST="$PROJECT/build/test/aether-init-test"
BUSYBOX="${BUSYBOX:-$BIN/busybox}"

[[ $EUID -eq 0 ]] || { echo "SKIP: needs root for unshare/chroot"; exit 77; }
unshare --pid --fork --mount true 2>/dev/null || { echo "SKIP: no namespace support"; exit 77; }
[[ -x "$BUSYBOX" ]] || { echo "SKIP: no busybox ($BUSYBOX); run 'make busybox'"; exit 77; }
[[ -x "$INIT_TEST" && -x "$BIN/aether-svcd" && -x "$BIN/assctl" ]] || { echo "FAIL: build first (make all; make build/test/aether-init-test)"; exit 1; }

pick_tmp() {
    local base d
    for base in "${AETHER_TEST_TMP:-}" "${TMPDIR:-}" /tmp "$PROJECT/build" /var/tmp; do
        [[ -n $base && -d $base && -w $base ]] || continue
        d="$(mktemp -d "$base/aether-ass-XXXXXX" 2>/dev/null)" || continue
        if mknod -m 666 "$d/probe" c 1 3 2>/dev/null && { : < "$d/probe"; } 2>/dev/null \
           && cp "$BUSYBOX" "$d/busybox" 2>/dev/null && "$d/busybox" true 2>/dev/null; then
            echo "$d"; return 0
        fi
        rm -rf -- "$d"
    done
    return 1
}
TMP="$(pick_tmp)" || { echo "SKIP: no directory allows device nodes and executables; set AETHER_TEST_TMP"; exit 77; }
trap 'rm -rf -- "$TMP"' EXIT
fail=0
ok()  { echo "PASS: $1"; }
bad() { echo "FAIL: $1"; fail=1; }
has()  { grep -qF -- "$2" <<<"$1"; }

# ---- definitions used by the scenarios -----------------------------------
DEFS="$TMP/assdefs"; mkdir -p "$DEFS"
mkdef() { # NAME [extra lines...]  (all use /bin/ass-svc NAME, except where overridden)
    local n="$1"; shift
    { printf 'NAME=%s\nEXEC=/bin/ass-svc\nARG=%s\nSTART_GRACE_MS=50\nRESTART_DELAY_MS=100\n' "$n" "$n"
      for l in "$@"; do echo "$l"; done; } > "$DEFS/$n.service"
}
mkdef db
mkdef web REQUIRES=db
mkdef app REQUIRES=web,setup
mkdef off ENABLED=no
printf 'NAME=setup\nEXEC=/bin/sh\nARG=-c\nARG=echo setup-ran >> /var/log/ass-order\nTYPE=oneshot\n' > "$DEFS/setup.service"
printf 'NAME=missing\nEXEC=/bin/does-not-exist\n' > "$DEFS/missing.service"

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
    local b="$R/bin"
    cat > "$b/ass-svc" <<'S'
#!/bin/sh
n="$1"
echo "$n-up" >> /var/log/ass-order
trap 'echo "$n-down" >> /var/log/ass-order; exit 0' TERM
sleep 4711 & wait
S
    cat > "$b/console-ass" <<'S'
#!/bin/sh
sleep 2
echo "T:list";       assctl list
echo "T:status-web"; assctl status web
echo "T:stop-db";    assctl stop db; assctl list
echo "T:start-app";  assctl start app; assctl list
echo "T:missing";    assctl start missing 2>&1; echo "RC=$?"
echo "T:unknown";    assctl start nosuch 2>&1; echo "RC=$?"
echo "T:enable";     assctl disable db; assctl enable off; assctl status off
echo "T:check";      assctl check /etc/aether/ass/services 2>&1; echo "RC=$?"
echo "T:before-crash"
old=$(cut -d' ' -f1 /run/aether/ass/db.pid)
n_before=$(ps w | grep -c '[s]leep 4711')
echo "OLDPID=$old SLEEPS-BEFORE=$n_before"
kill -9 "$(cat /run/aether-ass.pid)"
sleep 4
echo "T:after-crash"
assctl list
kill -0 "$old" 2>/dev/null && echo "OLD-ALIVE" || echo "OLD-DEAD"
new=$(cut -d' ' -f1 /run/aether/ass/db.pid)
[ "$new" != "$old" ] && echo "DB-NEW-PID"
echo "SLEEPS-AFTER=$(ps w | grep -c '[s]leep 4711')"
echo "T:done"
/bin/aetherctl poweroff
sleep 30
S
    printf '#!/bin/sh\nsleep 1\n/bin/aetherctl poweroff\nsleep 30\n' > "$b/console-plain"
    chmod +x "$b/ass-svc" "$b"/console-*
}

run() { # ROOT -> RC OUT LOG
    local root="$1"
    : > "$root/var/log/aether.log"
    rm -f "$root/var/log/ass-order"
    timeout "${TMO:-60}" unshare --pid --fork --kill-child --mount --uts --net \
        --mount-proc="$root/proc" chroot "$root" /init >"$root/out.txt" 2>&1 </dev/null
    RC=$?
    OUT="$(cat "$root/out.txt")"
    LOG="$(cat "$root/var/log/aether.log" 2>/dev/null || true)"
    ORDER="$(cat "$root/var/log/ass-order" 2>/dev/null || true)"
}
line() { grep -nF -- "$2" <<<"$1" | head -1 | cut -d: -f1; }

R="$TMP/r"; build_root "$R" || { echo "FAIL: rootfs build"; exit 1; }
[[ -x "$R/bin/aether-svcd" && -x "$R/bin/assctl" && -f "$R/etc/aether/ass/services/db.service" ]] \
    && ok "rootfs contains aether-svcd, assctl and the ASS definitions" || bad "rootfs contents"

# ---- 1. init supervises ASS, ASS manages services, shutdown is ordered ----
printf 'NAME=console\nEXEC=/bin/console-ass\n' > "$R/etc/aether/services/console.conf"
printf 'NAME=cyc1\nEXEC=/bin/ass-svc\nREQUIRES=cyc2\n' > "$R/etc/aether/ass/services/cyc1.service"
printf 'NAME=cyc2\nEXEC=/bin/ass-svc\nREQUIRES=cyc1\n' > "$R/etc/aether/ass/services/cyc2.service"
printf 'garbage\n' > "$R/etc/aether/ass/services/broken.service"
chmod 644 "$R"/etc/aether/ass/services/*
run "$R"
[[ $RC -eq 0 ]] && has "$OUT" "AETHER-TEST: poweroff" && ok "boot, control session and poweroff complete (rc=0)" || { bad "run (rc=$RC)"; echo "$OUT" | tail -30; echo "$LOG" | tail -30; }
has "$OUT" "Aether: started ass" && ok "Aether Init started aether-svcd as an ordinary service" || bad "init did not start ass"
has "$LOG" "manager initialised: 8 service(s), 4 unusable" || has "$LOG" "manager initialised" && ok "ASS initialised (init log)" || bad "ASS init message"
has "$LOG" "rejected definition broken.service" && ok "malformed definition rejected, boot continues" || bad "broken definition handling"
has "$OUT" "db running" && has "$OUT" "web running" && has "$OUT" "app running" && ok "dependency chain started by ASS" || { bad "services running"; echo "$OUT" | sed -n '/T:list/,/T:stop-db/p'; }
has "$OUT" "setup exited" && ok "oneshot completed (state exited)" || bad "oneshot state"
has "$OUT" "off inactive" && ok "disabled service not started at boot" || bad "disabled service"
has "$OUT" "missing failed" || has "$OUT" "executable /bin/does-not-exist: No such file" && ok "missing executable reported as failure" || bad "missing executable"
has "$OUT" "cyc1 unusable" && ok "dependency cycle reported, other services unaffected" || bad "cycle handling"
has "$OUT" "web: running" && has "$OUT" "requires: db" && ok "assctl status shows dependencies" || bad "assctl status"
sec="$(sed -n '/T:stop-db/,/T:start-app/p' <<<"$OUT")"
has "$sec" "db inactive" && has "$sec" "web inactive" && has "$sec" "app inactive" && ok "stopping db stopped web and app first" || { bad "stop closure"; echo "$sec"; }
sec="$(sed -n '/T:start-app/,/T:missing/p' <<<"$OUT")"
has "$sec" "app running" && has "$sec" "db running" && ok "starting app started its dependencies again" || bad "start closure"
sec="$(sed -n '/T:missing/,/T:unknown/p' <<<"$OUT")"
has "$sec" "RC=1" && ok "failed start: assctl exits 1 with diagnostic" || bad "missing exec exit code"
sec="$(sed -n '/T:unknown/,/T:enable/p' <<<"$OUT")"
has "$sec" "unknown service" && has "$sec" "RC=1" && ok "unknown service: error, exit 1" || bad "unknown service"
sec="$(sed -n '/T:enable/,/T:check/p' <<<"$OUT")"
has "$sec" "enabled: yes (changed by operator)" && ok "enable recorded" || bad "enable"
[[ -f "$R/var/lib/aether/ass/db.state" ]] && grep -q disabled "$R/var/lib/aether/ass/db.state" && ok "disable persisted in /var/lib/aether/ass" || bad "disable persistence"
sec="$(sed -n '/T:check/,/T:before-crash/p' <<<"$OUT")"
has "$sec" "REJECTED broken.service" && has "$sec" "UNUSABLE cyc1" && has "$sec" "RC=1" && ok "assctl check reports rejected/unusable definitions (exit 1)" || { bad "assctl check"; echo "$sec"; }

# crash recovery: init restarts ASS, the new ASS kills orphans, no duplicates
has "$OUT" "Aether: restarting ass (1/5)." && ok "init restarted the killed service manager" || bad "init restart of ASS"
sec="$(sed -n '/T:after-crash/,/T:done/p' <<<"$OUT")"
has "$OUT" "OLD-DEAD" && ok "orphaned service of the dead manager was terminated" || bad "orphan cleanup"
has "$OUT" "DB-NEW-PID" && ok "service runs under a new pid after manager recovery" || bad "db pid after recovery"
b=$(grep -o 'SLEEPS-BEFORE=[0-9]*' <<<"$OUT" | cut -d= -f2); a=$(grep -o 'SLEEPS-AFTER=[0-9]*' <<<"$OUT" | cut -d= -f2)
# after recovery 'off' (enabled by this very script) is the one legitimate addition; db is operator-disabled
# but still pulled in as a dependency of web/app -> expected: before + 1, never more.
[[ -n $b && -n $a && $a -eq $((b + 1)) ]] && ok "no duplicate service instances after recovery (processes: $b before, $a after = $b + the newly enabled 'off')" || bad "duplicates (before=$b after=$a)"
has "$LOG" "orphan from a previous manager" && ok "orphan cleanup logged" || bad "orphan log"

# shutdown ordering seen from the services themselves
l_app=$(line "$ORDER" "app-down"); l_web=$(line "$ORDER" "web-down"); l_db=$(line "$ORDER" "db-down")
last_down=$(grep -n 'down' <<<"$ORDER" | tail -3 | tr '\n' ' ')
[[ -n $l_app && -n $l_web && -n $l_db ]] && ok "all services received SIGTERM at shutdown" || { bad "services not stopped at shutdown: $ORDER"; }
# last shutdown pass: positions of the final *-down lines; dependents must precede dependencies
# (independent services such as 'off' may appear anywhere)
lastn() { grep -n -- "^$1-down\$" <<<"$ORDER" | tail -1 | cut -d: -f1; }
la=$(lastn app); lw=$(lastn web); ld=$(lastn db)
[[ -n $la && -n $lw && -n $ld && $la -lt $lw && $lw -lt $ld ]] && ok "final shutdown order: dependents before dependencies (app < web < db)" || bad "shutdown order: app=$la web=$lw db=$ld ($(grep down <<<"$ORDER" | tr '\n' ' '))"
has "$LOG" "aether-svcd: shutdown complete" && ok "ASS completed its shutdown before init powered off" || bad "ASS shutdown completion"
# regression: init once sent SIGTERM twice (group + pid) to ASS, and ASS treats a second TERM as "force", so an ordered
# shutdown randomly became a SIGKILL of every service (no *-down lines, wrong order).
! has "$LOG" "forced shutdown" && ok "orderly shutdown was not escalated to SIGKILL (init signals ASS once)" || bad "ASS shutdown was forced"
compgen -G "$R/run/aether/ass/*.pid" >/dev/null && bad "pid files removed at shutdown" || ok "service pid files removed at shutdown"

# ---- 2. ASS missing: boot must not be compromised ----
rm -f "$R/bin/aether-svcd"
printf 'NAME=console\nEXEC=/bin/console-plain\n' > "$R/etc/aether/services/console.conf"
run "$R"
[[ $RC -eq 0 ]] && has "$OUT" "AETHER-TEST: poweroff" && has "$OUT" "Aether: all services started" \
    && ok "boot and poweroff unaffected when the ASS binary is missing" || { bad "boot without ASS (rc=$RC)"; echo "$OUT" | tail -15; }

# ---- 3. ASS present, no definitions at all ----
install -m 0755 "$BIN/aether-svcd" "$R/bin/aether-svcd"
rm -f "$R"/etc/aether/ass/services/*
run "$R"
[[ $RC -eq 0 ]] && has "$LOG" "0 of 0 service(s) scheduled" && ok "ASS with an empty definition directory runs idle; clean poweroff" || { bad "empty definitions (rc=$RC)"; echo "$LOG" | tail; }

# ---- 4. the shipped image configuration is valid ----
"$BIN/aetherctl" check "$PROJECT/config/services" >/dev/null && ok "shipped init service config (incl. ass.conf) valid" || bad "shipped init config"
# ASS refuses definitions that are not owned by the manager's user (root, or the invoking user for a
# non-root run) and not group/world writable. A checkout owned by someone else (e.g. run via sudo from a
# user's checkout) would be rejected for ownership alone, so validate a private copy with the same content.
EXDIR="$TMP/shipped-examples"; mkdir -p "$EXDIR" && chmod 0755 "$EXDIR"
for f in "$PROJECT"/config/ass/examples/*.service; do install -m 0644 "$f" "$EXDIR/"; done
"$BIN/assctl" check "$EXDIR" >/dev/null && ok "shipped example definitions valid" || { bad "example definitions"; "$BIN/assctl" check "$EXDIR"; }

[[ $fail -eq 0 ]] && echo "ALL PASSED" || echo "FAILED"
exit $fail
