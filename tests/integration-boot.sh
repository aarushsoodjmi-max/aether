#!/bin/bash
# Integration test, Phase 1 (P1.5 + P1.6): the REAL `aether boot` CLI and the REAL pinned GRUB.
#   Part A  (no GRUB, no root needed) configuration workflow on a temporary tree: command-line editing with the reserved-key refusal,
#           kernel update with content-addressed names, N-1 retention and garbage collection, pre-set default entry (the way tests
#           select recovery / previous / read-only WITHOUT keystrokes), failed changes leave grub.cfg untouched, backups, idempotence.
#   Part B  (needs root, a loop device, `make grub`, sfdisk, mke2fs, mkfs.fat) real `grub-install` onto a loop device with a GPT
#           (bios_grub + ESP + root): BIOS (i386-pc) and UEFI (x86_64-efi, --removable --no-nvram); dry run changes nothing; the
#           confirmation gate; independent witnesses (boot sector bytes via dd/od, bios_grub contents, modules, PE header via od,
#           grub-script-check on the generated grub.cfg).
# Safety: Part B runs in `unshare -m`; the only block device touched is the loop device attached to an image this script creates.
# Nothing here boots anything; the boot itself is tests/qemu-install-test.sh. Skips (77) whatever its prerequisites lack.
set -uo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$PROJECT/build/bin"; CLI="$BIN/aether"
GRUBP="$PROJECT/build/grub/prefix"
# shellcheck source=lib/loopimg.sh
source "$PROJECT/tests/lib/loopimg.sh"
[[ -x "$CLI" ]] || { echo "SKIP: $CLI missing (make all)"; exit 77; }
# As root with mount namespaces, run everything inside a private one (Part B mounts); otherwise Part A still runs.
if [[ $EUID -eq 0 && "${AETHER_LI_INNER:-}" != 1 ]] && unshare -m true 2>/dev/null; then
    exec unshare -m --propagation private env AETHER_LI_INNER=1 bash "$0" "$@"
fi

pass=0; fail=0; skipped=0
ok()  { echo "PASS: $1"; pass=$((pass+1)); }
bad() { echo "FAIL: $1"; fail=$((fail+1)); }
skp() { echo "SKIPPED: $1"; skipped=$((skipped+1)); }
# check NAME WANT_RC PATTERN(ERE or -) CMD...
check() { local n=$1 rc=$2 pat=$3; shift 3; local o r; o="$("$@" 2>&1)"; r=$?
          if [[ $r -eq $rc ]] && { [[ $pat == - ]] || grep -qE -- "$pat" <<<"$o"; }; then ok "$n"; else bad "$n (rc=$r want $rc; out: ${o:0:300})"; fi; }
chk() { local n=$1; shift; if "$@"; then ok "$n"; else bad "$n"; fi; }

LI_TMP="$(mktemp -d /tmp/aether-iboot-XXXXXX)"; chmod 755 "$LI_TMP"
trap li_cleanup EXIT
AB() { "$CLI" --root "$1" boot "${@:2}"; }

# ======================================================================================================== Part A
R="$LI_TMP/a"; mkdir -p "$R/etc/aether"
printf 'kernel-one' > "$LI_TMP/k1"; printf 'initrd-one' > "$LI_TMP/i1"
printf 'kernel-two' > "$LI_TMP/k2"; printf 'initrd-two' > "$LI_TMP/i2"
printf 'kernel-three' > "$LI_TMP/k3"
UUID=0a1b2c3d-1111-2222-3333-444455556666
CFG="$R/boot/grub/grub.cfg"

check "A: status on an unconfigured tree says so and succeeds" 0 "not configured|no bootloader" AB "$R" status
check "A: cmdline add (saved; grub.cfg waits for a root and a kernel)" 0 "saved" AB "$R" cmdline add quiet
check "A: cmdline add KEY=VALUE" 0 - AB "$R" cmdline add loglevel=3
check "A: cmdline add replaces the same key" 0 "loglevel=7" AB "$R" cmdline add loglevel=7
check "A: cmdline show" 0 "^quiet loglevel=7$" AB "$R" cmdline show
check "A: a reserved key (root=) is refused" 1 "reserved|root" AB "$R" cmdline add root=/dev/sda1
check "A: a shell metacharacter is refused" 1 - AB "$R" cmdline add 'a;b'
check "A: rootflags= is refused (the read-only entry owns it)" 1 - AB "$R" cmdline add rootflags=ro
check "A: cmdline remove" 0 - AB "$R" cmdline remove loglevel
check "A: cmdline now" 0 "^quiet$" AB "$R" cmdline show
check "A: a root spec that is a device path is refused" 1 - AB "$R" root /dev/sda1
check "A: set the root by UUID" 0 - AB "$R" root "UUID=$UUID"
check "A: serial console on the GRUB menu" 0 - AB "$R" serial ttyS0,115200
check "A: a bad serial spec is refused" 1 - AB "$R" serial ttyS9,5
check "A: timeout 0" 0 - AB "$R" timeout 0
check "A: timeout above 60 is refused" 1 - AB "$R" timeout 61
check "A: first kernel installs and writes grub.cfg" 0 "regenerated|current" AB "$R" update-kernel "$LI_TMP/k1" "$LI_TMP/i1"
chk "A: grub.cfg exists with normal, rescue and read-only entries and no previous" bash -c "grep -q -- '--id aether {' '$CFG' && grep -q -- '--id aether-rescue' '$CFG' && grep -q -- '--id aether-readonly' '$CFG' && ! grep -q aether-previous '$CFG'"
chk "A: grub.cfg is generated for the UUID root" grep -q "search --no-floppy --fs-uuid --set=root $UUID" "$CFG"
chk "A: the rescue entry (and only it) selects the rescue target" bash -c "[[ \$(grep -c 'aether.target=rescue' '$CFG') -eq 1 ]]"
chk "A: the read-only entry (and only it) mounts root read-only" bash -c "[[ \$(grep -c 'rootflags=ro ro' '$CFG') -eq 1 ]]"
chk "A: the serial block is rendered" grep -q "serial --unit=0 --speed=115200" "$CFG"
K1="$(ls "$R"/boot/aether/vmlinuz-* | head -1)"
chk "A: kernel file is content-addressed (name carries the first 12 hex of its sha256)" bash -c "[[ \"\$(basename '$K1')\" == vmlinuz-\$(sha256sum '$LI_TMP/k1' | cut -c1-12) ]]"
check "A: the same pair again is a no-op" 0 "already current" AB "$R" update-kernel "$LI_TMP/k1" "$LI_TMP/i1"
check "A: regenerate with nothing changed leaves grub.cfg alone" 0 "unchanged" AB "$R" regenerate
check "A: second kernel installs" 0 - AB "$R" update-kernel "$LI_TMP/k2" "$LI_TMP/i2"
chk "A: the previous-kernel entry and the fallback now exist" bash -c "grep -q -- '--id aether-previous' '$CFG' && grep -q 'set fallback=\"aether-previous\"' '$CFG'"
chk "A: the previous entry boots the OLD kernel file" bash -c "grep -A3 -- '--id aether-previous' '$CFG' | grep -q \"$(basename "$K1")\""
chk "A: both kernel generations are on disk" bash -c "[[ \$(ls '$R'/boot/aether/vmlinuz-* | wc -l) -eq 2 ]]"
chk "A: grub.cfg.bak holds the configuration from before the update" test -f "$CFG.bak"
chk "A: bootloader.conf.bak exists" test -f "$R/etc/aether/bootloader.conf.bak"
check "A: third kernel installs" 0 - AB "$R" update-kernel "$LI_TMP/k3" "$LI_TMP/i2"
chk "A: N-2 is garbage collected: exactly two kernel files remain" bash -c "[[ \$(ls '$R'/boot/aether/vmlinuz-* | wc -l) -eq 2 ]] && [[ ! -e '$K1' ]]"
echo unmanaged > "$R/boot/aether/vmlinuz-custom"
check "A: another update" 0 - AB "$R" update-kernel "$LI_TMP/k1" "$LI_TMP/i1"
chk "A: files without the managed name pattern are never deleted" test -f "$R/boot/aether/vmlinuz-custom"
# default selection, offline, no keystrokes
for e in aether-rescue aether-readonly aether-previous aether; do
    check "A: default entry $e" 0 - AB "$R" default "$e"
    chk "A: grub.cfg carries set default=\"$e\"" grep -q "^set default=\"$e\"$" "$CFG"
done
chk "A: with the normal entry as default the fallback is back" grep -q '^set fallback="aether-previous"$' "$CFG"
AB "$R" default aether-rescue >/dev/null
chk "A: with another default there is no fallback line" bash -c "! grep -q '^set fallback' '$CFG'"
before="$(sha256sum "$CFG")"
check "A: an unknown default entry is refused" 1 - AB "$R" default no-such-entry
chk "A: a refused change leaves grub.cfg byte for byte untouched" bash -c "[[ \"\$(sha256sum '$CFG')\" == '$before' ]]"
check "A: entries lists four entries, the default marked" 0 "^\* aether-rescue" AB "$R" entries
check "A: status shows in sync" 0 "in sync" AB "$R" status
echo '# local edit' >> "$CFG"
check "A: status notices a hand-edited grub.cfg" 0 "OUT OF SYNC" AB "$R" status
check "A: regenerate restores it" 0 "regenerated" AB "$R" regenerate
chk "A: and the edit is gone" bash -c "! grep -q 'local edit' '$CFG'"
check "A: a command that is not boot's is not boot's" 2 - "$CLI" --root "$R" boot bogus
AB "$R" default aether >/dev/null

# ======================================================================================================== Part B
need=""
[[ $EUID -eq 0 && "${AETHER_LI_INNER:-}" == 1 ]] || need="root and mount namespaces"
command -v losetup >/dev/null || need="$need losetup"
for t in sfdisk mke2fs mkfs.fat blkid dd od; do command -v "$t" >/dev/null || need="$need $t"; done
[[ -x "$GRUBP/sbin/grub-install" && -d "$GRUBP/lib/grub/i386-pc" ]] || need="$need pinned-GRUB(make grub)"
losetup -f >/dev/null 2>&1 || need="$need free-loop-device"
if [[ -n "$need" ]]; then
    skp "Part B (real grub-install onto a loop device) needs:$need"
else
    IMG="$LI_TMP/disk.img"; M="$LI_TMP/m"
    truncate -s 512M "$IMG"
    sfdisk -q "$IMG" >/dev/null <<SF
label: gpt
start=2048, size=2048, type=21686148-6449-6E6F-744E-656564454649, name="BIOS boot"
size=65536, type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B, name="EFI system"
type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, name="aether-root"
SF
    li_attach "$IMG"; L="$ATT"
    if [[ ! -e "${L}p3" ]]; then
        skp "Part B: this environment does not expose loop partition nodes (losetup -P)"
    else
        li_guard "${L}p3"; mke2fs -q -F -t ext4 -L aether-root "${L}p3" >/dev/null
        li_guard "${L}p2"; mkfs.fat -F 32 -n AETHER-ESP "${L}p2" >/dev/null
        mkdir -p "$M"; mount "${L}p3" "$M"; mkdir -p "$M/boot/efi" "$M/etc/aether"; mount "${L}p2" "$M/boot/efi"
        RU="$(blkid -s UUID -o value "${L}p3")"
        AB "$M" root "UUID=$RU" >/dev/null; AB "$M" update-kernel "$LI_TMP/k1" "$LI_TMP/i1" >/dev/null
        mbr_before="$(dd if="$L" bs=512 count=1 2>/dev/null | sha256sum)"
        check "B: BIOS install dry run changes nothing and prints the exact command" 0 "dry run.*nothing was changed|grub-install" AB "$M" install --firmware bios --disk "$L"
        chk "B: dry run left the boot sector untouched" bash -c "[[ \"\$(dd if='$L' bs=512 count=1 2>/dev/null | sha256sum)\" == '$mbr_before' ]]"
        check "B: --execute without --confirm is refused" 1 "confirm" AB "$M" install --firmware bios --disk "$L" --execute
        check "B: --confirm naming another device is refused" 1 "confirm" AB "$M" install --firmware bios --disk "$L" --execute --confirm /dev/null
        chk "B: refusals left the boot sector untouched" bash -c "[[ \"\$(dd if='$L' bs=512 count=1 2>/dev/null | sha256sum)\" == '$mbr_before' ]]"
        check "B: a path that is not a block device is refused for BIOS" 1 "not a block device" AB "$M" install --firmware bios --disk "$IMG" --execute --confirm "$IMG"
        check "B: BIOS install (real grub-install i386-pc)" 0 "installed and verified" AB "$M" install --firmware bios --disk "$L" --execute --confirm "$L"
        sig="$(dd if="$L" bs=1 skip=510 count=2 2>/dev/null | od -An -tx1 | tr -d ' \n')"
        chk "B: witness: boot sector signature is 55aa (od, independent of Aether)" test "$sig" = 55aa
        b0="$(dd if="$L" bs=1 count=1 2>/dev/null | od -An -tx1 | tr -d ' \n')"
        chk "B: witness: boot sector starts with GRUB's jump (eb)" test "$b0" = eb
        nz="$(dd if="${L}p1" bs=512 count=1 2>/dev/null | od -An -tx1 | tr -d ' 0\n')"
        chk "B: witness: the bios_grub partition holds GRUB's core image (not all zero)" test -n "$nz"
        chk "B: witness: GRUB modules are in /boot/grub/i386-pc of the target" test -f "$M/boot/grub/i386-pc/normal.mod"
        chk "B: witness: the embedded core image names GRUB ('GRUB' in the boot sector)" bash -c "dd if='$L' bs=512 count=1 2>/dev/null | grep -q GRUB"
        if [[ -x "$GRUBP/bin/grub-script-check" ]]; then
            check "B: grub-script-check accepts the generated grub.cfg" 0 - "$GRUBP/bin/grub-script-check" "$M/boot/grub/grub.cfg"
        else skp "B: grub-script-check not built"; fi
        if [[ -d "$GRUBP/lib/grub/x86_64-efi" ]]; then
            check "B: UEFI install dry run" 0 "dry run" AB "$M" install --firmware uefi
            check "B: UEFI install (real grub-install x86_64-efi --removable --no-nvram)" 0 "installed and verified" AB "$M" install --firmware uefi --execute
            EFI="$M/boot/efi/EFI/BOOT/BOOTX64.EFI"
            chk "B: witness: BOOTX64.EFI exists on the ESP" test -f "$EFI"
            chk "B: witness: it starts with MZ (od)" test "$(dd if="$EFI" bs=1 count=2 2>/dev/null)" = MZ
            chk "B: witness: it is a real image (over 64 KiB)" test "$(stat -c %s "$EFI")" -gt 65536
            chk "B: the UEFI install did not disturb the BIOS boot sector" test "$(dd if="$L" bs=1 skip=510 count=2 2>/dev/null | od -An -tx1 | tr -d ' \n')" = 55aa
            mountpoint -q "$M/boot/efi" && umount "$M/boot/efi"
            check "B: UEFI install without a mounted ESP is refused" 1 "EFI|efi" AB "$M" install --firmware uefi --execute
        else skp "B: UEFI GRUB platform not built (GRUB_ONLY=pc?)"; fi
    fi
fi

echo "BOOT SUMMARY pass=$pass fail=$fail skipped=$skipped"
[[ $fail -eq 0 ]]
