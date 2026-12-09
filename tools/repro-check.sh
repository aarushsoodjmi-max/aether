#!/bin/bash
# Reproducible-build check (Phase 0, P0.9): two clean builds of the same sources must produce byte-identical
# initramfs images, package artifacts (.aether files, INDEX, INDEX.sig) and binaries.
#
# The two builds are made as different as a legitimate environment may be, so hidden inputs show up:
#   - different directories (a path leaking into any artifact differs)       - different TZ and LANG/LC_ALL
#   - different source-file mtimes and parallelism (make -j1 vs -jN)         - separate clean build trees
# and the same where reproducibility requires it: SOURCE_DATE_EPOCH, AETHER_INDEX_TIMESTAMP, the signing key
# (Ed25519 is deterministic: one key is generated once and installed in both trees), the pinned dependency cache.
#
# Usage: tools/repro-check.sh [--selftest-only] [--keep]
# Env:   REPRO_TARGETS="initramfs compat"   what to build/compare (initramfs = plain image; compat = glibc-compat image
#                                           + signed package repository; needs the pinned glibc runtime in dl/ or AETHER_MIRROR)
#        REPRO_KERNEL=1                     also build + compare the kernel (slow; needs the pinned kernel tarball)
#        REPRO_WORKDIR=DIR                  where the two trees go (default: a fresh temp dir, removed on success)
# Exit: 0 identical, 1 differences found, 2 could not build.
set -uo pipefail
P="$(cd "$(dirname "$0")/.." && pwd)"
KEEP=0; SELFONLY=0
for a in "$@"; do case "$a" in --keep) KEEP=1 ;; --selftest-only) SELFONLY=1 ;; *) sed -n '2,20p' "$0"; exit 2 ;; esac; done
TARGETS="${REPRO_TARGETS:-initramfs compat}"
SDE=1700000000; TS=1700000000

# ---- compare: print one "hash  relative/path" line per artifact, diff the two listings --------------------
list_artifacts() { # list_artifacts TREE -> sorted "sha256  path" lines
    local t="$1"
    ( cd "$t" && { ls build/aether-initramfs.cpio.gz build/aether-compat-initramfs.cpio.gz build/kernel/bzImage 2>/dev/null
                   [[ -d build/compat/repo ]] && find build/compat/repo -type f
                   find build/bin -maxdepth 1 -type f ; } | LC_ALL=C sort | xargs -r sha256sum )
}
compare_trees() { # compare_trees A B -> 0 if identical (and non-empty)
    local a b; a="$(list_artifacts "$1")"; b="$(list_artifacts "$2")"
    [[ -n "$a" ]] || { echo "repro: no artifacts found in $1" >&2; return 2; }
    if [[ "$a" == "$b" ]]; then echo "repro: $(wc -l <<<"$a") artifacts byte-identical"; return 0; fi
    echo "repro: DIFFERENCES between the two builds:" >&2
    diff <(echo "$a") <(echo "$b") | grep '^[<>]' | sed 's/^/    /' >&2
    return 1
}

selftest() { # the check must be able to fail: prove it detects a changed byte, a missing and an extra artifact
    local d; d="$(mktemp -d /tmp/aether-repro-self-XXXXXX)"; trap 'rm -rf "$d"' RETURN
    mkdir -p "$d"/{a,b}/build/bin "$d"/{a,b}/build/compat/repo
    for t in a b; do echo one > "$d/$t/build/aether-initramfs.cpio.gz"; echo bin > "$d/$t/build/bin/x"; echo pkg > "$d/$t/build/compat/repo/p.aether"; done
    compare_trees "$d/a" "$d/b" >/dev/null 2>&1 || { echo "repro selftest FAILED: identical trees reported different" >&2; return 1; }
    echo changed >> "$d/b/build/compat/repo/p.aether"
    compare_trees "$d/a" "$d/b" >/dev/null 2>&1 && { echo "repro selftest FAILED: changed package not detected" >&2; return 1; }
    echo pkg > "$d/b/build/compat/repo/p.aether"; echo extra > "$d/b/build/bin/y"
    compare_trees "$d/a" "$d/b" >/dev/null 2>&1 && { echo "repro selftest FAILED: extra binary not detected" >&2; return 1; }
    rm "$d/b/build/bin/y"; rm "$d/b/build/aether-initramfs.cpio.gz"
    compare_trees "$d/a" "$d/b" >/dev/null 2>&1 && { echo "repro selftest FAILED: missing initramfs not detected" >&2; return 1; }
    echo "repro selftest: comparison detects changed, extra and missing artifacts"
}
selftest || exit 1
[[ $SELFONLY -eq 1 ]] && exit 0

# ---- two clean trees, deliberately different ------------------------------------------------------------------
W="${REPRO_WORKDIR:-$(mktemp -d /tmp/aether-repro-XXXXXX)}"; mkdir -p "$W"
cleanup() { [[ $KEEP -eq 1 || -n "${REPRO_WORKDIR:-}" || ${FAILED:-0} -eq 1 ]] || rm -rf -- "$W"; }
FAILED=0; trap cleanup EXIT
A="$W/first/aether-build-one"; B="$W/second/some/other/dir/aether-2"
copy_tree() { # copy_tree DEST MTIME   - tracked + untracked-but-not-ignored files; never build/, dl/, .git
    mkdir -p "$1"
    if git -C "$P" rev-parse --git-dir >/dev/null 2>&1; then
        ( cd "$P" && git ls-files -co --exclude-standard -z | xargs -0 -r -I{} sh -c '[ -e "{}" ] && echo "{}"' | tar -cf - -T - ) | tar -C "$1" -xf -
    else
        tar -C "$P" --exclude=./build --exclude=./dl --exclude=./.git --exclude=./mirror -cf - . | tar -C "$1" -xf -
    fi
    find "$1" -exec touch -h -d "$2" {} +
}
echo "repro: trees: $A  and  $B"
copy_tree "$A" "2001-02-03 04:05:06"; copy_tree "$B" "2024-12-31 23:59:58"

build_one() { # build_one TREE TZ LANG JOBS
    local t="$1" tz="$2" lg="$3" j="$4"
    (   cd "$t" || exit 2
        export TZ="$tz" LANG="$lg" LC_ALL="$lg" SOURCE_DATE_EPOCH="$SDE" AETHER_INDEX_TIMESTAMP="$TS" JOBS="$j"
        export AETHER_DL_DIR="${AETHER_DL_DIR:-$P/dl}"
        make -j"$j" all busybox >"$W/$(basename "$t").build.log" 2>&1 || { echo "repro: build failed in $t (see $W/$(basename "$t").build.log)" >&2; exit 2; }
    )
}
echo "repro: building tree 1 (TZ=UTC LANG=C -j1) and tree 2 (TZ=Asia/Kolkata LANG=C.UTF-8 -j2) ..."
build_one "$A" UTC C 1 || { FAILED=1; exit 2; }
build_one "$B" Asia/Kolkata C.UTF-8 2 || { FAILED=1; exit 2; }

# one signing key for both trees (deterministic signatures => identical packages)
mkdir -p "$W/keys"; "$A/build/bin/aether-pm" keygen "$W/keys/dev" >/dev/null
for t in "$A" "$B"; do mkdir -p "$t/build/keys"; cp "$W/keys/dev.sec" "$W/keys/dev.pub" "$t/build/keys/"; done

stage_two() { # stage_two TREE TZ LANG JOBS
    local t="$1" tz="$2" lg="$3" j="$4"
    (   cd "$t" || exit 2
        export TZ="$tz" LANG="$lg" LC_ALL="$lg" SOURCE_DATE_EPOCH="$SDE" AETHER_INDEX_TIMESTAMP="$TS" JOBS="$j"
        export AETHER_DL_DIR="${AETHER_DL_DIR:-$P/dl}"
        for tg in $TARGETS; do
            case "$tg" in
                initramfs) tools/build-rootfs.sh >"$W/$(basename "$t").rootfs.log" 2>&1 ;;
                compat)    make -j"$j" compat-initramfs >"$W/$(basename "$t").compat.log" 2>&1 ;;
                *) echo "unknown REPRO_TARGETS entry: $tg" >&2; exit 2 ;;
            esac || { echo "repro: '$tg' failed in $t (logs in $W)" >&2; exit 2; }
        done
        [[ "${REPRO_KERNEL:-0}" == 1 ]] && { tools/build-kernel.sh >"$W/$(basename "$t").kernel.log" 2>&1 || { echo "repro: kernel failed in $t" >&2; exit 2; }; }
        exit 0
    )
}
echo "repro: building images/packages: $TARGETS${REPRO_KERNEL:+ kernel}"
stage_two "$A" UTC C 1 || { FAILED=1; exit 2; }
stage_two "$B" Asia/Kolkata C.UTF-8 2 || { FAILED=1; exit 2; }

compare_trees "$A" "$B"; rc=$?
if [[ $rc -ne 0 ]]; then
    FAILED=1
    for img in build/aether-initramfs.cpio.gz build/aether-compat-initramfs.cpio.gz; do
        [[ -f "$A/$img" && -f "$B/$img" ]] && ! cmp -s "$A/$img" "$B/$img" || continue
        echo "repro: $img differs; members whose metadata or content differ:" >&2
        gzip -dc "$A/$img" > "$W/a.cpio"; gzip -dc "$B/$img" > "$W/b.cpio"
        python3 -I - "$W/a.cpio" "$W/b.cpio" >&2 <<'PY'
import sys, hashlib
def parse(path):
    d = open(path, 'rb').read(); i = 0; out = {}
    while True:
        if d[i:i+6] != b'070701': print('  (not a newc archive, or truncated at byte %d)' % i); break
        f = lambda k: int(d[i+6+8*k:i+14+8*k], 16)
        mode, uid, gid, mtime, size, nl = f(1), f(2), f(3), f(5), f(6), f(11)
        name = d[i+110:i+110+nl-1].decode(errors='replace'); i = (i+110+nl+3) & ~3
        data = d[i:i+size]; i = (i+size+3) & ~3
        if name == 'TRAILER!!!': break
        out[name] = (oct(mode), uid, gid, mtime, size, hashlib.sha256(data).hexdigest()[:12])
    return out
a, b = parse(sys.argv[1]), parse(sys.argv[2])
n = 0
for k in sorted(set(a) | set(b)):
    if a.get(k) != b.get(k):
        print('    %s\n      first : %s\n      second: %s' % (k, a.get(k), b.get(k))); n += 1
        if n >= 25: print('    ...'); break
PY
    done
    echo "repro: kept build trees for inspection in $W" >&2
    exit 1
fi
echo "repro: PASS - two clean builds in different directories/timezones/locales/parallelism are identical"
exit 0
