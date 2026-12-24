#!/bin/bash
# Assemble the Aether root filesystem and pack it as a deterministic
# initramfs. Everything stays under build/; nothing touches the host.
#
# Environment overrides (used by the tests):
#   ROOT          rootfs directory       (default build/rootfs)
#   IMAGE         output .cpio.gz        (default build/aether-initramfs.cpio.gz)
#   INIT_BIN      init binary            (default build/bin/aether-init)
#   SERVICES_DIR  service .conf files    (default config/services)  [Aether Init]
#   ASS_SERVICES_DIR  *.service files    (default config/ass/services) [Aether System Services]
#   BUSYBOX       busybox binary         (default build/bin/busybox)
#   FSTAB         fstab to install       (default config/fstab)
#   STORAGE_TOOLS=1  require the pinned e2fsck/mke2fs/sfdisk/mkswap/mkfs.fat in the image (make storage-tools); default: optional
#   NO_IMAGE=1    only assemble the rootfs directory
set -euo pipefail

PROJECT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$PROJECT/build/bin"
ROOT="${ROOT:-$PROJECT/build/rootfs}"
IMAGE="${IMAGE:-$PROJECT/build/aether-initramfs.cpio.gz}"
INIT_BIN="${INIT_BIN:-$BIN/aether-init}"
SERVICES_DIR="${SERVICES_DIR:-$PROJECT/config/services}"
ASS_SERVICES_DIR="${ASS_SERVICES_DIR:-$PROJECT/config/ass/services}"
BUSYBOX="${BUSYBOX:-$BIN/busybox}"
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-0}"

# Refuse empty/short/root-like paths before the rm -rf below.
case "$ROOT" in
    ""|"/"|"/home"|"/root"|"/usr"|"/etc"|"/var") echo "refusing ROOT=$ROOT" >&2; exit 1 ;;
esac
[[ ${#ROOT} -ge 8 ]] || { echo "refusing short ROOT=$ROOT" >&2; exit 1; }

for f in "$INIT_BIN" "$BUSYBOX" "$BIN/aether" "$BIN/aetherctl" "$BIN/aether-config" "$BIN/heartbeat" \
         "$BIN/service-status" "$BIN/aether-svcd" "$BIN/assctl" "$BIN/mkinitramfs" "$BIN/aether-net" "$BIN/aether-netctl" "$BIN/aether-netd" "$BIN/aether-dnsd" "$BIN/aether-pm" \
         "$BIN/aether-sessiond" "$BIN/aether-netd" "$BIN/aether-stored" \
         "$BIN/aether-powerd" "$BIN/aether-audiod" "$BIN/aether-hotplugd" \
         "$BIN/aether-getty" "$BIN/aether-login" "$BIN/aether-priv"; do
    [[ -x "$f" ]] || { echo "missing $f (run 'make' / 'make busybox')" >&2; exit 1; }
done
compgen -G "$SERVICES_DIR/*.conf" >/dev/null \
    || { echo "no service configs in $SERVICES_DIR" >&2; exit 1; }

# Validate configuration before packing it.
"$BIN/aetherctl" check "$SERVICES_DIR" >/dev/null \
    || { echo "service configuration invalid:" >&2
         "$BIN/aetherctl" check "$SERVICES_DIR" >&2 || true; exit 1; }

rm -rf -- "$ROOT"
# usr-merged FHS layout (required by glibc-ABI binaries: PT_INTERP is /lib64/ld-linux-x86-64.so.2).
mkdir -p "$ROOT"/{etc,proc,sys,dev,run,tmp,root,usr/bin,usr/sbin,usr/lib,usr/lib64,var/log,var/lib/aether/pkg}
# Core v0.2 runtime layout (docs/rootfs-layout.md). Persistent state lives under /var/lib/aether, logs
# under /var/log/aether, volatile state under /run/aether (tmpfs, created by init at boot).
# Modes are set explicitly so the image does not depend on the build host's umask.
mkdir -p "$ROOT/var/log/aether" "$ROOT/var/lib/aether/ass" "$ROOT/var/lib/aether/config-backup"
chmod 0755 "$ROOT/var" "$ROOT/var/log" "$ROOT/var/log/aether" "$ROOT/var/lib" "$ROOT/var/lib/aether" \
           "$ROOT/var/lib/aether/ass" "$ROOT/var/lib/aether/pkg" "$ROOT/var/lib/aether/config-backup"
for l in bin sbin lib lib64; do ln -s "usr/$l" "$ROOT/$l"; done
chmod 1777 "$ROOT/tmp"

printf 'root:x:0:0:Root:/root:/bin/sh\n' > "$ROOT/etc/passwd"
printf 'root:x:0:\n' > "$ROOT/etc/group"

install -m 0755 "$BUSYBOX" "$ROOT/bin/busybox"
for cmd in sh ash ls cat echo mount umount clear setsid cttyhack \
           dmesg uname hostname head cut whoami id pwd tty date ps free df \
           mkdir rm cp mv ln sleep sync grep sed kill killall touch chmod chown \
           find tail wc sort tr tar gzip more less vi ip ifconfig route ping nc \
           udhcpc udhcpc6 ntpd nslookup hwclock wget blkid switch_root test '[' printf env basename dirname \
           stat du; do
    ln -s busybox "$ROOT/bin/$cmd"
done

mkdir -p "$ROOT/etc/aether/services"
cp "$SERVICES_DIR"/*.conf "$ROOT/etc/aether/services/"
# Aether System Services: definitions (validated before packing, like the init services above).
mkdir -p "$ROOT/etc/aether/ass/services" "$ROOT/var/lib/aether/ass"
if compgen -G "$ASS_SERVICES_DIR/*.service" >/dev/null; then
    cp "$ASS_SERVICES_DIR"/*.service "$ROOT/etc/aether/ass/services/"
    chmod 0644 "$ROOT"/etc/aether/ass/services/*.service
fi
ass_check="$("$BIN/assctl" check "$ROOT/etc/aether/ass/services" 2>&1)" \
    || { echo "ASS service definitions invalid:" >&2; echo "$ass_check" >&2; exit 1; }
[[ -f "$PROJECT/config/zram.conf" ]] && install -m 0644 "$PROJECT/config/zram.conf" "$ROOT/etc/aether/zram.conf"
FSTAB="${FSTAB:-$PROJECT/config/fstab}"          # tests substitute their own (block-backed lines for aether-stored)
[[ -f "$FSTAB" ]] && install -m 0644 "$FSTAB" "$ROOT/etc/aether/fstab"
# Core configuration (system/boot/services/logging .conf): written by aether-config, which creates only
# files that do not exist (never overwrites), then validated before packing.
"$BIN/aether-config" init "$ROOT/etc/aether" >/dev/null \
    || { echo "cannot install default core configuration" >&2; exit 1; }
"$BIN/aether-config" check "$ROOT/etc/aether" >/dev/null \
    || { echo "core configuration invalid:" >&2; "$BIN/aether-config" check "$ROOT/etc/aether" >&2 || true; exit 1; }
if compgen -G "$PROJECT/config/network/*.conf" >/dev/null; then
    mkdir -p "$ROOT/etc/aether/network"
    cp "$PROJECT"/config/network/*.conf "$ROOT/etc/aether/network/"
    "$BIN/aether-net" check "$ROOT/etc/aether/network" >/dev/null \
        || { echo "network configuration invalid" >&2; exit 1; }
fi

install -m 0755 "$BIN/service-status" "$ROOT/bin/service-status"
install -m 0755 "$BIN/heartbeat"      "$ROOT/bin/aether-heartbeat"
install -m 0755 "$BIN/aether"         "$ROOT/bin/aether"
install -m 0755 "$BIN/aetherctl"      "$ROOT/bin/aetherctl"
install -m 0755 "$BIN/aether-svcd"    "$ROOT/bin/aether-svcd"
install -m 0755 "$BIN/assctl"         "$ROOT/bin/assctl"
# v0.3 userland: three ASS-managed daemons (definitions installed above), the ASS start wrapper that
# prunes registrations of removed packages, and the directories they own.
install -m 0755 "$BIN/aether-sessiond" "$ROOT/bin/aether-sessiond"
install -m 0755 "$BIN/aether-netd"     "$ROOT/bin/aether-netd"
install -m 0755 "$BIN/aether-dnsd"     "$ROOT/bin/aether-dnsd"
install -m 0755 "$BIN/aether-stored"   "$ROOT/bin/aether-stored"
# --- Phase 3: hardware daemons, their defaults, and firmware (docs/hardware.md) -------------------------------------------
install -m 0755 "$BIN/aether-powerd"   "$ROOT/bin/aether-powerd"
install -m 0755 "$BIN/aether-audiod"   "$ROOT/bin/aether-audiod"
install -m 0755 "$BIN/aether-hotplugd" "$ROOT/bin/aether-hotplugd"
mkdir -p "$ROOT/etc/aether/power.d/pre" "$ROOT/etc/aether/power.d/post" "$ROOT/var/lib/aether/power" "$ROOT/var/lib/aether/audio" "$ROOT/var/lib/aether/storage"
chmod 0755 "$ROOT/etc/aether/power.d" "$ROOT/etc/aether/power.d/pre" "$ROOT/etc/aether/power.d/post"
install -m 0644 "$PROJECT/config/power.conf"   "$ROOT/etc/aether/power.conf"
install -m 0644 "$PROJECT/config/hotplug.conf" "$ROOT/etc/aether/hotplug.conf"
install -m 0644 "$PROJECT/config/input.conf"   "$ROOT/etc/aether/input.conf"
install -m 0644 "$PROJECT/config/storage.conf" "$ROOT/etc/aether/storage.conf"
# Firmware blobs staged by tools/stage-firmware.sh (pinned, checksum-verified). Optional: a QEMU image needs none. Built-in drivers read
# them from the initramfs, the persistent root keeps its own copy for late loads.
if [[ -d "$PROJECT/build/firmware" ]] && compgen -G "$PROJECT/build/firmware/*" >/dev/null; then
    mkdir -p "$ROOT/lib/firmware"; cp -a "$PROJECT/build/firmware/." "$ROOT/lib/firmware/"
    echo "firmware: $(find "$ROOT/lib/firmware" -type f | wc -l) file(s) staged into the image" >&2
elif [[ "${FIRMWARE:-0}" == 1 ]]; then echo "missing build/firmware (run tools/stage-firmware.sh)" >&2; exit 1
fi
# Upstream storage tools for fsck / GPT / mkfs (tools/build-storage-tools.sh; static, pinned). Optional so a plain image still builds
# offline; STORAGE_TOOLS=1 makes their absence an error. stored finds them in /usr/sbin and reports "e2fsck is not installed" otherwise.
for t in e2fsck mke2fs sfdisk mkswap mkfs.fat; do
    if [[ -x "$BIN/$t" ]]; then install -m 0755 "$BIN/$t" "$ROOT/usr/sbin/$t"
    elif [[ "${STORAGE_TOOLS:-0}" == 1 ]]; then echo "missing $BIN/$t (run 'make storage-tools')" >&2; exit 1
    else echo "note: $t not in the image (run 'make storage-tools'); aether storage fsck/partition/mkfs will report it missing" >&2; fi
done
install -m 0755 "$PROJECT/config/aether-svcd-start" "$ROOT/bin/aether-svcd-start"
# --- Phase 2: authentication and privilege (docs/authentication.md, docs/privilege.md, docs/login.md) -------------------
install -m 0755 "$BIN/aether-getty" "$ROOT/bin/aether-getty"
install -m 0755 "$BIN/aether-login" "$ROOT/bin/aether-login"
install -m 0755 "$PROJECT/config/aether-console-hold" "$ROOT/bin/aether-console-hold"
# aether-priv (sudo/su/doas) is the ONLY setuid-root program in the base system. The image packer keeps the mode bits and
# makes every file root-owned; the package manager still refuses setuid in packages.
install -m 4755 "$BIN/aether-priv"  "$ROOT/bin/aether-priv"
for n in sudo su doas; do ln -s aether-priv "$ROOT/bin/$n"; done
mkdir -p "$ROOT/etc/aether/auth.d" "$ROOT/var/lib/aether/faillock" "$ROOT/var/log/aether" "$ROOT/var/lib/aether/greeter"
chmod 0755 "$ROOT/etc/aether/auth.d" "$ROOT/var/lib/aether/greeter"; chmod 0700 "$ROOT/var/lib/aether/faillock"
install -m 0644 "$PROJECT"/config/auth.d/* "$ROOT/etc/aether/auth.d/"
install -m 0644 "$PROJECT/config/priv.conf" "$ROOT/etc/aether/priv.conf"
# Base accounts. Appended only if missing (the COMPAT block below may have rewritten the files). No password is set for
# anyone: every account is locked until `aether user passwd NAME` (or the build-time variables below, for dev/test images).
ensure_line() { grep -q "^$2:" "$1" 2>/dev/null || printf '%s\n' "$3" >> "$1"; }
ensure_accounts() {
    ensure_line "$ROOT/etc/passwd" aether-greeter 'aether-greeter:x:901:901:Aether greeter (unprivileged):/var/lib/aether/greeter:/bin/false'
    ensure_line "$ROOT/etc/group" wheel 'wheel:x:10:'
    ensure_line "$ROOT/etc/group" video 'video:x:44:'
    ensure_line "$ROOT/etc/group" audio 'audio:x:29:'
    ensure_line "$ROOT/etc/group" input 'input:x:101:'
    ensure_line "$ROOT/etc/group" aether-greeter 'aether-greeter:x:901:'
}
mkdir -p "$ROOT/etc/aether/mounts.d" "$ROOT/var/lib/aether/ass/registry" "$ROOT/usr/lib/aether/services" \
         "$ROOT/home" "$ROOT/mnt" "$ROOT/media" "$ROOT/srv"
chmod 0755 "$ROOT/home" "$ROOT/mnt" "$ROOT/media" "$ROOT/srv"
install -m 0755 "$BIN/aether-config"  "$ROOT/bin/aether-config"
install -m 0755 "$BIN/aether-net"     "$ROOT/bin/aether-net"
install -m 0755 "$BIN/aether-netctl"  "$ROOT/bin/aether-netctl"
# Network templates are reference copies only; nothing here is active until copied into /etc/aether.
mkdir -p "$ROOT/usr/share/aether/network-services"
cp "$PROJECT"/config/network-services/* "$ROOT/usr/share/aether/network-services/"
install -m 0755 "$BIN/aether-pm"      "$ROOT/bin/aether-pm"
ln -s aether-net "$ROOT/bin/aether-net-up"
ln -s aetherctl "$ROOT/bin/poweroff"
ln -s aetherctl "$ROOT/bin/reboot"
# Whole-configuration gate (core files, init services, ASS definitions) with the same tool the image ships.
"$BIN/aether" --root "$ROOT" config validate >/dev/null \
    || { echo "configuration invalid:" >&2; "$BIN/aether" --root "$ROOT" config validate >&2 || true; exit 1; }
install -m 0755 "$PROJECT/config/udhcpc.script" "$ROOT/etc/aether/udhcpc.script"
install -m 0755 "$PROJECT/config/udhcpc6.script" "$ROOT/etc/aether/udhcpc6.script"
mkdir -p "$ROOT/etc/aether"
: > "$ROOT/etc/aether/resolv.upstream"      # filled by DHCP or a profile's DNS=; no public resolver is preconfigured
printf 'nameserver 127.0.0.1\noptions timeout:2 attempts:2\n' > "$ROOT/etc/resolv.conf"
install -m 0755 "$INIT_BIN" "$ROOT/init"
# Persistent-root boot (Phase 1): switch_root defaults to /sbin/init.
ln -sf ../../init "$ROOT/usr/sbin/init"
# Preserved fallback: the original shell-script prototype init (Core v0.2). Not the default;
# select it for a QEMU boot with rdinit=/init.legacy (tools/run-qemu.sh: INIT=legacy).
install -m 0755 "$PROJECT/src/core/init" "$ROOT/init.legacy"

# --- optional glibc-ABI compatibility layer (COMPAT=1) -------------------------------
# Installs the signed compat packages (tools/build-compat-repo.sh) INTO the rootfs with aether-pm itself
# (real dependency resolution, signature verification, transactional install). The glibc runtime is a
# TEMPORARY upstream import; see docs/compat.md. The signing SECRET key never enters the image.
if [[ "${COMPAT:-0}" == 1 ]]; then
    REPO="$PROJECT/build/compat/repo"; KEYS="$PROJECT/build/keys"
    [[ -f "$REPO/INDEX" ]] || { echo "run tools/build-compat-repo.sh first" >&2; exit 1; }
    printf 'root:x:0:0:Root:/root:/bin/sh\nnobody:x:65534:65534:Nobody:/nonexistent:/bin/false\n' > "$ROOT/etc/passwd"
    printf 'root:x:0:\nnogroup:x:65534:\n' > "$ROOT/etc/group"
    printf '127.0.0.1 localhost\n::1 localhost\n127.0.1.1 aether\n' > "$ROOT/etc/hosts"
    printf 'NAME="Aether OS"\nID=aether\nPRETTY_NAME="Aether OS (glibc-compat preview)"\n' > "$ROOT/etc/os-release"
    mkdir -p "$ROOT/etc/aether/keys"; install -m 0644 "$KEYS/dev.pub" "$ROOT/etc/aether/keys/aether-dev.pub"
    printf 'repo aether file://%s\n' "$REPO" > "$ROOT/etc/aether/pm.conf"
    "$BIN/aether-pm" --root "$ROOT" update
    "$BIN/aether-pm" --root "$ROOT" install aether-compat-tests
    # loader cache: there is no post-install trigger mechanism yet, so the image build regenerates it
    "$ROOT/usr/sbin/ldconfig.real" -r "$ROOT" -C /etc/ld.so.cache
    # ldconfig's aux-cache records the build host's inode numbers and mtimes: it differs between otherwise identical
    # builds (found by tools/repro-check.sh) and is only a speed-up that ldconfig re-validates and regenerates.
    rm -rf "$ROOT/var/cache/ldconfig"
    # ship a small on-image repository so the running system can exercise update/install/upgrade/remove
    mkdir -p "$ROOT/var/lib/aether/repo"
    cp "$REPO"/INDEX "$REPO"/INDEX.sig "$REPO"/aether-hello*.aether "$ROOT/var/lib/aether/repo/"
    # INDEX lists every package; drop entries whose files are not shipped by re-indexing just the shipped ones
    "$BIN/aether-pm" index "$ROOT/var/lib/aether/repo" --name aether --key "$KEYS/dev.sec" --timestamp "${AETHER_INDEX_TIMESTAMP:-$(date +%s)}" >/dev/null
    printf 'repo aether file:///var/lib/aether/repo\n' > "$ROOT/etc/aether/pm.conf"
    rm -rf "$ROOT/var/cache/aether/pm"; mkdir -p "$ROOT/var/cache/aether/pm"
    rm -f "$ROOT/var/lib/aether/pm/state/"*.ts
fi

ensure_accounts
# Setting passwords goes through the account tool, which only root may use on a root tree (offline `user create/passwd` are root-only).
if [[ ( -n "${AETHER_ROOT_PASSWORD:-}" || -n "${AETHER_FIRST_USER:-}" ) && "$(id -u)" != 0 ]]; then
    echo "AETHER_ROOT_PASSWORD / AETHER_FIRST_USER need this build to run as root:" >&2
    echo "  sudo env AETHER_ROOT_PASSWORD=... AETHER_FIRST_USER=... AETHER_FIRST_USER_PASSWORD=... make rootfs initramfs" >&2
    exit 1
fi
# Dev/test images only: set passwords at build time through the real tool (Argon2id), never by writing hashes by hand.
if [[ -n "${AETHER_ROOT_PASSWORD:-}" ]]; then
    printf '%s\n' "$AETHER_ROOT_PASSWORD" | "$BIN/aether" --root "$ROOT" user passwd root --stdin >/dev/null \
        || { echo "cannot set the root password" >&2; exit 1; }
fi
if [[ -n "${AETHER_FIRST_USER:-}" ]]; then
    "$BIN/aether" --root "$ROOT" user create "$AETHER_FIRST_USER" >/dev/null || { echo "cannot create $AETHER_FIRST_USER" >&2; exit 1; }
    "$BIN/aether" --root "$ROOT" group add "$AETHER_FIRST_USER" wheel >/dev/null || { echo "cannot add to wheel" >&2; exit 1; }
    [[ -n "${AETHER_FIRST_USER_PASSWORD:-}" ]] && { printf '%s\n' "$AETHER_FIRST_USER_PASSWORD" | "$BIN/aether" --root "$ROOT" user passwd "$AETHER_FIRST_USER" --stdin >/dev/null || { echo "cannot set the password" >&2; exit 1; }; }
fi

# --- optional graphical session (GUI=1) -----------------------------------------------
# Installs the Aether compositor/shell/settings/notify binaries, desktop app metadata, the staged kernel
# modules (tools/stage-gui-modules.sh) and a 'session' service. Independent of the package manager.
if [[ "${GUI:-0}" == 1 ]]; then
    for b in aether-compositor aether-shell aether-settings aether-notify aether-terminal aether-files aether-greeter aether-dm; do install -m 0755 "$BIN/$b" "$ROOT/bin/$b"; done
    ln -s aether-greeter "$ROOT/bin/aether-lock"
    if [[ "${GUI_LEGACY_ROOT:-0}" == 1 ]]; then
        # Phase 1 behaviour, kept ONLY so the existing unattended QEMU desktop tests (which cannot type a password) still run:
        # the compositor and desktop run as ROOT. Not a supported configuration; never the default (docs/greeter.md).
        echo "WARNING: GUI_LEGACY_ROOT=1: this image runs the desktop as root (test-only)" >&2
        install -m 0755 "$PROJECT/config/gui/aether-session" "$ROOT/bin/aether-session"
        install -m 0644 "$PROJECT/config/gui/session.conf" "$ROOT/etc/aether/services/session.conf"
    else
        mkdir -p "$ROOT/usr/lib/aether" "$ROOT/run/user"
        install -m 0755 "$PROJECT/config/gui/dm-start"    "$ROOT/usr/lib/aether/dm-start"
        install -m 0755 "$PROJECT/config/gui/session-run" "$ROOT/usr/lib/aether/session-run"
        install -m 0644 "$PROJECT/config/gui/dm.service"  "$ROOT/etc/aether/ass/services/dm.service"
    fi
    # The desktop is part of the graphical boot target: select it for this image (boot.conf TARGET).
    "$BIN/aether" --root "$ROOT" config set boot.target graphical >/dev/null \
        || { echo "cannot select the graphical boot target" >&2; exit 1; }
    rm -f "$ROOT"/etc/aether/*.bak
    mkdir -p "$ROOT/usr/share/aether/apps" "$ROOT/usr/lib/aether/modules" "$ROOT/run"
    install -m 0644 "$PROJECT"/config/apps/*.app "$ROOT/usr/share/aether/apps/"
    if compgen -G "$PROJECT/build/gui-modules/*.ko" >/dev/null; then install -m 0644 "$PROJECT"/build/gui-modules/*.ko "$ROOT/usr/lib/aether/modules/"; else echo "warning: no staged GPU modules; the session will stay on the text console" >&2; fi
fi

# Shipped defaults (P1.8): `aether state init` copies these into place on a first boot, never over an existing file.
mkdir -p "$ROOT/usr/share/aether/defaults/etc/aether"
for f in "$ROOT"/etc/aether/*.conf; do
    [[ -f "$f" ]] && install -m 0644 "$f" "$ROOT/usr/share/aether/defaults/etc/aether/$(basename "$f")"
done

[[ "${NO_IMAGE:-0}" == 1 ]] && { echo "Aether rootfs built: $ROOT"; exit 0; }

mkdir -p "$(dirname "$IMAGE")"
# Device nodes are created inside the archive, so no root is needed.
"$BIN/mkinitramfs" -r "$ROOT" -o "$IMAGE.tmp" \
    -n dev/console:c:600:5:1 -n dev/null:c:666:1:3 \
    -n dev/tty:c:666:5:0
gzip -n -9 -c "$IMAGE.tmp" > "$IMAGE"
rm -f "$IMAGE.tmp"

echo "Aether initramfs built: $IMAGE"
ls -l "$IMAGE"
