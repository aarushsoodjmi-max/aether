#!/bin/bash
# aether-pm parity with the retired legacy package manager (aether-pkg / .apkg), Phase 0 task P0.8.
#
# The 34 checks of the old tests/test_pkg.sh are each either covered by an existing aether-pm test
# or re-expressed here against aether-pm, end to end through the CLI. The mapping is in
# docs/legacy-aether-pkg-retirement.md; every check below carries its legacy id (L01..L34).
# Hostile packages are hand-assembled byte by byte (not produced by `aether-pm build`), installed with
# --allow-unsigned so that rejection is proven to come from validation, not from a missing signature.
set -uo pipefail
P="$(cd "$(dirname "$0")/.." && pwd)"; PM="$P/build/bin/aether-pm"
[[ -x "$PM" ]] || { echo "build first: make build/bin/aether-pm" >&2; exit 1; }
TMP="$(mktemp -d /tmp/aether-pmparity-XXXXXX)"; trap 'chmod -R u+rwX "$TMP" 2>/dev/null; rm -rf -- "$TMP"' EXIT
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; [[ -n "${2:-}" ]] && echo "    $2" | head -5; fail=$((fail+1)); }

K="$TMP/keys"; mkdir -p "$K"; "$PM" keygen "$K/good" >/dev/null
newroot() { rm -rf "$1"; mkdir -p "$1/etc/aether/keys"; cp "$K/good.pub" "$1/etc/aether/keys/"; }
R="$TMP/root"; newroot "$R"
p() { "$PM" --root "$R" "$@"; }
mkpkg() { # mkpkg NAME VERSION TREE OUT
    printf 'format 1\nname %s\nversion %s\narch x86_64\nlibc none\nsummary parity test\n' "$1" "$2" > "$TMP/INFO.$1"
    "$PM" build "$TMP/INFO.$1" "$3" "$4" --key "$K/good.sec" >/dev/null
}

# ---- fixture tree (same shape as the legacy test: a script, a doc, a symlink) ------------------------
H="$TMP/hello"; mkdir -p "$H/usr/bin" "$H/usr/share/hello"
printf '#!/bin/sh\necho hello\n' > "$H/usr/bin/hello"; chmod 755 "$H/usr/bin/hello"
printf 'doc\n' > "$H/usr/share/hello/README"
ln -s hello "$H/usr/bin/hi"
mkpkg hello 1.0 "$H" "$TMP/hello-1.aether" && ok "L01 build package" || bad "L01 build package"
"$PM" build "$TMP/INFO.hello" "$H" "$TMP/hello-1b.aether" --key "$K/good.sec" >/dev/null
cmp -s "$TMP/hello-1.aether" "$TMP/hello-1b.aether" && ok "L02 build is deterministic (byte-identical)" || bad "L02 build deterministic"
SUM="$(sha256sum "$H/usr/share/hello/README" | cut -d' ' -f1)"
grep -aq "file 0644 4 $SUM usr/share/hello/README" "$TMP/hello-1.aether" && ok "L03 manifest checksum equals sha256sum" || bad "L03 manifest checksum"

out="$(p install "$TMP/hello-1.aether" 2>&1)"
if [[ $? -eq 0 ]]; then ok "L04 install a local package file (no repository involved)"; else bad "L04 install local file" "$out"; fi
[[ "$("$R/usr/bin/hello")" == hello && -L "$R/usr/bin/hi" && "$(readlink "$R/usr/bin/hi")" == hello && -x "$R/usr/bin/hello" && ! -x "$R/usr/share/hello/README" ]] \
    && ok "L05 files, modes and symlink installed" || bad "L05 installed content"
[[ "$(p list)" == "hello 1.0" ]] && ok "L06 list" || bad "L06 list" "$(p list)"
f="$(p files hello)"; grep -qx /usr/bin/hello <<<"$f" && grep -qx /usr/bin/hi <<<"$f" && ok "L07 files lists package contents" || bad "L07 files" "$f"
out="$(p check 2>&1)"; [[ $? -eq 0 && "$out" == *"0 problems"* ]] && ok "L08 check clean after install" || bad "L08 check clean" "$out"
find "$R" -name '*.aether-new' -o -name '*.aether-old' | grep -q . && bad "L09 no temp files left" || ok "L09 no temp files left"

echo tamper >> "$R/usr/bin/hello"
out="$(p check 2>&1)"; rc=$?; [[ $rc -eq 1 && "$out" == *"MODIFIED"*"usr/bin/hello"* ]] && ok "L10 check detects modified file" || bad "L10 modified" "rc=$rc $out"
rm "$R/usr/share/hello/README"
out="$(p check 2>&1)"; [[ "$out" == *"MISSING"*"usr/share/hello/README"* ]] && ok "L11 check detects missing file" || bad "L11 missing" "$out"
printf '#!/bin/sh\necho hello\n' > "$R/usr/bin/hello"; chmod 755 "$R/usr/bin/hello"; printf 'doc\n' > "$R/usr/share/hello/README"
p check >/dev/null 2>&1 || bad "restore after tamper"

# ---- upgrade drops stale files, keeps new -----------------------------------------------------------------
rm "$H/usr/share/hello/README"; printf 'new\n' > "$H/usr/bin/extra"; chmod 755 "$H/usr/bin/extra"
mkpkg hello 2.0 "$H" "$TMP/hello-2.aether"
out="$(p install "$TMP/hello-2.aether" 2>&1)"
[[ "$out" == *"upgrade"* && "$(p list)" == "hello 2.0" && ! -e "$R/usr/share/hello/README" && -f "$R/usr/bin/extra" ]] && ok "L12 upgrade removes stale files, adds new" || bad "L12 upgrade" "$out"

# ---- conflicts ---------------------------------------------------------------------------------------------------
O="$TMP/other"; mkdir -p "$O/usr/bin"; echo x > "$O/usr/bin/extra"; mkpkg other 1.0 "$O" "$TMP/other.aether"
out="$(p install "$TMP/other.aether" 2>&1)"; rc=$?
[[ $rc -ne 0 && "$out" == *"owned by another package"* && "$(cat "$R/usr/bin/extra")" == new && ! -e "$R/usr/bin/extra.aether-new" && "$(p list)" == "hello 2.0" ]] \
    && ok "L13 file owned by another installed package: refused, original intact" || bad "L13 package conflict" "rc=$rc $out"
echo mine > "$R/stray"; S="$TMP/stray"; mkdir -p "$S"; echo pkg > "$S/stray"; mkpkg stray 1.0 "$S" "$TMP/stray.aether"
out="$(p install "$TMP/stray.aether" 2>&1)"; rc=$?
[[ $rc -ne 0 && "$(cat "$R/stray")" == mine ]] && ok "L14 untracked file not overwritten" || bad "L14 untracked overwrite" "rc=$rc $out"

# ---- hostile / corrupt packages, hand assembled ------------------------------------------------------------------
python3 - "$TMP" <<'PY'
import sys, hashlib, struct, os
t = sys.argv[1]
def sha(b): return hashlib.sha256(b).hexdigest()
HDR = 'format 1\nname %s\nversion 1\narch x86_64\nlibc none\n'
def pkg(path, name, lines, payload=b''):
    meta = (HDR % name + ''.join(l + '\n' for l in lines)).encode()
    open(t + '/' + path, 'wb').write(b'AETHERPK' + struct.pack('<II', 1, len(meta)) + b'\0' * 8 + b'\0' * 64 + meta + payload)
one = sha(b'x')
pkg('traversal.aether', 'evil1', ['file 0644 1 %s ../escape' % one], b'x')
pkg('absolute.aether',  'evil2', ['file 0644 1 %s /etc/escape' % one], b'x')
pkg('dotdot.aether',    'evil3', ['file 0644 1 %s a/../../escape' % one], b'x')
pkg('badsum.aether',    'evil4', ['file 0644 4 %s usr/f' % sha(b'fake')], b'real')                # manifest hash != content
pkg('unlisted.aether',  'evil5', ['file 0644 1 %s usr/f' % one], b'xy')                           # payload has an unlisted extra byte
pkg('missing.aether',   'evil6', ['file 0644 1 %s usr/f' % one, 'file 0644 1 %s usr/g' % one], b'x')  # manifest lists more than the payload holds
pkg('dup.aether',       'evil7', ['file 0644 1 %s usr/f' % one, 'file 0644 1 %s usr/f' % one], b'xx')
pkg('badname.aether',   'bad name', ['file 0644 1 %s usr/f' % one], b'x')
pkg('device.aether',    'evil8', ['dev 0644 5:1 usr/d'])                                          # the format has no device entries
d = open(t + '/hello-1.aether', 'rb').read()
open(t + '/trunc.aether', 'wb').write(d[:len(d) // 2])
open(t + '/garbage.aether', 'wb').write(b'not an archive at all' * 20)
open(t + '/empty.aether', 'wb').write(b'')
PY
for n in traversal absolute dotdot badsum unlisted missing dup badname device trunc garbage empty; do
    newroot "$R"; out="$(p --allow-unsigned install "$TMP/$n.aether" 2>&1)"; rc=$?
    case $n in traversal) id=L15;; absolute) id=L16;; dotdot) id=L17;; badsum) id=L18;; unlisted) id=L19;; missing) id=L20;; dup) id=L21;;
               badname) id=L22;; device) id=L23;; trunc) id=L24;; garbage) id=L25;; empty) id=L26;; esac
    stray="$(find "$R" \( -type f -o -type l \) ! -path "$R/etc/aether/*" ! -path "$R/var/lib/aether/pm/*" ! -path "$R/var/cache/aether/*" 2>/dev/null)"
    if [[ $rc -eq 1 && -n "$out" && -z "$stray" && ! -e "$R/usr" && "$(p list 2>/dev/null)" == "" ]]; then ok "$id rejects $n.aether (nothing installed)"; else bad "$id rejects $n.aether" "rc=$rc out=$out stray=$stray"; fi
done
[[ ! -e "$TMP/escape" && ! -e "$R/../escape" && ! -e "$R/etc/escape" && ! -e /etc/escape ]] && ok "L27 nothing written outside the root" || bad "L27 escape files exist"
out="$(p install "$TMP/p-nonexistent.aether" 2>&1)"; [[ $? -eq 1 && -n "$out" ]] && ok "L28 missing file rejected" || bad "L28 missing file" "$out"

# ---- a package-installed symlink must never be written through ---------------------------------------------------
newroot "$R"; OUTSIDE="$TMP/outside"; mkdir -p "$OUTSIDE"
LK="$TMP/lnk"; mkdir -p "$LK/usr/lib"; ln -s "$OUTSIDE" "$LK/usr/lib/link"; mkpkg lnk 1.0 "$LK" "$TMP/lnk.aether"
UN="$TMP/under"; mkdir -p "$UN/usr/lib/link"; echo x > "$UN/usr/lib/link/pwned"; mkpkg under 1.0 "$UN" "$TMP/under.aether"
out="$(p install "$TMP/lnk.aether" 2>&1)"; [[ $? -eq 0 && -L "$R/usr/lib/link" ]] && ok "L29 package containing a symlink installs" || bad "L29 symlink package" "$out"
out="$(p install "$TMP/under.aether" 2>&1)"; rc=$?
[[ $rc -ne 0 && ! -e "$OUTSIDE/pwned" && -z "$(ls -A "$OUTSIDE")" ]] && ok "L30 write through a package-installed symlinked directory refused" || bad "L30 symlink escape" "rc=$rc $out $(ls -A "$OUTSIDE")"
p remove lnk >/dev/null 2>&1
[[ ! -e "$R/usr/lib/link" && ! -L "$R/usr/lib/link" && -d "$OUTSIDE" ]] && ok "L30b removing a symlink package removes the link, never its target" || bad "L30b symlink removal"

# ---- remove --------------------------------------------------------------------------------------------------------
newroot "$R"; p install "$TMP/hello-1.aether" >/dev/null 2>&1
p remove hello >/dev/null 2>&1 && [[ ! -e "$R/usr/bin/hello" && ! -e "$R/usr/bin/hi" && ! -L "$R/usr/bin/hi" && ! -d "$R/usr/share/hello" && -z "$(p list)" ]] \
    && ok "L31 remove deletes files, empty directories and the database entry" || bad "L31 remove"
out="$(p remove hello 2>&1)"; [[ $? -eq 1 && -n "$out" ]] && ok "L32 remove of an unknown package fails" || bad "L32 remove unknown" "$out"
out="$(p remove ../x 2>&1)"; [[ $? -eq 1 && -n "$out" ]] && ok "L33 remove rejects a malformed name" || bad "L33 remove bad name" "$out"
"$PM" >/dev/null 2>&1; [[ $? -eq 2 ]] && ok "L34 usage error exits 2" || bad "L34 usage"

# ---- regression for the defect this suite found --------------------------------------------------------------------
# Installing a local file used to abort with "internal: local package not found" unless a configured
# repository also offered the same name=version (the lookup compared pointers that can never be equal).
newroot "$R"; printf 'repo other file:///nonexistent\n' > "$R/etc/aether/pm.conf"
out="$(p install "$TMP/hello-1.aether" 2>&1)"; [[ $? -eq 0 && "$out" != *"internal"* && -x "$R/usr/bin/hello" ]] && ok "REG local file installs when no repository offers it" || bad "REG local install" "$out"

echo "PARITY SUMMARY pass=$pass fail=$fail"; [[ $fail -eq 0 ]]
