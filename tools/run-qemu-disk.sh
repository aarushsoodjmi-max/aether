#!/bin/bash
# Boot an INSTALLED Aether disk image through its own bootloader (no -kernel/-initrd): the firmware loads GRUB from the image.
#   DISK=path.img            required (raw image made by `aether install`)
#   FIRMWARE=bios|uefi       default bios (SeaBIOS); uefi uses OVMF pflash from build/hosttools/root/usr/share/OVMF (pinned test-env)
#   OVMF_DIR=dir             override the OVMF directory (needs OVMF_CODE_4M.fd and OVMF_VARS_4M.fd)
#   VARS=path                writable copy of OVMF_VARS used for UEFI (default: a temp copy removed on exit)
#   MEM=512
# Serial console on stdio, -no-reboot (a guest reboot ends QEMU), TCG unless /dev/kvm is usable.
set -euo pipefail
PROJECT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
: "${DISK:?DISK=image required}"
[[ -f "$DISK" ]] || { echo "disk image not found: $DISK" >&2; exit 1; }
command -v qemu-system-x86_64 >/dev/null || { echo "qemu-system-x86_64 not found" >&2; exit 1; }

accel=()
[[ -r /dev/kvm && -w /dev/kvm ]] && accel=(-enable-kvm -cpu host)

fw_args=()
case "${FIRMWARE:-bios}" in
    bios) ;;
    uefi)
        dir="${OVMF_DIR:-$PROJECT/build/hosttools/root/usr/share/OVMF}"
        [[ -f "$dir/OVMF_CODE_4M.fd" && -f "$dir/OVMF_VARS_4M.fd" ]] || { echo "OVMF not found in $dir (tools/setup-test-env.sh)" >&2; exit 1; }
        vars="${VARS:-}"
        if [[ -z "$vars" ]]; then
            vars="$(mktemp /tmp/aether-ovmf-vars-XXXXXX)"
            trap 'rm -f -- "$vars"' EXIT
            cp "$dir/OVMF_VARS_4M.fd" "$vars"
        fi
        fw_args=(-machine q35 -drive "if=pflash,format=raw,unit=0,readonly=on,file=$dir/OVMF_CODE_4M.fd" -drive "if=pflash,format=raw,unit=1,file=$vars")
        ;;
    *) echo "FIRMWARE must be bios or uefi" >&2; exit 1 ;;
esac

qemu-system-x86_64 "${accel[@]}" "${fw_args[@]}" -m "${MEM:-512}" -nographic -no-reboot \
    -drive "file=$DISK,format=raw,if=virtio"
