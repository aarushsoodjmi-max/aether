#!/usr/bin/env bash
# Run the repository's actual automated suites, including all existing QEMU targets.
set -uo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$PROJECT"
STAMP="$(date +%Y%m%d-%H%M%S)"
REPORT="${AETHER_TEST_REPORT_DIR:-/tmp/aether-test-report}/$STAMP"
mkdir -p "$REPORT"
ln -sfn "$REPORT" "${AETHER_TEST_REPORT_DIR:-/tmp/aether-test-report}/latest"

names=(); states=(); codes=(); passed=0; failed=0; skipped=0
repair_build_ownership() {
    # Root-only suites may create files below build/; return them to the invoking developer.
    sudo chown -R "$(id -u):$(id -g)" "$PROJECT/build" 2>/dev/null || true
    [[ ! -d "$PROJECT/dl" ]] || sudo chown -R "$(id -u):$(id -g)" "$PROJECT/dl" 2>/dev/null || true
}

run() {
    local name="$1"; shift
    local rc
    printf '  %-24s ' "$name"
    ( "$@" ) >"$REPORT/$name.log" 2>&1
    rc=$?
    names+=("$name"); codes+=("$rc")
    if [[ $rc -eq 0 ]]; then
        states+=(PASS); passed=$((passed+1)); echo PASS
    elif [[ $rc -eq 77 ]]; then
        states+=(SKIP); skipped=$((skipped+1)); echo 'SKIP (test reported 77)'
    else
        states+=(FAIL); failed=$((failed+1)); echo "FAIL (exit $rc)"
    fi
}

echo "Aether test run: $STAMP"
echo "Repository: $PROJECT"
echo "Logs: $REPORT"
echo

# Static/build/unit suites.
run build             make all
run lint              make lint
run unit              make unit
run unit-san          make unit-san
run package-manager   make pm-test
run reproducibility   make repro-check
run gui-headless      make gui-headless-test

# Integration suites need host privileges for namespaces, loop devices and mounts.
run integration       sudo make integration
repair_build_ownership

# Build the project's own kernel if it is not already available; all QEMU tests
# use tools/kernel-path.sh and therefore select this kernel by default.
if ! tools/kernel-path.sh --require >/dev/null 2>&1; then
    run kernel         make kernel
else
    echo '  kernel                   PRESENT (own kernel selected)'
fi

# Existing automated QEMU suites. None of these is an interactive manual boot.
run qemu-boot-login    make qemu-test
run qemu-init          make qemu-init-test
run qemu-ass           sudo make qemu-ass-test
run qemu-core          make qemu-core-test
run qemu-disk          make qemu-disk-test
run qemu-storage       sudo make qemu-storage-test
repair_build_ownership
run qemu-install       sudo make qemu-install-test
repair_build_ownership
run gui-qemu           make gui-qemu-test
run gui-interactive    make gui-interactive-test
run gui-display-manager sudo make gui-dm-qemu-test
repair_build_ownership
run compat-chroot      sudo make compat-chroot-test
repair_build_ownership
run compat-qemu        make compat-qemu-test

echo
echo '================ AETHER TEST REPORT ================'
for i in "${!names[@]}"; do
    printf '%-6s %-24s exit=%s\n' "${states[$i]}" "${names[$i]}" "${codes[$i]}"
done
echo '----------------------------------------------------'
echo "Passed: $passed | Failed: $failed | Skipped: $skipped"
echo "Logs: $REPORT"

if (( failed )); then
    echo
echo 'First diagnostic lines:'
    for i in "${!names[@]}"; do
        [[ "${states[$i]}" == FAIL ]] || continue
        f="$REPORT/${names[$i]}.log"
        echo "--- ${names[$i]} (exit ${codes[$i]})"
        grep -E '(^FAIL|error:|Error [0-9]|not ok|Permission denied|SKIP:)' "$f" | head -8 | cut -c1-220 || tail -n 8 "$f"
    done
fi
(( failed == 0 ))
