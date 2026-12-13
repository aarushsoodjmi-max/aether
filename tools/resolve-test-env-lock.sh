#!/bin/bash
# Resolve the CURRENT Ubuntu noble versions of the QEMU test environment with an isolated apt configuration
# (nothing on the host is touched) and print a new config/test-env.lock on stdout. This is the only place
# that follows the archive; normal builds use the committed lock. Review the diff, then run the QEMU suites.
set -euo pipefail
T="$(mktemp -d /tmp/aether-resolve-XXXXXX)"; trap 'rm -rf -- "$T"' EXIT
A="$T/apt"; mkdir -p "$A/state/lists/partial" "$A/cache/archives/partial" "$A/etc/preferences.d"
# Empty status: the closure must be resolved in isolation, never against the host's installed packages.
: > "$A/state/status"
cat > "$A/etc/sources.list" <<'EOS'
deb [trusted=yes] http://archive.ubuntu.com/ubuntu noble main universe
deb [trusted=yes] http://archive.ubuntu.com/ubuntu noble-updates main universe
deb [trusted=yes] http://security.ubuntu.com/ubuntu noble-security main universe
EOS
cat > "$A/apt.conf" <<EOC
Dir::State "$A/state"; Dir::State::status "$A/state/status"; Dir::Cache "$A/cache";
Dir::Etc::sourcelist "$A/etc/sources.list"; Dir::Etc::sourceparts "/dev/null"; Dir::Etc::preferencesparts "$A/etc/preferences.d";
APT::Get::AllowUnauthenticated "true"; Debug::NoLocking "true"; APT::Architecture "amd64";
EOC
export APT_CONFIG="$A/apt.conf"
apt-get update >/dev/null
K="$(apt-cache search '^linux-image-unsigned-.*-generic$' | awk '{print $1}' | sort -V | tail -1)"; KV="${K#linux-image-unsigned-}"
# Resolve the QEMU runtime closure only. The kernel image/modules are pinned test inputs, not QEMU runtime deps,
# so they are downloaded separately below (their own package dependencies would bloat the closure).
apt-get install -y --download-only --no-install-recommends qemu-system-x86 zstd kmod ovmf >/dev/null
( cd "$A/cache/archives" && apt-get download "$K" "linux-modules-$KV" >/dev/null )
echo "# resolved $(date -u +%Y-%m-%dT%H:%M:%SZ) from archive.ubuntu.com noble (isolated dpkg status)"
for d in "$A"/cache/archives/*.deb; do
    n="$(dpkg-deb -f "$d" Package)"; v="$(dpkg-deb -f "$d" Version)"
    fn="$(apt-cache show "$n=$v" | awk '/^Filename:/{print $2; exit}')"
    u="$(printf '%s%s' "http://archive.ubuntu.com/ubuntu/" "$fn" | sed 's/%/%25/g; s/~/%7e/g; s/+/%2b/g')"
    echo "$n $v $(sha512sum "$d" | cut -d' ' -f1) $(stat -c %s "$d") $u"
done | LC_ALL=C sort
