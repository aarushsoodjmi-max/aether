#!/bin/bash
# Build the Linux kernel into build/kernel/bzImage.
#
# The kernel source is NOT committed (Phase 0, P0.2). By default the pinned tarball listed in
# checksums/sources.sha256 is fetched by tools/fetch-sources.sh (download cache -> AETHER_MIRROR -> upstream,
# sha256-verified) and extracted into build/kernel-src. To use something else provide ONE of:
#   KERNEL_SRC=/path/to/linux-X.Y.Z            an unpacked kernel tree (not verified: your responsibility)
#   KERNEL_TARBALL=/path/to/linux-X.Y.Z.tar.xz a tarball (its sha256 must be listed in checksums/sources.sha256
#                                              or passed as KERNEL_SHA256=<hash>)
# Out-of-tree build: the kernel source is never modified.
# The result (build/kernel/bzImage) is Aether's OWN kernel: the default guest kernel of every QEMU test and tools/run-qemu*.sh
# (tools/kernel-path.sh). The Ubuntu stand-in lives in build/kernel/standin/ and is never written by this script.
# config/kernel.fragment is verified against the final .config (tools/check-kernel-config.sh); the build fails if an option was dropped.
set -euo pipefail

PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
OBJ="$PROJECT/build/kernel-obj"
OUT="$PROJECT/build/kernel/bzImage"
JOBS="${JOBS:-$(nproc)}"
export KBUILD_BUILD_TIMESTAMP="${KBUILD_BUILD_TIMESTAMP:-Thu Jan  1 00:00:00 UTC 1970}"
export KBUILD_BUILD_USER=aether KBUILD_BUILD_HOST=aether

if [[ -z "${KERNEL_SRC:-}" && -z "${KERNEL_TARBALL:-}" ]]; then
    KERNEL_TARBALL="$("$PROJECT/tools/fetch-sources.sh" --path kernel)"
fi
if [[ -n "${KERNEL_TARBALL:-}" ]]; then
    base="$(basename "$KERNEL_TARBALL")"
    want="${KERNEL_SHA256:-$(awk -v f="$base" '$2==f{print $1}' "$PROJECT/checksums/sources.sha256")}"
    [[ -n "$want" ]] || { echo "no checksum for $base: add it to checksums/sources.sha256 or set KERNEL_SHA256" >&2; exit 1; }
    got="$(sha256sum "$KERNEL_TARBALL" | cut -d' ' -f1)"
    [[ "$got" == "$want" ]] || { echo "kernel tarball checksum mismatch" >&2; exit 1; }
    # One directory per verified archive hash: a changed pin can never silently reuse an old tree.
    KERNEL_SRC="$PROJECT/build/kernel-src/${base%.tar*}"
    if [[ ! -f "$KERNEL_SRC/Makefile" || "$(cat "$KERNEL_SRC/.aether-source-sha256" 2>/dev/null)" != "$got" ]]; then
        rm -rf -- "$KERNEL_SRC"; mkdir -p "$PROJECT/build/kernel-src"
        tar -C "$PROJECT/build/kernel-src" -xf "$KERNEL_TARBALL"
        echo "$got" > "$KERNEL_SRC/.aether-source-sha256"
    fi
fi
[[ -n "${KERNEL_SRC:-}" && -f "$KERNEL_SRC/Makefile" ]] \
    || { echo "kernel source tree not found: $0 needs KERNEL_SRC, KERNEL_TARBALL or the pinned tarball (see its header)" >&2; exit 1; }

mkdir -p "$OBJ" "$(dirname "$OUT")" "$PROJECT/build/logs"
LOG="$PROJECT/build/logs/kernel.log"
# NOTE: a command group on the left of `||` runs with `set -e` disabled, so every step that must be fatal is checked explicitly.
# (Until Phase 3 the fragment verifier sat inside such a group, so a dropped option never failed the build.)
fail() { echo "kernel build failed at: $1; see $LOG" >&2; tail -n 20 "$LOG" >&2; exit 1; }
: >"$LOG"
make -C "$KERNEL_SRC" O="$OBJ" x86_64_defconfig >>"$LOG" 2>&1 || fail "x86_64_defconfig"
"$KERNEL_SRC/scripts/kconfig/merge_config.sh" -m -O "$OBJ" "$OBJ/.config" "$PROJECT/config/kernel.fragment" >>"$LOG" 2>&1 || fail "merge_config"
make -C "$KERNEL_SRC" O="$OBJ" olddefconfig >>"$LOG" 2>&1 || fail "olddefconfig"
# merge_config/olddefconfig drop options with unmet dependencies without an error: prove every fragment line survived.
"$PROJECT/tools/check-kernel-config.sh" "$PROJECT/config/kernel.fragment" "$OBJ/.config" >>"$LOG" 2>&1 || fail "fragment verification (options were dropped: grep MISSING in the log)"
make -C "$KERNEL_SRC" O="$OBJ" -j"$JOBS" bzImage >>"$LOG" 2>&1 || fail "bzImage"

install -m 0644 "$OBJ/arch/x86/boot/bzImage" "$OUT"
echo "Kernel built: $OUT"
