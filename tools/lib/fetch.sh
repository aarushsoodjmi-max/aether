#!/bin/bash
# Shared download-and-verify helpers for every tool that obtains third-party bytes.
# Source this file; do not execute it.
#
# Policy (Phase 0, P0.1/P0.2/P0.4)
#   * Nothing is used unless it matches a pinned checksum. A download is verified in a
#     temporary file BEFORE it is placed in the download cache, so a bad or truncated
#     file can never be mistaken for a good one later.
#   * Resolution order for a file:  download cache -> seed directories -> mirror(s) -> upstream.
#   * AETHER_OFFLINE=1 forbids all network use; the build then works from cache/mirror only.
#
# Environment
#   AETHER_DL_DIR      download cache                       (default: <project>/dl)
#   AETHER_MIRROR      one or more mirrors, whitespace separated. Each is a directory,
#                      a file:// URL or an http(s):// base URL with a FLAT layout:
#                      <mirror>/<filename>. See docs/dependencies.md and tools/mirror.sh.
#   AETHER_SEED_DIRS   extra directories searched like a cache (default: the pre-Phase-0
#                      build/deps/debs and build/compat/debs, so existing checkouts keep working)
#   AETHER_OFFLINE     1 = never use the network (http(s) mirrors are skipped too)
#   AETHER_CURL_OPTS   extra curl options (e.g. a proxy CA bundle); never used to disable TLS checks
[[ -n "${_AETHER_FETCH_LIB:-}" ]] && return 0
_AETHER_FETCH_LIB=1

AF_PROJECT="${AF_PROJECT:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
AF_DL_DIR="${AETHER_DL_DIR:-$AF_PROJECT/dl}"

af_log() { echo "fetch: $*" >&2; }
af_die() { echo "fetch: error: $*" >&2; exit 1; }

# Names that may be created inside the cache: no slashes, no leading dot, conservative charset.
af_valid_name() { [[ "$1" =~ ^[A-Za-z0-9][A-Za-z0-9._+~-]*$ && "$1" != *..* ]]; }

# Last URL path component, percent-decoded (only %HH escapes; result is validated by the caller).
af_name_from_url() {
    local t="${1##*/}"; t="${t%%\?*}"
    printf '%b' "${t//%/\\x}"
}

af_hash() { # af_hash ALGO FILE
    case "$1" in
        sha256) sha256sum "$2" | cut -d' ' -f1 ;;
        sha512) sha512sum "$2" | cut -d' ' -f1 ;;
        *) af_die "unsupported hash algorithm: $1" ;;
    esac
}
af_hash_len() { case "$1" in sha256) echo 64 ;; sha512) echo 128 ;; *) echo 0 ;; esac; }

# af_verify ALGO EXPECTED FILE  -> 0 if the file exists and matches.
af_verify() {
    [[ -f "$3" ]] || return 1
    [[ "$(af_hash "$1" "$3")" == "$2" ]]
}

af_offline() { [[ "${AETHER_OFFLINE:-0}" == 1 ]]; }

af_seed_dirs() {
    if [[ -n "${AETHER_SEED_DIRS+x}" ]]; then echo "$AETHER_SEED_DIRS"
    else echo "$AF_PROJECT/build/deps/debs $AF_PROJECT/build/compat/debs"; fi
}

# Copy SRC to the cache as NAME if (and only if) it verifies. Atomic (rename within the cache dir).
af_adopt() { # af_adopt ALGO HASH NAME SRC
    local tmp="$AF_DL_DIR/.$3.part.$$"
    mkdir -p "$AF_DL_DIR"
    cp -- "$4" "$tmp" 2>/dev/null || { rm -f "$tmp"; return 1; }
    if af_verify "$1" "$2" "$tmp"; then mv -f -- "$tmp" "$AF_DL_DIR/$3"; return 0; fi
    rm -f "$tmp"; return 1
}

af_curl() { # af_curl URL OUTFILE
    # shellcheck disable=SC2086
    curl -fsSL --retry 3 --connect-timeout 20 ${AETHER_CURL_OPTS:-} -o "$2" "$1"
}

# af_fetch ALGO HASH NAME URL...
#   Ensures $AF_DL_DIR/NAME exists and matches HASH. Sets AF_FILE to its path.
#   Never prints on a cache hit; reports where a file came from otherwise.
af_fetch() {
    local algo="$1" want="$2" name="$3"; shift 3
    local -a urls=("$@")
    af_valid_name "$name" || af_die "refusing unsafe file name: $name"
    [[ "$want" =~ ^[0-9a-f]+$ && ${#want} -eq $(af_hash_len "$algo") ]] || af_die "$name: malformed $algo pin"
    AF_FILE="$AF_DL_DIR/$name"
    local tried=""

    # 1. cache
    if [[ -f "$AF_FILE" ]]; then
        af_verify "$algo" "$want" "$AF_FILE" && return 0
        af_log "cache copy of $name fails its checksum; discarding"
        rm -f -- "$AF_FILE"
    fi

    # 2. seed directories (older layouts, hand-copied files)
    local d
    for d in $(af_seed_dirs); do
        [[ -f "$d/$name" ]] || continue
        if af_adopt "$algo" "$want" "$name" "$d/$name"; then af_log "$name <- $d"; return 0; fi
        af_log "WARNING: $d/$name does not match the pinned $algo; ignored"
    done

    # 3. mirrors
    local m src tmp
    tmp="$AF_DL_DIR/.$name.part.$$"
    mkdir -p "$AF_DL_DIR"
    for m in ${AETHER_MIRROR:-}; do
        m="${m%/}"; tried+=" $m"
        case "$m" in
            http://*|https://*)
                af_offline && { af_log "offline: skipping network mirror $m"; continue; }
                if af_curl "$m/$name" "$tmp" 2>/dev/null && af_verify "$algo" "$want" "$tmp"; then
                    mv -f -- "$tmp" "$AF_FILE"; af_log "$name <- mirror $m"; return 0
                fi ;;
            *)
                src="${m#file://}/$name"
                if [[ -f "$src" ]]; then
                    if af_adopt "$algo" "$want" "$name" "$src"; then af_log "$name <- mirror $m"; return 0; fi
                    af_log "WARNING: mirror $m has $name but it does not match the pinned $algo; ignored"
                fi ;;
        esac
        rm -f -- "$tmp"
    done

    # 4. upstream
    if af_offline; then
        af_log "$name is not in the cache or any usable mirror and AETHER_OFFLINE=1."
        af_log "  searched: $AF_DL_DIR${tried:+ and mirrors:$tried}"
        af_log "  populate a mirror on a connected machine (tools/mirror.sh populate DIR), copy it here,"
        af_log "  then set AETHER_MIRROR=DIR  (or run: tools/mirror.sh import DIR)."
        return 1
    fi
    local u
    for u in "${urls[@]}"; do
        if af_curl "$u" "$tmp" 2>/dev/null; then
            if af_verify "$algo" "$want" "$tmp"; then mv -f -- "$tmp" "$AF_FILE"; af_log "$name <- $u"; return 0; fi
            af_log "CHECKSUM MISMATCH from $u (expected $algo $want); discarded"
        else
            af_log "cannot download $u"
        fi
        rm -f -- "$tmp"
    done
    af_log "could not obtain $name from the cache, mirrors${tried:+ ($tried )}or upstream."
    af_log "  If upstream removed it, recover the exact file and run: tools/mirror.sh import <dir-containing-it>"
    return 1
}
