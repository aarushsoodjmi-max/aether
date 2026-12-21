#!/bin/bash
# The single entry point CI runs (Phase 0, P0.7). The GitHub workflow only calls `tools/ci.sh <job>`, so what a
# developer runs locally is exactly what CI runs.
#
#   tools/ci.sh lint          pins/mirror hygiene, test wiring, shell syntax (+ shellcheck errors when installed)
#   tools/ci.sh build         make all under -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror
#   tools/ci.sh unit          make unit  +  make unit-san (ASan+UBSan, undefined behaviour fatal)
#   tools/ci.sh integration   make integration pm-test (BusyBox from the pinned tarball)
#   tools/ci.sh qemu          provision the pinned QEMU env, then the QEMU boot/init/ASS/core/disk/storage/install suites (on the stand-in
#                             kernel unless an own kernel is built; stated in the log, never silent)
#   tools/ci.sh kernel        make kernel (own kernel, pinned source), then boot/disk/storage suites on it; slow, run on a build host
#   tools/ci.sh compat        glibc-compat chroot + QEMU suites (needs the pinned glibc runtime)
#   tools/ci.sh gui           headless GUI suite
#   tools/ci.sh repro         two clean builds must be byte-identical (tools/repro-check.sh)
#   tools/ci.sh offline       fresh copy of the tree, network namespace WITHOUT network, AETHER_OFFLINE=1,
#                             dependencies only from a mirror: build + unit + integration must pass
#   tools/ci.sh mirror-health every pinned upstream file is still served and still matches its checksum
#   tools/ci.sh all           lint build unit integration repro
#   tools/ci.sh summary       table of the jobs run so far (build/ci/summary.tsv)
# Every job logs to build/ci/<job>.log and appends "job<TAB>status<TAB>PASS lines<TAB>FAIL lines<TAB>seconds".
set -uo pipefail
P="$(cd "$(dirname "$0")/.." && pwd)"; cd "$P" || exit 1
OUT="$P/build/ci"; mkdir -p "$OUT"
export PATH="$P/build/hosttools/bin:$PATH"

record() { # record JOB RC LOG START
    local job="$1" rc="$2" log="$3" t0="$4" pass fail
    pass=$(grep -cE '^(PASS|ok)[: ]' "$log" 2>/dev/null || true); fail=$(grep -cE '^(FAIL|not ok)[: ]' "$log" 2>/dev/null || true)
    printf '%s\t%s\t%s\t%s\t%s\n' "$job" "$([[ $rc -eq 0 ]] && echo pass || echo FAIL)" "${pass:-0}" "${fail:-0}" "$(( $(date +%s) - t0 ))" >> "$OUT/summary.tsv"
}
run_job() { # run_job JOB cmd...   (stdout+stderr to the log and the console)
    local job="$1"; shift; local log="$OUT/$job.log" t0; t0=$(date +%s)
    echo "::group::ci $job"; echo "== ci job: $job"
    ( set -o pipefail; "$@" 2>&1 | tee "$log" ); local rc=${PIPESTATUS[0]}
    echo "::endgroup::"; record "$job" "$rc" "$log" "$t0"
    echo "== ci job $job: $([[ $rc -eq 0 ]] && echo PASS || echo FAIL)"; return "$rc"
}

job_lint() {
    tools/check-pins.sh && tools/check-test-wiring.sh || return 1
    local f bad=0; while IFS= read -r f; do bash -n "$f" || bad=1; done < <(find tools tests -name '*.sh' | sort)
    [[ $bad -eq 0 ]] || { echo "shell syntax errors"; return 1; }
    echo "PASS: bash -n on every shell script"
    if command -v shellcheck >/dev/null; then
        # only the scripts introduced or rewritten in Phase 0 are held to shellcheck errors (warnings reported, not fatal)
        shellcheck -S error tools/lib/*.sh tools/fetch-*.sh tools/mirror.sh tools/check-*.sh tools/ci.sh tools/repro-check.sh \
            tools/build-busybox.sh tools/setup-test-env.sh tools/resolve-test-env-lock.sh tests/test_fetch.sh tests/test_pm_legacy_parity.sh \
            && echo "PASS: shellcheck (errors) on Phase 0 scripts" || return 1
    else echo "note: shellcheck not installed; skipped"; fi
    bash tests/test_fetch.sh
}
job_build()       { make -j"$(nproc)" all; }
job_unit()        { make unit && make unit-san; }
job_integration() { make -j"$(nproc)" all busybox >/dev/null && make storage-tools grub >/dev/null && make integration pm-test; }   # grub: integration-boot/install need the pinned GRUB build
job_qemu() {
    tools/setup-test-env.sh >/dev/null || return 1
    # CI provisions the Ubuntu stand-in, not an own kernel (make kernel takes far too long here): say so explicitly. A machine that has
    # built its own kernel uses it (tools/kernel-path.sh); there is never a silent fallback between the two.
    if [[ -z "${KERNEL:-}" && -z "${KERNEL_FLAVOR:-}" ]] && ! KERNEL_FLAVOR=own tools/kernel-path.sh --require >/dev/null 2>&1; then
        echo "ci: no own kernel built; running the QEMU suite on the pinned stand-in (KERNEL_FLAVOR=standin)"
        export KERNEL_FLAVOR=standin
    fi
    # initramfs needs BusyBox, which `all` does not build
    make -j"$(nproc)" all busybox >/dev/null || return 1
    make storage-tools qemu-test qemu-init-test qemu-ass-test qemu-core-test qemu-disk-test qemu-storage-test qemu-install-test
}
job_kernel() { make kernel && make all busybox storage-tools && KERNEL_FLAVOR=own make qemu-test qemu-disk-test qemu-storage-test qemu-install-test; }
job_compat()  { make compat-chroot-test compat-qemu-test; }
job_gui()     { make gui-headless-test; }
job_repro()   { tools/repro-check.sh; }
job_mirror_health() {
    local d; d="$(mktemp -d /tmp/aether-mirror-health-XXXXXX)"; trap 'rm -rf "$d"' RETURN
    # No cache, no seed dirs, no mirror: this asks upstream directly. A failure means upstream dropped or changed
    # a pinned file: recover it (tools/mirror.sh import) and publish it to the project mirror BEFORE builds break.
    AETHER_DL_DIR="$d/dl" AETHER_SEED_DIRS="" AETHER_MIRROR="" tools/mirror.sh populate "$d/mirror" && tools/mirror.sh verify "$d/mirror"
}
job_offline() {
    # needs: AETHER_MIRROR (or dl/) already holding every pin that the suites need; run mirror.sh populate first.
    command -v unshare >/dev/null || { echo "unshare required"; return 1; }
    local d; d="$(mktemp -d /tmp/aether-offline-XXXXXX)"; trap 'rm -rf "$d"' RETURN
    mkdir -p "$d/clone"
    if git rev-parse --git-dir >/dev/null 2>&1; then git ls-files -co --exclude-standard -z | tar --null -T - -cf - | tar -C "$d/clone" -xf -
    else tar --exclude=./build --exclude=./dl --exclude=./.git -cf - . | tar -C "$d/clone" -xf -; fi
    [[ -n "${AETHER_MIRROR:-}" || -d "$P/dl" ]] || { echo "offline job needs AETHER_MIRROR or a populated dl/"; return 1; }
    # prove there is no network: an actual connection attempt must fail inside the namespace
    unshare -n sh -c '! curl -s -m 3 -o /dev/null https://archive.ubuntu.com/ 2>/dev/null' || { echo "network namespace still has connectivity"; return 1; }
    echo "PASS: namespace has no network"
    ( cd "$d/clone" && AETHER_OFFLINE=1 AETHER_DL_DIR="${AETHER_DL_DIR:-$P/dl}" AETHER_MIRROR="${AETHER_MIRROR:-}" \
        unshare -n bash -c 'lo_up() { ip link set lo up 2>/dev/null && return 0
                                python3 -c "import fcntl,socket,struct;s=socket.socket();fcntl.ioctl(s,0x8914,struct.pack(\"16sH14x\",b\"lo\",0x1|0x40|0x8))" 2>/dev/null; }
                            lo_up   # a fresh namespace has loopback DOWN; a real offline machine does not
                            make -j"$(nproc)" all busybox >/dev/null && make storage-tools grub >/dev/null && make unit && make integration pm-test' )
}
job_all() { local rc=0 j; for j in lint build unit integration repro; do run_job "$j" "job_$j" || rc=1; done; return $rc; }

j="${1:-}"; [[ -n "$j" ]] || { sed -n '2,24p' "$0"; exit 2; }
case "$j" in
    summary) printf '%-14s %-6s %6s %6s %8s\n' job status PASS FAIL seconds; awk -F'\t' '{r[$1]=sprintf("%-14s %-6s %6s %6s %8s",$1,$2,$3,$4,$5); if(!($1 in o)){o[$1]=++n; k[n]=$1}} END{for(i=1;i<=n;i++)print r[k[i]]}' "$OUT/summary.tsv" 2>/dev/null ;;   # latest run of each job
    all) job_all ;;
    lint|build|unit|integration|qemu|kernel|compat|gui|repro|offline) run_job "$j" "job_$j" ;;
    mirror-health) run_job mirror-health job_mirror_health ;;
    *) sed -n '2,24p' "$0"; exit 2 ;;
esac
