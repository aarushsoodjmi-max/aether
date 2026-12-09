#!/bin/bash
# Boot Aether in QEMU (serial console on this terminal; Ctrl-A X quits).
#   KERNEL=build/kernel/bzImage  INITRD=build/aether-initramfs.cpio.gz
#   MEM=256  EXTRA="extra kernel args"
#   INIT=aether (default)  the native C init, /init
#   INIT=legacy            the preserved shell-script prototype, /init.legacy
set -euo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
KERNEL="${KERNEL:-$PROJECT/build/kernel/bzImage}"
INITRD="${INITRD:-$PROJECT/build/aether-initramfs.cpio.gz}"

command -v qemu-system-x86_64 >/dev/null || { echo "qemu-system-x86_64 not found" >&2; exit 1; }
[[ -f "$KERNEL" ]] || { echo "kernel not found: $KERNEL (run 'make kernel' or set KERNEL=)" >&2; exit 1; }
[[ -f "$INITRD" ]] || { echo "initramfs not found: $INITRD (run 'make initramfs')" >&2; exit 1; }

case "${INIT:-aether}" in
    aether) RDINIT=/init ;;
    legacy) RDINIT=/init.legacy ;;
    *) echo "INIT must be 'aether' or 'legacy' (got '${INIT}')" >&2; exit 1 ;;
esac

accel=()
[[ -r /dev/kvm && -w /dev/kvm ]] && accel=(-enable-kvm -cpu host)

disk_args=()
if [[ -n "${DISK:-}" ]]; then
    [[ -f "$DISK" ]] || { echo "disk image not found: $DISK" >&2; exit 1; }
    disk_args=(-drive "file=$DISK,format=raw,if=virtio")
fi

exec qemu-system-x86_64 "${accel[@]}" -m "${MEM:-256}" -nographic -no-reboot \
    -kernel "$KERNEL" -initrd "$INITRD" \
    "${disk_args[@]}" \
    -append "console=ttyS0 rdinit=$RDINIT panic=1 ${EXTRA:-}"
