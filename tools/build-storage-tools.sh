#!/bin/bash
# Build the upstream storage tools Aether wraps (Phase 1, P1.3/P1.4) as STATIC binaries into build/bin/:
#   e2fsck mke2fs        e2fsprogs 1.47.0    (fsck policy; `aether storage mkfs ext4`)
#   sfdisk mkswap        util-linux 2.39.3   (GPT partitioning; swap formatting)
#   mkfs.fat             dosfstools 4.2      (EFI system partition)
# Sources are the pinned tarballs of checksums/sources.sha256, fetched and verified by tools/fetch-sources.sh (cache -> mirror ->
# upstream), extracted into build/src/ and built out of tree. Nothing is committed, nothing is downloaded unverified, and no
# partitioning/filesystem code is written by Aether: these are the unmodified upstream programs.
#   tools/build-storage-tools.sh            build whatever is missing (re-runnable; a long build can be resumed)
#   STORAGE_TOOLS_ONLY=e2fsprogs|util-linux|dosfstools   build one package
set -euo pipefail

PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$PROJECT/build/bin"
JOBS="${JOBS:-$(nproc)}"
ONLY="${STORAGE_TOOLS_ONLY:-}"
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-0}"
# These are old upstream trees. Pin the C standard instead of inheriting the compiler default: GCC 15 defaults to C23, where `bool` is a
# keyword, and e2fsprogs 1.47.0 does `typedef int bool;` (lib/ext2fs/tdb.c) and fails to build. The flag is appended after any -std
# in CC, so it also holds if CC itself carries one.
RFLAGS="-std=gnu17 -O2 -ffile-prefix-map=$PROJECT=. -fdebug-prefix-map=$PROJECT=."
mkdir -p "$BIN" "$PROJECT/build/logs" "$PROJECT/build/src"

# fetch_extract NAME -> prints the extracted source directory (re-extracted when the verified archive changes)
fetch_extract() {
    local name="$1" tarball dir stamp want
    tarball="$("$PROJECT/tools/fetch-sources.sh" --path "$name")"
    dir="$PROJECT/build/src/$(basename "$tarball" | sed -E 's/\.orig\.tar\..*$//; s/_/-/')"
    stamp="$dir/.aether-source-sha256"
    want="$(sha256sum "$tarball" | cut -d' ' -f1)"
    if [[ "$(cat "$stamp" 2>/dev/null)" != "$want" ]]; then
        rm -rf -- "$dir" "$PROJECT/build/storage-obj/$name"
        mkdir -p "$dir"
        tar -C "$dir" --strip-components=1 -xf "$tarball"
        echo "$want" > "$stamp"
    fi
    echo "$dir"
}

want() { [[ -z "$ONLY" || "$ONLY" == "$1" ]]; }
have() { local f; for f in "$@"; do [[ -x "$BIN/$f" ]] || return 1; done; }
run() { local log="$1"; shift; "$@" >>"$log" 2>&1 || { echo "build failed; see $log" >&2; tail -n 25 "$log" >&2; exit 1; }; }

if want e2fsprogs && ! have e2fsck mke2fs; then
    src="$(fetch_extract e2fsprogs)"; obj="$PROJECT/build/storage-obj/e2fsprogs"; log="$PROJECT/build/logs/e2fsprogs.log"
    mkdir -p "$obj"; : > "$log"
    if [[ ! -f "$obj/Makefile" ]]; then
        ( cd "$obj" && run "$log" "$src/configure" CFLAGS="$RFLAGS" LDFLAGS=-static --disable-nls --disable-fuse2fs --disable-uuidd \
              --disable-e2initrd-helper --disable-debugfs --disable-imager --disable-resizer --disable-defrag --disable-rpath \
              --without-libarchive --without-libiconv-prefix )
    fi
    run "$log" make -C "$obj" -j"$JOBS" libs
    run "$log" make -C "$obj/e2fsck" -j"$JOBS" e2fsck
    run "$log" make -C "$obj/misc" -j"$JOBS" mke2fs
    install -m 0755 "$obj/e2fsck/e2fsck" "$BIN/e2fsck"
    install -m 0755 "$obj/misc/mke2fs" "$BIN/mke2fs"
    echo "built e2fsck, mke2fs (e2fsprogs)"
fi

if want util-linux && ! have sfdisk mkswap; then
    src="$(fetch_extract util-linux)"; obj="$PROJECT/build/storage-obj/util-linux"; log="$PROJECT/build/logs/util-linux.log"
    mkdir -p "$obj"; : > "$log"
    if [[ ! -f "$obj/Makefile" ]] \
        || ! grep -Fq -- '--without-ncursesw ' "$obj/config.log" \
        || ! grep -Fq -- '--without-ncurses ' "$obj/config.log"; then
        rm -rf -- "$obj"
        mkdir -p "$obj"
        # Configured normally (programs whose dependencies are missing are skipped by "check" mode); only sfdisk and mkswap are
        # COMPILED below. (--disable-all-programs would also switch mkswap off, and cfdisk needs ncurses, hence =check.)
        ( cd "$obj" && run "$log" "$src/configure" CFLAGS="$RFLAGS" --disable-nls --disable-bash-completion --disable-shared \
              --enable-static --enable-fdisks=check --without-python --without-ncursesw --without-ncurses --without-tinfo --without-systemd \
              --without-udev --without-readline --without-libz --disable-pylibmount --disable-liblastlog2 \
              --disable-makeinstall-chown --disable-makeinstall-setuid )
    fi
    run "$log" make -C "$obj" -j"$JOBS" LDFLAGS=-all-static sfdisk mkswap
    install -m 0755 "$obj/sfdisk" "$BIN/sfdisk"
    install -m 0755 "$obj/mkswap" "$BIN/mkswap"
    echo "built sfdisk, mkswap (util-linux)"
fi

if want dosfstools && ! have mkfs.fat; then
    src="$(fetch_extract dosfstools)"; obj="$PROJECT/build/storage-obj/dosfstools"; log="$PROJECT/build/logs/dosfstools.log"
    mkdir -p "$obj"; : > "$log"
    if [[ ! -f "$obj/Makefile" ]]; then
        ( cd "$obj" && run "$log" "$src/configure" CFLAGS="$RFLAGS" LDFLAGS=-static --without-udev --disable-compat-symlinks )
    fi
    run "$log" make -C "$obj/src" -j"$JOBS" mkfs.fat
    install -m 0755 "$obj/src/mkfs.fat" "$BIN/mkfs.fat"
    echo "built mkfs.fat (dosfstools)"
fi

# They must be static: the initramfs has no libc.
for t in e2fsck mke2fs sfdisk mkswap mkfs.fat; do
    [[ -x "$BIN/$t" ]] || continue
    if ldd "$BIN/$t" >/dev/null 2>&1; then echo "ERROR: $BIN/$t is dynamically linked" >&2; exit 1; fi
done
echo "storage tools in $BIN: $(cd "$BIN" && ls e2fsck mke2fs sfdisk mkswap mkfs.fat 2>/dev/null | tr '\n' ' ')"
