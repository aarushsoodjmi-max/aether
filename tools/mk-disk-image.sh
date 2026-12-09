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

mkdir -p "$(dirname "$DISK")"
rm -f -- "$DISK"
# Create image file (sparse).
truncate -s "$DISK_SIZE" "$DISK"

# Populate ext4 from directory. -d avoids mounting. Deterministic-ish metadata where possible.
# Note: mke2fs embeds timestamps; SOURCE_DATE_EPOCH is respected by newer mke2fs.
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-0}"
E2FSPROGS_FAKE_TIME="${SOURCE_DATE_EPOCH}" \
mke2fs -q -F -t ext4 -d "$ROOT" -L "$DISK_LABEL" -U "$DISK_UUID" \
    -O ^metadata_csum_seed -E hash_seed="$DISK_UUID" \
    "$DISK" >/dev/null

echo "Aether disk image built: $DISK (label=$DISK_LABEL uuid=$DISK_UUID size=$DISK_SIZE)"
ls -l "$DISK"
