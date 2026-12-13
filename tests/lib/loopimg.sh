#!/bin/bash
# Shared helpers for the Phase 1 boot/install tests (source this file; do not execute it): loop devices over image files this test
# creates, partition device nodes without udev, and cleanup. Only devices attached through li_attach are ever handed to a destructive
# command (li_guard refuses anything else), and every test runs inside `unshare -m` so mounts never reach the host.
#   li_need_root_loop   exit 77 (skip) unless root, losetup and a free loop device exist
#   li_private_ns "$0" "$@"   re-exec inside a private mount namespace (once)
#   li_attach IMG       attach with partition scanning; sets $ATT; remembers it for cleanup
#   li_nodes DEV        create /dev/<dev>pN nodes from sysfs when udev did not
#   li_guard DEV        abort (exit 99) unless DEV (or one of its partitions) was attached by this test
#   li_cleanup          unmount everything under $LI_TMP, detach loop devices, remove $LI_TMP (install with `trap li_cleanup EXIT`)

LI_LOOPS=()
LI_TMP=""
ATT=""

li_need_root_loop() {
    [[ $EUID -eq 0 ]] || { echo "SKIP: needs root (loop devices, mount namespaces)"; exit 77; }
    command -v losetup >/dev/null || { echo "SKIP: losetup missing"; exit 77; }
    command -v unshare >/dev/null || { echo "SKIP: unshare missing"; exit 77; }
    unshare -m true 2>/dev/null || { echo "SKIP: no mount namespaces"; exit 77; }
    local lo; lo="$(losetup -f 2>/dev/null)" || { echo "SKIP: no free loop device"; exit 77; }
    [[ -n "$lo" ]] || { echo "SKIP: no loop devices"; exit 77; }
}

li_private_ns() {
    if [[ "${AETHER_LI_INNER:-}" != 1 ]]; then
        exec unshare -m --propagation private env AETHER_LI_INNER=1 bash "$@"
    fi
}

li_attach() {
    ATT="$(losetup -f --show -P "$1")" || { echo "cannot attach $1"; exit 1; }
    LI_LOOPS+=("$ATT")
    li_nodes "$ATT"
}

li_nodes() {
    local dev="$1" name n mm i
    name="${dev##*/}"
    for i in 1 2 3 4 5 6; do
        n="${dev}p$i"
        [[ -e "$n" ]] && continue
        mm="$(cat "/sys/class/block/${name}p$i/dev" 2>/dev/null)" || continue
        mknod "$n" b "${mm%:*}" "${mm#*:}" 2>/dev/null
    done
}

li_guard() {
    local d="$1" l
    for l in "${LI_LOOPS[@]}"; do [[ "$d" == "$l" || "$d" == "${l}p"[0-9]* ]] && return 0; done
    [[ -n "$LI_TMP" && "$d" == "$LI_TMP"/* ]] && return 0
    echo "REFUSING to run a destructive test on $d" >&2; exit 99
}

li_cleanup() {
    local m l
    wait 2>/dev/null
    if [[ -n "$LI_TMP" ]]; then
        for m in $(awk -v r="$LI_TMP" 'index($5, r) == 1 {print $5}' /proc/self/mountinfo | sort -r); do umount -l "$m" 2>/dev/null; done
    fi
    for l in "${LI_LOOPS[@]}"; do losetup -d "$l" 2>/dev/null; done
    [[ -n "$LI_TMP" ]] && rm -rf -- "$LI_TMP"
    return 0
}
