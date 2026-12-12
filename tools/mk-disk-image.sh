#!/bin/bash
# Build a persistent ext4 disk image from an Aether rootfs directory.
# Does not mount anything and does not require root (uses mke2fs -d).
#
# Environment:
#   ROOT        rootfs directory (default build/rootfs-disk)
#   DISK        output image path (default build/aether-disk.img)
#   DISK_SIZE   image size (default 256M)
#   DISK_LABEL  filesystem label (default AETHER_ROOT)
#   DISK_UUID   filesystem UUID (default deterministic)
set -euo pipefail

PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
ROOT="${ROOT:-$PROJECT/build/rootfs-disk}"
DISK="${DISK:-$PROJECT/build/aether-disk.img}"
DISK_SIZE="${DISK_SIZE:-256M}"
DISK_LABEL="${DISK_LABEL:-AETHER_ROOT}"
DISK_UUID="${DISK_UUID:-a3e7a3e7-0000-4000-8000-000000000001}"

[[ -d "$ROOT" ]] || { echo "missing rootfs dir: $ROOT" >&2; exit 1; }
command -v mke2fs >/dev/null || { echo "mke2fs not found" >&2; exit 1; }
command -v debugfs >/dev/null || { echo "debugfs not found (install e2fsprogs)" >&2; exit 1; }

mkdir -p "$(dirname "$DISK")"
rm -f -- "$DISK"
# Create image file (sparse).
truncate -s "$DISK_SIZE" "$DISK"

# Populate ext4 from directory. -d avoids mounting. Deterministic-ish metadata where possible.
# Note: mke2fs embeds timestamps; SOURCE_DATE_EPOCH is respected by newer mke2fs.
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-0}"
E2FSPROGS_FAKE_TIME="${SOURCE_DATE_EPOCH}" \
mke2fs -q -F -t ext4 -d "$ROOT" -L "$DISK_LABEL" -U "$DISK_UUID" \
    -O ^metadata_csum_seed -E "root_owner=0:0,hash_seed=$DISK_UUID" \
    "$DISK" >/dev/null

# mke2fs -d preserves the build user's ownership. A bootable system image must not
# make system files owner-writable by whichever user happened to build it.
owner_commands="$(mktemp)"
owner_log="$(mktemp)"
trap 'rm -f -- "$owner_commands" "$owner_log"' EXIT
while IFS= read -r -d '' path; do
    if [[ "$path" == "$ROOT" ]]; then image_path="/"; else image_path="/${path#"$ROOT"/}"; fi
    printf 'set_inode_field "%s" uid 0\nset_inode_field "%s" gid 0\n' \
        "$image_path" "$image_path" >>"$owner_commands"
done < <(find "$ROOT" -print0)
if ! debugfs -w -f "$owner_commands" "$DISK" >"$owner_log" 2>&1; then
    cat "$owner_log" >&2
    exit 1
fi
if grep -qE 'File not found|Command not found|Bad field|Unknown field' "$owner_log"; then
    cat "$owner_log" >&2
    exit 1
fi

echo "Aether disk image built: $DISK (label=$DISK_LABEL uuid=$DISK_UUID size=$DISK_SIZE)"
ls -l "$DISK"
