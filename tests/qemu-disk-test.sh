#!/bin/bash
# Phase 1 P1.2/P1.8: boot from initramfs, switch_root to a persistent ext4 disk,
# then reboot and confirm state persists on the disk image.
# Exits 77 (skip) when QEMU or a kernel is missing.
set -uo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
export PATH="$PROJECT/build/hosttools/bin:$PATH"
KERNEL="${KERNEL:-$PROJECT/build/kernel/bzImage}"
INITRD="${INITRD:-$PROJECT/build/aether-initramfs.cpio.gz}"
DISK_SRC="${DISK:-$PROJECT/build/aether-disk.img}"
command -v qemu-system-x86_64 >/dev/null || { echo "SKIP: qemu-system-x86_64 not installed"; exit 77; }
[[ -f "$KERNEL" ]] || { echo "SKIP: no kernel at $KERNEL"; exit 77; }
[[ -f "$INITRD" ]] || { echo "FAIL: no initramfs at $INITRD"; exit 1; }
[[ -f "$DISK_SRC" ]] || { echo "FAIL: no disk image at $DISK_SRC (run make disk-image)"; exit 1; }

TMP="$(mktemp -d /tmp/aether-qemu-disk-XXXXXX)"
DISK="$TMP/disk.img"
cp "$DISK_SRC" "$DISK"
LOG1="$TMP/boot1.log"
LOG2="$TMP/boot2.log"
trap 'rm -rf -- "$TMP"' EXIT

fail=0
expect() { local log="$1" pat="$2" name="$3"; grep -qF "$pat" "$log" && echo "PASS: $name" || { echo "FAIL: $name (missing '$pat')"; fail=1; }; }

# Boot 1: handoff to disk root, write persistence marker, power off.
( sleep 18
  echo "echo PERSIST_MARKER=phase1 > /var/lib/aether/persist-proof"
  echo "sync"
  echo "cat /var/lib/aether/persist-proof"
  echo "mount | grep ' / ' || echo ROOT_MOUNT_UNKNOWN"
  echo "poweroff"
  sleep 20 ) |
    timeout 120 env KERNEL="$KERNEL" INITRD="$INITRD" DISK="$DISK" EXTRA="root=/dev/vda rootfstype=ext4"         "$PROJECT/tools/run-qemu.sh" >"$LOG1" 2>&1 || true

expect "$LOG1" "Aether: init: mounted root" "initramfs mounted the persistent root"
expect "$LOG1" "AETHER OS" "disk system booted (Aether banner)"
expect "$LOG1" "Aether: all services started" "disk system reached ready state"
expect "$LOG1" "PERSIST_MARKER=phase1" "marker written on disk root"
expect "$LOG1" "Aether: powering off" "boot 1 powered off cleanly"

# Boot 2: same disk, marker must persist.
( sleep 18
  echo "cat /var/lib/aether/persist-proof"
  echo "poweroff"
  sleep 20 ) |
    timeout 120 env KERNEL="$KERNEL" INITRD="$INITRD" DISK="$DISK" EXTRA="root=/dev/vda rootfstype=ext4"         "$PROJECT/tools/run-qemu.sh" >"$LOG2" 2>&1 || true

expect "$LOG2" "Aether: init: mounted root" "boot 2 mounted persistent root"
expect "$LOG2" "PERSIST_MARKER=phase1" "marker persisted across reboot"
expect "$LOG2" "Aether: powering off" "boot 2 powered off cleanly"

if [[ $fail -ne 0 ]]; then
    echo "--- boot1 tail ---"; tail -n 40 "$LOG1"
    echo "--- boot2 tail ---"; tail -n 40 "$LOG2"
    exit 1
fi
echo "qemu-disk-test: PASS"
