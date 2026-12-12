# Building and testing

Host needs: gcc, make, python3, binutils (`readelf`), `dpkg-deb`, curl, e2fsprogs (`mke2fs`, `debugfs`), root (integration tests use namespaces/chroot). Optional: Python Pillow
(only for `tools/gen-font.py` and PNG screenshots). Nothing is installed system-wide; everything lands under `build/`.

```
tools/setup-test-env.sh                 # QEMU + stand-in kernel + modules + zstd/kmod into build/hosttools, from config/test-env.lock (pinned; isolated; ~1 min)
export PATH="$PWD/build/hosttools/bin:$PATH"

make                                    # all binaries (fetches pinned libsodium into build/deps on first use); strict -Werror
make busybox                            # pinned BusyBox 1.37.0 (needed by integration tests / images)
make test                               # unit (core + PM + GUI, sanitizers) + integration + PM integration   -> exits 0
make qemu-test                          # base image boots, services start, clean poweroff
make qemu-core-test                     # Core v0.2: targets, ASS services, device discovery, aether CLI, rescue (QEMU)

make compat-initramfs                   # glibc runtime + test programs as signed .aether packages, installed with aether-pm
tests/compat/chroot-test.sh             # ELF-compat suite in a chroot (host kernel)
make compat-qemu-test                   # ELF-compat suite in QEMU
tests/pm-qemu-test.sh                   # aether-pm on the running system (update/install/upgrade/remove/tamper)

make gui-initramfs                      # desktop image (GUI=1 COMPAT=1)
make gui-qemu-test                      # drives the desktop with mouse/keyboard, checks screenshots -> build/gui-shots/*.png
make run  /  tools/run-qemu.sh          # interactive (set INITRD=build/aether-gui-initramfs.cpio.gz for the desktop)
```
Skipped tests exit 77 (no QEMU/kernel). The QEMU suites use TCG, so allow ~20-60 s each.
Reproducibility notes: libsodium and the glibc runtime are pinned by SHA-512 (`config/*.lock`); the QEMU/kernel set from `setup-test-env.sh` is pinned in `config/test-env.lock`;
BusyBox and the kernel source are pinned by `config/sources.sha256` and fetched at build time.
All downloads go through `tools/lib/fetch.sh` (cache `dl/`, then `AETHER_MIRROR`, then upstream); `make deps` fetches everything, `make mirror` fills a mirror,
`AETHER_OFFLINE=1` forbids network. See `dependencies.md`. `tools/ci.sh <job>` runs the CI jobs locally; `make repro-check` checks reproducibility. The signing key for the dev repository is generated in `build/keys/` and is never put in an image.

## Aether System Services

```
make ass-unit           # ASS unit tests
make qemu-ass-test      # QEMU test (private image with test definitions)
ASS_SERVICES_DIR=dir tools/build-rootfs.sh   # use other *.service definitions (default config/ass/services)
```

## Aether v0.3 userland

```
make                                   # also builds aether-sessiond, aether-netd, aether-stored
make build/test/test_ipc build/test/test_users build/test/test_netmgr build/test/test_storage build/test/test_svcreg   # all part of `make unit`
bash tests/integration-daemons.sh      # sessiond/netd/stored under real init+ASS in a namespace (needs root, BusyBox); part of `make integration`
bash tests/integration-sys.sh          # daemons + CLI against a fake root; part of `make integration`; no host state touched
```
`make unit` / `make integration` also need libsodium (package manager tests); the v0.3 tests do not.
