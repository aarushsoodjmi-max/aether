#!/usr/bin/env bash
# Interactive QEMU launcher for the supported Aether user-session image.
set -euo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$PROJECT"

usage() {
    cat <<'HELP'
aqemu                 boot the supported Aether desktop (greeter + user session)
aqemu text            boot the serial/text image
aqemu rebuild        rebuild the graphical user-session image, then boot it
aqemu usb             boot the desktop with a disposable 64 MiB USB storage image
aqemu help           show this help

The graphical image is separate from the legacy root-desktop test image.
The first graphical build asks for a username and password. The password is
stored only as the image's Argon2id hash; it is not saved in the shell.
HELP
}

ensure_kernel() {
    if ! tools/kernel-path.sh --require >/dev/null 2>&1; then
        echo "aqemu: building Aether's own kernel..."
        make kernel
    fi
}

build_user_image() {
    local user pass confirm image="$PROJECT/build/aether-gui-user-initramfs.cpio.gz"
    read -rp "Aether username [aarush]: " user
    user="${user:-aarush}"
    [[ "$user" =~ ^[a-z_][a-z0-9_-]{0,31}$ ]] || { echo "Invalid username." >&2; return 2; }
    read -rsp "Password for $user (minimum 8 characters): " pass; echo
    [[ ${#pass} -ge 8 ]] || { unset pass; echo "Password must be at least 8 characters." >&2; return 2; }
    read -rsp "Confirm password: " confirm; echo
    [[ "$pass" == "$confirm" ]] || { unset pass confirm; echo "Passwords do not match." >&2; return 2; }
    echo "aqemu: building the non-root desktop image (this may take a while)..."
    export AETHER_FIRST_USER="$user" AETHER_FIRST_USER_PASSWORD="$pass" GUI_DM_IMAGE="$image"
    if ! sudo --preserve-env=AETHER_FIRST_USER,AETHER_FIRST_USER_PASSWORD,GUI_DM_IMAGE make gui-dm-initramfs; then
        unset AETHER_FIRST_USER AETHER_FIRST_USER_PASSWORD GUI_DM_IMAGE pass confirm
        return 1
    fi
    unset AETHER_FIRST_USER AETHER_FIRST_USER_PASSWORD GUI_DM_IMAGE pass confirm
    # The image build needs root for account creation; return generated build files to the developer.
    sudo chown -R "$(id -u):$(id -g)" "$PROJECT/build"
    [[ ! -d "$PROJECT/dl" ]] || sudo chown -R "$(id -u):$(id -g)" "$PROJECT/dl"
    printf 'aqemu: graphical image ready for user %s\n' "$user"
}

mode="${1:-gui}"
rebuild=0
if [[ "$mode" == rebuild ]]; then mode=gui; rebuild=1; shift
elif [[ "$mode" == gui && "${2:-}" == rebuild ]]; then rebuild=1; shift 2
elif [[ "$mode" == text && "${2:-}" == rebuild ]]; then rebuild=1; shift 2
else [[ $# -gt 0 ]] && shift || true
fi
[[ $# -eq 0 ]] || { echo "aqemu: unexpected extra arguments" >&2; usage; exit 2; }

case "$mode" in
    help|-h|--help) usage; exit 0 ;;
    text|serial)
        ensure_kernel
        [[ -f build/aether-initramfs.cpio.gz && "$rebuild" == 0 ]] || make initramfs
        exec tools/run-qemu.sh
        ;;
    gui|desktop|usb)
        ensure_kernel
        image="$PROJECT/build/aether-gui-user-initramfs.cpio.gz"
        if [[ "$rebuild" == 1 || ! -f "$image" ]] || find src config tools Makefile -type f -newer "$image" -print -quit 2>/dev/null | grep -q .; then
            build_user_image
        fi
        if [[ "$mode" == usb ]]; then
            usb="$PROJECT/build/aether-qemu-usb.img"
            command -v mkfs.fat >/dev/null || { echo "aqemu usb: install dosfstools (Arch: sudo pacman -S --needed dosfstools)" >&2; exit 1; }
            if [[ ! -f "$usb" ]]; then
                truncate -s 64M "$usb"
                mkfs.fat -n AETHERUSB "$usb" >/dev/null
            fi
            echo "aqemu: attaching $usb as removable USB storage"
            AUDIO=1 USB_DISK="$usb" INITRD="$image" exec tools/run-qemu-gui.sh
        else
            echo "aqemu: booting Aether display manager and authenticated user desktop"
            AUDIO=1 INITRD="$image" exec tools/run-qemu-gui.sh
        fi
        ;;
    *) echo "aqemu: unknown mode '$mode' (try aqemu help)" >&2; exit 2 ;;
esac
