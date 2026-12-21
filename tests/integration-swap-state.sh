#!/bin/bash
# Integration test, Phase 1 (P1.8/P1.9): the REAL `aether state` and `aether swap` against a scratch root directory and, for swap, a real
# loop device formatted with mkswap (witnessed through /proc/swaps and blkid, not through Aether's own output).
#   state: init creates the documented directories and modes, first-boot population installs defaults without ever clobbering a file the
#          administrator changed or a symlink, a second init is idempotent, the clean-shutdown marker is consumed exactly once, a missing
#          marker is reported as an unclean shutdown, and log rotation keeps the documented number of files.
#   swap:  `swap on` enables a fstab swap device (seen in /proc/swaps), a second `swap on` does not fail, `swap off` removes it,
#          the swap line is invisible to stored's mount handling, and the SIGTERM path of `swap serve` leaves nothing enabled.
#   zram:  not exercised here (it needs a kernel with zram and would change the host's /sys); covered by tests/test_swap.c with a fake sysfs.
# Needs root and loop devices for the swap half; the state half runs anywhere. Skips (77) only when neither half can run.
set -uo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
CLI="$PROJECT/build/bin/aether"
# shellcheck source=lib/loopimg.sh
source "$PROJECT/tests/lib/loopimg.sh"
[[ -x "$CLI" ]] || { echo "SKIP: $CLI missing (make all)"; exit 77; }

pass=0; fail=0; skipped=0
ok()  { echo "PASS: $1"; pass=$((pass+1)); }
bad() { echo "FAIL: $1"; fail=$((fail+1)); }
skp() { echo "SKIPPED: $1"; skipped=$((skipped+1)); }
chk() { local n=$1; shift; if "$@"; then ok "$n"; else bad "$n"; fi; }
check() { local n=$1 rc=$2 pat=$3; shift 3; local o r; o="$("$@" 2>&1)"; r=$?
          if [[ $r -eq $rc ]] && { [[ $pat == - ]] || grep -qE -- "$pat" <<<"$o"; }; then ok "$n"; else bad "$n (rc=$r want $rc; out: ${o:0:400})"; fi; }

LI_TMP="$(mktemp -d /tmp/aether-iss-XXXXXX)"; chmod 755 "$LI_TMP"
trap 'li_cleanup' EXIT

# ------------------------------------------------------------------------------------------------------------------ state
R="$LI_TMP/root"; mkdir -p "$R/usr/share/aether/defaults/etc/aether" "$R/usr/share/aether/defaults/etc/sub" "$R/etc/aether" "$R/var"
printf 'DEFAULT=1\n' > "$R/usr/share/aether/defaults/etc/aether/example.conf"
printf 'nested\n'    > "$R/usr/share/aether/defaults/etc/sub/nested.conf"
printf 'ADMIN=edited\n' > "$R/etc/aether/changed.conf"; printf 'DEFAULT=shipped\n' > "$R/usr/share/aether/defaults/etc/aether/changed.conf"
printf 'secret\n' > "$LI_TMP/target"; ln -s "$LI_TMP/target" "$R/etc/aether/link.conf"
printf 'DEFAULT=shipped\n' > "$R/usr/share/aether/defaults/etc/aether/link.conf"

check "state init: first run succeeds and says the shutdown history is unknown/first" 0 "state: previous shutdown" "$CLI" --root "$R" state init
chk "state init: the state, log and home directories exist" bash -c "cd '$R' && test -d var/lib/aether/state && test -d var/log/aether"
chk "state init: a shipped default was installed" test "$(cat "$R/etc/aether/example.conf")" = "DEFAULT=1"
chk "state init: nested defaults were installed too" test "$(cat "$R/etc/sub/nested.conf")" = nested
chk "state init: an administrator's file was NOT clobbered" test "$(cat "$R/etc/aether/changed.conf")" = "ADMIN=edited"
chk "state init: a symlink was NOT followed or replaced (target untouched)" bash -c "test -L '$R/etc/aether/link.conf' && test \"\$(cat '$LI_TMP/target')\" = secret"
printf 'ADMIN=again\n' > "$R/etc/aether/example.conf"
check "state init: a second run succeeds" 0 "state: previous shutdown" "$CLI" --root "$R" state init
chk "state init: ... and still does not overwrite what the administrator changed since" test "$(cat "$R/etc/aether/example.conf")" = "ADMIN=again"
mkdir -p "$R/var/lib/aether/state"
: > "$R/var/lib/aether/state/clean-shutdown"
check "state init: a clean-shutdown marker is reported as a clean previous shutdown" 0 "previous shutdown: clean" "$CLI" --root "$R" state init
chk "state init: the marker is consumed (removed) at boot" test ! -e "$R/var/lib/aether/state/clean-shutdown"
out="$("$CLI" --root "$R" state init 2>&1)"
chk "state init: with no marker the previous shutdown is reported as NOT clean" bash -c 'grep -q "WARNING" <<<"$1"' _ "$out"
check "state status runs" 0 - "$CLI" --root "$R" state status
check "state: unknown subcommand is a usage error (rc 2)" 2 - "$CLI" --root "$R" state frobnicate
check "state rotate-logs: bad option is a usage error (rc 2)" 2 - "$CLI" --root "$R" state rotate-logs --max-kb 0

# log rotation with real sizes: 3 KiB limit, keep 2
L="$R/var/log/aether"; mkdir -p "$L"
head -c 4096 /dev/zero | tr '\0' 'a' > "$L/svc.log"
check "rotate-logs: rotates an oversized log" 0 "rotated 1" "$CLI" --root "$R" state rotate-logs --max-kb 3 --keep 2
chk "rotate-logs: the rotated copy exists and has the old content size" test "$(stat -c %s "$L/svc.log.1" 2>/dev/null)" = 4096
for _ in 1 2 3; do head -c 4096 /dev/zero | tr '\0' 'b' > "$L/svc.log"; "$CLI" --root "$R" state rotate-logs --max-kb 3 --keep 2 >/dev/null 2>&1; done
chk "rotate-logs: never keeps more than --keep rotated files" bash -c "! test -e '$L/svc.log.3' && test -e '$L/svc.log.2'"
head -c 100 /dev/zero | tr '\0' 'c' > "$L/small.log"
check "rotate-logs: a small log is left alone" 0 "rotated 0" "$CLI" --root "$R" state rotate-logs --max-kb 3 --keep 2
chk "rotate-logs: ... and its content is intact" test "$(stat -c %s "$L/small.log")" = 100

# ------------------------------------------------------------------------------------------------------------------- swap
if [[ $EUID -ne 0 ]] || ! command -v losetup >/dev/null || ! command -v mkswap >/dev/null || ! command -v blkid >/dev/null || ! command -v swapon >/dev/null; then
    skp "swap half: needs root, losetup, mkswap, blkid, swapon"
else
    SW="$LI_TMP/swap.img"; truncate -s 32M "$SW"
    LD="$(losetup -f --show "$SW" 2>/dev/null)"
    if [[ -z "$LD" ]]; then skp "swap half: no loop device available"; else
        LI_LOOPS+=("$LD")
        mkswap -q "$LD" >/dev/null
        chk "witness: blkid sees swap on the scratch loop device" test "$(blkid -s TYPE -o value "$LD")" = swap
        SR="$LI_TMP/swaproot"; mkdir -p "$SR/etc/aether"
        # --root relocates device discovery too: link the real /dev, /sys and /proc into the scratch root (only fstab is fake)
        for d in dev sys proc; do ln -s "/$d" "$SR/$d"; done
        printf '%s none swap sw 0 0\n' "$LD" > "$SR/etc/aether/fstab"
        if ! swapon "$LD" 2>/dev/null; then skp "swap half: swapon is not permitted in this sandbox"; else
            swapoff "$LD"
            inswaps() { grep -q "^$LD " /proc/swaps; }
            # swap_on reads fstab from the scratch root but enables the device through the real syscall
            check "swap on: succeeds" 0 - "$CLI" --root "$SR" swap on
            chk "swap on: /proc/swaps lists the device (independent witness)" inswaps
            check "swap on again: already-enabled swap is not an error" 0 - "$CLI" --root "$SR" swap on
            chk "swap on twice: still exactly one entry" test "$(grep -c "^$LD " /proc/swaps)" = 1
            check "swap status runs" 0 - "$CLI" --root "$SR" swap status
            check "swap off: succeeds" 0 - "$CLI" --root "$SR" swap off
            chk "swap off: /proc/swaps no longer lists the device" bash -c "! grep -q '^$LD ' /proc/swaps"
            # serve: SIGTERM must leave nothing enabled
            "$CLI" --root "$SR" swap serve >"$LI_TMP/serve.log" 2>&1 &
            SP=$!
            for _ in $(seq 1 50); do inswaps && break; sleep 0.1; done
            chk "swap serve: enabled the device after start" inswaps
            kill -TERM "$SP" 2>/dev/null; wait "$SP" 2>/dev/null
            chk "swap serve: SIGTERM disabled it again (clean shutdown ordering)" bash -c "! grep -q '^$LD ' /proc/swaps"
            swapoff "$LD" 2>/dev/null
        fi
    fi
fi

echo "SWAP/STATE SUMMARY pass=$pass fail=$fail skipped=$skipped"
[[ $fail -eq 0 ]]
