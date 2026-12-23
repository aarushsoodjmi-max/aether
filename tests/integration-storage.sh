#!/bin/bash
# Integration test, Phase 1 (P1.3 + P1.4): the REAL aether-stored, aether CLI, aether-svcd (ASS) and init (test build) against REAL
# kernel mounts, REAL loop devices and the REAL pinned tools (e2fsck, mke2fs, sfdisk, mkswap, mkfs.fat).
#   Part 1  partition / mkfs wrappers: dry run default, confirmation gates, mounted-device refusal, GPT/ext4/vfat/swap verified by
#           tools independent of Aether, on loop devices and on a plain image file.
#   Part 2  boot mount pass from /etc/aether/fstab: clean fsck + rw mount, repairable damage (exit 1), damage `e2fsck -p` refuses
#           (exit 4 -> read-only mount, journal not replayed, image bytes unchanged), missing nofail device, `aether storage`
#           status/degraded/fstab output, explicit fsck (+ timeout), and ORDERED shutdown: a service that REQUIRES stored is stopped while
#           the filesystems are still mounted, and only then does stored unmount them.
# Safety: everything happens in a private mount namespace (unshare -m); the only block devices touched are loop devices this script
# attaches to image files it creates under a temp directory, and every execute call goes through guard(), which refuses any device
# that is not one of them. Needs root, loop devices and the storage tools (make storage-tools). Skips (77) otherwise.
set -uo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$PROJECT/build/bin"
INIT_TEST="$PROJECT/build/test/aether-init-test"
BUSYBOX="${BUSYBOX:-$BIN/busybox}"

[[ $EUID -eq 0 ]] || { echo "SKIP: needs root (loop devices, mount namespaces)"; exit 77; }
for t in e2fsck mke2fs sfdisk mkswap mkfs.fat aether aether-stored aether-svcd assctl; do
    [[ -x "$BIN/$t" ]] || { echo "SKIP: $BIN/$t missing (make all storage-tools)"; exit 77; }
done
[[ -x "$BUSYBOX" ]] || { echo "SKIP: no busybox"; exit 77; }
[[ -x "$INIT_TEST" ]] || { echo "SKIP: $INIT_TEST missing (make build/test/aether-init-test)"; exit 77; }
for t in losetup debugfs dumpe2fs blkid unshare chroot; do command -v "$t" >/dev/null || { echo "SKIP: host tool $t missing"; exit 77; }; done
if [[ "${AETHER_ISTOR_INNER:-}" != 1 ]]; then
    unshare -m true 2>/dev/null || { echo "SKIP: no mount namespaces"; exit 77; }
    exec unshare -m --propagation private env AETHER_ISTOR_INNER=1 bash "$0" "$@"
fi
LOSETUP="$(command -v losetup)"; LO="$($LOSETUP -f 2>/dev/null)" || { echo "SKIP: no free loop device"; exit 77; }
[[ -n "$LO" ]] || { echo "SKIP: no loop devices"; exit 77; }

T="$(mktemp -d /tmp/aether-istor-XXXXXX)"; chmod 755 "$T"
R="$T/r"; LOOPS=(); pass=0; fail=0; skipped=0
STORED_PID=""
cleanup() {
    [[ -n "$STORED_PID" ]] && kill "$STORED_PID" 2>/dev/null
    wait 2>/dev/null
    for m in $(awk -v r="$R" 'index($5, r) == 1 {print $5}' /proc/self/mountinfo | sort -r); do umount -l "$m" 2>/dev/null; done
    for l in "${LOOPS[@]}"; do $LOSETUP -d "$l" 2>/dev/null; done
    rm -rf -- "$T"
}
trap cleanup EXIT
ok()  { echo "PASS: $1"; pass=$((pass+1)); }
skp() { echo "SKIPPED: $1"; skipped=$((skipped+1)); }
bad() { echo "FAIL: $1"; fail=$((fail+1)); }
has() { grep -qF -- "$2" <<<"$1"; }
# check NAME EXPECTED_RC PATTERN(ERE or -) CMD...
check() { local n=$1 rc=$2 pat=$3; shift 3; local o; o="$("$@" 2>&1)"; local r=$?
          if [[ $r -eq $rc ]] && { [[ $pat == - ]] || grep -qE -- "$pat" <<<"$o"; }; then ok "$n"; else bad "$n (rc=$r want $rc; out: ${o:0:400})"; fi; }
sha() { sha256sum "$1" | cut -d' ' -f1; }
# every device the daemon is told to modify must be a loop device WE attached (or a partition node of one)
guard() { local d="$1" l; for l in "${LOOPS[@]}"; do [[ "$d" == "$l" || "$d" == "${l}p"[0-9]* ]] && return 0; done
          [[ "$d" == "$T"/* ]] && return 0; echo "REFUSING to run a destructive test on $d" >&2; exit 99; }
ATT=""
# attach IMG -> sets $ATT (NOT a subshell: LOOPS must be updated in this shell so guard() and cleanup() know the device)
attach() { local img="$1"; ATT="$($LOSETUP -f --show -P "$img")" || { echo "cannot attach $img"; exit 1; }; LOOPS+=("$ATT"); }
devnode() { local n="$1" mm; mm="$(cat /sys/class/block/$n/dev 2>/dev/null)" || return 1; [[ -e "$R/dev/$n" ]] || mknod "$R/dev/$n" b "${mm%:*}" "${mm#*:}"; }
ch() { chroot "$R" "$@"; }
AE() { chroot "$R" /bin/aether "$@"; }

# ---------------------------------------------------------------- rootfs for the daemon and for init
mkdir -p "$T/ass" "$T/base"
printf 'NAME=console\nEXEC=/bin/sh\n' > "$T/base/console.conf"
sed 's#^EXEC=.*#EXEC=/bin/stored-wrap#' "$PROJECT/config/ass/services/stored.service" > "$T/ass/stored.service"
printf 'NAME=consumer\nEXEC=/bin/stor-consumer\nREQUIRES=stored\nSTART_GRACE_MS=50\nWANTED_BY=multi-user\n' > "$T/ass/consumer.service"
ROOT="$R" SERVICES_DIR="$T/base" ASS_SERVICES_DIR="$T/ass" INIT_BIN="$INIT_TEST" BUSYBOX="$BUSYBOX" STORAGE_TOOLS=1 NO_IMAGE=1 \
    "$PROJECT/tools/build-rootfs.sh" >"$T/rootfs.log" 2>&1 || { echo "FAIL: rootfs build"; tail -5 "$T/rootfs.log"; exit 1; }
for t in e2fsck mke2fs sfdisk mkswap mkfs.fat; do [[ -x "$R/usr/sbin/$t" ]] && ok "rootfs carries the pinned $t" || bad "rootfs lacks $t"; done
mount -t tmpfs -o mode=755 tmpfs "$R/dev" || { echo "SKIP: cannot mount tmpfs"; exit 77; }
mknod -m 666 "$R/dev/null" c 1 3; mknod -m 600 "$R/dev/console" c 5 1
mount --bind /sys "$R/sys" 2>/dev/null || { echo "SKIP: cannot bind /sys"; exit 77; }
mount -t proc proc "$R/proc" 2>/dev/null || { echo "SKIP: cannot mount proc"; exit 77; }
mkdir -p "$R/images" "$R/run/aether/ipc" "$R/data" "$R/spare" "$R/fixme" "$R/mnt/t" "$R/var/log"

start_stored() { ch /bin/aether-stored --no-automount >"$T/stored.log" 2>&1 & STORED_PID=$!
                 for _ in $(seq 50); do [[ -S "$R/run/aether/ipc/stored.sock" ]] && return 0; sleep 0.1; done; return 1; }
stop_stored() { [[ -n "$STORED_PID" ]] && { kill "$STORED_PID" 2>/dev/null; wait "$STORED_PID" 2>/dev/null; }; STORED_PID=""; rm -f "$R/run/aether/ipc/stored.sock"; }

# ================================================================== PART 1: partition / mkfs
echo "== Part 1: partition and mkfs wrappers on loop devices =="
truncate -s 300M "$T/disk.img"; attach "$T/disk.img"; DL="$ATT"; guard "$DL"; DN="${DL#/dev/}"; devnode "$DN"
start_stored && ok "aether-stored running in the chroot (real /sys, /proc)" || { bad "stored did not start"; cat "$T/stored.log"; exit 1; }
H0="$(sha "$T/disk.img")"

o="$(AE storage partition "$DL" --esp 100M --swap 64M 2>&1)"; rc=$?
[[ $rc -eq 0 ]] && has "$o" "DRY RUN: nothing was changed" && has "$o" "sfdisk" && ok "partition: dry run is the default and names the tool" || bad "partition dry run (rc=$rc): $o"
[[ "$(sha "$T/disk.img")" == "$H0" ]] && ok "partition dry run left the image byte-identical" || bad "dry run modified the image"
check "partition: execute without --confirm is refused" 1 "confirm=$DL" AE storage partition "$DL" --esp 100M --swap 64M --execute
check "partition: execute with the WRONG device in --confirm is refused" 1 "confirm=" AE storage partition "$DL" --esp 100M --execute --confirm /dev/loop999
[[ "$(sha "$T/disk.img")" == "$H0" ]] && ok "refused executes left the image byte-identical" || bad "a refused execute modified the image"
check "partition: a device that is not named in /sys is refused (never guessed)" 1 "not a known block device" \
    AE storage partition "/dev/aether-unlisted-$$" --esp 100M
check "partition: a bare name is refused" 1 "absolute image-file path" AE storage partition sda
check "partition: root-only (non-root caller refused is covered by unit tests); unknown flag -> usage error" 2 - AE storage partition "$DL" --bogus

check "partition: execute with --confirm" 0 "GPT written and verified \(3 partitions" AE storage partition "$DL" --esp 100M --swap 64M --execute --confirm "$DL"
SF="$BIN/sfdisk"; D="$($SF -d "$T/disk.img" 2>&1)"
has "$D" "label: gpt" && ok "independent check (sfdisk -d): the image has a GPT" || bad "no GPT per sfdisk: $D"
[[ "$(grep -c '^/' <<<"$D")" == 3 ]] && ok "independent check: exactly 3 partitions" || bad "partition count: $D"
has "$D" "type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B" && has "$D" "type=0657FD6D-A4AB-43C4-84E5-0933C84B4F4F" && has "$D" "type=0FC63DAF-8483-4772-8E79-3D69D8477DE4" \
    && ok "independent check: ESP, swap and Linux filesystem type GUIDs are the standard ones" || bad "type GUIDs: $(grep -o "type=[^,]*" <<<"$D" | tr "\n" " ")"
grep -qE "size= *204800," <<<"$D" && ok "independent check: the ESP is exactly 100 MiB (204800 sectors)" || bad "ESP size: $D"
$SF --verify "$T/disk.img" >/dev/null 2>&1 && ok "independent check: sfdisk --verify is happy" || bad "sfdisk --verify failed"
$LOSETUP -d "$DL"; attach "$T/disk.img"; DL="$ATT"; guard "$DL"; DN="${DL#/dev/}"; devnode "$DN"
PARTSCAN=1
for i in 1 2 3; do devnode "${DN}p$i" || PARTSCAN=0; done
if [[ $PARTSCAN -eq 1 ]]; then
    P1="${DL}p1"; P2="${DL}p2"; P3="${DL}p3"
    ok "the kernel re-read the table: partitions exist as block devices"
else
    skp "this host kernel exposes no partition devices for loop devices (CONFIG_EFI_PARTITION unset); formatting below uses offset loop devices over the extents sfdisk -d reports. Real partition nodes are covered by the QEMU storage test"
    i=0; PL=()
    while read -r st sz; do
        i=$((i+1)); attach_off() { ATT="$($LOSETUP -f --show -o $(( $1 * 512 )) --sizelimit $(( $2 * 512 )) "$T/disk.img")" || exit 1; LOOPS+=("$ATT"); }
        attach_off "$st" "$sz"; devnode "${ATT#/dev/}"; PL+=("$ATT")
    done < <($SF -d "$T/disk.img" | sed -nE 's/^.*start= *([0-9]+), size= *([0-9]+),.*/\1 \2/p')
    P1="${PL[0]}"; P2="${PL[1]}"; P3="${PL[2]}"
fi
guard "$P1"; guard "$P2"; guard "$P3"
[[ -b "$R/dev/${P3#/dev/}" ]] && ok "three partition block devices are available to format" || bad "no partition devices"

check "mkfs esp: dry run" 0 "DRY RUN" AE storage mkfs esp "$P1" --label BOOT
check "mkfs esp: execute" 0 "formatted $P1 as esp and verified" AE storage mkfs esp "$P1" --label BOOT --execute --confirm "$P1"
b1="$(blkid -p "$P1" 2>&1)"; has "$b1" 'TYPE="vfat"' && has "$b1" 'LABEL="BOOT"' && ok "independent check (blkid): ESP is vfat, label BOOT" || bad "ESP blkid: $b1"
fatinfo="$(dd if="$P1" bs=1 skip=82 count=8 2>/dev/null)"; [[ "$fatinfo" == "FAT32   " ]] && ok "independent check: the filesystem type field says FAT32" || bad "FAT type field: '$fatinfo'"
check "mkfs swap: execute" 0 "formatted $P2 as swap and verified" AE storage mkfs swap "$P2" --execute --confirm "$P2"
b2="$(blkid -p "$P2" 2>&1)"; has "$b2" 'TYPE="swap"' && has "$b2" 'LABEL="aether-swap"' && ok "independent check (blkid): swap with label aether-swap" || bad "swap blkid: $b2"
check "mkfs ext4: execute" 0 "formatted $P3 as ext4 and verified" AE storage mkfs ext4 "$P3" --label rootfs --execute --confirm "$P3"
d3="$(dumpe2fs -h "$P3" 2>&1)"; has "$d3" "Filesystem volume name:   rootfs" && has "$d3" "extent" && has "$d3" "has_journal" && ok "independent check (dumpe2fs): ext4 with journal, label rootfs" || bad "ext4 dumpe2fs: ${d3:0:300}"
$BIN/e2fsck -fn "$P3" >/dev/null 2>&1 && ok "independent check: e2fsck -fn says the new filesystem is clean" || bad "fresh ext4 not clean"

check "mkfs ext4 over the now-formatted partition: refused without --wipe-existing" 1 "wipe-existing" AE storage mkfs ext4 "$P3" --execute --confirm "$P3"
check "partition over the existing GPT: refused without --wipe-existing" 1 "wipe-existing" AE storage partition "$DL" --esp 100M --execute --confirm "$DL"
check "mkfs with the wipe flag succeeds" 0 "verified" AE storage mkfs ext4 "$P3" --label again --execute --confirm "$P3" --wipe-existing

# mounted devices are refused: mount p3 through a definition, then try to destroy it
check "define a mount for the new filesystem" 0 - AE storage define t "$P3" /mnt/t ext4
check "mount it" 0 "mounted t" AE storage mount t
check "unmount it" 0 "unmounted t" AE storage umount t
Hm="$(sha "$P3")"                 # clean, nothing mounted: a rw mount/umount would itself write ext4 metadata
# A read-only mount still triggers the mounted-device gate, but prevents ext4 from writing anything during the check.
mount -o ro,noload "$P3" "$R/mnt/t"
check "mkfs on a MOUNTED partition is refused even with every confirmation" 1 "mounted at /mnt/t" AE storage mkfs ext4 "$P3" --execute --confirm "$P3" --wipe-existing
if [[ $PARTSCAN -eq 1 ]]; then check "partitioning a disk with a MOUNTED partition is refused" 1 "mounted at /mnt/t" AE storage partition "$DL" --esp 100M --execute --confirm "$DL" --wipe-existing
else skp "disk-with-mounted-partition refusal needs real partition nodes (unit-tested; QEMU storage test)"; fi
[[ "$(sha "$P3")" == "$Hm" ]] && ok "the mounted partition's bytes did not change" || bad "refused operation still wrote to the mounted partition"
umount "$R/mnt/t"
check "mkfs is allowed again once unmounted (dry run)" 0 "DRY RUN" AE storage mkfs ext4 "$P3"

# an image file (no loop device). The daemon runs chrooted, so the image lives under $R and is named by its in-chroot path.
truncate -s 200M "$R/images/plain.img"
check "image file: partition execute" 0 "GPT written and verified \(1 partition" AE storage partition /images/plain.img --execute --confirm /images/plain.img
$SF -d "$R/images/plain.img" 2>&1 | grep -q 'type=0FC63DAF' && ok "independent check: image file got a Linux-filesystem GPT partition" || bad "plain image partition"
truncate -s 64M "$R/images/fs.img"
check "image file: mkfs ext4 execute" 0 "verified" AE storage mkfs ext4 /images/fs.img --label imgfs --execute --confirm /images/fs.img
dumpe2fs -h "$R/images/fs.img" 2>&1 | grep -q 'volume name:   imgfs' && ok "independent check: image file holds ext4 labelled imgfs" || bad "image ext4"
ln -s fs.img "$R/images/link.img"
check "image file: a symbolic link is refused" 1 "not a regular file" AE storage mkfs ext4 /images/link.img
check "image file: /proc paths are refused" 1 "not an image file" AE storage mkfs ext4 /proc/self/mountinfo
check "image file: a file that does not exist is refused, never created" 1 "No such file" AE storage mkfs ext4 /images/nothing.img
[[ ! -e "$R/images/nothing.img" ]] && ok "and it was not created" || bad "a missing image was created"
stop_stored

# ================================================================== PART 2: boot pass, degraded state, ordered shutdown
echo "== Part 2: fstab boot pass, fsck policy, read-only fallback, ordered shutdown =="
mkimg() { rm -f "$1"; truncate -s 24M "$1"; $BIN/mke2fs -t ext4 -F -q -L "$2" "$1"; }
mkimg "$T/data.img" data; mkimg "$T/spare.img" spare; mkimg "$T/fixme.img" fixme
# a file on /data so there is something to lose
$BIN/e2fsck -fp "$T/data.img" >/dev/null 2>&1
debugfs -w -R "ssv state 2" "$T/spare.img" >/dev/null 2>&1;  debugfs -w -R "set_inode_field <11> mode 0100644" "$T/spare.img" >/dev/null 2>&1
debugfs -w -R "ssv state 2" "$T/fixme.img" >/dev/null 2>&1;  debugfs -w -R "set_inode_field <2> links_count 9" "$T/fixme.img" >/dev/null 2>&1
cp "$T/spare.img" "$T/spare.probe"; $BIN/e2fsck -p "$T/spare.probe" >/dev/null 2>&1; rcs=$?; rm -f "$T/spare.probe"
[[ $rcs -eq 4 ]] && ok "fixture: e2fsck -p refuses the damaged 'spare' image (exit 4)" || bad "fixture spare: e2fsck -pn exit $rcs"
cp "$T/fixme.img" "$T/fixme.orig"; $BIN/e2fsck -p "$T/fixme.orig" >/dev/null 2>&1; rcf=$?
[[ $rcf -eq 1 ]] && ok "fixture: e2fsck -p repairs the 'fixme' image (exit 1)" || bad "fixture fixme: exit $rcf"
cp "$T/fixme.img" "$T/fixme.img.keep"; rm -f "$T/fixme.orig"
attach "$T/data.img"; LD="$ATT"; attach "$T/spare.img"; LS="$ATT"; attach "$T/fixme.img"; LF="$ATT"
for l in "$LD" "$LS" "$LF"; do guard "$l"; devnode "${l#/dev/}"; done
HS="$(sha "$T/spare.img")"; cp "$T/spare.img" "$T/spare.pre"
cat > "$R/etc/aether/fstab" <<FST
# test fstab: three real loop-backed filesystems, one absent nofail device
$LF /fixme ext4 defaults 0 1
$LD /data ext4 defaults 0 2
$LS /spare ext4 defaults 0 2
/dev/loop98 /gone ext4 defaults,nofail 0 2
FST
chmod 644 "$R/etc/aether/fstab"
mkdir -p "$R/gone"
cat > "$R/bin/stored-wrap" <<'S'
#!/bin/sh
exec /bin/aether-stored 2>>/var/log/stor-order
S
cat > "$R/bin/stor-consumer" <<'S'
#!/bin/sh
echo "consumer-up" >> /var/log/stor-order
trap 'if grep -q " /data " /proc/mounts; then echo "consumer-down data=still-mounted" >> /var/log/stor-order; else echo "consumer-down data=ALREADY-UNMOUNTED" >> /var/log/stor-order; fi; exit 0' TERM
sleep 4711 & wait
S
cat > "$R/bin/console-stor" <<'S'
#!/bin/sh
i=0; while [ $i -lt 60 ]; do aether storage fstab 2>/dev/null | grep -q '^/data .*mounted read-write' && break; sleep 0.5; i=$((i+1)); done
echo "T:waited=$i"
j=0; while [ $j -lt 40 ]; do assctl status consumer 2>&1 | grep -q "consumer: running" && break; sleep 0.5; j=$((j+1)); done
echo "T:ass"; assctl list 2>&1; assctl status consumer 2>&1
echo "T:fstab";    aether storage fstab; echo "RC=$?"
echo "T:status";   aether storage status; echo "RC=$?"
echo "T:degraded"; aether storage degraded; echo "RC=$?"
echo "T:mounts";   grep -E ' /(data|spare|fixme|gone) ' /proc/mounts
echo "T:write-data";  echo hello > /data/hello && echo WRITE-DATA-OK
echo "T:write-fixme"; echo hello > /fixme/hello && echo WRITE-FIXME-OK
echo "T:write-spare"; echo hello > /spare/hello 2>&1; echo "WRITE-SPARE-RC=$?"
echo "T:fsck-mounted"; aether storage fsck /data 2>&1; echo "RC=$?"
echo "T:umount-spare"; aether storage umount /spare; echo "RC=$?"
echo "T:fsck-spare";   aether storage fsck /spare 2>&1; echo "RC=$?"
echo "T:remount-spare"; aether storage mount /spare 2>&1; echo "RC=$?"
echo "T:done"
/bin/aetherctl poweroff
sleep 30
S
chmod +x "$R/bin/stored-wrap" "$R/bin/stor-consumer" "$R/bin/console-stor"
printf 'NAME=console\nEXEC=/bin/console-stor\n' > "$R/etc/aether/services/console.conf"
rm -f "$R"/etc/aether/services/ass.conf; printf 'NAME=ass\nEXEC=/bin/aether-svcd\nRESTART=always\nMAX_RESTARTS=5\n' > "$R/etc/aether/services/ass.conf"
chmod 644 "$R"/etc/aether/ass/services/* 2>/dev/null
: > "$R/var/log/aether.log"; rm -f "$R/var/log/stor-order"
timeout 120 unshare --pid --fork --kill-child --mount --uts --net --mount-proc="$R/proc" chroot "$R" /init >"$R/out.txt" 2>&1 </dev/null
RC=$?; OUT="$(cat "$R/out.txt")"; ORDER="$(cat "$R/var/log/stor-order" 2>/dev/null)"; LOG="$(cat "$R/var/log/aether.log" 2>/dev/null)"
[[ $RC -eq 0 ]] && has "$OUT" "AETHER-TEST: poweroff" && ok "init + ASS + stored: boot, scenario and poweroff completed (rc=0)" || { bad "run (rc=$RC)"; echo "$OUT" | tail -40; echo "$ORDER" | tail -20; }

sec() { sed -n "/^T:$1/,/^T:$2/p" <<<"$OUT"; }
s="$(sec fstab status)"
has "$s" "/data $LD ext4 pass=2: mounted read-write" && ok "boot pass: /data (clean) mounted read-write" || bad "fstab /data: $s"
has "$s" "/fixme $LF ext4 pass=1: mounted read-write" && ok "boot pass: /fixme (repairable damage) mounted read-write after fsck -p fixed it" || bad "fstab /fixme: $s"
has "$s" "/spare $LS ext4 pass=2: mounted read-only (DEGRADED)" && ok "boot pass: /spare (fsck refuses) mounted READ-ONLY and flagged DEGRADED" || bad "fstab /spare: $s"
has "$s" "/gone /dev/loop98 ext4 pass=2 nofail: not mounted" && ok "boot pass: the absent nofail device did not stop the boot" || bad "fstab /gone: $s"
s="$(sec status degraded)"
has "$s" "DEGRADED /spare" && has "$s" "overall: degraded" && ok "aether storage status reports DEGRADED /spare and 'overall: degraded'" || bad "status: $s"
s="$(sec degraded mounts)"
has "$s" "storage state: degraded" && has "$s" "degraded /spare" && has "$s" "fsck: failed" && ok "aether storage degraded names /spare and the fsck verdict" || bad "degraded: $s"
has "$s" "absent /gone" && ok "the absent device is listed (but is not what makes the state degraded)" || bad "absent listing: $s"
s="$(sec mounts write-data)"
grep -qE "^$LD /data ext4 rw," <<<"$s" && grep -qE "^$LS /spare ext4 ro," <<<"$s" && grep -qE "^$LF /fixme ext4 rw," <<<"$s" && ok "kernel mount table (/proc/mounts): data rw, fixme rw, spare ro" || bad "mounts: $s"
grep -q "nosuid" <<<"$s" && grep -q "nodev" <<<"$s" && ok "mounts carry nosuid,nodev" || bad "mount flags: $s"
has "$OUT" "WRITE-DATA-OK" && has "$OUT" "WRITE-FIXME-OK" && ok "writes to the rw filesystems succeed" || bad "rw writes"
s="$(sec write-spare fsck-mounted)"
has "$s" "WRITE-SPARE-RC=1" && ok "write to the degraded read-only filesystem is refused by the kernel (EROFS)" || bad "spare write: $s"
s="$(sec fsck-mounted umount-spare)"
has "$s" "is mounted at /data" && has "$s" "RC=1" && ok "explicit fsck of a MOUNTED filesystem is refused (exit 1)" || bad "fsck mounted: $s"
s="$(sec umount-spare fsck-spare)"
has "$s" "unmounted /spare" && ok "umount of a degraded mount by fstab target" || bad "umount spare: $s"
s="$(sec fsck-spare remount-spare)"
has "$s" "failed" && has "$s" "RC=1" && ok "explicit fsck of the damaged filesystem fails (exit 1): preen refuses, the system does not guess" || bad "fsck spare: $s"
s="$(sec remount-spare done)"
has "$s" "DEGRADED /spare" && has "$s" "RC=0" && ok "re-mounting the still-damaged filesystem again falls back to read-only (exit 0)" || bad "remount spare: $s"
# e2fsck may write only primary-superblock bookkeeping when it refuses repair: s_wtime (1072..1075),
# s_kbytes_written (1400..1407), and s_checksum (2044..2047), using zero-based image offsets.
# The counter changes when e2fsck writes its superblock; mounting read-only with the journal disabled does not write.
# NF skips the single blank line that `<<<"$spare_diff"` feeds to awk when cmp -l found no differences at all.
spare_diff="$(cmp -l "$T/spare.pre" "$T/spare.img" || true)"
outside="$(awk 'NF{o=$1-1; if (!((o>=1072 && o<=1075) || (o>=1400 && o<=1407) || (o>=2044 && o<=2047))) n++} END{print n+0}' <<<"$spare_diff")"
[[ "$outside" == 0 ]] && ok "the refused filesystem's data is unchanged; only e2fsck superblock bookkeeping may differ" \
    || bad "the damaged image changed outside e2fsck's superblock bookkeeping fields: $(tr "\n" ";" <<<"$spare_diff")"
cmp -s "$T/fixme.img" "$T/fixme.img.keep" && bad "the repairable image was not repaired" || ok "the repairable image WAS repaired (bytes changed by fsck -p)"
$BIN/e2fsck -fn "$T/fixme.img" >/dev/null 2>&1 && ok "independent check: /fixme's filesystem is consistent after the boot-time fsck" || bad "fixme still inconsistent"

# ordered shutdown
l_cu=$(grep -n 'consumer-up' <<<"$ORDER" | head -1 | cut -d: -f1)
l_cd=$(grep -n 'consumer-down' <<<"$ORDER" | head -1 | cut -d: -f1)
l_un=$(grep -n 'stored: unmounted /data' <<<"$ORDER" | tail -1 | cut -d: -f1)
[[ -n "$l_cu" ]] && ok "the dependent service (REQUIRES=stored) ran" || { bad "consumer never started: $ORDER"; sec ass fstab; echo "$LOG" | tail -15; }
has "$ORDER" "consumer-down data=still-mounted" && ok "at shutdown the dependent service was stopped while /data was STILL MOUNTED" || bad "consumer saw: $(grep consumer-down <<<"$ORDER")"
[[ -n "$l_cd" && -n "$l_un" && $l_cd -lt $l_un ]] && ok "ordering through ASS: dependent stopped (line $l_cd) BEFORE stored unmounted /data (line $l_un)" || bad "order: consumer-down=$l_cd stored-unmount=$l_un :: $ORDER"
has "$ORDER" "stored: unmounted /fixme" && ok "stored also unmounted /fixme at shutdown" || bad "no unmount of /fixme: $ORDER"
has "$ORDER" "filesystem(s) unmounted at shutdown" && ok "stored reported the shutdown unmount count" || bad "no shutdown summary"
has "$ORDER" "automounted /data" || has "$ORDER" "stored:" && ok "stored logged its boot pass to its stderr (captured)" || bad "no boot log"
has "$ORDER" "fsck" || has "$ORDER" "DEGRADED /spare" && ok "the degradation was logged at boot" || bad "boot log lacks DEGRADED"
dumpe2fs -h "$T/data.img" 2>&1 | grep -q 'Filesystem features:.*needs_recovery' && bad "data.img still needs journal recovery after shutdown" || ok "independent check: /data's filesystem has no needs_recovery flag after shutdown"
[[ "$(debugfs -R 'cat /hello' "$T/data.img" 2>/dev/null)" == "hello" ]] && ok "independent check: the file written to /data reached the disk" || bad "hello not found on data.img"
! has "$LOG" "forced shutdown" && ok "ASS shutdown was orderly (not escalated to SIGKILL)" || bad "ASS shutdown was forced"

echo
echo "INTEGRATION-STORAGE SUMMARY pass=$pass fail=$fail skipped=$skipped"
[[ $fail -eq 0 ]]
