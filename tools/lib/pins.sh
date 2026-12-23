#!/bin/bash
# Enumerates every pinned third-party artifact as tab-separated records:
#   kind  name  version  algo  hash  size  filename  url[ url...]
# kinds: build-dep (config/build-deps.lock), compat-runtime (config/compat-runtime.lock),
#        source (checksums/sources.sha256 + config/source-urls.lock), test-env (config/test-env.lock),
#        firmware (config/firmware.lock: device firmware blobs, sha256)
# Source this file; it needs lib/fetch.sh (af_name_from_url).
[[ -n "${_AETHER_PINS_LIB:-}" ]] && return 0
_AETHER_PINS_LIB=1

# AETHER_PIN_ROOT lets the unit tests point at a fabricated project; AETHER_*_LOCK override single files.
AP_ROOT="${AETHER_PIN_ROOT:-$AF_PROJECT}"
AP_BUILD_DEPS_LOCK="${AETHER_BUILD_DEPS_LOCK:-$AP_ROOT/config/build-deps.lock}"
AP_COMPAT_LOCK="${AETHER_COMPAT_LOCK:-$AP_ROOT/config/compat-runtime.lock}"
AP_TESTENV_LOCK="${AETHER_TESTENV_LOCK:-$AP_ROOT/config/test-env.lock}"
AP_FIRMWARE_LOCK="${AETHER_FIRMWARE_LOCK:-$AP_ROOT/config/firmware.lock}"
AP_SOURCES_SUMS="${AETHER_SOURCES_SUMS:-$AP_ROOT/checksums/sources.sha256}"
AP_SOURCES_URLS="${AETHER_SOURCES_URLS:-$AP_ROOT/config/source-urls.lock}"

_ap_deb_lock() { # _ap_deb_lock KIND FILE   (format: NAME VERSION SHA512 SIZE URL [URL...])
    local kind="$1" f="$2" name ver sha size url rest urls
    [[ -f "$f" ]] || return 0
    while read -r name ver sha size url rest; do
        [[ -z "${name:-}" || "$name" == \#* ]] && continue
        # Extra URLs are tried in order only after the cache, mirrors and the primary URL; every one is verified
        # against the SAME pinned SHA512, so a fallback cannot weaken verification.
        urls="$url${rest:+ $rest}"
        printf '%s\t%s\t%s\tsha512\t%s\t%s\t%s\t%s\n' "$kind" "$name" "$ver" "$sha" "$size" "$(af_name_from_url "$url")" "$urls"
    done < "$f"
}

_ap_firmware_lock() { # FILE   (format: RELPATH COMMIT SHA256 SIZE URL); the pin name is the relative path under /lib/firmware
    local f="$1" name ver sha size url
    [[ -f "$f" ]] || return 0
    while read -r name ver sha size url; do
        [[ -z "${name:-}" || "$name" == \#* ]] && continue
        printf 'firmware\t%s\t%s\tsha256\t%s\t%s\t%s\t%s\n' "$name" "$ver" "$sha" "$size" "$(af_name_from_url "$url")" "$url"
    done < "$f"
}

ap_pins() { # ap_pins [KIND...]   (no argument = all kinds)
    local want=" ${*:-build-dep compat-runtime source test-env firmware} "
    [[ "$want" == *" build-dep "*      ]] && _ap_deb_lock build-dep      "$AP_BUILD_DEPS_LOCK"
    [[ "$want" == *" compat-runtime "* ]] && _ap_deb_lock compat-runtime "$AP_COMPAT_LOCK"
    [[ "$want" == *" test-env "*       ]] && _ap_deb_lock test-env       "$AP_TESTENV_LOCK"
    [[ "$want" == *" firmware "*       ]] && _ap_firmware_lock           "$AP_FIRMWARE_LOCK"
    if [[ "$want" == *" source "* && -f "$AP_SOURCES_SUMS" ]]; then
        local hash file urls ufile rest
        while read -r hash file; do
            [[ -z "${hash:-}" || "$hash" == \#* ]] && continue
            urls=""
            if [[ -f "$AP_SOURCES_URLS" ]]; then
                while read -r ufile rest; do
                    [[ "$ufile" == "$file" ]] && urls="$rest"
                done < <(grep -v '^[[:space:]]*#' "$AP_SOURCES_URLS" || true)
            fi
            printf 'source\t%s\t-\tsha256\t%s\t-\t%s\t%s\n' "$file" "$hash" "$file" "$urls"
        done < "$AP_SOURCES_SUMS"
    fi
}

# ap_fetch_kind KIND  -> fetch every pin of that kind into the cache (fails on the first problem)
ap_fetch_kind() {
    local kind name ver algo hash size file urls rc=0
    while IFS=$'\t' read -r kind name ver algo hash size file urls; do
        # shellcheck disable=SC2086
        af_fetch "$algo" "$hash" "$file" $urls || rc=1
    done < <(ap_pins "$1")
    return $rc
}
