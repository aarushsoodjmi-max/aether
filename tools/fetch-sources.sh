#!/bin/bash
# Fetch and verify pinned source archives (BusyBox, Linux kernel) into the download cache (dl/).
# Usage: tools/fetch-sources.sh [busybox|kernel|all]     (default: all)
#        tools/fetch-sources.sh --path busybox|kernel     print the verified archive path (fetching if needed)
# Hashes: checksums/sources.sha256   URLs: config/source-urls.lock   (see docs/dependencies.md)
set -euo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=lib/fetch.sh
. "$PROJECT/tools/lib/fetch.sh"
# shellcheck source=lib/pins.sh
. "$PROJECT/tools/lib/pins.sh"

pick() { # pick busybox|kernel -> record on stdout
    local pat; case "$1" in busybox) pat='busybox-' ;; kernel) pat='linux-' ;; *) echo "unknown source: $1" >&2; exit 2 ;; esac
    ap_pins source | awk -F'\t' -v p="$pat" 'index($2, p) == 1' 
}
fetch_one() {
    local rec kind name ver algo hash size file urls
    rec="$(pick "$1")"; [[ -n "$rec" ]] || { echo "no pinned source for '$1' in checksums/sources.sha256" >&2; exit 1; }
    [[ "$(wc -l <<<"$rec")" -eq 1 ]] || { echo "more than one pinned source matches '$1'" >&2; exit 1; }
    IFS=$'\t' read -r kind name ver algo hash size file urls <<<"$rec"
    # shellcheck disable=SC2086
    af_fetch "$algo" "$hash" "$file" $urls
}

if [[ "${1:-}" == --path ]]; then
    fetch_one "${2:?busybox|kernel}" >&2 || exit 1
    echo "$AF_FILE"; exit 0
fi
case "${1:-all}" in
    all) fetch_one busybox; echo "source: $AF_FILE"; fetch_one kernel; echo "source: $AF_FILE" ;;
    busybox|kernel) fetch_one "$1"; echo "source: $AF_FILE" ;;
    *) echo "usage: $0 [busybox|kernel|all] | --path busybox|kernel" >&2; exit 2 ;;
esac
