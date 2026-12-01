#!/bin/bash
# Build the pinned BusyBox release out-of-tree into build/busybox-obj and
# install the resulting static binary at build/bin/busybox.
set -euo pipefail

PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$PROJECT/src/packages/busybox-1.37.0"
TARBALL="$PROJECT/src/packages/busybox-1.37.0.tar.bz2"
OBJ="$PROJECT/build/busybox-obj"
OUT="$PROJECT/build/bin/busybox"
JOBS="${JOBS:-$(nproc)}"

# Only the BusyBox line: the kernel tarball is listed too but is externally managed and absent here.
( cd "$PROJECT/src/packages" && grep ' busybox-' "$PROJECT/checksums/sources.sha256" | sha256sum -c - >/dev/null ) \
    || { echo "BusyBox tarball checksum mismatch" >&2; exit 1; }

# Re-extract from the verified tarball if the source tree is missing.
if [[ ! -f "$SRC/Makefile" ]]; then
    tar -C "$PROJECT/src/packages" -xjf "$TARBALL"
fi

mkdir -p "$OBJ" "$PROJECT/build/logs" "$(dirname "$OUT")"
cp "$PROJECT/config/busybox.config" "$OBJ/.config"

LOG="$PROJECT/build/logs/busybox.log"
if ! { make -C "$SRC" O="$OBJ" oldconfig </dev/null &&
       make -C "$SRC" O="$OBJ" -j"$JOBS" busybox; } >"$LOG" 2>&1; then
    echo "BusyBox build failed; see $LOG" >&2
    tail -n 20 "$LOG" >&2
    exit 1
fi

install -m 0755 "$OBJ/busybox" "$OUT"
echo "BusyBox built: $OUT"
