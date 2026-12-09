#!/bin/bash
# Tests for the dependency fetch/mirror tooling (tools/lib/fetch.sh, tools/lib/pins.sh, tools/mirror.sh,
# tools/fetch-sources.sh). Hermetic: upstream is a file:// directory, the http mirror is a local
# python http.server on 127.0.0.1; nothing leaves this machine and no real dependency is touched.
set -uo pipefail
PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d /tmp/aether-fetchtest-XXXXXX)"
HTTP_PID=""
trap '[[ -n "$HTTP_PID" ]] && kill "$HTTP_PID" 2>/dev/null; rm -rf -- "$TMP"' EXIT
fail=0; pass=0
ok()  { echo "PASS: $1"; pass=$((pass+1)); }
bad() { echo "FAIL: $1"; [[ -n "${2:-}" ]] && echo "    $2" | head -5; fail=1; }
check() { local n="$1"; shift; if "$@"; then ok "$n"; else bad "$n"; fi; }

export NO_PROXY=127.0.0.1,localhost no_proxy=127.0.0.1,localhost
unset HTTP_PROXY HTTPS_PROXY http_proxy https_proxy ALL_PROXY all_proxy AETHER_MIRROR AETHER_OFFLINE AETHER_SEED_DIRS AETHER_CURL_OPTS \
      AETHER_BUILD_DEPS_LOCK AETHER_COMPAT_LOCK AETHER_TESTENV_LOCK AETHER_SOURCES_SUMS AETHER_SOURCES_URLS AETHER_DL_DIR

# ---- fabricated project: two "debs" (sha512), one source archive (sha256) -------------------------
UP="$TMP/upstream"; mkdir -p "$UP" "$TMP/proj/config" "$TMP/proj/checksums"
printf 'alpha payload\n' > "$UP/alpha_1.0_amd64.deb"
printf 'beta payload\n'  > "$UP/beta_2.0~rc1_amd64.deb"
printf 'tarball bytes\n' > "$UP/toolx-9.9.tar.bz2"
H_A="$(sha512sum "$UP/alpha_1.0_amd64.deb" | cut -d' ' -f1)"
H_B="$(sha512sum "$UP/beta_2.0~rc1_amd64.deb" | cut -d' ' -f1)"
H_T="$(sha256sum "$UP/toolx-9.9.tar.bz2" | cut -d' ' -f1)"
{
  echo "# fabricated"
  echo "alpha 1.0 $H_A $(stat -c %s "$UP/alpha_1.0_amd64.deb") file://$UP/alpha_1.0_amd64.deb"
  echo "beta 2.0~rc1 $H_B $(stat -c %s "$UP/beta_2.0~rc1_amd64.deb") file://$UP/beta_2.0%7erc1_amd64.deb"
} > "$TMP/proj/config/build-deps.lock"
printf '%s  toolx-9.9.tar.bz2\n' "$H_T" > "$TMP/proj/checksums/sources.sha256"
printf 'toolx-9.9.tar.bz2 file://%s/toolx-9.9.tar.bz2\n' "$UP" > "$TMP/proj/config/source-urls.lock"
export AETHER_PIN_ROOT="$TMP/proj" AETHER_SEED_DIRS=""
MIR="$PROJECT/tools/mirror.sh"; FS="$PROJECT/tools/fetch-sources.sh"
newdl() { export AETHER_DL_DIR="$TMP/dl.$1"; rm -rf "$AETHER_DL_DIR"; }
lib() { ( . "$PROJECT/tools/lib/fetch.sh"; . "$PROJECT/tools/lib/pins.sh"; "$@" ); }

# ---- pin enumeration ---------------------------------------------------------------------------------
n="$(lib ap_pins | wc -l)"; [[ "$n" -eq 3 ]] && ok "pins: three records enumerated" || bad "pins: expected 3, got $n"
pl="$(lib ap_pins)"; grep -q $'^build-dep\tbeta\t2.0~rc1\tsha512\t' <<<"$pl" && ok "pins: version and kind parsed" || bad "pins: parse"
lib ap_pins | awk -F'\t' '$2=="beta"{print $7}' | grep -qx 'beta_2.0~rc1_amd64.deb' && ok "pins: %7e in URL decoded to ~ in file name" || bad "pins: url decoding"
lib ap_pins source | awk -F'\t' '{print $8}' | grep -q "toolx-9.9.tar.bz2" && ok "pins: source URL joined to its checksum" || bad "pins: source url join"

# ---- fetch: upstream, cache, verification --------------------------------------------------------------
newdl a
out="$(lib ap_fetch_kind build-dep 2>&1)"; rc=$?
[[ $rc -eq 0 && -f "$AETHER_DL_DIR/alpha_1.0_amd64.deb" && -f "$AETHER_DL_DIR/beta_2.0~rc1_amd64.deb" ]] && ok "fetch from upstream populates the cache" || bad "upstream fetch" "$out"
[[ -z "$(ls -A "$AETHER_DL_DIR" | grep '^\.')" ]] && ok "no partial files left in the cache" || bad "partial files left"
mv "$UP" "$UP.gone"
out="$(AETHER_OFFLINE=1 lib ap_fetch_kind build-dep 2>&1)"; rc=$?
[[ $rc -eq 0 && -z "$out" ]] && ok "cache hit needs no network and prints nothing" || bad "cache hit" "$out"
echo corrupt >> "$AETHER_DL_DIR/alpha_1.0_amd64.deb"
out="$(AETHER_OFFLINE=1 lib ap_fetch_kind build-dep 2>&1)"; rc=$?
[[ $rc -ne 0 && "$out" == *"fails its checksum"* && ! -e "$AETHER_DL_DIR/alpha_1.0_amd64.deb" ]] && ok "corrupt cache copy is discarded, offline build fails loudly" || bad "corrupt cache offline" "$out"
[[ "$out" == *"tools/mirror.sh"* ]] && ok "offline failure tells the user how to populate a mirror" || bad "offline hint" "$out"
mv "$UP.gone" "$UP"

# ---- fetch: wrong upstream content is rejected and never cached ----------------------------------------
newdl b; cp "$UP/alpha_1.0_amd64.deb" "$TMP/alpha.keep"; printf 'evil\n' > "$UP/alpha_1.0_amd64.deb"
out="$(lib ap_fetch_kind build-dep 2>&1)"; rc=$?
[[ $rc -ne 0 && "$out" == *"CHECKSUM MISMATCH"* && ! -e "$AETHER_DL_DIR/alpha_1.0_amd64.deb" ]] && ok "upstream file with wrong checksum rejected, not cached" || bad "bad upstream accepted" "$out"
cp "$TMP/alpha.keep" "$UP/alpha_1.0_amd64.deb"

# ---- mirror (directory) ---------------------------------------------------------------------------------
newdl c; MD="$TMP/mirror"; mkdir -p "$MD"; cp "$UP"/alpha_1.0_amd64.deb "$UP"/beta_2.0~rc1_amd64.deb "$MD/"
mv "$UP" "$UP.gone"
out="$(AETHER_MIRROR="$MD" AETHER_OFFLINE=1 lib ap_fetch_kind build-dep 2>&1)"; rc=$?
[[ $rc -eq 0 && -f "$AETHER_DL_DIR/beta_2.0~rc1_amd64.deb" ]] && ok "directory mirror serves a build with upstream gone and AETHER_OFFLINE=1" || bad "dir mirror offline" "$out"
newdl d; printf 'tampered\n' > "$MD/alpha_1.0_amd64.deb"
out="$(AETHER_MIRROR="$MD" AETHER_OFFLINE=1 lib ap_fetch_kind build-dep 2>&1)"; rc=$?
[[ $rc -ne 0 && "$out" == *"does not match the pinned"* && ! -e "$AETHER_DL_DIR/alpha_1.0_amd64.deb" ]] && ok "tampered mirror file ignored and not cached" || bad "tampered mirror accepted" "$out"
cp "$TMP/alpha.keep" "$MD/alpha_1.0_amd64.deb"
newdl e; out="$(AETHER_MIRROR="file://$MD" AETHER_OFFLINE=1 lib ap_fetch_kind build-dep 2>&1)"
[[ $? -eq 0 ]] && ok "file:// mirror URL accepted" || bad "file:// mirror" "$out"
mv "$UP.gone" "$UP"

# ---- mirror (http) ---------------------------------------------------------------------------------------
PORT=$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1])')
( cd "$MD" && exec python3 -m http.server "$PORT" --bind 127.0.0.1 >/dev/null 2>&1 ) & HTTP_PID=$!
for _ in $(seq 1 50); do curl -s -o /dev/null "http://127.0.0.1:$PORT/" && break; sleep 0.1; done
mv "$UP" "$UP.gone"
newdl f; out="$(AETHER_MIRROR="http://127.0.0.1:$PORT" lib ap_fetch_kind build-dep 2>&1)"; rc=$?
[[ $rc -eq 0 && -f "$AETHER_DL_DIR/beta_2.0~rc1_amd64.deb" ]] && ok "http mirror serves the pinned files (upstream gone)" || bad "http mirror" "$out"
newdl g; out="$(AETHER_MIRROR="http://127.0.0.1:$PORT" AETHER_OFFLINE=1 lib ap_fetch_kind build-dep 2>&1)"; rc=$?
[[ $rc -ne 0 && "$out" == *"offline: skipping network mirror"* ]] && ok "AETHER_OFFLINE=1 never contacts an http mirror" || bad "offline http" "$out"
printf 'tampered\n' > "$MD/beta_2.0~rc1_amd64.deb"; newdl h
out="$(AETHER_MIRROR="http://127.0.0.1:$PORT" lib ap_fetch_kind build-dep 2>&1)"; rc=$?
[[ $rc -ne 0 && ! -e "$AETHER_DL_DIR/beta_2.0~rc1_amd64.deb" ]] && ok "tampered http mirror download rejected" || bad "tampered http accepted" "$out"
kill "$HTTP_PID" 2>/dev/null; HTTP_PID=""; mv "$UP.gone" "$UP"; cp "$UP/beta_2.0~rc1_amd64.deb" "$MD/"

# ---- seed directories + import (recovering a file upstream no longer serves) -------------------------------
newdl i; SEED="$TMP/seed"; mkdir -p "$SEED"; cp "$TMP/alpha.keep" "$SEED/alpha_1.0_amd64.deb"; printf 'wrong\n' > "$SEED/beta_2.0~rc1_amd64.deb"
out="$(AETHER_SEED_DIRS="$SEED" "$MIR" import "$SEED" 2>&1)"
[[ "$out" == *"imported alpha_1.0_amd64.deb"* && "$out" == *"skipped"*"beta_2.0~rc1_amd64.deb"* && -f "$AETHER_DL_DIR/alpha_1.0_amd64.deb" && ! -e "$AETHER_DL_DIR/beta_2.0~rc1_amd64.deb" ]] \
    && ok "import adopts matching files and refuses non-matching ones" || bad "import" "$out"
newdl j; out="$(AETHER_SEED_DIRS="$SEED" AETHER_OFFLINE=1 lib af_fetch sha512 "$H_A" alpha_1.0_amd64.deb 2>&1)"
[[ $? -eq 0 && -f "$AETHER_DL_DIR/alpha_1.0_amd64.deb" ]] && ok "seed directory (legacy build/*/debs layout) is honoured" || bad "seed dir" "$out"

# ---- unsafe names and malformed pins --------------------------------------------------------------------
newdl k
for nm in '../escape' '/abs' '.hidden' 'a/b' 'a..b'; do
    out="$(lib af_fetch sha512 "$H_A" "$nm" file:///dev/null 2>&1)"; rc=$?
    [[ $rc -ne 0 && "$out" == *"unsafe file name"* ]] && ok "unsafe name refused: $nm" || bad "unsafe name accepted: $nm" "$out"
done
out="$(lib af_fetch sha512 abcd alpha_1.0_amd64.deb file:///dev/null 2>&1)"; rc=$?
[[ $rc -ne 0 && "$out" == *"malformed sha512 pin"* ]] && ok "short checksum pin refused" || bad "short pin accepted" "$out"
[[ ! -e "$TMP/escape" && ! -e "/escape" ]] && ok "nothing written outside the cache" || bad "escape file exists"

# ---- mirror populate / verify -----------------------------------------------------------------------------
newdl l; PD="$TMP/populated"
out="$("$MIR" populate "$PD" 2>&1)"; rc=$?
[[ $rc -eq 0 && -f "$PD/SHA256SUMS" && -f "$PD/MANIFEST.tsv" && -f "$PD/toolx-9.9.tar.bz2" && -f "$PD/alpha_1.0_amd64.deb" ]] && ok "populate writes every pinned file plus SHA256SUMS and MANIFEST.tsv" || bad "populate" "$out"
( cd "$PD" && sha256sum -c --quiet SHA256SUMS ) >/dev/null 2>&1 && ok "populate: SHA256SUMS verifies" || bad "SHA256SUMS"
out="$("$MIR" verify "$PD" 2>&1)"; [[ $? -eq 0 && "$out" == *OK* ]] && ok "verify: good mirror passes" || bad "verify good" "$out"
echo x >> "$PD/alpha_1.0_amd64.deb"
out="$("$MIR" verify "$PD" 2>&1)"; [[ $? -ne 0 && "$out" == *"MISMATCH alpha_1.0_amd64.deb"* ]] && ok "verify: modified file detected" || bad "verify mismatch" "$out"
rm "$PD/alpha_1.0_amd64.deb"
out="$("$MIR" verify "$PD" 2>&1)"; [[ $? -ne 0 && "$out" == *"MISSING  alpha_1.0_amd64.deb"* ]] && ok "verify: missing file detected" || bad "verify missing" "$out"
echo stray > "$PD/stray.bin"; out="$("$MIR" verify "$PD" 2>&1)"; grep -q "unpinned file in mirror: stray.bin" <<<"$out" && ok "verify: stray file reported" || bad "verify stray" "$out"

# populate when upstream lost one file: fails by default, succeeds (and says so) with --allow-missing
newdl m; rm "$UP/beta_2.0~rc1_amd64.deb"
out="$("$MIR" populate "$TMP/p2" 2>&1)"; rc=$?
[[ $rc -ne 0 && "$out" == *"MISSING beta_2.0~rc1_amd64.deb"* && "$out" == *"mirror.sh import"* ]] && ok "populate fails when upstream lost a pinned file, and points to import" || bad "populate missing" "$out"
out="$("$MIR" populate "$TMP/p3" --allow-missing 2>&1)"; [[ $? -eq 0 && "$out" == *"1 missing"* ]] && ok "populate --allow-missing reports the gap but succeeds" || bad "allow-missing" "$out"
out="$(AETHER_OFFLINE=1 "$MIR" status 2>&1)"; [[ $? -ne 0 && "$out" == *"MISSING"*"beta_2.0~rc1_amd64.deb"* ]] && ok "status flags what is not available offline" || bad "status" "$out"

# ---- fetch-sources.sh ------------------------------------------------------------------------------------
newdl n
p="$("$FS" --path toolx 2>/dev/null)"; rc=$?; [[ $rc -ne 0 ]] && ok "fetch-sources: only busybox|kernel are valid names" || bad "fetch-sources bad name"
cp "$UP/toolx-9.9.tar.bz2" "$UP/busybox-1.0.tar.bz2" 2>/dev/null
HB="$(sha256sum "$UP/busybox-1.0.tar.bz2" | cut -d' ' -f1)"
printf '%s  busybox-1.0.tar.bz2\n' "$HB" >> "$TMP/proj/checksums/sources.sha256"
printf 'busybox-1.0.tar.bz2 file://%s/busybox-1.0.tar.bz2\n' "$UP" >> "$TMP/proj/config/source-urls.lock"
p="$("$FS" --path busybox 2>/dev/null)"; rc=$?
[[ $rc -eq 0 && "$p" == "$AETHER_DL_DIR/busybox-1.0.tar.bz2" && "$(sha256sum "$p" | cut -d' ' -f1)" == "$HB" ]] && ok "fetch-sources --path returns the verified archive" || bad "fetch-sources --path" "rc=$rc p=$p"

echo "FETCH SUMMARY pass=$pass fail=$fail"
exit $fail
