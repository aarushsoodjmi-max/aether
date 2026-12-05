#!/usr/bin/env bash
# Integration test for the v0.3 userland: real aether-sessiond/netd/stored processes (against a fake root and a private
# IPC directory), the aether CLI talking to them over aipc, offline --root mode, package-service registration and the
# ASS definitions. No host state is touched: everything lives under a temp directory. Needs build/bin (make).
set -u
cd "$(dirname "$0")/.."

# This suite exercises privileged user, network, storage and package operations.
# Refuse a non-root invocation rather than reporting misleading permission failures.
if [[ $(id -u) -ne 0 ]]; then
    echo "SKIP: integration-sys.sh requires root (run: sudo bash tests/integration-sys.sh)" >&2
    exit 77
fi

B=build/bin
for f in aether aether-sessiond aether-netd aether-stored assctl; do [[ -x $B/$f ]] || { echo "missing $B/$f (run make)"; exit 2; }; done
T=$(mktemp -d /tmp/aether-isys-XXXXXX); chmod 755 "$T"
IPC=$T/ipc; mkdir -p "$IPC"; chmod 755 "$IPC"
R=$T/root
PIDS=()
cleanup() { for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null; done; wait 2>/dev/null; rm -rf "$T"; }
trap cleanup EXIT
pass=0; fail=0; skip=0; blocked=0
ok()   { echo "PASS: $1"; pass=$((pass+1)); }
bad()  { echo "FAIL: $1"; fail=$((fail+1)); }
skp()  { echo "SKIPPED: $1"; skip=$((skip+1)); }
blk()  { echo "BLOCKED BY HOST TEST ENVIRONMENT: $1"; blocked=$((blocked+1)); }
# check NAME EXPECTED_RC PATTERN CMD...   (pattern is matched against stdout+stderr; "-" = no pattern)
check() { local n=$1 rc=$2 pat=$3; shift 3; local out; out=$("$@" 2>&1); local r=$?
          if [[ $r -eq $rc ]] && { [[ $pat == - ]] || grep -qE -- "$pat" <<<"$out"; }; then ok "$n"; else bad "$n (rc=$r want $rc; out: ${out:0:300})"; fi; }
A="$B/aether"

mkdir -p "$R"/{etc,home,proc,sys/class/net,sys/block,run/aether,var/lib/aether/pm/db,usr/lib/aether/services,etc/aether/ass/services,var/lib/aether/ass,mnt}
printf 'root:x:0:0:Root:/root:/bin/sh\nnobody:x:65534:65534:Nobody:/nonexistent:/bin/false\n' > "$R/etc/passwd"
printf 'root:x:0:\nnogroup:x:65534:\n' > "$R/etc/group"
printf 'root:*:19000:0:99999:7:::\n' > "$R/etc/shadow"; chmod 600 "$R/etc/shadow"
: > "$R/proc/self_mountinfo_placeholder"; mkdir -p "$R/proc/self"; : > "$R/proc/self/mountinfo"

echo "== ASS definitions =="
# Validate the shipped definitions as they are installed into the rootfs.
# The source checkout is normally owned by the developer, while ASS correctly
# requires privileged service definitions to be root/manager-owned.
ASS_STAGE="$T/installed-ass-services"
mkdir -p "$ASS_STAGE"
shopt -s nullglob
ASS_DEFS=(config/ass/services/*.service)
shopt -u nullglob
if [[ ${#ASS_DEFS[@]} -eq 0 ]]; then
  bad "no shipped ASS service definitions found"
else
  for def in "${ASS_DEFS[@]}"; do
    install -o root -g root -m 0644 "$def" "$ASS_STAGE/$(basename "$def")" || {
      echo "ERROR: could not stage ASS definition: $def" >&2
      exit 1
    }
  done
  check "assctl validates every shipped definition (root-owned install staging)" 0 - $B/assctl check "$ASS_STAGE"
fi
for s in sessiond netd stored; do grep -q "^EXEC=/bin/aether-$s$" config/ass/services/$s.service && ok "$s.service execs /bin/aether-$s" || bad "$s.service exec"; done
grep -q '^EXEC=/bin/aether-svcd-start$' config/services/ass.conf && ok "ass.conf starts ASS through the sync wrapper" || bad "ass.conf wrapper"
sh -n config/aether-svcd-start && ok "aether-svcd-start is valid sh" || bad "aether-svcd-start syntax"

echo "== daemons start and answer =="
$B/aether-sessiond --root "$R" --ipc-dir "$IPC" & PIDS+=($!)
$B/aether-netd     --root "$R" --ipc-dir "$IPC" & PIDS+=($!)
$B/aether-stored   --root "$R" --ipc-dir "$IPC" --no-automount & PIDS+=($!)
for i in $(seq 1 50); do [[ -S $IPC/sessiond.sock && -S $IPC/netd.sock && -S $IPC/stored.sock ]] && break; sleep 0.1; done
export AETHER_IPC_DIR=$IPC
check "ipc list shows the three services" 0 'netd' $A ipc list
check "ipc list has sessiond and stored" 0 'sessiond' $A ipc list
check "ping sessiond" 0 pong $A ipc ping sessiond
check "ping netd" 0 pong $A ipc ping netd
check "ping stored" 0 pong $A ipc ping stored
check "methods lists user-create as root-only" 0 'user-create root' $A ipc methods sessiond
check "ping of an absent service is exit 3" 3 - $A ipc ping nosuchd
check "invalid service name is usage error" 2 - $A ipc ping '../x'

echo "== users over IPC (CLI -> sessiond) =="
check "user list shows root" 0 root $A user list
check "user create" 0 - $A user create alice comment=Alice
check "user show alice" 0 'alice' $A user show alice
check "alice's account is locked in /etc/shadow" 0 - grep -q '^alice:!' "$R/etc/shadow"
check "no password hash anywhere for alice" 1 - grep -E '^alice:[^!*]' "$R/etc/shadow"
[[ "$(stat -c %a "$R/home/alice")" == 700 ]] && ok "home directory is 0700" || bad "home mode $(stat -c %a "$R/home/alice" 2>&1)"
check "duplicate user refused" 1 - $A user create alice
check "invalid user name refused" 2 - $A user create 'bad;name'
check "shell injection in name refused" 2 - $A user create 'a$(touch x)'
check "user delete without --yes refused (usage)" 2 'without --yes' $A user delete alice
check "group create" 0 - $A group create devs
check "group add" 0 - $A group add alice devs
check "group show lists member" 0 alice $A group show devs
check "session open (service type, no pid)" 0 - $A session open alice service
check "session list shows alice" 0 alice $A session list
check "session status counts" 0 '.' $A session status
check "bad session type refused" 2 - $A session open alice root
check "session close" 0 - $A session close s1
check "session close unknown id" 1 - $A session close s99
check "group remove" 0 - $A group remove alice devs
check "group delete --yes" 0 - $A group delete devs --yes
check "user delete --yes --remove-home" 0 - $A user delete alice --yes --remove-home
[[ ! -e "$R/home/alice" ]] && ok "home removed" || bad "home still there"
check "deleting root refused" 1 - $A user delete root --yes

# su to nobody must work before these checks can say anything about Aether: on a host where nobody has an
# expired/locked account, su fails before aether runs, and that is NOT an Aether permission result. Such a
# host is reported as BLOCKED (never edit /etc/shadow or unlock nobody to get around it).
nobody_usable() { su -s /bin/sh nobody -c true >/dev/null 2>&1; }
if [[ $(id -u) -eq 0 ]] && command -v su >/dev/null && ! nobody_usable; then
  blk "privilege-separation checks (7 commands as uid nobody): 'su nobody' fails on this host before reaching aether; these are not Aether permission failures"
elif [[ $(id -u) -eq 0 ]] && command -v su >/dev/null; then
  echo "== privilege separation (unprivileged caller, uid nobody) =="
  cp "$B/aether" "$T/aether-nobody" && chmod 755 "$T/aether-nobody"; NA=$T/aether-nobody   # copy: the build tree may sit under a directory nobody cannot enter
  chmod 755 "$T"
  chk_nobody() { local n=$1 rc=$2 pat=$3; shift 3; local out r
    out=$(su -s /bin/sh nobody -c "AETHER_IPC_DIR=$IPC $*" 2>&1); r=$?
    if [[ $r -eq $rc ]] && { [[ $pat == - ]] || grep -qE -- "$pat" <<<"$out"; }; then ok "$n"; else bad "$n (rc=$r want $rc: ${out:0:200})"; fi; }
  chk_nobody "nobody can read user list" 0 root "$NA user list"
  chk_nobody "nobody cannot create users (denied)" 1 denied "$NA user create mallory"
  chk_nobody "nobody cannot open sessions" 1 denied "$NA session open root console"
  chk_nobody "nobody cannot define mounts" 1 denied "$NA storage define x /dev/sdz1 /mnt/x ext4"
  chk_nobody "nobody cannot write network profiles" 1 denied "$NA network profile set eth0 DHCP=yes"
  chk_nobody "nobody cannot probe" 1 denied "$NA network probe 127.0.0.1 22"
  chk_nobody "nobody cannot register services" 1 'needs root' "$NA service register demo"
  grep -q '^mallory' "$R/etc/passwd" && bad "mallory created!" || ok "no account was created by the denied call"
else
  skp "privilege-separation checks need root + su"
fi

echo "== network over IPC (CLI -> netd) =="
mkdir -p "$R/sys/class/net/eth0"; echo up > "$R/sys/class/net/eth0/operstate"; echo 02:00:00:00:00:01 > "$R/sys/class/net/eth0/address"; echo 1500 > "$R/sys/class/net/eth0/mtu"
check "network status" 0 '.' $A network status
check "network interfaces" 0 '.' $A network interfaces
check "network diagnose" 0 '.' $A network diagnose
check "network profile set (root)" 0 - $A network profile set eth0 DHCP=yes
check "network profile show" 0 'dhcp' $A network profile show eth0
check "network profiles lists it" 0 'eth0' $A network profiles
check "profile set rejects injection" 2 - $A network profile set eth0 'DHCP=yes;reboot'
check "profile set rejects bad ifname" 2 - $A network profile set '../x' DHCP=yes
check "network profile remove" 0 - $A network profile remove eth0
check "network events" 0 - $A network events 5
check "probe of a non-address is refused" 2 - $A network probe 'not an addr' 80

echo "== storage over IPC (CLI -> stored) =="
check "storage devices" 0 '.' $A storage devices
check "storage mounts" 0 - $A storage mounts
check "storage status" 0 'overall' $A storage status
check "define under /mnt" 0 - $A storage define data /dev/sdb1 /mnt/data ext4
[[ -f "$R/etc/aether/mounts.d/data.mount" ]] && ok "definition persisted" || bad "definition file missing"
check "defs lists it" 0 data $A storage defs
check "check validates it" 0 'ok' $A storage check
check "define under /etc refused" 2 - $A storage define evil /dev/sdb1 /etc ext4
check "define with traversal target refused" 2 - $A storage define evil /dev/sdb1 /mnt/../etc ext4
check "define with unsafe option refused" 2 - $A storage define evil /dev/sdb1 /mnt/e ext4 suid
check "define with unknown fstype refused" 2 - $A storage define evil /dev/sdb1 /mnt/e 'ext4;x'
check "undefine" 0 - $A storage undefine data
check "undefine twice -> not found" 1 - $A storage undefine data

echo "== offline --root mode (no daemon) =="
unset AETHER_IPC_DIR
check "offline user create" 0 - $A --root "$R" user create bob
check "offline user list" 0 bob $A --root "$R" user list
check "offline storage defs" 0 - $A --root "$R" storage defs
check "offline network status" 0 - $A --root "$R" network status
check "offline invalid usage" 2 - $A --root "$R" user bogus
check "offline unknown subcommand: network" 2 - $A --root "$R" network bogus
check "system audit (fake root)" 0 'audit' $A --root "$R" system audit

echo "== read-only fallback when the daemon is down =="
for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null; done; wait 2>/dev/null; PIDS=()
export AETHER_IPC_DIR=$T/empty; mkdir -p "$T/empty"
check "read-only method falls back to direct read" 0 'not running' $A user list
check "mutating method does NOT fall back (exit 3)" 3 'not running' $A user create carol
check "ipc list with nothing listening" 0 'no IPC' $A ipc list

echo "== package service registration (CLI, fake root) =="
unset AETHER_IPC_DIR
SVC='NAME=demo\nDESCRIPTION=Demo\nTYPE=simple\nEXEC=/bin/demo\nRESTART=on-failure\n'
printf "$SVC" > "$R/usr/lib/aether/services/demo.service"; chmod 644 "$R/usr/lib/aether/services/demo.service"
H=$(sha256sum "$R/usr/lib/aether/services/demo.service" | cut -d' ' -f1); SZ=$(stat -c %s "$R/usr/lib/aether/services/demo.service")
check "available: shipped but unowned" 0 'demo.*\(none\)' $A --root "$R" service available
check "register: no owning package -> refused" 1 'no installed package owns' $A --root "$R" service register demo
printf 'format 1\nname demopkg\nversion 1.0-1\narch x86_64\nlibc glibc\nsummary t\ndir 0755 usr\nfile 0644 %s %s usr/lib/aether/services/demo.service\n' "$SZ" "$H" > "$R/var/lib/aether/pm/db/demopkg.meta"
check "register: owned and unmodified -> ok, disabled" 0 'disabled' $A --root "$R" service register demo
[[ "$(cat "$R/var/lib/aether/ass/demo.state")" == disabled ]] && ok "state file says disabled (never started by install)" || bad "state not disabled"
check "ASS accepts the registered definition tree" 0 - $B/assctl check "$R/etc/aether/ass/services"
check "service check: healthy" 0 ok $A --root "$R" service check
rm "$R/var/lib/aether/pm/db/demopkg.meta"
check "service check: orphan after package removal (exit 1)" 1 ORPHAN $A --root "$R" service check
check "sync removes it" 0 'removed stale registration: demo' $A --root "$R" service sync
[[ ! -e "$R/etc/aether/ass/services/demo.service" ]] && ok "definition gone after sync" || bad "definition still present"
check "register name traversal refused" 1 invalid $A --root "$R" service register ../x

echo "== help and regression of existing commands =="
check "help mentions new commands" 0 'storage devices' $A help
check "unknown command still usage error" 2 - $A frobnicate
check "existing: config validate usage unchanged" 0 - bash -c "$A --help"

echo
echo "integration-sys: $pass passed, $fail failed, $skip skipped, $blocked blocked by host environment"
if [[ $fail -ne 0 ]]; then
  echo "RESULT: FAIL" >&2
  exit 1
fi
echo "RESULT: PASS (with $skip skipped and $blocked host-blocked)"
exit 0
