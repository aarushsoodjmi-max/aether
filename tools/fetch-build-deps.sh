#!/bin/bash
# Fetch, verify (SHA-512) and extract pinned build-time deps (config/build-deps.lock) into build/deps.
# Source order: download cache (dl/) -> AETHER_MIRROR -> upstream; see tools/lib/fetch.sh and docs/dependencies.md.
# Never touches the host.
set -euo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=lib/fetch.sh
. "$PROJECT/tools/lib/fetch.sh"
# shellcheck source=lib/pins.sh
. "$PROJECT/tools/lib/pins.sh"
OUT="$PROJECT/build/deps/root"
rm -rf -- "$OUT"; mkdir -p "$OUT"
while IFS=$'\t' read -r kind name ver algo hash size file urls; do
    echo "dep $name $ver"
    # shellcheck disable=SC2086
    af_fetch "$algo" "$hash" "$file" $urls || { echo "cannot obtain $name $ver (see messages above)" >&2; exit 1; }
    dpkg-deb -x "$AF_FILE" "$OUT"
done < <(ap_pins build-dep)
echo "build deps extracted: $OUT"
