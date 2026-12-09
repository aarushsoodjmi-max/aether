#!/bin/bash
# Build the pinned BusyBox release out-of-tree into build/busybox-obj and
# install the resulting static binary at build/bin/busybox.
#
# The source is NOT committed (Phase 0, P0.2): the pinned tarball is obtained by tools/fetch-sources.sh
# (download cache -> AETHER_MIRROR -> upstream, sha256-verified against checksums/sources.sha256) and
# extracted into build/src/. Nothing is generated inside a source tree that is tracked by git.
set -euo pipefail

PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
OBJ="$PROJECT/build/busybox-obj"
OUT="$PROJECT/build/bin/busybox"
JOBS="${JOBS:-$(nproc)}"

TARBALL="$("$PROJECT/tools/fetch-sources.sh" --path busybox)"
VER="$(basename "$TARBALL" .tar.bz2)"            # busybox-1.37.0
SRC="$PROJECT/build/src/$VER"
STAMP="$SRC/.aether-source-sha256"
WANT="$(sha256sum "$TARBALL" | cut -d' ' -f1)"

# (Re-)extract from the verified tarball unless the tree already came from exactly this archive.
if [[ ! -f "$SRC/Makefile" || "$(cat "$STAMP" 2>/dev/null)" != "$WANT" ]]; then
    rm -rf -- "$SRC" "$OBJ"
    mkdir -p "$PROJECT/build/src"
    tar -C "$PROJECT/build/src" -xjf "$TARBALL"
    echo "$WANT" > "$STAMP"
fi

mkdir -p "$OBJ" "$PROJECT/build/logs" "$(dirname "$OUT")"
cp "$PROJECT/config/busybox.config" "$OBJ/.config"

# Reproducibility: no wall-clock time and no build-path leakage in the binary.
export KCONFIG_NOTIMESTAMP=1
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-0}"
RFLAGS="-ffile-prefix-map=$PROJECT=. -fdebug-prefix-map=$PROJECT=."

LOG="$PROJECT/build/logs/busybox.log"
if ! { make -C "$SRC" O="$OBJ" oldconfig </dev/null &&
       make -C "$SRC" O="$OBJ" -j"$JOBS" EXTRA_CFLAGS="$RFLAGS" busybox; } >"$LOG" 2>&1; then
    echo "BusyBox build failed; see $LOG" >&2
    tail -n 20 "$LOG" >&2
    exit 1
fi

install -m 0755 "$OBJ/busybox" "$OUT"
echo "BusyBox built: $OUT"
