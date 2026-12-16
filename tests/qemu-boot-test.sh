#!/bin/bash
# End-to-end boot test: use the documented rescue target because ordinary
# serial login now requires credentials. Verify the rescue boot and clean
# shutdown without adding a test password or bypassing authentication.
set -uo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
INITRD="${INITRD:-$PROJECT/build/aether-initramfs.cpio.gz}"
command -v qemu-system-x86_64 >/dev/null || { echo "SKIP: qemu-system-x86_64 not installed"; exit 77; }
KERNEL="$("$PROJECT/tools/kernel-path.sh" --require)" || exit $?     # own kernel by default; KERNEL_FLAVOR=standin / KERNEL=... to override
echo "kernel: $("$PROJECT/tools/kernel-path.sh" --describe)"
[[ -f "$INITRD" ]] || { echo "FAIL: no initramfs at $INITRD"; exit 1; }

LOG="$(mktemp /tmp/aether-qemu-XXXXXX.log)"
trap 'rm -f "$LOG"' EXIT
( sleep 25; echo "poweroff"; sleep 20 ) |
    EXTRA="aether.target=rescue" timeout 90 "$PROJECT/tools/run-qemu.sh" >"$LOG" 2>&1
rc=$?
fail=0
for pat in "AETHER OS" "Aether: boot target: rescue" "Aether: boot target rescue: starting recovery shell" \
           "Aether: powering off"; do
    grep -qF "$pat" "$LOG" && echo "PASS: saw '$pat'" || { echo "FAIL: missing '$pat'"; fail=1; }
done
[[ $rc -ne 124 ]] && echo "PASS: QEMU exited after poweroff" || { echo "FAIL: timed out"; fail=1; }
[[ $fail -eq 0 ]] || tail -n 40 "$LOG"
exit $fail
