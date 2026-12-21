#!/bin/bash
# Boot the Aether desktop in a QEMU window with a mouse that follows your real pointer.
#   POINTER=tablet (default; absolute usb-tablet: no grab, the guest pointer is exactly where your pointer is)
#           ps2    (relative PS/2 mouse: click the window to grab, Ctrl+Alt+G to release)
#           virtio (absolute virtio-tablet)
#   DISPLAY_BACKEND=gtk|sdl|vnc=:0 (default gtk)   MEM=512   INITRD=...
#   AUDIO=1 adds an emulated Intel HDA card (null host backend); USB_DISK=/path/to/raw.img attaches removable USB storage.
#   Kernel: Aether's own (the output of make kernel) by default; KERNEL_FLAVOR=standin or KERNEL=/path to override (tools/kernel-path.sh).
set -euo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
KERNEL="$("$PROJECT/tools/kernel-path.sh")" || exit 2
INITRD="${INITRD:-$PROJECT/build/aether-gui-initramfs.cpio.gz}"
QEMU="${QEMU:-$(command -v qemu-system-x86_64 || echo "$PROJECT/build/hosttools/bin/qemu-system-x86_64")}"
[[ -x "$QEMU" ]] || { echo "qemu-system-x86_64 not found (tools/setup-test-env.sh installs a project-local one)" >&2; exit 1; }
[[ -f "$KERNEL" ]] || { "$PROJECT/tools/kernel-path.sh" --require >/dev/null || true; exit 1; }
[[ -f "$INITRD" ]] || { echo "need $INITRD (make gui-initramfs)" >&2; exit 1; }
ptr=()
case "${POINTER:-tablet}" in
    tablet) ptr=(-usb -device usb-tablet) ;;
    virtio) ptr=(-device virtio-tablet-pci) ;;
    ps2) ptr=() ;;
    *) echo "POINTER must be tablet, virtio or ps2" >&2; exit 1 ;;
esac
accel=(); [[ -r /dev/kvm && -w /dev/kvm ]] && accel=(-enable-kvm -cpu host)
audio=()
if [[ "${AUDIO:-0}" == 1 ]]; then
    audio=(-audiodev none,id=aether-audio -device intel-hda -device hda-duplex,audiodev=aether-audio)
fi
usb_disk=()
if [[ -n "${USB_DISK:-}" ]]; then
    [[ -f "$USB_DISK" ]] || { echo "USB_DISK does not exist: $USB_DISK" >&2; exit 1; }
    # -usb is already present for the default tablet; add it for PS/2/virtio too.
    [[ "${POINTER:-tablet}" == tablet ]] || usb_disk+=(-usb)
    usb_disk+=(-drive "if=none,id=aether-usb,format=raw,file=$USB_DISK" -device usb-storage,drive=aether-usb)
fi
exec "$QEMU" "${accel[@]}" -m "${MEM:-512}" -vga std -display "${DISPLAY_BACKEND:-gtk}" "${ptr[@]}" "${audio[@]}" "${usb_disk[@]}" -serial stdio -no-reboot \
    -kernel "$KERNEL" -initrd "$INITRD" -append "console=ttyS0 rdinit=/init panic=1 ${EXTRA:-}"
