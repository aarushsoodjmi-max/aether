#!/bin/bash
# QEMU test, Phase 1 (P1.3 + P1.4) on a real kernel: the real init, ASS, aether-stored and the pinned tools.
#   Boot 1  fstab boot pass (init defers the block entry, stored runs fsck + mounts rw), partition + mkfs wrappers on a REAL
#           virtio disk (real GPT re-read by the kernel, real /dev/vdb1..3 nodes), safety gates, orderly unmount at poweroff.
#   Boot 2  the data disk is deliberately damaged (e2fsck -p refuses it): the system still boots, mounts it READ-ONLY and
#           reports the degraded state.
# Host-side checks use e2fsprogs/util-linux tools from the host as independent witnesses. Skips (77) without QEMU, a kernel,
# or the storage tools. Own kernel by default; KERNEL_FLAVOR=standin / KERNEL=... to override (tools/kernel-path.sh).
set -uo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$PROJECT/build/bin"
export PATH="$PROJECT/build/hosttools/bin:$PATH"
command -v qemu-system-x86_64 >/dev/null || { echo "SKIP: qemu-system-x86_64 not installed"; exit 77; }
KERNEL="$("$PROJECT/tools/kernel-path.sh" --require)" || exit $?
echo "kernel: $("$PROJECT/tools/kernel-path.sh" --describe)"
for t in e2fsck mke2fs sfdisk mkswap mkfs.fat; do [[ -x "$BIN/$t" ]] || { echo "SKIP: $BIN/$t missing (make storage-tools)"; exit 77; }; done
for t in debugfs dumpe2fs blkid; do command -v $t >/dev/null || { echo "SKIP: host $t missing"; exit 77; }; done

TMP="$(mktemp -d /tmp/aether-qemu-stor-XXXXXX)"; trap 'rm -rf -- "$TMP"' EXIT
fail=0; pass=0
expect() { grep -qF -- "$1" "$2" && { echo "PASS: $3"; pass=$((pass+1)); } || { echo "FAIL: $3 (missing '$1')"; fail=1; }; }
expectre() { grep -qE -- "$1" "$2" && { echo "PASS: $3"; pass=$((pass+1)); } || { echo "FAIL: $3 (no match for /$1/)"; fail=1; }; }
refute() { grep -qF -- "$1" "$2" && { echo "FAIL: $3 (found '$1')"; fail=1; } || { echo "PASS: $3"; pass=$((pass+1)); }; }
ok() { echo "PASS: $1"; pass=$((pass+1)); }; bad() { echo "FAIL: $1"; fail=1; }

# ---- image: block-backed fstab lines, storage tools installed ------------------------------------------------
cat > "$TMP/fstab" <<'FST'
# Aether fstab for the storage QEMU test
/dev/vda  /data  ext4  defaults         0  2
/dev/vdc  /gone  ext4  defaults,nofail  0  2
FST
cat "$PROJECT/config/fstab" | grep -v '^#' | grep -v '^$' >> "$TMP/fstab" 2>/dev/null || true
source "$PROJECT/tests/lib/serial_login.sh"
AETHER_ROOT_PASSWORD="$ROOT_PASS" STORAGE_TOOLS=1 FSTAB="$TMP/fstab" IMAGE="$TMP/stor.cpio.gz" ROOT="$TMP/rootfs" "$PROJECT/tools/build-rootfs.sh" >/dev/null 2>"$TMP/build.err" \
    || { echo "FAIL: image build"; tail -5 "$TMP/build.err"; exit 1; }

truncate -s 24M "$TMP/data.img"; "$BIN/mke2fs" -t ext4 -F -q -L data "$TMP/data.img"
truncate -s 400M "$TMP/blank.img"
E0="$(sha256sum "$TMP/blank.img" | cut -c1-16)"

# ---- boot 1 --------------------------------------------------------------------------------------------------
LOG1="$TMP/boot1.log"
( serial_login "$LOG1"
  echo "echo M:fstab; aether storage fstab"; sleep 1
  echo "echo M:status; aether storage status"; sleep 1
  echo "echo M:mounts; grep -E ' /data ' /proc/mounts"; sleep 1
  echo "echo M:write; echo hello > /data/hello && echo WRITE-OK; sync"; sleep 1
  echo "echo M:dry; aether storage partition /dev/vdb --esp 100M --swap 64M; echo RC=\$?"; sleep 1
  echo "echo M:noconfirm; aether storage partition /dev/vdb --esp 100M --swap 64M --execute; echo RC=\$?"; sleep 1
  echo "echo M:exec; aether storage partition /dev/vdb --esp 100M --swap 64M --execute --confirm /dev/vdb; echo RC=\$?"; sleep 3
  echo "echo M:nodes; ls /dev/vdb1 /dev/vdb2 /dev/vdb3; echo RC=\$?"; sleep 1
  echo "echo M:mkfs-esp; aether storage mkfs esp /dev/vdb1 --label BOOT --execute --confirm /dev/vdb1; echo RC=\$?"; sleep 2
  echo "echo M:mkfs-swap; aether storage mkfs swap /dev/vdb2 --execute --confirm /dev/vdb2; echo RC=\$?"; sleep 2
  echo "echo M:mkfs-ext4; aether storage mkfs ext4 /dev/vdb3 --label rootx --execute --confirm /dev/vdb3; echo RC=\$?"; sleep 3
  echo "echo M:define; aether storage define x /dev/vdb3 /mnt/x ext4; aether storage mount x; echo RC=\$?"; sleep 2
  echo "echo M:refuse-part; aether storage mkfs ext4 /dev/vdb3 --execute --confirm /dev/vdb3 --wipe-existing; echo RC=\$?"; sleep 1
  echo "echo M:refuse-disk; aether storage partition /dev/vdb --esp 100M --execute --confirm /dev/vdb --wipe-existing; echo RC=\$?"; sleep 1
  echo "echo M:refuse-data; aether storage partition /dev/vda; echo RC=\$?"; sleep 1
  echo "echo M:umount; aether storage umount x; echo RC=\$?"; sleep 1
  echo "echo M:fsck-dev; aether storage fsck /dev/vdb3; echo RC=\$?"; sleep 2
  echo "echo M:stop-stored; grep -c ' /data ' /proc/mounts; assctl stop stored; echo STOP-RC=\$?"; sleep 3
  echo "echo M:after-stop; grep ' /data ' /proc/mounts || echo DATA-NOT-MOUNTED; aether log service stored | tail -n 8"; sleep 2
  echo "echo M:done"; sleep 1
  echo "poweroff"; sleep 25 ) |
    KERNEL="$KERNEL" INITRD="$TMP/stor.cpio.gz" DISK="$TMP/data.img" DISK2="$TMP/blank.img" timeout 280 "$PROJECT/tools/run-qemu.sh" >"$LOG1" 2>&1
rc1=$?
[[ $rc1 -ne 124 ]] && ok "boot 1: QEMU exited after poweroff (no timeout)" || bad "boot 1 timed out"
expect "block-backed; left to aether-stored" "$LOG1" "real init deferred the block-backed fstab line to aether-stored (no fsck-less mount by PID 1)"
expectre "^/data /dev/vda ext4 pass=2: mounted read-write" "$LOG1" "boot pass: /data fsck'd and mounted read-write"
expectre "^/gone /dev/vdc ext4 pass=2 nofail: not mounted" "$LOG1" "boot pass: the absent nofail device did not stop the boot"
expect "overall: ok" "$LOG1" "aether storage status: overall ok"
expectre "/dev/vda /data ext4 rw,nosuid,nodev" "$LOG1" "kernel mount table: /data is rw,nosuid,nodev"
expect "WRITE-OK" "$LOG1" "write to the data filesystem"
expect "DRY RUN: nothing was changed" "$LOG1" "partition: dry run by default"
s="$(sed -n '/^M:noconfirm/,/^M:exec/p' "$LOG1")"; grep -q 'confirm=/dev/vdb' <<<"$s" && grep -q 'RC=1' <<<"$s" && ok "partition: execute without --confirm refused (exit 1)" || bad "noconfirm: $s"
[[ "$(sha256sum "$TMP/blank.img" | cut -c1-16)" != "$E0" ]] && ok "the blank disk changed only after the confirmed execute" || bad "disk unchanged after execute"
s="$(sed -n '/^M:exec/,/^M:nodes/p' "$LOG1")"; grep -q 'GPT written and verified (3 partitions' <<<"$s" && grep -q 'RC=0' <<<"$s" && ok "partition: GPT written and verified on the real virtio disk (exit 0)" || bad "exec: $s"
s="$(sed -n '/^M:nodes/,/^M:mkfs-esp/p' "$LOG1")"; grep -q '/dev/vdb1' <<<"$s" && grep -q '/dev/vdb3' <<<"$s" && grep -q 'RC=0' <<<"$s" && ok "the guest kernel re-read the GPT: /dev/vdb1, vdb2, vdb3 exist" || bad "nodes: $s"
expect "formatted /dev/vdb1 as esp and verified" "$LOG1" "mkfs esp (FAT32) on a real partition"
expect "formatted /dev/vdb2 as swap and verified" "$LOG1" "mkfs swap on a real partition"
expect "formatted /dev/vdb3 as ext4 and verified" "$LOG1" "mkfs ext4 on a real partition"
expect "mounted x: /dev/vdb3" "$LOG1" "the new ext4 partition mounts"
s="$(sed -n '/^M:refuse-part/,/^M:refuse-disk/p' "$LOG1")"; grep -q 'mounted at /mnt/x' <<<"$s" && grep -q 'RC=1' <<<"$s" && ok "GATE: mkfs on a MOUNTED partition refused despite every confirmation" || bad "refuse-part: $s"
s="$(sed -n '/^M:refuse-disk/,/^M:refuse-data/p' "$LOG1")"; grep -q 'mounted at /mnt/x' <<<"$s" && grep -q 'RC=1' <<<"$s" && ok "GATE: re-partitioning a disk with a MOUNTED partition refused (real parent/child sysfs relation)" || bad "refuse-disk: $s"
s="$(sed -n '/^M:refuse-data/,/^M:umount/p' "$LOG1")"; grep -q 'mounted at /data' <<<"$s" && grep -q 'RC=1' <<<"$s" && ok "GATE: the disk holding the mounted /data is refused" || bad "refuse-data: $s"
expect "fsck /dev/vdb3: clean" "$LOG1" "explicit fsck of the new unmounted filesystem"
expect "Aether: powering off" "$LOG1" "boot 1 powered off"
s="$(sed -n '/^M:after-stop/,/^M:done/p' "$LOG1")"
grep -q 'DATA-NOT-MOUNTED' <<<"$s" && ok "stopping stored through ASS (SIGTERM) unmounted /data" || bad "after-stop: $s"
grep -q 'stored: unmounted /data' <<<"$s" && grep -q 'filesystem(s) unmounted at shutdown' <<<"$s" && ok "stored logged the orderly unmount of /data" || bad "stored log: $s"

# independent witnesses, after poweroff
D="$("$BIN/sfdisk" -d "$TMP/blank.img" 2>&1)"
grep -q 'label: gpt' <<<"$D" && [[ "$(grep -c '^/' <<<"$D")" == 3 ]] && ok "host sfdisk -d: GPT with exactly 3 partitions" || bad "host sees: $D"
grep -q 'type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B' <<<"$D" && grep -q 'type=0657FD6D-A4AB-43C4-84E5-0933C84B4F4F' <<<"$D" && grep -q 'type=0FC63DAF-8483-4772-8E79-3D69D8477DE4' <<<"$D" && ok "host sfdisk -d: ESP, swap and Linux-filesystem type GUIDs" || bad "GUIDs: $D"
off() { sed -nE "s/^.*img$1 *: *start= *([0-9]+),.*/\1/p" <<<"$D"; }; size() { sed -nE "s/^.*img$1 *: *start= *[0-9]+, size= *([0-9]+),.*/\1/p" <<<"$D"; }
part() { dd if="$TMP/blank.img" of="$TMP/p$1.img" bs=512 skip="$(off $1)" count="$(size $1)" 2>/dev/null; }
part 1; part 2; part 3
blkid -p "$TMP/p1.img" 2>&1 | grep -q 'TYPE="vfat"' && ok "host blkid: partition 1 is vfat" || bad "p1: $(blkid -p "$TMP/p1.img" 2>&1)"
blkid -p "$TMP/p2.img" 2>&1 | grep -q 'TYPE="swap"' && ok "host blkid: partition 2 is swap" || bad "p2: $(blkid -p "$TMP/p2.img" 2>&1)"
dumpe2fs -h "$TMP/p3.img" 2>&1 | grep -q 'volume name:   rootx' && ok "host dumpe2fs: partition 3 is ext4 labelled rootx" || bad "p3 label"
dumpe2fs -h "$TMP/data.img" 2>&1 | grep -q 'Filesystem features:.*needs_recovery' && bad "data.img still needs journal recovery (was not unmounted cleanly)" || ok "host dumpe2fs: /data's filesystem has no needs_recovery flag (it was unmounted cleanly before the guest powered off)"
[[ "$(debugfs -R 'cat /hello' "$TMP/data.img" 2>/dev/null)" == "hello" ]] && ok "host debugfs: the file written in the guest is on the disk" || bad "hello missing"
"$BIN/e2fsck" -fn "$TMP/data.img" >/dev/null 2>&1 && ok "host e2fsck -fn: the data filesystem is consistent" || bad "data.img inconsistent"

# ---- boot 2: damaged data disk -------------------------------------------------------------------------------
debugfs -w -R "ssv state 2" "$TMP/data.img" >/dev/null 2>&1; debugfs -w -R "set_inode_field <11> mode 0100644" "$TMP/data.img" >/dev/null 2>&1
cp "$TMP/data.img" "$TMP/probe.img"; "$BIN/e2fsck" -p "$TMP/probe.img" >/dev/null 2>&1; [[ $? -eq 4 ]] && ok "fixture: e2fsck -p refuses the damaged data disk (exit 4)" || bad "fixture not unrepairable"
cp "$TMP/data.img" "$TMP/data.pre"
LOG2="$TMP/boot2.log"
( serial_login "$LOG2"
  echo "echo M:degraded; aether storage degraded; echo RC=\$?"; sleep 1
  echo "echo M:status; aether storage status"; sleep 1
  echo "echo M:mounts; grep -E ' /data ' /proc/mounts"; sleep 1
  echo "echo M:write; echo x > /data/y; echo WRITE-RC=\$?"; sleep 1
  echo "echo M:alive; echo BOOT-CONTINUED; aether service list | head -3"; sleep 1
  echo "poweroff"; sleep 25 ) |
    KERNEL="$KERNEL" INITRD="$TMP/stor.cpio.gz" DISK="$TMP/data.img" DISK2="$TMP/blank.img" timeout 280 "$PROJECT/tools/run-qemu.sh" >"$LOG2" 2>&1
rc2=$?
[[ $rc2 -ne 124 ]] && ok "boot 2: QEMU exited after poweroff (no timeout)" || bad "boot 2 timed out"
expect "Aether: all services started" "$LOG2" "boot 2: the system still boots to the ready state with a failed-fsck disk"
expect "BOOT-CONTINUED" "$LOG2" "boot 2: shell and services usable"
expect "storage state: degraded" "$LOG2" "boot 2: aether storage degraded reports it"
expectre "degraded /data: fsck failed" "$LOG2" "boot 2: names /data and the fsck verdict"
expect "overall: degraded" "$LOG2" "boot 2: status says overall degraded"
expectre "/dev/vda /data ext4 ro,nosuid,nodev" "$LOG2" "boot 2: kernel mounted /data READ-ONLY"
expectre "WRITE-RC=[1-9]" "$LOG2" "boot 2: a write to the degraded filesystem fails"
expect "Aether: powering off" "$LOG2" "boot 2 powered off"
diff="$(cmp -l "$TMP/data.pre" "$TMP/data.img" || true)"
outside="$(awk '{o=$1-1; if (!((o>=1072 && o<=1075) || (o>=1400 && o<=1407) || (o>=2044 && o<=2047))) n++} END{print n+0}' <<<"$diff")"
if [[ "$outside" == 0 ]]; then
    ok "boot 2: filesystem data is unchanged (only e2fsck superblock bookkeeping may differ)"
else
    bad "boot 2: damaged disk changed in $outside place(s): $(tr '\n' ';' <<<"$diff")"
fi

echo
echo "QEMU-STORAGE SUMMARY pass=$pass fail=$fail"
if [[ $fail -ne 0 ]]; then echo "--- boot1 tail ---"; tail -n 60 "$LOG1"; echo "--- boot2 tail ---"; tail -n 40 "$LOG2"; exit 1; fi
echo "qemu-storage-test: PASS"
