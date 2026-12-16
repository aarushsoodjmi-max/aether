#!/bin/bash
# Verify that a finished kernel .config really contains every option of an Aether fragment (Phase 1, P1.1).
#   tools/check-kernel-config.sh [--expect-count N] FRAGMENT DOTCONFIG
# --expect-count N additionally fails (exit 1) unless the fragment holds exactly N option lines: a guard against a silently
# dropped or duplicated line (config/kernel.fragment has 70 as of Phase 1 P1.9; tests/test_kernel_config.sh pins that number).
# merge_config.sh + olddefconfig silently DROP an option whose dependencies are not met or whose name does not exist, so a
# fragment line is not evidence of anything until the resulting .config is compared with it. This does that comparison:
#   CONFIG_X=y|m|"str"|N   must appear identically in DOTCONFIG
#   # CONFIG_X is not set  must be "# CONFIG_X is not set" or absent in DOTCONFIG
# Prints one line per mismatch; exit 0 = all honoured, 1 = mismatch, 2 = usage / unreadable input.
set -uo pipefail
expect=""
if [[ "${1:-}" == "--expect-count" ]]; then
    [[ $# -ge 2 && "$2" =~ ^[0-9]+$ ]] || { echo "check-kernel-config: --expect-count needs a number" >&2; exit 2; }
    expect="$2"; shift 2
fi
[[ $# -eq 2 && -r "$1" && -r "$2" ]] || { echo "usage: check-kernel-config.sh [--expect-count N] FRAGMENT DOTCONFIG" >&2; exit 2; }
frag="$1"; cfg="$2"; bad=0; n=0
while IFS= read -r line || [[ -n "$line" ]]; do
    line="${line%$'\r'}"
    if [[ "$line" =~ ^(CONFIG_[A-Za-z0-9_]+)=(.*)$ ]]; then
        sym="${BASH_REMATCH[1]}"; n=$((n+1))
        if ! grep -qxF -- "$line" "$cfg"; then
            got="$(grep -E "^(# )?${sym}[= ]" "$cfg" | head -1)"
            echo "check-kernel-config: MISSING $line   (final .config has: ${got:-nothing})"
            bad=$((bad+1))
        fi
    elif [[ "$line" =~ ^#\ (CONFIG_[A-Za-z0-9_]+)\ is\ not\ set$ ]]; then
        sym="${BASH_REMATCH[1]}"; n=$((n+1))
        if grep -qE "^$sym=" "$cfg"; then
            echo "check-kernel-config: WRONG $sym is set in the final .config but the fragment says it is not set"
            bad=$((bad+1))
        fi
    fi
done < "$frag"
[[ $n -gt 0 ]] || { echo "check-kernel-config: fragment has no options" >&2; exit 2; }
if [[ -n "$expect" && "$n" -ne "$expect" ]]; then
    echo "check-kernel-config: COUNT the fragment has $n options, expected $expect"
    bad=$((bad+1))
fi
if [[ $bad -eq 0 ]]; then echo "check-kernel-config: OK ($n fragment options honoured)"; exit 0; fi
echo "check-kernel-config: FAIL ($bad of $n fragment options were not honoured)"; exit 1
