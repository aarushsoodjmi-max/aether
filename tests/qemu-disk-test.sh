#!/bin/bash
# Phase 1 P1.2/P1.8: boot from initramfs, switch_root to a persistent ext4 disk,
# then reboot and confirm state persists on the disk image.
# Exits 77 (skip) when QEMU or a kernel is missing.
set -uo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
export PATH="$PROJECT/build/hosttools/bin:$PATH"
INITRD="${INITRD:-$PROJECT/build/aether-initramfs.cpio.gz}"
DISK_SRC="${DISK:-$PROJECT/build/aether-disk.img}"
command -v qemu-system-x86_64 >/dev/null || { echo "SKIP: qemu-system-x86_64 not installed"; exit 77; }
KERNEL="$("$PROJECT/tools/kernel-path.sh" --require)" || exit $?     # own kernel by default; KERNEL_FLAVOR=standin / KERNEL=... to override
echo "kernel: $("$PROJECT/tools/kernel-path.sh" --describe)"
[[ -f "$INITRD" ]] || { echo "FAIL: no initramfs at $INITRD"; exit 1; }
[[ -f "$DISK_SRC" ]] || { echo "FAIL: no disk image at $DISK_SRC (run make disk-image)"; exit 1; }

TMP="$(mktemp -d /tmp/aether-qemu-disk-XXXXXX)"
DISK="$TMP/disk.img"
cp "$DISK_SRC" "$DISK"
LOG1="$TMP/boot1.log"
LOG2="$TMP/boot2.log"
trap 'rm -rf -- "$TMP"' EXIT

# Boot a private copy of the disk rootfs that has a root password, so the shell commands below can sign in (needs root).
source "$PROJECT/tests/lib/serial_login.sh"
cp -a "$PROJECT/build/rootfs-disk" "$TMP/rootfs"
printf '%s\n' "$ROOT_PASS" | "$PROJECT/build/bin/aether" --root "$TMP/rootfs" user passwd root --stdin >/dev/null || { echo "FAIL: cannot set the root password"; exit 1; }
ROOT="$TMP/rootfs" DISK="$DISK" "$PROJECT/tools/mk-disk-image.sh" >/dev/null || { echo "FAIL: disk image build"; exit 1; }

fail=0
expect() { local log="$1" pat="$2" name="$3"; grep -qF "$pat" "$log" && echo "PASS: $name" || { echo "FAIL: $name (missing '$pat')"; fail=1; }; }

# Boot 1: handoff to disk root, write persistence marker, power off.
( serial_login "$LOG1"
  echo "echo PERSIST_MARKER=phase1 > /var/lib/aether/persist-proof"
  echo "sync"
  echo "cat /var/lib/aether/persist-proof"
  echo "mount | grep ' / ' || echo ROOT_MOUNT_UNKNOWN"
  echo "echo M:rootgate; aether storage partition /dev/vda --esp 100M --execute --confirm /dev/vda --wipe-existing; echo ROOTGATE_RC=\$?"
  echo "echo M:rootgate2; aether storage mkfs ext4 /dev/vda --execute --confirm /dev/vda --wipe-existing; echo ROOTGATE2_RC=\$?"
  echo "poweroff"
  sleep 20 ) |
    timeout 220 env KERNEL="$KERNEL" INITRD="$INITRD" DISK="$DISK" EXTRA="root=/dev/vda rootfstype=ext4"         "$PROJECT/tools/run-qemu.sh" >"$LOG1" 2>&1 || true

expect "$LOG1" "Aether: init: mounted root" "initramfs mounted the persistent root"
expect "$LOG1" "AETHER OS" "disk system booted (Aether banner)"
expect "$LOG1" "Aether: all services started" "disk system reached ready state"
expect "$LOG1" "PERSIST_MARKER=phase1" "marker written on disk root"
expect "$LOG1" "Aether: powering off" "boot 1 powered off cleanly"
# Phase 1 P1.3/P1.4 additions: the root device gate on a REAL disk-root system, and init's orderly root remount at poweroff.
expect "$LOG1" "holds the root filesystem" "storage gate: partitioning the root disk is refused (real /dev/root mount)"
expect "$LOG1" "ROOTGATE_RC=1" "storage gate: refusal exits 1 even with execute + confirm + wipe-existing"
expect "$LOG1" "ROOTGATE2_RC=1" "storage gate: mkfs on the root disk refused too"
expect "$LOG1" "Aether: root filesystem remounted read-only" "init remounted the disk root read-only at poweroff"
if command -v dumpe2fs >/dev/null; then
    # 'Filesystem state: clean' stays set while a journaled ext4 is mounted; the reliable sign of an orderly unmount is that the
    # needs_recovery feature flag is gone.
    dumpe2fs -h "$DISK" 2>&1 | grep -q 'Filesystem features:.*needs_recovery' && { echo "FAIL: disk root still needs journal recovery after poweroff (not unmounted cleanly)"; fail=1; } || echo "PASS: host dumpe2fs: the disk root has no needs_recovery flag after poweroff (unmounted cleanly)"
fi

# Boot 2: same disk, marker must persist.
( serial_login "$LOG2"
  echo "cat /var/lib/aether/persist-proof"
  echo "poweroff"
  sleep 20 ) |
    timeout 220 env KERNEL="$KERNEL" INITRD="$INITRD" DISK="$DISK" EXTRA="root=/dev/vda rootfstype=ext4"         "$PROJECT/tools/run-qemu.sh" >"$LOG2" 2>&1 || true

expect "$LOG2" "Aether: init: mounted root" "boot 2 mounted persistent root"
expect "$LOG2" "PERSIST_MARKER=phase1" "marker persisted across reboot"
expect "$LOG2" "Aether: powering off" "boot 2 powered off cleanly"

if [[ $fail -ne 0 ]]; then
    echo "--- boot1 tail ---"; tail -n 40 "$LOG1"
    echo "--- boot2 tail ---"; tail -n 40 "$LOG2"
    exit 1
fi
echo "qemu-disk-test: PASS"
