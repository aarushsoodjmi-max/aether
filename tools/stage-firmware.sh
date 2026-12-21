#!/bin/bash
# Fetch the pinned device firmware (config/firmware.lock), verify every file (SHA-256) and lay it out under build/firmware exactly as the
# kernel asks for it under /lib/firmware. tools/build-rootfs.sh copies build/firmware into the image (so the initramfs has it for built-in
# drivers). Source order: download cache (dl/) -> AETHER_MIRROR -> upstream; see tools/lib/fetch.sh. Never touches the host.
#   tools/stage-firmware.sh            stage everything in the lock
#   tools/stage-firmware.sh --list     show the pins and whether each is already staged
set -euo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=lib/fetch.sh
. "$PROJECT/tools/lib/fetch.sh"
# shellcheck source=lib/pins.sh
. "$PROJECT/tools/lib/pins.sh"
OUT="$PROJECT/build/firmware"
list=0
case "${1:-}" in
    "") ;;
    --list) list=1 ;;
    *) echo "usage: stage-firmware.sh [--list]" >&2; exit 2 ;;
esac
n=0
while IFS=$'\t' read -r kind name ver algo hash size file urls; do
    n=$((n+1))
    # The relative path comes from a tracked lock file, but it still must not climb out of the firmware tree.
    case "$name" in /*|*..*|"") echo "refusing unsafe firmware path '$name'" >&2; exit 1 ;; esac
    if [[ $list == 1 ]]; then
        if [[ -f "$OUT/$name" ]]; then st=staged; else st="not staged"; fi
        printf '%-44s %9s  %s\n' "$name" "$size" "$st"; continue
    fi
    # shellcheck disable=SC2086
    af_fetch "$algo" "$hash" "$file" $urls || { echo "cannot obtain $name (see messages above)" >&2; exit 1; }
    mkdir -p "$OUT/$(dirname "$name")"
    install -m 0644 "$AF_FILE" "$OUT/$name"
    echo "firmware $name ($size bytes, $algo verified)"
done < <(ap_pins firmware)
[[ $n -gt 0 ]] || { echo "no firmware pins in config/firmware.lock" >&2; exit 1; }
[[ $list == 1 ]] || echo "firmware staged in $OUT ($n file(s))"
