#!/usr/bin/env bash
# P2.9 privilege-separation tests. Real kernel permission checks: real uids, real setuid, real chroot, real sockets.
#
# Isolation: everything happens inside private mount, pid, net, ipc and uts namespaces and a throwaway root tree on tmpfs
# (the host's /usr is bind-mounted READ-ONLY for the interpreter and libraries). The host's /etc, /run, /var and /home are not
# visible and not touched; nothing is written outside the namespace's tmpfs; no host user is assumed (the tree has its own
# passwd/group/shadow with accounts alice, bob, carol, eve and the greeter). Needs root (to create the namespaces and switch
# uids): without it the test SKIPS (exit 77) - a skip is NOT a pass. Needs build/bin (make) and python3 at /usr/bin/python3.
set -u
cd "$(dirname "$0")/.." || exit 1
PROJECT=$PWD
if [[ ${1:-} != --inner ]]; then
    if [[ $(id -u) -ne 0 ]]; then echo "SKIP: integration-isolation.sh requires root for namespaces and real uids (run: sudo bash tests/integration-isolation.sh)" >&2; exit 77; fi
    command -v unshare >/dev/null && command -v setpriv >/dev/null && PY=$(readlink -f /usr/bin/python3 2>/dev/null) && [[ -x $PY && $PY == /usr/* ]] || { echo "SKIP: needs unshare, setpriv and /usr/bin/python3" >&2; exit 77; }
    unshare --mount --pid --net --ipc --uts --fork true 2>/dev/null || { echo "SKIP: this environment does not allow creating namespaces" >&2; exit 77; }
    exec unshare --mount --pid --net --ipc --uts --fork bash "$0" --inner
fi

B=$PROJECT/build/bin
for f in aether aether-sessiond aether-login aether-getty aether-priv aether-dm; do [[ -x $B/$f ]] || { echo "missing $B/$f (run make)"; exit 2; }; done
mount --make-rprivate / || exit 2
J=$(mktemp -d /tmp/aether-iso.XXXXXX) || exit 2
mount -t tmpfs -o suid,dev,mode=755 tmpfs "$J" || exit 2
mkdir -p "$J"/{usr,bin,etc/aether,dev,proc,run/aether,tmp,var/lib/aether,var/log/aether,home,root,t,sbin}
chmod 1777 "$J/tmp"
mount --rbind /usr "$J/usr" && mount -o remount,bind,ro "$J/usr" 2>/dev/null
for l in lib lib64; do if [[ -L /$l ]]; then ln -s "usr/$l" "$J/$l"; elif [[ -d /$l ]]; then mkdir "$J/$l"; mount --rbind "/$l" "$J/$l"; fi; done
mount -t proc proc "$J/proc"
mount -t tmpfs -o mode=755 tmpfs "$J/dev"
mknod -m 666 "$J/dev/null" c 1 3; mknod -m 666 "$J/dev/zero" c 1 5; mknod -m 666 "$J/dev/urandom" c 1 9; mknod -m 666 "$J/dev/random" c 1 8; mknod -m 666 "$J/dev/tty" c 5 0
mkdir -p "$J/dev/pts"; mount -t devpts -o newinstance,ptmxmode=0666,mode=0620 devpts "$J/dev/pts"; ln -sf pts/ptmx "$J/dev/ptmx"
trap 'umount -R "$J" 2>/dev/null; rmdir "$J" 2>/dev/null' EXIT

for b in aether aether-sessiond aether-login aether-getty aether-dm; do install -m 0755 "$B/$b" "$J/bin/$b"; done
install -m 4755 "$B/aether-priv" "$J/bin/aether-priv"; for n in sudo su doas; do ln -s aether-priv "$J/bin/$n"; done
gcc -static -O2 -o "$J/bin/probe" tests/iso/probe.c || { echo "cannot build the probe (needs gcc)"; exit 2; }
cp "$J/bin/probe" "$J/bin/psh"
cp tests/iso/run.py tests/iso/seatclient.py tests/iso/aipc_login.py "$J/t/"
mkdir -p "$J/etc/aether/auth.d"; cp config/auth.d/* "$J/etc/aether/auth.d/"; chmod 755 "$J/etc/aether" "$J/etc/aether/auth.d"; chmod 644 "$J"/etc/aether/auth.d/*

# throwaway accounts through the real tool (offline mode on the tree) - nothing about the host is assumed
printf 'root:x:0:0:Root:/root:/bin/psh\naether-greeter:x:901:901:greeter:/nonexistent:/bin/false\n' > "$J/etc/passwd"
printf 'root:x:0:\nwheel:x:10:\nvideo:x:44:\naether-greeter:x:901:\n' > "$J/etc/group"
A="$B/aether --root $J"
for u in alice:2001 bob:2002 carol:2003 eve:2004; do $A user create "${u%%:*}" "uid=${u##*:}" shell=/bin/psh >/dev/null || { echo "cannot create ${u%%:*}"; exit 2; }; done
$A group add carol wheel >/dev/null || exit 2
ROOTPW='rootpass-ok-1'; ALICEPW='alice-pass-1'; BOBPW='bob-pass-22'; CAROLPW='carol-pass-3'; EVEPW='eve-pass-444'
for up in root:$ROOTPW alice:$ALICEPW bob:$BOBPW carol:$CAROLPW eve:$EVEPW; do printf '%s\n' "${up#*:}" | $A user passwd "${up%%:*}" --stdin >/dev/null || { echo "cannot set password for ${up%%:*}"; exit 2; }; done

PY=$(readlink -f /usr/bin/python3)
chroot "$J" "$PY" /t/run.py
rc=$?
exit $rc
