#!/bin/bash
# QEMU end-to-end networking test: virtio-net on user-mode networking, the normal multi-user boot, a root login,
# configuration through netd. Needs qemu-system-x86_64, a kernel (tools/kernel-path.sh) and built binaries.
# Exit 77 when it cannot run.
set -euo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
command -v qemu-system-x86_64 >/dev/null || { echo "SKIP: qemu-system-x86_64 unavailable"; exit 77; }
command -v python3 >/dev/null || { echo "SKIP: python3 unavailable"; exit 77; }
"$PROJECT/tools/kernel-path.sh" --require >/dev/null || exit 77
echo "kernel: $("$PROJECT/tools/kernel-path.sh" --describe)"
TMP="$(mktemp -d /tmp/aether-qemu-network-XXXXXX)"
trap 'rm -rf -- "$TMP"' EXIT
PASS="$(od -An -N16 -tx1 /dev/urandom | tr -d ' \n')"
AETHER_ROOT_PASSWORD="$PASS" ROOT="$TMP/rootfs" IMAGE="$TMP/network.cpio.gz" "$PROJECT/tools/build-rootfs.sh" >/dev/null
AETHER_TEST_ROOT_PASSWORD="$PASS" AETHER_TEST_INITRD="$TMP/network.cpio.gz" python3 "$PROJECT/tests/qemu-network-test.py"
