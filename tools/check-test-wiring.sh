#!/bin/bash
# Phase 0 (P0.7): every C unit test must be built WITH sanitizers and be part of `make unit`;
# every shell test must be reachable from a make target (or be on the documented manual list).
# Fails the moment someone adds tests/test_foo.c or tests/test_foo.sh and forgets to wire it.
set -uo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"; cd "$PROJECT" || exit 1
fail=0; bad() { echo "check-wiring: FAIL: $*"; fail=1; }
MANUAL='^(tests/pm-qemu-test\.sh)$'     # run by hand / by tools that need a QEMU image; keep this list short

unit_recipe="$(make -n -B unit 2>/dev/null)" || { bad "make -n unit failed"; exit 1; }
for c in tests/test_*.c; do
    base="$(basename "$c" .c)"
    if ! grep -q "build/test/$base\b" <<<"$unit_recipe"; then bad "$c is not run by 'make unit'"; continue; fi
    cmd="$(grep -E -- "-o build/test/$base( |$)" <<<"$unit_recipe" | head -1)"
    [[ "$cmd" == *"-fsanitize=address,undefined"* ]] || bad "$c is built without -fsanitize=address,undefined"
done
for s in tests/*.sh; do
    [[ "$s" =~ $MANUAL ]] && continue
    grep -qE "$(basename "$s")" Makefile tools/*.sh tools/ci.sh 2>/dev/null || bad "$s is not reachable from the Makefile or tools/"
done
[[ $fail -eq 0 ]] && echo "check-wiring: OK ($(ls tests/test_*.c | wc -l) C unit tests sanitized and wired; shell tests reachable)"
exit $fail
