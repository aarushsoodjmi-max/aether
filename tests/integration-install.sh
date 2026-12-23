#!/bin/bash
# Integration test, Phase 1 (P1.7): the REAL `aether install` onto IMAGE FILES (loop devices attached by the installer itself), with the
# REAL host partition/mkfs tools (through the storage wrappers' gates) and the REAL pinned GRUB.
#   - dry run is the default and changes nothing (no image is created, no device touched)
#   - every refusal gate: missing/relative/odd target, no firmware, bad rootfs, no --confirm, wrong --confirm, existing image +
#     --create-size, existing partition table without --wipe-existing, a MOUNTED target, and (dry run only) the host's own root device
#     and active swap devices
#   - full installs (BIOS+UEFI, with and without a separate /home) verified by tools independent of Aether: sfdisk -d, blkid, dumpe2fs,
#     e2fsck -fn, od on the boot sector and BOOTX64.EFI, sha256 of the kernel copy, tree comparison of the copied rootfs, fstab UUIDs
#     versus blkid, bootloader.conf/grub.cfg content
#   - cleanup: no loop device left attached by the installer, no scratch directory left behind
# Safety: runs in `unshare -m`; every destructive command targets an image file this script created (the host's own devices are only ever
# named in DRY RUNS, which cannot change anything). Needs root, loop devices with partition nodes, `make all grub`, sfdisk, mke2fs, mkfs.fat,
# mkswap, blkid, dumpe2fs, e2fsck. Skips (77) whatever it lacks.
set -uo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
CLI="$PROJECT/build/bin/aether"; GRUBP="$PROJECT/build/grub/prefix"
# shellcheck source=lib/loopimg.sh
source "$PROJECT/tests/lib/loopimg.sh"

[[ -x "$CLI" ]] || { echo "SKIP: $CLI missing (make all)"; exit 77; }
li_need_root_loop
for t in sfdisk mke2fs mkfs.fat mkswap blkid dumpe2fs e2fsck od dd cp diff; do command -v "$t" >/dev/null || { echo "SKIP: host tool $t missing"; exit 77; }; done
[[ -x "$GRUBP/sbin/grub-install" && -d "$GRUBP/lib/grub/i386-pc" && -d "$GRUBP/lib/grub/x86_64-efi" ]] || { echo "SKIP: pinned GRUB (both platforms) not built: make grub"; exit 77; }
li_private_ns "$0" "$@"

pass=0; fail=0; skipped=0
ok()  { echo "PASS: $1"; pass=$((pass+1)); }
bad() { echo "FAIL: $1"; fail=$((fail+1)); }
skp() { echo "SKIPPED: $1"; skipped=$((skipped+1)); }
check() { local n=$1 rc=$2 pat=$3; shift 3; local o r; o="$("$@" 2>&1)"; r=$?
          if [[ $r -eq $rc ]] && { [[ $pat == - ]] || grep -qE -- "$pat" <<<"$o"; }; then ok "$n"; else bad "$n (rc=$r want $rc; out: ${o:0:400})"; fi; }
chk() { local n=$1; shift; if "$@"; then ok "$n"; else bad "$n"; fi; }

LI_TMP="$(mktemp -d /tmp/aether-iinst-XXXXXX)"; chmod 755 "$LI_TMP"
trap li_cleanup EXIT
RF="$LI_TMP/rootfs"
mkdir -p "$RF/usr/bin" "$RF/bin" "$RF/sbin" "$RF/etc/aether" "$RF/var/lib/aether" "$RF/home" "$RF/usr/share/aether/defaults/etc/aether"
cp "$CLI" "$RF/usr/bin/aether"; ln -s ../usr/bin/aether "$RF/bin/aether"
printf 'hello from the rootfs\n' > "$RF/etc/aether-release"; chmod 640 "$RF/etc/aether-release"
printf '#!/bin/sh\necho x\n' > "$RF/sbin/tool"; chmod 755 "$RF/sbin/tool"
printf 'tmpfs /tmp tmpfs rw,nosuid,nodev 0 0\n/dev/vdz1 /stale ext4 rw 0 2\n' > "$RF/etc/aether/fstab"
printf 'kernel image bytes' > "$LI_TMP/vmlinuz"; printf 'initramfs bytes' > "$LI_TMP/initramfs.img"
INST() { "$CLI" install "$@" --rootfs "$RF" --kernel "$LI_TMP/vmlinuz" --initramfs "$LI_TMP/initramfs.img"; }
export AETHER_GRUB_PREFIX="$GRUBP"

# --------------------------------------------------------------------------------------------- dry run and refusals
IMG="$LI_TMP/a.img"
check "dry run: prints the plan for a new image and succeeds" 0 "DRY RUN" INST "$IMG" --firmware both --create-size 1280M
chk "dry run: the image was NOT created" test ! -e "$IMG"
out="$(INST "$IMG" --firmware both --create-size 1280M 2>&1)"
chk "dry run: all four partitions are in the plan" bash -c 'for w in "BIOS boot" "EFI system" "Linux swap" "Linux root"; do grep -q "$w" <<<"$1" || exit 1; done' _ "$out"
check "gate: no target" 1 "no target" "$CLI" install --firmware bios --rootfs "$RF" --kernel "$LI_TMP/vmlinuz" --initramfs "$LI_TMP/initramfs.img"
check "gate: no firmware" 1 "firmware" INST "$IMG" --create-size 1280M
check "gate: a relative target path" 1 - INST relative.img --firmware bios --create-size 1280M
check "gate: a missing image without --create-size" 1 "create-size" INST "$IMG" --firmware bios
check "gate: a rootfs that is not an Aether root" 1 "does not look like" "$CLI" install "$IMG" --firmware bios --create-size 1280M --rootfs "$LI_TMP" --kernel "$LI_TMP/vmlinuz" --initramfs "$LI_TMP/initramfs.img"
check "gate: a missing kernel" 1 "kernel" "$CLI" install "$IMG" --firmware bios --create-size 1280M --rootfs "$RF" --kernel "$LI_TMP/none" --initramfs "$LI_TMP/initramfs.img"
check "gate: a disk too small for the layout" 1 "MiB" INST "$IMG" --firmware both --create-size 300M
check "gate: reserved parameter in --cmdline" 1 - INST "$IMG" --firmware bios --create-size 1280M --cmdline "quiet root=/dev/sda1"
check "gate: --execute without --confirm" 1 "confirm" INST "$IMG" --firmware bios --create-size 1280M --execute
check "gate: --confirm naming something else" 1 "exactly as named" INST "$IMG" --firmware bios --create-size 1280M --execute --confirm "$LI_TMP/other.img"
chk "gates: none of the refusals created the image" test ! -e "$IMG"
check "gate: --root is not supported" 1 "not supported" "$CLI" --root /tmp install "$IMG" --firmware bios

# the host's own devices: DRY RUNS only (they cannot change anything); the storage gates must speak even then
rootdev="$(findmnt -n -o SOURCE / 2>/dev/null)"
# On CI findmnt can report /dev/mapper/... (or a subvolume suffix); canonicalise to /dev/NAME so the CLI's
# target-name check does not reject it before the storage root/mounted gate can speak in a dry run.
if [[ "$rootdev" == /dev/* ]]; then rootdev="$(readlink -f -- "$rootdev" 2>/dev/null || printf '%s' "$rootdev")"; fi
if [[ "$rootdev" =~ ^/dev/[a-z][a-z0-9_-]{0,31}$ && -b "$rootdev" ]]; then
    check "gate (dry run only): the device holding the running root is refused" 1 "root|mounted" INST "$rootdev" --firmware bios
else skp "gate: the running root is not a plain /dev device here ($rootdev)"; fi
swapdev="$(awk 'NR>1 && $1 ~ /^\/dev\// {print $1; exit}' /proc/swaps)"
if [[ -n "$swapdev" ]]; then
    check "gate (dry run only): an active swap device is refused" 1 "swap" INST "$swapdev" --firmware bios
else skp "gate: no active swap device on this host to name"; fi

# ------------------------------------------------------------------------------------------------- full install #1
verify_install() {   # IMG NAME HOME(yes|no)
    local img="$1" n="$2" home="$3" L M ru eu su hu dump
    dump="$(sfdisk -d "$img" 2>&1)"
    chk "$n: sfdisk -d: a GPT" grep -q "label: gpt" <<<"$dump"
    chk "$n: sfdisk -d: bios_grub, ESP, swap and Linux partition types" bash -c "grep -qi '21686148-6449-6E6F-744E-656564454649' <<<'$dump' && grep -qi 'C12A7328-F81F-11D2-BA4B-00A0C93EC93B' <<<'$dump' && grep -qi '0657FD6D-A4AB-43C4-84E5-0933C84B4F4F' <<<'$dump' && grep -qi '0FC63DAF-8483-4772-8E79-3D69D8477DE4' <<<'$dump'"
    chk "$n: the installer left no loop device attached to the image" bash -c "[[ -z \"\$(losetup -j '$img' -n)\" ]]"
    chk "$n: the installer left no scratch directory behind" bash -c "! ls -d /tmp/aether-install-* 2>/dev/null | grep -q ."
    li_attach "$img"; L="$ATT"
    if [[ ! -e "${L}p4" ]]; then skp "$n: partition nodes unavailable here"; return; fi
    M="$LI_TMP/mnt-$n"; mkdir -p "$M"
    mount -o ro "${L}p4" "$M" 2>/dev/null || mount -o ro,noload "${L}p4" "$M" || { bad "$n: cannot mount the new root"; return; }
    ru="$(blkid -s UUID -o value "${L}p4")"; eu="$(blkid -s UUID -o value "${L}p2")"; su="$(blkid -s UUID -o value "${L}p3")"
    chk "$n: blkid: root is ext4, ESP is vfat, p3 is swap" bash -c "[[ \"\$(blkid -s TYPE -o value '${L}p4')\" == ext4 && \"\$(blkid -s TYPE -o value '${L}p2')\" == vfat && \"\$(blkid -s TYPE -o value '${L}p3')\" == swap ]]"
    chk "$n: fstab has the root UUID blkid reports" grep -q "^UUID=$ru / ext4 rw,noatime 0 1$" "$M/etc/aether/fstab"
    chk "$n: fstab has the ESP UUID blkid reports" grep -q "^UUID=$eu /boot/efi vfat noatime,nofail 0 2$" "$M/etc/aether/fstab"
    chk "$n: fstab has the swap UUID blkid reports" grep -q "^UUID=$su none swap sw 0 0$" "$M/etc/aether/fstab"
    chk "$n: fstab kept the rootfs's tmpfs line and dropped its stale block-device line" bash -c "grep -q '^tmpfs /tmp tmpfs' '$M/etc/aether/fstab' && ! grep -q vdz1 '$M/etc/aether/fstab'"
    if [[ "$home" == yes ]]; then
        hu="$(blkid -s UUID -o value "${L}p5")"
        chk "$n: separate /home: fstab has its UUID" grep -q "^UUID=$hu /home ext4 noatime 0 2$" "$M/etc/aether/fstab"
        chk "$n: separate /home: it is ext4" test "$(blkid -s TYPE -o value "${L}p5")" = ext4
    fi
    chk "$n: bootloader.conf names the new root by UUID" grep -q "^ROOT=UUID=$ru$" "$M/etc/aether/bootloader.conf"
    chk "$n: kernel copy is content-addressed and byte-identical" bash -c "f=\$(ls '$M'/boot/aether/vmlinuz-*); [[ \$(basename \$f) == vmlinuz-\$(sha256sum '$LI_TMP/vmlinuz' | cut -c1-12) ]] && cmp -s \$f '$LI_TMP/vmlinuz'"
    chk "$n: initramfs copy is byte-identical" bash -c "cmp -s \$(ls '$M'/boot/aether/initramfs-*.img) '$LI_TMP/initramfs.img'"
    chk "$n: grub.cfg finds the root by UUID and has all three non-previous entries" bash -c "grep -q 'fs-uuid --set=root $ru' '$M/boot/grub/grub.cfg' && grep -q -- '--id aether-rescue' '$M/boot/grub/grub.cfg' && grep -q -- '--id aether-readonly' '$M/boot/grub/grub.cfg'"
    chk "$n: the rootfs was copied (tool, release file, symlink, modes)" bash -c "[[ -x '$M/sbin/tool' && -L '$M/bin/aether' && \$(stat -c %a '$M/etc/aether-release') == 640 && \$(cat '$M/etc/aether-release') == 'hello from the rootfs' ]]"
    chk "$n: files are owned by root, not by whoever built the rootfs" bash -c "[[ \$(stat -c %u '$M/sbin/tool') -eq 0 ]]"
    chk "$n: tree comparison: nothing from the rootfs is missing (cmp of every regular file)" bash -c "cd '$RF' && find . -type f ! -path './etc/aether/fstab' | while read -r f; do cmp -s \"\$f\" '$M'/\"\$f\" || { echo differs: \$f; exit 1; }; done"
    chk "$n: BOOTX64.EFI is on the ESP" bash -c "mkdir -p '$M/boot/efi' && mount -o ro '${L}p2' '$M/boot/efi' && head -c2 '$M/boot/efi/EFI/BOOT/BOOTX64.EFI' | grep -q MZ"
    umount "$M/boot/efi" 2>/dev/null; umount "$M"
    chk "$n: dumpe2fs: root is a clean ext4 with the fstab UUID" bash -c "dumpe2fs -h '${L}p4' 2>/dev/null | grep -q 'Filesystem UUID: *$ru' && dumpe2fs -h '${L}p4' 2>/dev/null | grep -q 'Filesystem state: *clean'"
    chk "$n: e2fsck -fn finds nothing wrong" e2fsck -fn "${L}p4"
    chk "$n: boot sector signature 55aa and the bios_grub partition is not empty" bash -c "[[ \$(dd if='$L' bs=1 skip=510 count=2 2>/dev/null | od -An -tx1 | tr -d ' \n') == 55aa && -n \"\$(dd if='${L}p1' bs=512 count=1 2>/dev/null | od -An -tx1 | tr -d ' 0\n')\" ]]"
    losetup -d "$L" 2>/dev/null
}

check "install #1: BIOS+UEFI onto a new 1280M image (real mkfs, copy, grub-install x2, verification)" 0 "installed" INST "$IMG" --firmware both --create-size 1280M --swap 64M --esp 100M --serial ttyS0,115200 --cmdline "quiet" --execute --confirm "$IMG"
chk "install #1: the image exists" test -f "$IMG"
verify_install "$IMG" "install#1" no
chk "install #1: serial console and cmdline are in the configuration" bash -c "L=\$(losetup -f --show -P '$IMG'); sleep 0.2; for i in 1 2 3 4; do [[ -e \${L}p\$i ]] || { m=\$(cat /sys/class/block/\$(basename \$L)p\$i/dev 2>/dev/null) && mknod \${L}p\$i b \${m%:*} \${m#*:}; }; done; mkdir -p '$LI_TMP/m1' && mount -o ro \${L}p4 '$LI_TMP/m1' && grep -q '^CMDLINE=.*quiet' '$LI_TMP/m1/etc/aether/bootloader.conf' && grep -q 'console=ttyS0,115200' '$LI_TMP/m1/etc/aether/bootloader.conf'; r=\$?; umount '$LI_TMP/m1'; losetup -d \$L; exit \$r"

# the installed image is now an existing disk: running the same install again must be refused, and must not change a byte
before="$(sha256sum "$IMG" | cut -d' ' -f1)"
check "gate: installing over an image that already has a partition table is refused without --wipe-existing" 1 - INST "$IMG" --firmware both --execute --confirm "$IMG"
chk "gate: ... and the image is byte-identical afterwards" test "$(sha256sum "$IMG" | cut -d' ' -f1)" = "$before"
check "gate: --create-size on an existing image" 1 "already exists" INST "$IMG" --firmware both --create-size 1280M --execute --confirm "$IMG"

# a MOUNTED target: attach, mount, then try to install onto the loop device itself (DRY RUN first, then executed with every flag)
li_attach "$IMG"; ML="$ATT"
if [[ -e "${ML}p4" ]]; then
    mkdir -p "$LI_TMP/busy"
    before="$(sha256sum "$IMG" | cut -d' ' -f1)"      # taken with nothing mounted
    # A read-only mount still triggers the mounted-device gate, but cannot let ext4 write superblock bookkeeping
    # or lazily initialise metadata during the test, so any byte change would be from the refused installer.
    mount -o ro,noload "${ML}p4" "$LI_TMP/busy"
    check "gate: a target with a mounted partition is refused (dry run)" 1 "mounted|in use|busy" INST "$ML" --firmware both
    li_guard "$ML"
    check "gate: ... and refused again with --execute --confirm --wipe-existing" 1 "mounted|in use|busy" INST "$ML" --firmware both --execute --confirm "$ML" --wipe-existing
    umount "$LI_TMP/busy"
    chk "gate: ... and not a byte of the image changed" test "$(sha256sum "$IMG" | cut -d' ' -f1)" = "$before"
fi
losetup -d "$ML" 2>/dev/null

# ------------------------------------------------------------------------------------------------- full install #2 (/home)
IMG2="$LI_TMP/b.img"
check "install #2: BIOS+UEFI image with a separate /home" 0 "installed" INST "$IMG2" --firmware both --create-size 1280M --swap 64M --esp 100M --home 128M --execute --confirm "$IMG2"
verify_install "$IMG2" "install#2" yes

# install onto an EXISTING image with --wipe-existing (a blank image file is not 'existing data'; a partitioned one is)
IMG3="$LI_TMP/c.img"; truncate -s 1280M "$IMG3"
check "install #3: onto an existing blank image file (no --create-size needed)" 0 "installed" INST "$IMG3" --firmware uefi --swap 0 --esp 100M --execute --confirm "$IMG3"
chk "install #3: UEFI only: no bios_grub partition, no swap partition (two partitions)" bash -c "[[ \$(sfdisk -d '$IMG3' | grep -c 'start=') -eq 2 ]]"
check "install #3 again with --wipe-existing succeeds" 0 "installed" INST "$IMG3" --firmware uefi --swap 0 --esp 100M --execute --confirm "$IMG3" --wipe-existing

echo "INSTALL SUMMARY pass=$pass fail=$fail skipped=$skipped"
[[ $fail -eq 0 ]]
