#!/bin/bash
# Run a command and write a hardware-evidence record under docs/evidence/ (Phase 0, P0.5).
# Usage: tools/record-hw-evidence.sh [--note TEXT] NAME -- COMMAND [ARGS...]
# Everything in the record is observed by this script; see docs/evidence/README.md.
set -uo pipefail
P="$(cd "$(dirname "$0")/.." && pwd)"; cd "$P" || exit 1
note=""; [[ "${1:-}" == --note ]] && { note="${2:-}"; shift 2; }
name="${1:-}"; shift || true; [[ "${1:-}" == -- ]] && shift
[[ -n "$name" && $# -ge 1 && "$name" =~ ^[A-Za-z0-9._-]+$ ]] || { sed -n '2,3p' "$0"; exit 2; }
machine="$(cat /sys/class/dmi/id/product_name 2>/dev/null | tr -c 'A-Za-z0-9_.\n-' '-' | sed 's/--*/-/g; s/^-//; s/-$//')"; machine="${machine:-unknown-machine}"
day="$(date -u +%Y-%m-%d)"; out="docs/evidence/$day-$machine-$name.md"; mkdir -p docs/evidence
log="$(mktemp /tmp/aether-evidence-XXXXXX)"; trap 'rm -f "$log"' EXIT
t0=$(date +%s); start="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
"$@" 2>&1 | tee "$log"; rc=${PIPESTATUS[0]}
dur=$(( $(date +%s) - t0 ))
if git rev-parse --git-dir >/dev/null 2>&1; then
    repo="git commit $(git rev-parse HEAD), working tree $([[ -z "$(git status --porcelain)" ]] && echo clean || echo DIRTY)"
else repo="not a git checkout; tree hash $(find . -path ./build -prune -o -path ./dl -prune -o -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum | cut -c1-16)"; fi
{
  echo "# Hardware evidence: $name on $machine ($day)"
  echo
  echo "| Field | Value |"; echo "|---|---|"
  echo "| Command | \`$*\` |"
  echo "| Started (UTC) | $start |"
  echo "| Duration | ${dur}s |"
  echo "| Exit status | $rc |"
  echo "| Kernel | \`$(uname -srvm)\` |"
  echo "| CPU | $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2- | sed 's/^ //') |"
  echo "| Machine (DMI) | $(cat /sys/class/dmi/id/sys_vendor 2>/dev/null) $(cat /sys/class/dmi/id/product_name 2>/dev/null) |"
  echo "| OS | $(. /etc/os-release 2>/dev/null; echo "${PRETTY_NAME:-unknown}") |"
  echo "| Repository | $repo |"
  echo "| Pinned inputs | sources.sha256: \`$(sha256sum checksums/sources.sha256 | cut -c1-16)\`, build-deps.lock: \`$(sha256sum config/build-deps.lock | cut -c1-16)\`, compat-runtime.lock: \`$(sha256sum config/compat-runtime.lock | cut -c1-16)\`, test-env.lock: \`$(sha256sum config/test-env.lock | cut -c1-16)\` |"
  echo "| Log SHA-256 | \`$(sha256sum "$log" | cut -d' ' -f1)\` ($(wc -l < "$log") lines) |"
  echo "| PASS / FAIL lines | $(grep -cE '^(PASS|ok)[: ]' "$log") / $(grep -cE '^(FAIL|not ok)[: ]' "$log") |"
  [[ -n "$note" ]] && echo "| Note | $note |"
  echo; echo "Last 40 lines of output:"; echo; echo '```'; tail -n 40 "$log"; echo '```'
} > "$out"
echo "evidence record written: $out (exit status $rc)"
exit "$rc"
