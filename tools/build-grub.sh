#!/bin/bash
# Build the pinned upstream GRUB (Phase 1, P1.5) into build/grub/prefix: the i386-pc (BIOS) and x86_64-efi (UEFI) platforms, plus the host
# tools `grub-install`, `grub-probe`, `grub-mkimage`, `grub-script-check` that `aether boot install` / `aether install` run.
# The source is the pinned tarball of checksums/sources.sha256 (grub2_2.12.orig.tar.xz), fetched and verified by tools/fetch-sources.sh
# (cache -> mirror -> upstream), extracted into build/src/ and built out of tree. Nothing is committed, nothing is downloaded unverified,
# and no bootloader code is written by Aether: GRUB is the unmodified upstream release.
#   tools/build-grub.sh                    build whatever is missing (re-runnable)
#   GRUB_ONLY=pc|efi tools/build-grub.sh   build one platform
#   GRUB_PREFIX=DIR                        install prefix (default build/grub/prefix); the prefix is compiled into the tools, so the
#                                          tree must stay where it was built (aether finds it next to build/bin, or via AETHER_GRUB_PREFIX)
# Host requirements (reported, never installed for you): gcc make bison flex python3 gawk (GRUB's genmoddep.awk needs gawk's asorti; mawk/busybox awk fail).
set -euo pipefail

PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
PREFIX="${GRUB_PREFIX:-$PROJECT/build/grub/prefix}"
JOBS="${JOBS:-$(nproc)}"
ONLY="${GRUB_ONLY:-}"
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-0}"
# GRUB 2.12 predates C23: pin the standard instead of inheriting the compiler default (GCC 15+ defaults to C23). The flag is applied to
# both the host tools and the freestanding target code.
STD="-std=gnu17"
# GCC's cold-block partitioning (on by default at -O2) emits .text.unlikely sections; GNU ld's default script places
# .text.unlikely BEFORE .text. In i386-pc kernel.img that moves __start (startup.S) off 0x9000, while the LZMA decompressor
# jumps to the fixed address 0x100000 (0x9000 + 0xf7000) expecting __start at the very first byte. It then lands in a cold
# fragment, calls grub_error() and hits ud2 -> triple fault -> "GRUB loading" and a reboot loop under SeaBIOS.
# Keep all freestanding target code in .text so __start stays at link_addr (0x9000).
TARGET_EXTRA="-fno-reorder-blocks-and-partition"
HFLAGS="$STD -O2 -ffile-prefix-map=$PROJECT=. -fdebug-prefix-map=$PROJECT=."
STAMP="$STD $TARGET_EXTRA"
mkdir -p "$PROJECT/build/logs" "$PROJECT/build/src" "$PROJECT/build/grub"

missing=""
for t in gcc make bison flex python3 gawk; do command -v "$t" >/dev/null 2>&1 || missing="$missing $t"; done
if [[ -n "$missing" ]]; then
    echo "build-grub: missing host tools:$missing (GRUB needs gcc, make, bison, flex, python3 and gawk to build)" >&2
    exit 1
fi

tarball="$("$PROJECT/tools/fetch-sources.sh" --path grub)"
src="$PROJECT/build/src/$(basename "$tarball" | sed -E 's/\.orig\.tar\..*$//; s/_/-/')"
want="$(sha256sum "$tarball" | cut -d' ' -f1)"
stamp="$src/.aether-source-sha256"
if [[ "$(cat "$stamp" 2>/dev/null)" != "$want" ]]; then
    rm -rf -- "$src" "$PROJECT/build/grub/obj"
    mkdir -p "$src"
    tar -C "$src" --strip-components=1 -xf "$tarball"
    echo "$want" > "$stamp"
fi
# The Ubuntu "orig" tarball is a repack that lacks grub-core/extra_deps.lst, which upstream tracks as an EMPTY file (extra module dependencies
# for out-of-tree modules); syminfo.lst depends on it. Recreate it empty, exactly as upstream has it.
[[ -e "$src/grub-core/extra_deps.lst" ]] || : > "$src/grub-core/extra_deps.lst"

run() { local log="$1"; shift; "$@" >>"$log" 2>&1 || { echo "build-grub: failed; see $log" >&2; tail -n 25 "$log" >&2; exit 1; }; }

# build_platform NAME TARGET PLATFORM MODDIR  (NAME is the obj directory; MODDIR the directory the modules must land in)
build_platform() {
    local name="$1" target="$2" platform="$3" moddir="$4"
    local obj="$PROJECT/build/grub/obj/$name" log="$PROJECT/build/logs/grub-$name.log"
    if [[ -f "$PREFIX/lib/grub/$moddir/normal.mod" && "$(cat "$PREFIX/.aether-grub-$name" 2>/dev/null)" == "$want $STAMP" ]]; then
        echo "grub $name: already built"
        return 0
    fi
    rm -rf -- "$obj"; mkdir -p "$obj"; : > "$log"
    # No regeneration of autotools output (the release tarball ships it all), no docs, no translations, no fonts/themes/FUSE/device-mapper/zfs.
    # TARGET_* is the freestanding code that becomes the modules; the plain CFLAGS are for the host tools.
    ( cd "$obj" && run "$log" env AUTOCONF=true AUTOMAKE=true ACLOCAL=true AUTOHEADER=true MAKEINFO=true \
          PYTHON=python3 AWK=gawk CFLAGS="$HFLAGS" TARGET_CFLAGS="$STD $TARGET_EXTRA" \
          "$src/configure" --prefix="$PREFIX" --target="$target" --with-platform="$platform" \
          --disable-werror --disable-nls --disable-grub-mkfont --disable-grub-themes --disable-grub-mount \
          --disable-device-mapper --disable-libzfs --disable-efiemu --disable-liblzma )
    run "$log" env AUTOCONF=true AUTOMAKE=true ACLOCAL=true AUTOHEADER=true MAKEINFO=true make -C "$obj" -j"$JOBS"
    run "$log" env AUTOCONF=true AUTOMAKE=true ACLOCAL=true AUTOHEADER=true MAKEINFO=true make -C "$obj" install
    echo "$want $STAMP" > "$PREFIX/.aether-grub-$name"
    echo "built grub $name ($platform)"
}

mkdir -p "$PREFIX"
[[ -z "$ONLY" || "$ONLY" == pc ]]  && build_platform pc  i386   pc  i386-pc
[[ -z "$ONLY" || "$ONLY" == efi ]] && build_platform efi x86_64 efi x86_64-efi

# What `aether` needs. A missing piece is an error, never a silent partial install.
bad=0
for f in sbin/grub-install bin/grub-script-check bin/grub-mkimage sbin/grub-probe; do
    [[ -x "$PREFIX/$f" ]] || { echo "build-grub: $PREFIX/$f was not installed" >&2; bad=1; }
done
[[ -z "$ONLY" || "$ONLY" == pc ]]  && for f in boot.img kernel.img normal.mod; do
    [[ -f "$PREFIX/lib/grub/i386-pc/$f" ]] || { echo "build-grub: $PREFIX/lib/grub/i386-pc/$f missing" >&2; bad=1; }
done
[[ -z "$ONLY" || "$ONLY" == efi ]] && for f in kernel.img normal.mod; do
    [[ -f "$PREFIX/lib/grub/x86_64-efi/$f" ]] || { echo "build-grub: $PREFIX/lib/grub/x86_64-efi/$f missing" >&2; bad=1; }
done
[[ $bad -eq 0 ]] || exit 1
echo "grub in $PREFIX: $(cd "$PREFIX/lib/grub" && ls | tr '\n' ' ')"
