#!/bin/bash
# Boot Aether in QEMU (serial console on this terminal; Ctrl-A X quits).
#   Kernel: Aether's own kernel (build/kernel/bzImage, from `make kernel`) by default.
#     KERNEL_FLAVOR=standin  boot the pinned Ubuntu stand-in instead (build/kernel/standin/bzImage)
#     KERNEL=/path/to/bzImage  boot an explicit kernel
#   INITRD=build/aether-initramfs.cpio.gz
#   MEM=256  EXTRA="extra kernel args"   DISK=root-or-first.img  DISK2=second.img  DISK3=third.img  (virtio disks vda, vdb, vdc)
#   INIT=aether (default)  the native C init, /init
#   INIT=legacy            the preserved shell-script prototype, /init.legacy
#   NET=1                  attach a QEMU user-mode network and virtio-net-pci NIC
set -euo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
KERNEL="$("$PROJECT/tools/kernel-path.sh")" || exit 2
INITRD="${INITRD:-$PROJECT/build/aether-initramfs.cpio.gz}"

command -v qemu-system-x86_64 >/dev/null || { echo "qemu-system-x86_64 not found" >&2; exit 1; }
[[ -f "$KERNEL" ]] || { "$PROJECT/tools/kernel-path.sh" --require >/dev/null || true; echo "kernel not found: $KERNEL" >&2; exit 1; }
echo "run-qemu: kernel $("$PROJECT/tools/kernel-path.sh" --describe)" >&2
[[ -f "$INITRD" ]] || { echo "initramfs not found: $INITRD (run 'make initramfs')" >&2; exit 1; }

case "${INIT:-aether}" in
    aether) RDINIT=/init ;;
    legacy) RDINIT=/init.legacy ;;
    *) echo "INIT must be 'aether' or 'legacy' (got '${INIT}')" >&2; exit 1 ;;
esac

accel=()
[[ -r /dev/kvm && -w /dev/kvm ]] && accel=(-enable-kvm -cpu host)

net_args=()
if [[ "${NET:-0}" == "1" ]]; then
    net_args=(-netdev user,id=aether-net0 -device virtio-net-pci,netdev=aether-net0)
elif [[ "${NET:-0}" != "0" ]]; then
    echo "NET must be 0 or 1 (got '${NET}')" >&2
    exit 2
fi

disk_args=()
if [[ -n "${DISK:-}" ]]; then
    [[ -f "$DISK" ]] || { echo "disk image not found: $DISK" >&2; exit 1; }
    disk_args=(-drive "file=$DISK,format=raw,if=virtio")
fi

# DISK2 / DISK3: further raw images as virtio disks (vdb, vdc), e.g. for storage tests.
for extra in "${DISK2:-}" "${DISK3:-}"; do
    [[ -z "$extra" ]] && continue
    [[ -f "$extra" ]] || { echo "disk image not found: $extra" >&2; exit 1; }
    disk_args+=(-drive "file=$extra,format=raw,if=virtio")
done

exec qemu-system-x86_64 "${accel[@]}" -m "${MEM:-256}" -nographic -no-reboot \
    -kernel "$KERNEL" -initrd "$INITRD" \
    "${disk_args[@]}" "${net_args[@]}" \
    -append "console=ttyS0 rdinit=$RDINIT panic=1 ${EXTRA:-}"
