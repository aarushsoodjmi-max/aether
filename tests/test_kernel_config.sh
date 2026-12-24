#!/bin/bash
# P1.1: config/kernel.fragment + tools/check-kernel-config.sh.
#  - the verifier itself (fabricated .config files: honoured / module / dropped / "not set" / usage)
#  - policy: the fragment builds the drivers Aether needs IN (=y), none as modules
#  - names: every fragment symbol exists in the pinned stand-in's config (catches typos; skipped if it is not staged)
# This does NOT prove the pinned 7.2.10 kernel honours the fragment: only `make kernel` (which runs the verifier) can.
set -uo pipefail
P="$(cd "$(dirname "$0")/.." && pwd)"
V="$P/tools/check-kernel-config.sh"; F="$P/config/kernel.fragment"
T="$(mktemp -d /tmp/aether-kcfg-XXXXXX)"; trap 'rm -rf -- "$T"' EXIT
pass=0; fail=0
ok()  { echo "PASS: $1"; pass=$((pass+1)); }
bad() { echo "FAIL: $1"; fail=$((fail+1)); }
chk() { local name="$1"; shift; if "$@"; then ok "$name"; else bad "$name"; fi; }

# --- verifier -------------------------------------------------------------------------------------------------
printf 'CONFIG_A=y\nCONFIG_B=y\n# CONFIG_C is not set\nCONFIG_D=64\n' > "$T/frag"
printf 'CONFIG_A=y\nCONFIG_B=y\n# CONFIG_C is not set\nCONFIG_D=64\nCONFIG_EXTRA=m\n' > "$T/good"
out="$("$V" "$T/frag" "$T/good")"; rc=$?
chk "verifier: all options honoured -> exit 0" test $rc -eq 0
chk "verifier: reports the count" grep -q 'OK (4 fragment options honoured)' <<<"$out"
printf 'CONFIG_A=y\nCONFIG_B=m\n# CONFIG_C is not set\nCONFIG_D=64\n' > "$T/mod"
out="$("$V" "$T/frag" "$T/mod")"; rc=$?
chk "verifier: =m instead of =y -> exit 1" test $rc -eq 1
chk "verifier: names the module option and what the .config has" grep -q 'MISSING CONFIG_B=y.*CONFIG_B=m' <<<"$out"
printf 'CONFIG_A=y\n# CONFIG_C is not set\nCONFIG_D=64\n' > "$T/drop"
out="$("$V" "$T/frag" "$T/drop")"; rc=$?
chk "verifier: silently dropped option -> exit 1, 'nothing'" bash -c "[ $rc -eq 1 ] && grep -q 'MISSING CONFIG_B=y.*nothing' <<<'$out'"
printf 'CONFIG_A=y\nCONFIG_B=y\nCONFIG_C=y\nCONFIG_D=64\n' > "$T/wrongc"
out="$("$V" "$T/frag" "$T/wrongc")"; rc=$?
chk "verifier: option that must be unset but is set -> exit 1" bash -c "[ $rc -eq 1 ] && grep -q 'WRONG CONFIG_C' <<<'$out'"
printf 'CONFIG_A=y\nCONFIG_B=y\nCONFIG_D=64\n' > "$T/absentc"
"$V" "$T/frag" "$T/absentc" >/dev/null; chk "verifier: 'not set' honoured by absence" test $? -eq 0
printf 'CONFIG_AB=y\nCONFIG_B=y\n' > "$T/prefix"
printf 'CONFIG_A=y\n' > "$T/frag2"
"$V" "$T/frag2" "$T/prefix" >/dev/null; chk "verifier: CONFIG_A is not satisfied by CONFIG_AB (no prefix match)" test $? -eq 1
"$V" "$T/frag" >/dev/null 2>&1; chk "verifier: missing argument -> exit 2" test $? -eq 2
"$V" "$T/frag" "$T/nonexistent" >/dev/null 2>&1; chk "verifier: unreadable .config -> exit 2" test $? -eq 2
: > "$T/empty"; "$V" "$T/empty" "$T/good" >/dev/null 2>&1; chk "verifier: empty fragment -> exit 2 (never a vacuous pass)" test $? -eq 2
printf 'CONFIG_A=y\r\nCONFIG_B=y\r\n' > "$T/crlf"; "$V" "$T/crlf" "$T/good" >/dev/null; chk "verifier: CRLF fragment lines tolerated" test $? -eq 0

# --- policy on the real fragment ----------------------------------------------------------------------------
chk "fragment: has at least 50 options" test "$(grep -c '^CONFIG_' "$F")" -ge 50
chk "fragment: every option is =y (built in, no modules)" bash -c "! grep -E '^CONFIG_' '$F' | grep -vq '=y$'"
for sym in VIRTIO_BLK EXT4_FS DRM_BOCHS DRM_VIRTIO_GPU INPUT INPUT_EVDEV HID HID_GENERIC USB_HID VIRTIO_INPUT MOUSE_PS2 \
           EFI_PARTITION VFAT_FS SWAP DEVTMPFS BLK_DEV_NVME SATA_AHCI; do
    chk "fragment: CONFIG_$sym=y" grep -qx "CONFIG_$sym=y" "$F"
done
chk "fragment: no duplicate options" bash -c "[ -z \"\$(grep -E '^CONFIG_' '$F' | cut -d= -f1 | sort | uniq -d)\" ]"
# the verifier agrees that a .config built from the fragment itself is honoured
cp "$F" "$T/self"; "$V" "$F" "$T/self" >/dev/null; chk "fragment: verifier accepts a .config made of the fragment" test $? -eq 0

# --- exact-count guard (P1.9: the fragment grew from 64 to 70 options) ---------------------------------------------
out="$("$V" --expect-count 4 "$T/frag" "$T/good")"; rc=$?
chk "verifier: --expect-count matching the fragment -> exit 0" test $rc -eq 0
out="$("$V" --expect-count 5 "$T/frag" "$T/good")"; rc=$?
chk "verifier: --expect-count differing from the fragment -> exit 1 and says COUNT" bash -c "test $rc -eq 1 && grep -q 'COUNT the fragment has 4 options, expected 5' <<<'$out'"
"$V" --expect-count x "$T/frag" "$T/good" >/dev/null 2>&1; rc=$?
chk "verifier: --expect-count with a non-number -> exit 2" test $rc -eq 2
chk "fragment: exactly 168 option lines (64 before P1.9, +6 for zram and EFI, +86 for Phase 3 hardware, +12 for Phase 4)" test "$(grep -c '^CONFIG_' "$F")" -eq 168
chk "fragment: zram and its compressor are built in" bash -c "grep -qx 'CONFIG_ZRAM=y' '$F' && grep -qx 'CONFIG_ZSMALLOC=y' '$F' && grep -qx 'CONFIG_ZRAM_BACKEND_LZO=y' '$F' && grep -qx 'CONFIG_CRYPTO_LZO=y' '$F'"
chk "fragment: EFI and EFI_STUB are built in" bash -c "grep -qx 'CONFIG_EFI=y' '$F' && grep -qx 'CONFIG_EFI_STUB=y' '$F'"
chk "fragment: no duplicate symbols" test -z "$(grep -oE '^CONFIG_[A-Z0-9_]+' "$F" | sort | uniq -d)"
# --- names against the stand-in's real config (optional) -------------------------------------------------------
SC="$(ls "$P"/build/hosttools/modules/boot/config-* 2>/dev/null | head -1)"
if [[ -n "$SC" ]]; then
    unknown=""; while IFS= read -r sym; do grep -qE "^(# )?$sym[= ]" "$SC" || unknown="$unknown $sym"; done < <(grep -oE '^CONFIG_[A-Z0-9_]+' "$F")
    chk "fragment: every symbol exists in the stand-in kernel config ($(basename "$SC"))" test -z "$unknown"
    [[ -z "$unknown" ]] || echo "  unknown symbols:$unknown"
    # and the verifier reports exactly the options the stand-in builds as modules (demonstrates why an own kernel is needed)
    out="$("$V" "$F" "$SC")"; rc=$?
    chk "stand-in config does NOT satisfy the fragment (it builds GPU/HID/NVMe/AHCI as modules)" test $rc -eq 1
    chk "verifier names DRM_BOCHS and HID among the stand-in's module-only options" bash -c "grep -q 'CONFIG_DRM_BOCHS=y' <<<'$out' && grep -q 'CONFIG_HID=y' <<<'$out'"
else
    echo "SKIP: stand-in kernel config not staged (tools/setup-test-env.sh); name check not run"
fi
echo "KCONFIG SUMMARY pass=$pass fail=$fail"
[[ $fail -eq 0 ]]
