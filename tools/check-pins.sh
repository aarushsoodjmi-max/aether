#!/bin/bash
# Static hygiene checks for third-party inputs (Phase 0). Fast, offline, no downloads.
#  1. every pin is well formed (hash length, size, URL scheme, unique file names)
#  2. checksums/sources.sha256 and config/source-urls.lock list exactly the same files
#  3. no tool fetches from the network except through tools/lib/fetch.sh (allowlist below)
#  4. no third-party archives/trees are tracked in git; no unexpected files in the repository root
set -uo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=lib/fetch.sh
. "$PROJECT/tools/lib/fetch.sh"
# shellcheck source=lib/pins.sh
. "$PROJECT/tools/lib/pins.sh"
cd "$PROJECT" || exit 1
fail=0; bad() { echo "check-pins: FAIL: $*"; fail=1; }

# 1 --------------------------------------------------------------------------------------------
declare -A seen_hash=()
n=0
while IFS=$'\t' read -r kind name ver algo hash size file urls; do
    n=$((n+1))
    [[ "$hash" =~ ^[0-9a-f]+$ && ${#hash} -eq $(af_hash_len "$algo") ]] || bad "$kind/$name: malformed $algo"
    [[ "$size" == - || "$size" =~ ^[0-9]+$ ]] || bad "$kind/$name: size is not a number"
    af_valid_name "$file" || bad "$kind/$name: unsafe file name '$file'"
    if [[ -n "${seen_hash[$file]:-}" ]]; then
        [[ "${seen_hash[$file]}" == "$algo:$hash:$size" ]] || bad "conflicting duplicate pin for $file"
    else
        seen_hash[$file]="$algo:$hash:$size"
    fi
    [[ -n "$urls" ]] || bad "$kind/$name: no upstream URL"
    for u in $urls; do [[ "$u" =~ ^https?:// ]] || bad "$kind/$name: non-http(s) URL $u"; done
done < <(ap_pins)
[[ $n -gt 0 ]] || bad "no pins found"

# 2 --------------------------------------------------------------------------------------------
if [[ -f "$AP_SOURCES_SUMS" && -f "$AP_SOURCES_URLS" ]]; then
    a="$(grep -v '^[[:space:]]*#' "$AP_SOURCES_SUMS" | awk 'NF{print $2}' | sort)"
    b="$(grep -v '^[[:space:]]*#' "$AP_SOURCES_URLS" | awk 'NF{print $1}' | sort)"
    [[ "$a" == "$b" ]] || bad "checksums/sources.sha256 and config/source-urls.lock list different files"
fi

# 3 --------------------------------------------------------------------------------------------
# Allowed to talk to the network or a package manager directly (each must stay pinned/verified by other means):
ALLOW='^(tools/lib/fetch\.sh|tools/check-pins\.sh|tools/resolve-test-env-lock\.sh|tools/build-rootfs\.sh|tests/test_fetch\.sh)$|tools/ci\.sh|\.github/workflows/ci\.yml'   # build-rootfs.sh only names the busybox 'wget' applet; test_fetch.sh curls 127.0.0.1
while IFS= read -r f; do
    [[ "$f" =~ $ALLOW ]] && continue
    if grep -nE '(^|[^A-Za-z_-])(curl|wget|apt-get|apt|pip3? install|npm install|git clone|go get)([[:space:]]|$)' "$f" \
        | grep -vE '^[0-9]+:[[:space:]]*#' | grep -q .; then
        bad "$f fetches or installs software outside tools/lib/fetch.sh"
    fi
done < <(find tools tests .github -type f \( -name '*.sh' -o -name '*.yml' \) 2>/dev/null | sort; echo Makefile)

# 4 --------------------------------------------------------------------------------------------
if git -C "$PROJECT" rev-parse --git-dir >/dev/null 2>&1; then
    t="$(git ls-files | grep -E '(\.(tar|tgz|deb|whl|rpm|zip|xz|bz2|gz)$|^src/packages/|^dl/|^src/kernel/)' || true)"
    [[ -z "$t" ]] || bad "third-party archives or fetched sources are tracked: $(echo "$t" | head -5 | tr '\n' ' ')"
fi
# Only these may exist in the repository root (this is what catches stray files such as a stray .whl).
ROOT_ALLOW='^(\.git|\.github|\.gitignore|Makefile|README\.md|LICENSE|checksums|config|docs|src|tests|tools|build|dl|mirror|DEV_STAGES\.md|current_stage\.md)$'
for e in $(ls -A "$PROJECT"); do [[ "$e" =~ $ROOT_ALLOW ]] || bad "unexpected entry in repository root: $e"; done

[[ $fail -eq 0 ]] && echo "check-pins: OK ($n pins, sources/URLs consistent, no stray inputs)"
exit $fail
