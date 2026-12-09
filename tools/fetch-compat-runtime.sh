#!/bin/bash
# Fetch, verify (SHA-512) and extract the pinned glibc-ABI runtime listed in
# config/compat-runtime.lock into build/compat/{debs,runtime}. Never touches the host.
# The runtime is an UPSTREAM glibc 2.39 import (temporary); see docs/compat.md.
# Source order: download cache (dl/) -> AETHER_MIRROR -> upstream (see tools/lib/fetch.sh, docs/dependencies.md).
# Ubuntu removes superseded package versions from archive.ubuntu.com, so the mirror is the durable source.
set -euo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=lib/fetch.sh
. "$PROJECT/tools/lib/fetch.sh"
# shellcheck source=lib/pins.sh
. "$PROJECT/tools/lib/pins.sh"
DEBS="$PROJECT/build/compat/debs"
OUT="$PROJECT/build/compat/runtime"
mkdir -p "$DEBS"
rm -rf -- "$OUT"; mkdir -p "$OUT"
# Stale debs from an earlier pin must not be picked up by tools/build-compat-repo.sh's globs.
find "$DEBS" -maxdepth 1 -name '*.deb' -delete
while IFS=$'\t' read -r kind name ver algo hash size file urls; do
    echo "runtime $name $ver"
    # shellcheck disable=SC2086
    af_fetch "$algo" "$hash" "$file" $urls || { echo "cannot obtain $name $ver (see messages above)" >&2; exit 1; }
    cp -f -- "$AF_FILE" "$DEBS/$file"
    dpkg-deb -x "$AF_FILE" "$OUT"
done < <(ap_pins compat-runtime)
echo "compat runtime extracted: $OUT"
