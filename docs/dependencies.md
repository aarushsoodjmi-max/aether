# Third-party inputs: pinning, fetching, mirroring (Phase 0: P0.1, P0.2, P0.4)

Aether obtains exactly these things from outside the repository. Every one is pinned by checksum, verified before use,
and can be served from a mirror so that a build never depends on an upstream host being reachable.

| Kind | Pinned in | Fetched by | Used for |
|---|---|---|---|
| `build-dep` (libsodium-dev, libsodium23 .debs) | `config/build-deps.lock` (SHA-512) | `tools/fetch-build-deps.sh` | linking `aether-pm` (Ed25519) |
| `compat-runtime` (glibc 2.39 runtime, libgcc, libstdc++, zlib .debs) | `config/compat-runtime.lock` (SHA-512) | `tools/fetch-compat-runtime.sh` | the ELF-compat image and its packages |
| `source` (BusyBox tarball, Linux kernel tarball, **and since Phase 1: e2fsprogs 1.47.0, util-linux 2.39.3, dosfstools 4.2**) | `checksums/sources.sha256` (SHA-256) + `config/source-urls.lock` (URLs) | `tools/fetch-sources.sh` (called by `build-busybox.sh`, `build-kernel.sh`, `build-storage-tools.sh`) | static BusyBox, `make kernel` |
| `test-env` (QEMU 8.2.2 closure, zstd, kmod, stand-in Ubuntu kernel + modules .debs) | `config/test-env.lock` (SHA-512) | `tools/setup-test-env.sh` | the QEMU suites |

`tools/resolve-test-env-lock.sh` resolves the test-env closure with an isolated empty dpkg status (no host package state) and records the full QEMU runtime dependency closure; the kernel image/modules are pinned separately as test inputs.

BusyBox and kernel sources are **not committed** (`.gitignore` excludes `dl/`, fetched archives and extracted trees).
BusyBox is extracted under `build/src/`, the kernel under `build/kernel-src/<version>/`; the sources are never modified and
never generated into inside a tracked directory.

The three storage-tool tarballs (`e2fsprogs_1.47.0.orig.tar.gz`, `util-linux_2.39.3.orig.tar.xz`, `dosfstools_4.2.orig.tar.gz`) are the unmodified upstream release tarballs as redistributed in the Ubuntu archive; their SHA-256 values were checked against the archive's signed `Sources` index when they were pinned (103 pins in total now). They are built static into `build/bin/` by `tools/build-storage-tools.sh` (`make storage-tools`) and installed into the image by `tools/build-rootfs.sh`. Upstream author signatures were not verified.

## Resolution order (`tools/lib/fetch.sh`)
1. **Download cache** `dl/` (override: `AETHER_DL_DIR`). Hits are re-verified; a corrupt cache file is discarded.
2. **Seed directories**: the pre-Phase-0 `build/deps/debs` and `build/compat/debs` (override: `AETHER_SEED_DIRS`), so an existing checkout, such as the laptop's, keeps working offline.
3. **Mirror(s)** `AETHER_MIRROR`: whitespace separated; each is a directory, a `file://` URL or an `http(s)://` base URL with a flat layout `<mirror>/<filename>`.
4. **Upstream** URLs from the lock files, unless `AETHER_OFFLINE=1`.

Every candidate is verified in a temporary file against the pinned hash **before** it enters the cache. A file with the
wrong hash is reported and ignored; it can never be used, even if it came from your own mirror. File names are validated
(no slashes, no leading dot) before anything is written.

`AETHER_OFFLINE=1` forbids all network access (an http(s) mirror counts as network). Then a missing file is a hard error that
says how to populate a mirror.

## Mirror workflow
```
tools/mirror.sh list                    # every pin
tools/mirror.sh status                  # what is available right now, without network
make deps                               # fetch every pin into dl/   (= tools/mirror.sh fetch)
make mirror MIRROR_DIR=/srv/aether-mirror   # write the mirror: all pinned files + SHA256SUMS + MANIFEST.tsv
make mirror-verify MIRROR_DIR=/srv/aether-mirror
tools/mirror.sh import /some/old/dir    # adopt matching files you still have (see below)
export AETHER_MIRROR=/srv/aether-mirror AETHER_OFFLINE=1
make test                               # builds and runs with no network
```
Serve the mirror directory with any static web server (or attach its files to a release) and set `AETHER_MIRROR=https://...`
on CI. The CI workflow reads it from the repository variable `AETHER_MIRROR`.

### Upstream rot is real: the glibc pin is already gone
Ubuntu deletes superseded package versions. When this phase was implemented, `libc6` and `libc-bin` **2.39-0ubuntu8.9**
(the pinned versions) returned 404 on `archive.ubuntu.com`; the archive now carries 2.39-0ubuntu8.12. The other
compat-runtime pins and all build-dep and test-env pins were still served. Consequences:
* The **pin was not changed**: swapping glibc is a behaviour change that needs the compat suites re-run on hardware-relevant images, so it is a decision, not hygiene.
* The files exist on machines that built before: **run `tools/mirror.sh import build/compat/debs` on the laptop**, then `tools/mirror.sh populate <mirror-dir>`. Import only accepts files whose SHA-512 matches the pin.
* Until the two files are in a mirror, `make compat-runtime` (and everything built on it) fails on a fresh machine with a message naming the files. Everything else (`make all`, `make unit`, `make test`, plain QEMU suites) does not need glibc.
* Re-pinning to a current version later: edit `config/compat-runtime.lock` (name, version, SHA-512, size, URL), run the compat suites, update `STATUS.md`.
* The scheduled CI job `mirror-health` asks upstream directly for every pin each night, so the next purge is noticed before it breaks a build.

## Guards
* `tools/check-pins.sh` (`make check-pins`, CI `lint`): pins well formed; `sources.sha256` and `source-urls.lock` list the same files; **no script fetches or installs software except through `tools/lib/fetch.sh`** (explicit allowlist); no archives/fetched sources tracked in git; no unexpected file in the repository root (this is what catches stray files such as the removed `qemu-0.0.0a1-py3-none-any.whl`).
* `tests/test_fetch.sh` (36 checks, hermetic): cache, mirror (directory, `file://`, http), offline mode, tampered/short/wrong files, unsafe names, populate/verify/import.

## Phase 1, Part 3 pins
* **GRUB 2.12** (`grub2_2.12.orig.tar.xz`, Ubuntu `grub2` source): SHA-256 in `checksums/sources.sha256` was computed from the file downloaded from `archive.ubuntu.com` and matches the archive's index; URLs in `config/source-urls.lock`. `make grub` builds it (host: gcc make bison flex python3 **gawk**). Upstream GPG signatures were not checked.
* **OVMF** `2024.02-2ubuntu0.10` in `config/test-env.lock` (sha512 from the archive index, 5188306 bytes), resolved by `tools/resolve-test-env-lock.sh`; used only by the UEFI QEMU test. Ubuntu purges old versions, see the glibc note above.

## What was not verifiable here
* `config/source-urls.lock` URLs for BusyBox and the kernel follow the projects' published layouts, but `busybox.net` and `kernel.org` were **not reachable from the development sandbox**. The BusyBox tarball was verified (SHA-256 `ba7e…` as already pinned) against the copy that had been committed; the kernel archive (`linux-7.2.10.tar.xz`) could not be fetched at all, so **`make kernel` from the pinned tarball has not been run**. Populate the mirror once on the laptop (`make mirror`) and the pin is checked there.
* The glibc 8.9 debs (above).
