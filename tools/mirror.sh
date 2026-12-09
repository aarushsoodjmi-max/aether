#!/bin/bash
# Manage the dependency mirror (Phase 0, P0.4): a flat directory of the exact pinned archives, each verified
# against the checksum in the repository. A mirror can be a directory (CI cache, USB disk, NFS), served over
# http(s) by any static file server, or attached to a release; point builds at it with AETHER_MIRROR.
#
#   tools/mirror.sh list                       every pinned artifact: kind, name, version, hash prefix, file
#   tools/mirror.sh status                     where each pin is available right now (cache / mirror), no network
#   tools/mirror.sh fetch [KIND...]            fetch every pin into the download cache dl/ only (make deps)
#   tools/mirror.sh populate DIR [--allow-missing] [KIND...]
#                                              fetch every pin (cache -> seed -> AETHER_MIRROR -> upstream), verify,
#                                              copy into DIR, write DIR/SHA256SUMS and DIR/MANIFEST.tsv
#   tools/mirror.sh import DIR...              adopt already-downloaded files (e.g. an old build/compat/debs) into the
#                                              cache if - and only if - they match a pin. Use this when upstream has
#                                              dropped a pinned version.
#   tools/mirror.sh verify DIR                 every pin present in DIR and matching; no stray or modified files
# KIND is one of: build-dep compat-runtime source test-env
set -euo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=lib/fetch.sh
. "$PROJECT/tools/lib/fetch.sh"
# shellcheck source=lib/pins.sh
. "$PROJECT/tools/lib/pins.sh"

usage() { sed -n '2,22p' "$0" | sed 's/^# \{0,1\}//'; exit 2; }
cmd="${1:-}"; [[ -n "$cmd" ]] || usage; shift || true

cmd_list() {
    local kind name ver algo hash size file urls
    printf '%-15s %-22s %-28s %-8s %s\n' KIND NAME VERSION HASH FILE
    while IFS=$'\t' read -r kind name ver algo hash size file urls; do
        printf '%-15s %-22s %-28s %-8s %s\n' "$kind" "$name" "$ver" "${algo}:${hash:0:6}" "$file"
    done < <(ap_pins)
}

cmd_status() {
    local kind name ver algo hash size file urls where d m miss=0
    while IFS=$'\t' read -r kind name ver algo hash size file urls; do
        where="MISSING"
        if af_verify "$algo" "$hash" "$AF_DL_DIR/$file"; then where="cache"
        else
            for d in $(af_seed_dirs); do af_verify "$algo" "$hash" "$d/$file" && { where="seed:$d"; break; }; done
            if [[ "$where" == MISSING ]]; then
                for m in ${AETHER_MIRROR:-}; do
                    case "$m" in http*) continue ;; esac
                    af_verify "$algo" "$hash" "${m#file://}/$file" && { where="mirror:$m"; break; }
                done
            fi
        fi
        [[ "$where" == MISSING ]] && miss=$((miss+1))
        printf '%-8s %-15s %s\n' "$where" "$kind" "$file"
    done < <(ap_pins "$@")
    [[ $miss -eq 0 ]] || { echo "$miss pinned artifact(s) are not available offline" >&2; return 1; }
}

cmd_fetch() {
    local kind name ver algo hash size file urls rc=0 n=0
    while IFS=$'\t' read -r kind name ver algo hash size file urls; do
        # shellcheck disable=SC2086
        if af_fetch "$algo" "$hash" "$file" $urls; then n=$((n+1)); else rc=1; fi
    done < <(ap_pins "$@")
    echo "deps: $n pinned artifact(s) available in $AF_DL_DIR"
    return $rc
}

cmd_populate() {
    local dest="" allow_missing=0 kinds=() a
    for a in "$@"; do
        case "$a" in
            --allow-missing) allow_missing=1 ;;
            build-dep|compat-runtime|source|test-env) kinds+=("$a") ;;
            -*) usage ;;
            *) [[ -z "$dest" ]] && dest="$a" || usage ;;
        esac
    done
    [[ -n "$dest" ]] || usage
    mkdir -p "$dest"
    local kind name ver algo hash size file urls n=0 missing=() sums
    while IFS=$'\t' read -r kind name ver algo hash size file urls; do
        # shellcheck disable=SC2086
        if af_fetch "$algo" "$hash" "$file" $urls; then
            if ! af_verify "$algo" "$hash" "$dest/$file"; then
                cp -f -- "$AF_FILE" "$dest/.$file.part" && mv -f -- "$dest/.$file.part" "$dest/$file"
            fi
            n=$((n+1))
        else
            missing+=("$file")
        fi
    done < <(ap_pins "${kinds[@]}")
    # Index files are regenerated from what is actually in DIR, never from the pins, so they cannot lie.
    ( cd "$dest" && : > .SHA256SUMS.new && for f in $(ls -1 | grep -v -e '^SHA256SUMS$' -e '^MANIFEST.tsv$' | LC_ALL=C sort); do sha256sum -- "$f" >> .SHA256SUMS.new; done && mv .SHA256SUMS.new SHA256SUMS )
    ap_pins "${kinds[@]}" | awk -F'\t' '{print $1 "\t" $2 "\t" $3 "\t" $4 ":" $5 "\t" $7}' | LC_ALL=C sort > "$dest/MANIFEST.tsv"
    echo "mirror $dest: $n artifact(s) present, ${#missing[@]} missing"
    if [[ ${#missing[@]} -gt 0 ]]; then
        printf '  MISSING %s\n' "${missing[@]}" >&2
        echo "  (upstream no longer serves these; if you still have the files, run: tools/mirror.sh import <dir>, then populate again)" >&2
        [[ $allow_missing -eq 1 ]] || return 1
    fi
}

cmd_import() {
    [[ $# -ge 1 ]] || usage
    local kind name ver algo hash size file urls d found=0 left=0 hit
    while IFS=$'\t' read -r kind name ver algo hash size file urls; do
        hit=0
        if af_verify "$algo" "$hash" "$AF_DL_DIR/$file"; then continue; fi
        for d in "$@"; do
            [[ -f "$d/$file" ]] || continue
            if af_adopt "$algo" "$hash" "$file" "$d/$file"; then echo "imported $file from $d"; found=$((found+1)); hit=1; break
            else echo "skipped  $d/$file: does not match the pinned $algo" >&2; fi
        done
        [[ $hit -eq 1 ]] || left=$((left+1))
    done < <(ap_pins)
    echo "import: $found adopted; $left pinned artifact(s) still not in the cache"
}

cmd_verify() {
    local dir="${1:-}"; [[ -d "$dir" ]] || usage
    local kind name ver algo hash size file urls bad=0 known=" "
    while IFS=$'\t' read -r kind name ver algo hash size file urls; do
        known+="$file "
        if [[ ! -f "$dir/$file" ]]; then echo "MISSING  $file"; bad=$((bad+1))
        elif ! af_verify "$algo" "$hash" "$dir/$file"; then echo "MISMATCH $file"; bad=$((bad+1)); fi
    done < <(ap_pins)
    local f; for f in "$dir"/*; do
        f="${f##*/}"; [[ "$f" == SHA256SUMS || "$f" == MANIFEST.tsv || "$f" == '*' ]] && continue
        [[ "$known" == *" $f "* ]] || echo "note: unpinned file in mirror: $f"
    done
    if [[ -f "$dir/SHA256SUMS" ]]; then
        ( cd "$dir" && sha256sum -c --quiet SHA256SUMS ) >/dev/null 2>&1 || { echo "SHA256SUMS does not match the directory contents"; bad=$((bad+1)); }
    fi
    if [[ $bad -eq 0 ]]; then echo "mirror $dir: OK ($(ap_pins | wc -l) pinned artifacts)"; else echo "mirror $dir: $bad problem(s)" >&2; return 1; fi
}

case "$cmd" in
    list) cmd_list ;;
    fetch) cmd_fetch "$@" ;;
    status) cmd_status "$@" ;;
    populate) cmd_populate "$@" ;;
    import) cmd_import "$@" ;;
    verify) cmd_verify "$@" ;;
    *) usage ;;
esac
