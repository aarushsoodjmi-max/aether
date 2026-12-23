#!/bin/bash
# Phase 1 (P1.5-P1.8) under QEMU: install Aether onto an image with the REAL `aether install`, then boot THAT IMAGE through its own GRUB.
#   STEPS (env, default all): bios reboot rescue readonly fallback uefi
#   bios      BIOS boot of the installed image (GRUB from the MBR/bios_grub), disk root by UUID, persistence marker written, clean poweroff
#   reboot    boot again: the marker survived and init reports the previous shutdown as clean; host-side e2fsck of the image
#   rescue    default entry pre-set OFFLINE (no keystrokes): `aether boot default aether-rescue`; boots the rescue target
#   readonly  default entry aether-readonly: `/` is mounted read-only and a write fails
#   fallback  a second kernel is installed (so the first becomes aether-previous), the NEW kernel file is truncated, and GRUB's
#             `fallback` boots aether-previous
#   uefi      the same image under OVMF: GRUB from the ESP fallback path, disk root, marker survives
# Evidence is the kernel's own "Kernel command line:" and the entry echo "Aether: entry <id>" from grub.cfg, never our own bookkeeping.
# KERNEL_FLAVOR=standin for the Ubuntu stand-in kernel. Needs root, loop devices, qemu-system-x86_64, `make all grub disk-rootfs`.
# Skips (77) with a clear message for anything missing. Nothing here touches a host disk: every device is a loop device over an image
# file this script created, and the whole script runs in a private mount namespace.
set -uo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
CLI="$PROJECT/build/bin/aether"; GRUBP="$PROJECT/build/grub/prefix"
ROOTFS="${ROOTFS:-$PROJECT/build/rootfs-disk}"; INITRD="${INITRD:-$PROJECT/build/aether-initramfs.cpio.gz}"
STEPS="${STEPS:-bios reboot rescue readonly fallback uefi}"
# shellcheck source=lib/loopimg.sh
source "$PROJECT/tests/lib/loopimg.sh"

command -v qemu-system-x86_64 >/dev/null || { echo "SKIP: qemu-system-x86_64 not installed"; exit 77; }
li_need_root_loop
KERNEL="$("$PROJECT/tools/kernel-path.sh" --require)" || exit $?
echo "kernel: $("$PROJECT/tools/kernel-path.sh" --describe)"
[[ -x "$CLI" ]] || { echo "SKIP: $CLI missing (make all)"; exit 77; }
[[ -x "$GRUBP/sbin/grub-install" ]] || { echo "SKIP: pinned GRUB not built (make grub)"; exit 77; }
[[ -d "$ROOTFS/usr" ]] || { echo "SKIP: $ROOTFS missing (make disk-rootfs)"; exit 77; }
[[ -f "$INITRD" ]] || { echo "SKIP: $INITRD missing (make initramfs)"; exit 77; }
for t in sfdisk mke2fs mkfs.fat mkswap blkid e2fsck; do command -v "$t" >/dev/null || { echo "SKIP: host tool $t missing"; exit 77; }; done
li_private_ns "$0" "$@"
export AETHER_GRUB_PREFIX="$GRUBP"

fail=0; pass=0; skipped=0
declare -A DUMPED=()
STEP_LOG=""
ok()  { echo "PASS: $1"; pass=$((pass+1)); }
bad() { echo "FAIL: $1"; fail=$((fail+1)); }
skp() { echo "SKIPPED: $1"; skipped=$((skipped+1)); }
# li_cleanup removes $LI_TMP at exit, so surface the failing step's serial tail while it still exists.
# QEMU's -nographic log mixes SeaBIOS/GRUB ANSI cursor sequences with CR-only lines: normalise those before
# taking the last 60 lines, otherwise box-drawing/redraw noise crowds out the actual boot output.
dump_tail() { # LOG
    local log="${1:-}"
    [[ -n "$log" && "$log" == "$LI_TMP/"* && -f "$log" ]] || return 0
    [[ -n "${DUMPED[$log]:-}" ]] && return 0
    DUMPED[$log]=1
    echo "--- last 60 lines of $log ---" >&2
    sed -E 's/\x1b\[[0-9;?]*[A-Za-z]//g; s/\r/\n/g' -- "$log" | grep -v '^[[:space:]]*$' | tail -n 60 >&2
    echo "--- end of $log ---" >&2
}
chk()    { local n=$1; shift; if "$@"; then ok "$n"; else bad "$n"; dump_tail "$STEP_LOG"; fi; }
expect() { local log=$1 pat=$2 name=$3; if grep -qF -- "$pat" "$log"; then ok "$name"; else bad "$name (missing '$pat' in $log)"; dump_tail "$log"; fi; }
refuse() { local log=$1 pat=$2 name=$3; if grep -qxF -- "$pat" "$log"; then bad "$name (found '$pat' in $log)"; dump_tail "$log"; else ok "$name"; fi; }
want() { [[ " $STEPS " == *" $1 "* ]]; }

LI_TMP="$(mktemp -d /tmp/aether-qinst-XXXXXX)"; chmod 755 "$LI_TMP"
trap 'li_cleanup' EXIT
source "$PROJECT/tests/lib/serial_login.sh"
cp -a "$ROOTFS" "$LI_TMP/rootfs"; ROOTFS="$LI_TMP/rootfs"
printf '%s\n' "$ROOT_PASS" | "$CLI" --root "$ROOTFS" user passwd root --stdin >/dev/null || { echo "FAIL: cannot set the root password"; exit 1; }
IMG="$LI_TMP/aether.img"; M="$LI_TMP/m"; mkdir -p "$M"

wait_for() {  # LOG PATTERN SECONDS [QEMU_PID]
    local i
    for ((i = 0; i < $3 * 2; i++)); do
        grep -qF -- "$2" "$1" 2>/dev/null && return 0
        # A guest triple-fault / reboot makes QEMU -no-reboot exit; do not keep waiting in that case.
        if [[ -n "${4:-}" ]] && ! kill -0 "$4" 2>/dev/null; then
            echo "# QEMU exited before '$2' appeared" >&2
            return 1
        fi
        sleep 0.5
    done
    echo "# timed out after ${3}s waiting for '$2'" >&2
    return 1
}
# boot NAME FIRMWARE TIMEOUT CMD...  -> $LI_TMP/NAME.log ; commands are typed on the serial console once the system is ready, then poweroff
boot() {
    local name=$1 fw=$2 tmo=$3 log fifo qpid qrc i; shift 3
    log="$LI_TMP/$name.log"; fifo="$LI_TMP/$name.in"; : > "$log"; mkfifo "$fifo"
    STEP_LOG="$log"
    timeout $((tmo + 180)) env FIRMWARE="$fw" DISK="$IMG" MEM=512 "$PROJECT/tools/run-qemu-disk.sh" \
        <"$fifo" >"$log" 2>&1 &
    qpid=$!
    exec 3<>"$fifo"                 # O_RDWR so a QEMU startup failure cannot block the writer
    ( wait_for "$log" "Aether: all services started" "$tmo" "$qpid" || echo "# never became ready" >&2
      if kill -0 "$qpid" 2>/dev/null; then
          sleep 2
          # recovery entries give a shell without a login; give getty a moment and sign in only if it asks
          wait_serial "$log" "login:" 20 && serial_login "$log"
          for c in "$@"; do kill -0 "$qpid" 2>/dev/null || break; echo "$c"; sleep 1; done
          kill -0 "$qpid" 2>/dev/null || exit 0
          echo "poweroff"
          for ((i = 0; i < 30; i++)); do kill -0 "$qpid" 2>/dev/null || break; sleep 1; done
      fi ) >&3
    exec 3>&-
    wait "$qpid"; qrc=$?
    echo "# QEMU exit status: $qrc" >> "$log"
    rm -f "$fifo"
}
mount_img() { li_attach "$IMG"; mount "${ATT}p4" "$M" || { echo "cannot mount the image root"; exit 1; }; }
umount_img() { umount "$M"; losetup -d "$ATT"; }

# ------------------------------------------------------------------------------------------------------------------ install
echo "== install: aether install onto a new image (BIOS + UEFI)"
if ! "$CLI" install "$IMG" --firmware both --rootfs "$ROOTFS" --kernel "$KERNEL" --initramfs "$INITRD" --create-size 1536M --swap 64M \
        --serial ttyS0,115200 --cmdline "rootfstype=ext4 panic=1" --execute --confirm "$IMG" >"$LI_TMP/install.log" 2>&1; then
    dump_tail "$LI_TMP/install.log"; bad "aether install failed"; echo "SUMMARY pass=$pass fail=$fail skipped=$skipped"; exit 1
fi
ok "aether install completed"
sfdisk -d "$IMG" 2>/dev/null | grep -q 'label: gpt' && ok "installed image has a GPT (sfdisk -d)" || bad "no GPT on the installed image"

if want bios; then
    echo "== bios: boot the installed image under SeaBIOS"
    boot bios bios 300 "echo PERSIST_MARKER=\$((20+22)) > /var/lib/aether/persist-proof" "sync" "echo MARK:\$(cat /var/lib/aether/persist-proof)" "echo CMD:\$(cat /proc/cmdline)"
    expect "$LI_TMP/bios.log" "Aether: entry aether" "GRUB ran the default entry from the installed image (BIOS)"
    expect "$LI_TMP/bios.log" "aether.entry=aether" "kernel command line carries the entry id"
    expect "$LI_TMP/bios.log" "Aether: init: mounted root" "initramfs mounted the disk root"
    expect "$LI_TMP/bios.log" "MARK:PERSIST_MARKER=42" "persistence marker written to the disk root"
    expect "$LI_TMP/bios.log" "Aether: powering off" "clean poweroff"
    mount_img
    if [[ "$(cat "$M/var/lib/aether/persist-proof" 2>/dev/null)" == "PERSIST_MARKER=42" ]]; then ok "host: marker is on the disk after poweroff"; else bad "host: marker missing on disk"; fi
    [[ -e "$M/var/lib/aether/state/clean-shutdown" ]] && ok "host: clean-shutdown marker written by init" || bad "host: no clean-shutdown marker"
    umount_img
fi

if want reboot; then
    echo "== reboot: second boot of the same image"
    boot reboot bios 300 "echo MARK:\$(cat /var/lib/aether/persist-proof)" "aether state status"
    expect "$LI_TMP/reboot.log" "MARK:PERSIST_MARKER=42" "state persisted across a reboot"
    expect "$LI_TMP/reboot.log" "previous-shutdown=clean" "init reported the previous shutdown as clean"
    li_attach "$IMG"; e2fsck -fn "${ATT}p4" >"$LI_TMP/fsck.log" 2>&1 && ok "host e2fsck -fn: filesystem clean after two boots" || { tail -5 "$LI_TMP/fsck.log"; bad "host e2fsck found problems"; }
    losetup -d "$ATT"
fi

if want rescue; then
    echo "== rescue: default entry pre-set offline (no keystrokes)"
    mount_img
    "$CLI" --root "$M" boot default aether-rescue >"$LI_TMP/setdef.log" 2>&1 && ok "aether boot default aether-rescue (offline)" || { cat "$LI_TMP/setdef.log"; bad "could not set the default entry"; }
    grep -q 'set default="aether-rescue"' "$M/boot/grub/grub.cfg" && ok "grub.cfg now defaults to aether-rescue" || bad "grub.cfg default not updated"
    umount_img
    boot rescue bios 300 "echo CMD:\$(cat /proc/cmdline)"
    expect "$LI_TMP/rescue.log" "Aether: entry aether-rescue" "GRUB booted the rescue entry"
    expect "$LI_TMP/rescue.log" "aether.target=rescue" "kernel got aether.target=rescue"
    expect "$LI_TMP/rescue.log" "boot target rescue" "init started the rescue target"
fi

if want readonly; then
    echo "== readonly: read-only-root entry"
    mount_img; "$CLI" --root "$M" boot default aether-readonly >/dev/null 2>&1 || bad "could not set default aether-readonly"; umount_img
    boot readonly bios 300 "touch /ro-probe 2>/dev/null && echo RWRESULT=writable || echo RWRESULT=denied" "grep ' / ' /proc/mounts"
    expect "$LI_TMP/readonly.log" "Aether: entry aether-readonly" "GRUB booted the read-only entry"
    expect "$LI_TMP/readonly.log" "RWRESULT=denied" "a write to / is refused"
    refuse "$LI_TMP/readonly.log" "RWRESULT=writable" "no write to / succeeded"
fi

if want fallback; then
    echo "== fallback: broken newest kernel -> previous kernel"
    mount_img
    cp "$KERNEL" "$LI_TMP/kernel2"; head -c 4096 /dev/zero >> "$LI_TMP/kernel2"
    "$CLI" --root "$M" boot default aether >/dev/null 2>&1
    if "$CLI" --root "$M" boot update-kernel "$LI_TMP/kernel2" "$INITRD" >"$LI_TMP/upd.log" 2>&1; then
        ok "update-kernel installed a second kernel (the first is now aether-previous)"
        new="$(ls -t "$M"/boot/aether/vmlinuz-* | head -1)"
        grep -q '^set fallback="1"$' "$M/boot/grub/grub.cfg" && ok "grub.cfg falls back to the previous entry's numeric index" || bad "no numeric fallback line in grub.cfg"
        : > "$new"      # the newest kernel is now empty: GRUB's linux command fails and falls back
        umount_img
        boot fallback bios 360 "echo CMD:\$(cat /proc/cmdline)"
        expect "$LI_TMP/fallback.log" "Aether: entry aether-previous" "GRUB fell back to aether-previous"
        expect "$LI_TMP/fallback.log" "aether.entry=aether-previous" "kernel command line shows the previous entry"
    else cat "$LI_TMP/upd.log"; bad "update-kernel failed"; umount_img; fi
fi

if want uefi; then
    echo "== uefi: the installed image under OVMF"
    OV="$PROJECT/build/hosttools/root/usr/share/OVMF/OVMF_CODE_4M.fd"
    if [[ ! -f "$OV" ]]; then skp "uefi: OVMF missing at $OV (tools/setup-test-env.sh)"; else
        mount_img; "$CLI" --root "$M" boot default aether >/dev/null 2>&1; umount_img
        boot uefi uefi 480 "echo MARK:\$(cat /var/lib/aether/persist-proof)" "echo EFI:\$(ls /sys/firmware/efi >/dev/null 2>&1 && echo yes || echo no)"
        expect "$LI_TMP/uefi.log" "Aether: entry aether" "GRUB ran from the ESP under OVMF"
        expect "$LI_TMP/uefi.log" "Aether: init: mounted root" "disk root mounted after a UEFI boot"
        expect "$LI_TMP/uefi.log" "MARK:PERSIST_MARKER=42" "state persisted into the UEFI boot"
        expect "$LI_TMP/uefi.log" "EFI:yes" "the guest kernel really booted via EFI"
    fi
fi

echo "QEMU INSTALL SUMMARY pass=$pass fail=$fail skipped=$skipped  (logs: $LI_TMP, removed on exit)"
[[ $fail -eq 0 ]]
