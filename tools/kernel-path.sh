#!/bin/bash
# Print the path of the guest kernel that QEMU tests and tools/run-qemu*.sh must boot (Phase 1, P1.1).
# This is the ONE place that decides; shell tools use "$(tools/kernel-path.sh)", Python tests call it as a subprocess.
#
#   KERNEL=/path/to/bzImage   explicit override (any kernel; the file is not checked here)
#   KERNEL_FLAVOR=own         (default) Aether's own kernel: the output of `make kernel`, build/kernel/bzImage
#   KERNEL_FLAVOR=standin     the pinned Ubuntu stand-in kernel from tools/setup-test-env.sh,
#                             build/kernel/standin/bzImage (explicit fallback; never selected silently)
#
#   tools/kernel-path.sh              print the path (exit 0), or exit 2 for an invalid KERNEL_FLAVOR
#   tools/kernel-path.sh --describe   print "<flavor> <path>" for logs (flavor is own, standin or explicit)
#   tools/kernel-path.sh --require    like the plain form, but exit 77 (= test "skip") with a message on stderr
#                                     telling how to get the kernel when the file does not exist
# There is deliberately NO automatic fallback from the own kernel to the stand-in: a test that runs on the
# stand-in must say so (KERNEL_FLAVOR=standin) so a green run can never be mistaken for an own-kernel run.
set -euo pipefail
P="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
mode=path
case "${1:-}" in
    "") ;;
    --describe) mode=describe ;;
    --require) mode=require ;;
    *) echo "usage: kernel-path.sh [--describe|--require]" >&2; exit 2 ;;
esac

if [[ -n "${KERNEL:-}" ]]; then
    flavor=explicit; path="$KERNEL"
else
    flavor="${KERNEL_FLAVOR:-own}"
    case "$flavor" in
        own)     path="$P/build/kernel/bzImage" ;;
        standin) path="$P/build/kernel/standin/bzImage" ;;
        *) echo "kernel-path: KERNEL_FLAVOR must be 'own' or 'standin' (got '$flavor')" >&2; exit 2 ;;
    esac
fi

case "$mode" in
    path)     echo "$path" ;;
    describe) echo "$flavor $path" ;;
    require)
        if [[ ! -f "$path" ]]; then
            case "$flavor" in
                own)      echo "no own kernel at $path: run 'make kernel', or select the stand-in explicitly with KERNEL_FLAVOR=standin (tools/setup-test-env.sh provides it), or set KERNEL=/path/to/bzImage" >&2 ;;
                standin)  echo "no stand-in kernel at $path: run tools/setup-test-env.sh" >&2 ;;
                *)        echo "KERNEL=$path does not exist" >&2 ;;
            esac
            exit 77
        fi
        echo "$path" ;;
esac
