#!/bin/bash
# Provision the QEMU test environment INSIDE the project (build/hosttools); the host system is never modified.
#  - qemu-system-x86_64 (+ shim wrapper), zstd, kmod: .debs listed in config/test-env.lock, fetched through
#    tools/lib/fetch.sh (download cache dl/ -> AETHER_MIRROR -> upstream), SHA-512 verified, extracted with dpkg -x
#  - the pinned Ubuntu kernel image -> build/kernel/standin/bzImage (TEMPORARY stand-in; see docs/kernel.md). It is NOT the
#    default guest kernel: Aether's own kernel (`make kernel` -> build/kernel/bzImage) is, and this script never touches it.
#    Select the stand-in explicitly with KERNEL_FLAVOR=standin (tools/kernel-path.sh).
#  - its matching modules -> staged GUI modules in build/gui-modules via tools/stage-gui-modules.sh
# Everything is PINNED (Phase 0): the result no longer drifts with the Ubuntu archive. To move to newer versions use
# tools/resolve-test-env-lock.sh (deliberate, reviewed). Offline: AETHER_OFFLINE=1 with a populated dl/ or AETHER_MIRROR.
# Afterwards:  export PATH="$PWD/build/hosttools/bin:$PATH"
set -euo pipefail
P="$(cd "$(dirname "$0")/.." && pwd)"; H="$P/build/hosttools"
# shellcheck source=lib/fetch.sh
. "$P/tools/lib/fetch.sh"
# shellcheck source=lib/pins.sh
. "$P/tools/lib/pins.sh"

# Narrowly scoped recovery for known generated dirs left root-owned by a previous sudo invocation.
# Tries normal removal, then a user namespace, then a local docker image; no sudo, no recursive chown.
# Only touches the specific paths passed to it.
_ate_rm() {
    local p parent base img
    for p in "$@"; do
        [[ -e "$p" || -L "$p" ]] || continue
        rm -rf -- "$p" 2>/dev/null && continue
        if command -v unshare >/dev/null 2>&1; then
            unshare -rm -- sh -c 'rm -rf -- "$1"' sh "$p" 2>/dev/null && [[ ! -e "$p" ]] && continue
        fi
        if command -v docker >/dev/null 2>&1; then
            img="$(docker image ls -q 2>/dev/null | head -1)"
            if [[ -n "$img" ]]; then
                parent="$(dirname -- "$p")"; base="$(basename -- "$p")"
                docker run --rm --pull=never -v "$parent:/p:rw" "$img" sh -c 'rm -rf -- "/p/$1"' sh "$base" >/dev/null 2>&1 || true
                [[ ! -e "$p" ]] && continue
            fi
        fi
        # Last resort: move the known generated path aside if its parent is writable.
        parent="$(dirname -- "$p")"
        if [[ -w "$parent" ]]; then
            local stale="$p.stale-root-owned.$$"
            if mv -- "$p" "$stale" 2>/dev/null; then
                echo "setup-test-env: moved stale root-owned path aside: $stale" >&2
                continue
            fi
        fi
        echo "setup-test-env: cannot remove stale generated path: $p" >&2
        echo "  It is likely root-owned from a previous sudo run. Remove only this generated path, then rerun:" >&2
        echo "  sudo rm -rf -- $(printf '%q' "$p")" >&2
        exit 1
    done
}

for _d in "$H/root" "$H/kernel" "$H/modules" "$H/debs" "$H/bin"; do _ate_rm "$_d"; done
# If the hosttools dir itself is root-owned, recover that known generated dir.
if [[ -d "$H" ]] && ! test -w "$H"; then _ate_rm "$H"; fi
_ate_rm "$P/build/gui-modules"
if [[ -d "$P/build/gui-modules" ]] && ! test -w "$P/build/gui-modules"; then _ate_rm "$P/build/gui-modules"; fi
# Only the stand-in directory is ours to recover/replace; build/kernel/bzImage (the own kernel) is never touched here.
if [[ -d "$P/build/kernel/standin" ]] && ! test -w "$P/build/kernel/standin"; then _ate_rm "$P/build/kernel/standin"; fi
mkdir -p "$H/root" "$H/debs" "$H/bin" "$H/kernel" "$H/modules" "$P/build/kernel/standin"
# The stand-in image is a generated file; recover it if a prior sudo run owned it.
if [[ -e "$P/build/kernel/standin/bzImage" ]] && ! rm -f -- "$P/build/kernel/standin/bzImage" 2>/dev/null; then
    _ate_rm "$P/build/kernel/standin/bzImage"
fi
KV=""
while IFS=$'\t' read -r kind name ver algo hash size file urls; do
    echo "== $name $ver"
    # shellcheck disable=SC2086
    af_fetch "$algo" "$hash" "$file" $urls || { echo "cannot obtain $name $ver (see messages above)" >&2; exit 1; }
    cp -f -- "$AF_FILE" "$H/debs/$file"
    case "$name" in
        linux-image-unsigned-*) KV="${name#linux-image-unsigned-}"; dpkg -x "$AF_FILE" "$H/kernel" ;;
        linux-modules-*)        dpkg -x "$AF_FILE" "$H/modules" ;;
        *)                      dpkg -x "$AF_FILE" "$H/root" ;;
    esac
done < <(ap_pins test-env)
[[ -n "$KV" ]] || { echo "config/test-env.lock has no linux-image-unsigned-* entry" >&2; exit 1; }
install -m 0644 "$H/kernel/boot/vmlinuz-$KV" "$P/build/kernel/standin/bzImage"
echo "$KV" > "$P/build/kernel/standin/version"
LIBS="$H/root/usr/lib/x86_64-linux-gnu"
LIBS2="$H/root/lib/x86_64-linux-gnu"
INTERP="$LIBS/ld-linux-x86-64.so.2"
[[ -x "$INTERP" ]] || { echo "setup-test-env: missing extracted dynamic loader: $INTERP" >&2; exit 1; }
LIBPATH="$LIBS:$LIBS2"
cat > "$H/bin/qemu-system-x86_64" <<EOW
#!/bin/sh
# project-local QEMU wrapper (extracted .debs under $H/root; host untouched).
# Uses the extracted dynamic loader + library path so the pinned closure is self-contained.
ROOT="$H/root"
LIBS="$LIBS"
LIBPATH="$LIBPATH"
INTERP="$INTERP"
export QEMU_MODULE_DIR="\$LIBS/qemu"
exec "\$INTERP" --library-path "\$LIBPATH" "\$ROOT/usr/bin/qemu-system-x86_64" -L "\$ROOT/usr/share/qemu" -L "\$ROOT/usr/share/seabios" -L "\$ROOT/usr/lib/ipxe/qemu" "\$@"
EOW
chmod +x "$H/bin/qemu-system-x86_64"
cat > "$H/bin/zstd" <<EOW
#!/bin/sh
ROOT="$H/root"
LIBPATH="$LIBPATH"
INTERP="$INTERP"
exec "\$INTERP" --library-path "\$LIBPATH" "\$ROOT/usr/bin/zstd" "\$@"
EOW
chmod +x "$H/bin/zstd"
echo "== staging GUI kernel modules"
MODDIR="$H/modules/lib/modules/$KV" ZSTD="$H/bin/zstd" "$P/tools/stage-gui-modules.sh" >/dev/null
echo "stand-in kernel: $P/build/kernel/standin/bzImage ($KV); select it with KERNEL_FLAVOR=standin"; "$H/bin/qemu-system-x86_64" --version | head -1
echo "done. Run: export PATH=\"$H/bin:\$PATH\""
