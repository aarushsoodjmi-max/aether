#!/bin/bash
# P1.1: the own kernel is the default guest kernel; the stand-in is only ever selected explicitly.
#  - tools/kernel-path.sh resolution rules (default, KERNEL_FLAVOR, KERNEL, invalid, --require, --describe)
#  - NO silent fallback: with only a stand-in present, the default must refuse (exit 77) instead of using it
#  - tools/run-qemu.sh really boots the selected kernel (fake qemu records its arguments)
#  - regression guard: no QEMU test/tool hardcodes build/kernel/bzImage any more
# Runs in a scratch copy of the tools, so it needs neither QEMU nor a kernel.
set -uo pipefail
P="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d /tmp/aether-ksel-XXXXXX)"; trap 'rm -rf -- "$T"' EXIT
pass=0; fail=0
ok()  { echo "PASS: $1"; pass=$((pass+1)); }
bad() { echo "FAIL: $1"; fail=$((fail+1)); }
chk() { local name="$1"; shift; if "$@"; then ok "$name"; else bad "$name"; fi; }

mkdir -p "$T/proj/tools" "$T/proj/build/kernel/standin" "$T/bin"
cp "$P/tools/kernel-path.sh" "$P/tools/run-qemu.sh" "$T/proj/tools/"
KP="$T/proj/tools/kernel-path.sh"
unset KERNEL KERNEL_FLAVOR

# --- resolution -------------------------------------------------------------------------------------------------
chk "default is the own kernel path" test "$("$KP")" = "$T/proj/build/kernel/bzImage"
chk "default --describe says 'own'" test "$("$KP" --describe)" = "own $T/proj/build/kernel/bzImage"
chk "KERNEL_FLAVOR=own is the same as the default" test "$(KERNEL_FLAVOR=own "$KP")" = "$T/proj/build/kernel/bzImage"
chk "KERNEL_FLAVOR=standin selects build/kernel/standin/bzImage" test "$(KERNEL_FLAVOR=standin "$KP")" = "$T/proj/build/kernel/standin/bzImage"
chk "KERNEL_FLAVOR=standin --describe says 'standin'" test "$(KERNEL_FLAVOR=standin "$KP" --describe)" = "standin $T/proj/build/kernel/standin/bzImage"
chk "KERNEL=/x/bzImage overrides everything" test "$(KERNEL=/x/bzImage "$KP")" = "/x/bzImage"
chk "KERNEL wins over KERNEL_FLAVOR" test "$(KERNEL=/x/bzImage KERNEL_FLAVOR=standin "$KP" --describe)" = "explicit /x/bzImage"
KERNEL_FLAVOR=bogus "$KP" >/dev/null 2>"$T/err"; rc=$?
chk "invalid KERNEL_FLAVOR -> exit 2" test $rc -eq 2
chk "invalid KERNEL_FLAVOR message names the valid values" grep -q "'own' or 'standin'" "$T/err"
"$KP" --bogus >/dev/null 2>&1; chk "unknown option -> exit 2" test $? -eq 2

# --- --require / no silent fallback -----------------------------------------------------------------------------
echo stand-in > "$T/proj/build/kernel/standin/bzImage"
"$KP" --require >"$T/out" 2>"$T/err"; rc=$?
chk "only a stand-in exists: the DEFAULT refuses (exit 77), it never falls back silently" test $rc -eq 77
chk "  ... prints nothing on stdout" test ! -s "$T/out"
chk "  ... tells how to build the own kernel" grep -q "make kernel" "$T/err"
chk "  ... tells how to select the stand-in explicitly" grep -q "KERNEL_FLAVOR=standin" "$T/err"
out="$(KERNEL_FLAVOR=standin "$KP" --require 2>&1)"; rc=$?
chk "stand-in selected explicitly and present -> path, exit 0" bash -c "[ $rc -eq 0 ] && [ '$out' = '$T/proj/build/kernel/standin/bzImage' ]"
rm "$T/proj/build/kernel/standin/bzImage"
KERNEL_FLAVOR=standin "$KP" --require >/dev/null 2>"$T/err"; rc=$?
chk "stand-in selected but absent -> exit 77 with a setup hint" bash -c "[ $rc -eq 77 ] && grep -q setup-test-env '$T/err'"
KERNEL=/nonexistent/bzImage "$KP" --require >/dev/null 2>&1; chk "explicit KERNEL that does not exist -> exit 77" test $? -eq 77
echo own > "$T/proj/build/kernel/bzImage"
out="$("$KP" --require 2>&1)"; rc=$?
chk "own kernel present -> default resolves to it, exit 0" bash -c "[ $rc -eq 0 ] && [ '$out' = '$T/proj/build/kernel/bzImage' ]"
echo stand-in > "$T/proj/build/kernel/standin/bzImage"
chk "both present: the default is still the OWN kernel" test "$("$KP" --require)" = "$T/proj/build/kernel/bzImage"

# --- tools/run-qemu.sh boots what was selected -------------------------------------------------------------------
cat > "$T/bin/qemu-system-x86_64" <<'EOQ'
#!/bin/sh
printf '%s\n' "$@" > "$FAKE_QEMU_ARGS"
EOQ
chmod +x "$T/bin/qemu-system-x86_64"
echo initrd > "$T/proj/initrd.cpio.gz"
run() { FAKE_QEMU_ARGS="$T/args" PATH="$T/bin:$PATH" INITRD="$T/proj/initrd.cpio.gz" "$@" "$T/proj/tools/run-qemu.sh" 2>"$T/rq.err"; }
kernel_arg() { awk 'f{print; exit} $0=="-kernel"{f=1}' "$T/args"; }
rm -f "$T/args"; run env; chk "run-qemu.sh default boots the own kernel" test "$(kernel_arg)" = "$T/proj/build/kernel/bzImage"
chk "run-qemu.sh logs which kernel it uses" grep -q "kernel own $T/proj/build/kernel/bzImage" "$T/rq.err"
rm -f "$T/args"; run env KERNEL_FLAVOR=standin; chk "run-qemu.sh KERNEL_FLAVOR=standin boots the stand-in" test "$(kernel_arg)" = "$T/proj/build/kernel/standin/bzImage"
rm -f "$T/args"; run env KERNEL=/some/other/bzImage; rc=$?
chk "run-qemu.sh with a missing explicit KERNEL refuses and does not start QEMU" bash -c "[ ! -e '$T/args' ]"
cp "$T/proj/build/kernel/bzImage" "$T/custom"; rm -f "$T/args"; run env KERNEL="$T/custom"; chk "run-qemu.sh KERNEL=path boots that file" test "$(kernel_arg)" = "$T/custom"
rm "$T/proj/build/kernel/bzImage"; rm -f "$T/args"; run env; rc=$?
chk "run-qemu.sh without an own kernel and without a flavor does NOT start QEMU (no silent stand-in)" bash -c "[ $rc -ne 0 ] && [ ! -e '$T/args' ]"
chk "  ... and says so" grep -q "kernel not found" "$T/rq.err"

# --- the Python GUI tests resolve the kernel through the same script (no QEMU needed to check the logic) ----------------
py() { (cd "$P/tests/gui" && env "$@" python3 -c '
import sys
from qemu_session import resolve_kernel, Skip
try:
    path, desc = resolve_kernel(); print("OK", path, desc)
except Skip as e:
    print("SKIP", e)'); }
out="$(py KERNEL=/nonexistent/bzImage)"
chk "python: a missing explicit KERNEL raises Skip with the reason" bash -c 'case "$1" in SKIP*"does not exist"*) exit 0;; esac; exit 1' _ "$out"
out="$(py KERNEL=/bin/sh)"
chk "python: an existing explicit KERNEL resolves and is described as explicit" test "$out" = "OK /bin/sh explicit /bin/sh"
out="$(py KERNEL_FLAVOR=bogus)"
chk "python: an invalid KERNEL_FLAVOR is a Skip, not a silent default" bash -c 'case "$1" in SKIP*) exit 0;; esac; exit 1' _ "$out"
if [[ ! -f "$P/build/kernel/bzImage" ]]; then
    out="$(py KERNEL_FLAVOR=own)"
    chk "python: with no own kernel built, KERNEL_FLAVOR=own is a Skip that points at 'make kernel'" bash -c 'case "$1" in SKIP*"make kernel"*) exit 0;; esac; exit 1' _ "$out"
    out="$(py)"
    chk "python: the DEFAULT with no own kernel is a Skip (never the stand-in)" bash -c 'case "$1" in SKIP*"make kernel"*) exit 0;; esac; exit 1' _ "$out"
else
    echo "SKIP: an own kernel is built in this tree; the 'no own kernel' Python cases are not run"
fi

# --- regression guard: nothing may hardcode the old shared path again ------------------------------------------------
hard="$(cd "$P" && grep -rnE 'build/kernel/bzImage' tests tools --include='*.sh' --include='*.py' \
        | grep -vE '^(tools/kernel-path\.sh|tools/build-kernel\.sh|tools/repro-check\.sh|tests/test_kernel_select\.sh|tests/test_kernel_config\.sh):' \
        | grep -vE ':[0-9]+:[[:space:]]*#' || true)"
chk "no QEMU test or tool hardcodes build/kernel/bzImage (they all use tools/kernel-path.sh)" test -z "$hard"
[[ -z "$hard" ]] || echo "$hard"
for f in tests/qemu-boot-test.sh tests/qemu-init-test.sh tests/qemu-ass-test.sh tests/qemu-core-test.sh tests/qemu-disk-test.sh \
         tests/pm-qemu-test.sh tests/compat/qemu-test.sh tools/run-qemu.sh tools/run-qemu-gui.sh tests/gui/qemu_session.py tests/gui/qemu_gui_test.py; do
    chk "$f uses tools/kernel-path.sh" grep -q 'kernel-path.sh' "$P/$f"
done
echo "KERNEL-SELECT SUMMARY pass=$pass fail=$fail"
[[ $fail -eq 0 ]]
