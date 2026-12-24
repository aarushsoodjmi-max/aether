# Aether OS top-level build.
#   make            build Aether binaries and tools        (build/bin)
#   make test       unit tests + integration tests
#   make deps       fetch + verify every pinned third-party archive into dl/   (docs/dependencies.md)
#   make busybox    build the pinned BusyBox                (build/bin/busybox; source is fetched, not committed)
#   make initramfs  build rootfs and initramfs image
#   make kernel     build the Linux kernel (needs KERNEL_SRC, see docs)
#   make qemu       boot the image in QEMU
#   make unit-san   unit tests rebuilt with ASan+UBSan (UB is fatal) into build/test-san
#   make check-pins / mirror / mirror-verify / repro-check   Phase 0 hygiene tools
#   make clean
CC      ?= gcc
WERROR  ?= -Werror
WARN    := -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wstrict-prototypes
CFLAGS  ?= -O2
# -ffile-prefix-map: no absolute build path ends up in any binary (reproducible-build check, tools/repro-check.sh).
CFLAGS  += -std=gnu11 $(WARN) $(WERROR) -ffile-prefix-map=$(CURDIR)=.
LDFLAGS ?= -static

B  := build/bin
T  := build/test
C  := src/core

# Sanitizer flags for unit tests (all new C code must be built with these; tools/check-test-wiring.sh enforces it).
SAN     := -g -fsanitize=address,undefined

# Reproducible: no timestamps embedded by this build.
export SOURCE_DATE_EPOCH ?= 0

BINS := $(B)/aether $(B)/aether-init $(B)/aetherctl $(B)/aether-config $(B)/heartbeat $(B)/service-status \
        $(B)/mkinitramfs $(B)/aether-net $(B)/aether-netctl $(B)/aether-pm $(B)/aether-svcd $(B)/assctl $(B)/aether-sessiond $(B)/aether-netd $(B)/aether-dnsd $(B)/aether-stored $(B)/aether-powerd $(B)/aether-audiod $(B)/aether-hotplugd $(B)/aether-getty $(B)/aether-login $(B)/aether-priv $(B)/aether-dm $(GUIBINS)

.PHONY: firmware all test unit unit-san ass-unit integration busybox storage-tools rootfs initramfs kernel qemu \
        deps deps-status mirror mirror-verify check-pins check-wiring repro-check lint \
        qemu-test qemu-login-test qemu-init-test qemu-ass-test qemu-core-test qemu-network-test pm-test gui gui-initramfs gui-dm-initramfs gui-dm-qemu-test gui-qemu-test gui-interactive-test qemu-gui gui-headless-test compat-runtime compat-tests-build compat-initramfs \
        compat-chroot-test compat-qemu-test disk-rootfs disk-image qemu-disk-test qemu-storage-test qemu-install-test grub kernel-check clean distclean
all: $(BINS)

$(B) $(T):
	mkdir -p $@

# --- third-party inputs (Phase 0): every archive is pinned by checksum; see docs/dependencies.md ---
# make deps                      fetch everything pinned into dl/ (cache -> $$AETHER_MIRROR -> upstream)
# AETHER_OFFLINE=1 make ...      never touch the network (needs a populated dl/ or AETHER_MIRROR)
deps:
	tools/mirror.sh fetch
deps-status:
	tools/mirror.sh status
# make mirror MIRROR_DIR=/path   write a verified mirror (all pinned files + SHA256SUMS) for offline/CI use
mirror:
	@test -n "$(MIRROR_DIR)" || { echo "usage: make mirror MIRROR_DIR=/path/to/mirror" >&2; exit 2; }
	tools/mirror.sh populate "$(MIRROR_DIR)"
mirror-verify:
	@test -n "$(MIRROR_DIR)" || { echo "usage: make mirror-verify MIRROR_DIR=/path/to/mirror" >&2; exit 2; }
	tools/mirror.sh verify "$(MIRROR_DIR)"
check-pins:
	tools/check-pins.sh
check-wiring:
	tools/check-test-wiring.sh
repro-check:
	tools/repro-check.sh
lint: check-pins check-wiring

INITSRC := $(C)/init.c $(C)/initlib.c $(C)/service.c $(C)/service_order.c $(C)/config.c $(C)/alog.c $(C)/bootstate.c
INITHDR := $(C)/initlib.h $(C)/service.h $(C)/config.h $(C)/alog.h $(C)/bootstate.h

$(B)/aether-init: $(INITSRC) $(INITHDR) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(INITSRC)
$(B)/aether-config: $(C)/config_tool.c $(C)/config.c $(C)/config.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(C)/config_tool.c $(C)/config.c
$(B)/aetherctl: $(C)/aetherctl.c $(C)/service.c $(C)/service_order.c $(C)/service.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(C)/aetherctl.c $(C)/service.c $(C)/service_order.c
$(B)/heartbeat: $(C)/heartbeat.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<
$(B)/service-status: $(C)/service_status.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<
# --- Aether System Services (src/svc): service manager daemon + client ---
ASSCORE := src/core/config.c
ASSLIB  := src/svc/ass_util.c src/svc/ass_def.c src/svc/ass_graph.c src/svc/ass_log.c src/svc/ass_mgr.c src/svc/ass_ctl.c
ASSHDR  := src/svc/ass.h
$(B)/aether-svcd: src/svc/aether-svcd.c $(ASSLIB) $(ASSCORE) $(ASSHDR) src/core/config.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ src/svc/aether-svcd.c $(ASSLIB) $(ASSCORE)
$(B)/assctl: src/svc/assctl.c $(ASSLIB) $(ASSHDR) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ src/svc/assctl.c $(ASSLIB)

# Unified administration CLI (docs/cli.md)
# v0.3 userland libraries (aipc + users/network/storage/package-service modules), shared by the daemons, the CLI and the tests.
IPCSRC  := src/ipc/aipc.c src/ipc/aperm.c src/ipc/aipc_daemon.c
IPCHDR  := src/ipc/aipc.h src/ipc/aperm.h src/ipc/aipc_daemon.h
USERSRC := src/users/users.c
# Phase 2: the one authentication framework (Argon2id from the pinned libsodium; docs/authentication.md). Everything that
# authenticates links these files: sessiond, login, aether-priv, the CLI. alog gives the shared auth log.
AUTHSRC := src/auth/auth.c src/core/alog.c
AUTHHDR := src/auth/auth.h src/core/alog.h
AUTHINC := -Ibuild/deps/root/usr/include
SODIUM  := build/deps/root/usr/lib/x86_64-linux-gnu/libsodium.a
AUTHLIBS := $(AUTHSRC) src/ipc/aperm.c $(SODIUM)
NETSRC  := src/netmgr/netmgr.c src/netmgr/environment.c
STORSRC := src/storage/storage.c src/storage/runner.c src/storage/fstab.c src/storage/gpt.c src/storage/fsck.c src/storage/partition.c \
           src/storage/removable.c src/storage/smart.c src/hwd/hwd_common.c
REGSRC  := src/svcreg/svcreg.c src/pkg/sha256.c
SYSHDR  := $(IPCHDR) src/users/users.h src/netmgr/netmgr.h src/netmgr/environment.h src/storage/storage.h src/storage/storage_priv.h src/svcreg/svcreg.h src/pkg/sha256.h src/storage/smart.h src/hwd/hwd_common.h
$(B)/aether-sessiond: src/users/sessiond.c src/seat/seat.c src/seat/seat.h $(USERSRC) $(IPCSRC) $(SYSHDR) $(AUTHSRC) $(AUTHHDR) $(SODIUM) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) $(AUTHINC) -o $@ src/users/sessiond.c src/seat/seat.c $(USERSRC) $(IPCSRC) $(AUTHSRC) $(SODIUM)
LOGINSRC := src/login/logincommon.c src/ipc/aipc.c src/ipc/aperm.c
$(B)/aether-getty: src/login/getty.c $(LOGINSRC) src/login/logincommon.h | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ src/login/getty.c $(LOGINSRC)
$(B)/aether-login: src/login/login.c $(LOGINSRC) src/login/logincommon.h $(AUTHSRC) $(AUTHHDR) $(SODIUM) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) $(AUTHINC) -o $@ src/login/login.c $(LOGINSRC) $(AUTHSRC) $(SODIUM)
$(B)/aether-dm: src/dm/dm.c $(LOGINSRC) src/login/logincommon.h src/ipc/aipc_daemon.c $(AUTHSRC) $(AUTHHDR) $(SODIUM) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) $(AUTHINC) -o $@ src/dm/dm.c $(LOGINSRC) src/ipc/aipc_daemon.c $(AUTHSRC) $(SODIUM)
PRIVSRC := src/priv/policy.c
$(B)/aether-priv: src/priv/priv.c $(PRIVSRC) src/priv/policy.h $(LOGINSRC) src/login/logincommon.h $(AUTHSRC) $(AUTHHDR) $(SODIUM) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) $(AUTHINC) -o $@ src/priv/priv.c $(PRIVSRC) $(LOGINSRC) $(AUTHSRC) $(SODIUM)
$(B)/aether-netd: src/netmgr/netd.c $(NETSRC) $(IPCSRC) $(SYSHDR) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ src/netmgr/netd.c $(NETSRC) $(IPCSRC)
$(B)/aether-dnsd: src/netmgr/dnsd.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<
$(B)/aether-stored: src/storage/stored.c $(STORSRC) $(IPCSRC) $(SYSHDR) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ src/storage/stored.c $(STORSRC) $(IPCSRC)

# Phase 3 hardware daemons (docs/hardware.md): power/lid/thermal/brightness/rfkill, sound control, hotplug + USB automount.
P3HDR   := src/hwd/hwd_common.h src/power/power.h src/audio/audio.h src/hotplug/hotplug.h src/hw/hw.h $(IPCHDR)
$(B)/aether-powerd: src/power/powerd.c src/power/power.c src/hwd/hwd_common.c src/hw/hw.c $(IPCSRC) $(P3HDR) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -Isrc/hw -o $@ src/power/powerd.c src/power/power.c src/hwd/hwd_common.c src/hw/hw.c $(IPCSRC)
$(B)/aether-audiod: src/audio/audiod.c src/audio/audio.c src/hwd/hwd_common.c $(IPCSRC) $(P3HDR) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ src/audio/audiod.c src/audio/audio.c src/hwd/hwd_common.c $(IPCSRC) -lm
$(B)/aether-hotplugd: src/hotplug/hotplugd.c src/hotplug/hotplug.c src/hwd/hwd_common.c $(IPCSRC) $(P3HDR) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ src/hotplug/hotplugd.c src/hotplug/hotplug.c src/hwd/hwd_common.c $(IPCSRC)

# Phase 1 persistent system: bootloader (P1.5/P1.6), installer (P1.7), swap + zram (P1.9), persistent state (P1.8).
BOOTSRC  := src/boot/boot_util.c src/boot/boot_conf.c src/boot/boot_render.c src/boot/boot_files.c src/boot/boot_grub.c src/boot/boot_cli.c
BOOTHDR  := src/boot/boot.h
INSTSRC  := src/install/install_plan.c src/install/install_exec.c src/install/install_cli.c
INSTHDR  := src/install/install.h src/install/storage_priv_bridge.h
SWAPSRC  := src/storage/swap.c
STATESRC := src/state/state.c src/core/alog.c
P1HDR    := $(BOOTHDR) $(INSTHDR) src/storage/swap.h src/state/state.h src/core/alog.h
P1SRC    := $(BOOTSRC) $(INSTSRC) $(SWAPSRC) $(STATESRC)
CLISRC  := src/cli/aether.c src/cli/aether_sys.c src/cli/aether_hwctl.c src/hw/hw.c src/power/power.c src/audio/audio.c src/core/config.c src/core/config_edit.c src/core/service.c src/core/service_order.c $(ASSLIB) \
           $(USERSRC) $(NETSRC) $(STORSRC) $(REGSRC) $(IPCSRC) $(P1SRC)
$(B)/aether: $(CLISRC) src/cli/aether_sys.h src/cli/aether_hwctl.h src/hw/hw.h src/power/power.h src/audio/audio.h $(ASSHDR) src/core/config.h src/core/service.h $(SYSHDR) $(P1HDR) $(AUTHHDR) $(SODIUM) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -Isrc/hw $(AUTHINC) -o $@ $(CLISRC) src/auth/auth.c $(SODIUM) -lm

$(B)/mkinitramfs: tools/mkinitramfs.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

# --- aether-pm: native .aether package manager (libsodium, pinned in config/build-deps.lock) ---
SODIUM  := build/deps/root/usr/lib/x86_64-linux-gnu/libsodium.a
PMSRC   := src/pm/util.c src/pm/version.c src/pm/verify.c src/pm/pkgfile.c src/pm/repo.c \
           src/pm/resolve.c src/pm/fsops.c src/pm/db.c
PMHDR   := $(wildcard src/pm/*.h)
PMINC   := -Isrc/pm -Ibuild/deps/root/usr/include

$(SODIUM):
	tools/fetch-build-deps.sh

$(B)/aether-pm: $(PMSRC) src/pm/main.c $(PMHDR) $(SODIUM) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) $(PMINC) -o $@ $(PMSRC) src/pm/main.c $(SODIUM)

# --- Aether GUI (compositor, shell, settings, notifications) ---
GUISRC_COMMON := src/gui/gfx.c src/gui/font8x16.c src/gui/proto.c src/gui/font.c src/gui/fontdata.c src/gui/icons.c
GUIHDR := $(wildcard src/gui/*.h)
GUIBINS := $(B)/aether-compositor $(B)/aether-shell $(B)/aether-settings $(B)/aether-notify $(B)/aether-terminal $(B)/aether-files $(B)/aether-greeter
GUI_DM_IMAGE ?= $(CURDIR)/build/aether-gui-dm-initramfs.cpio.gz
UICORE := $(GUISRC_COMMON) src/gui/ui.c

# Phase 3 GUI additions: touchpad engine, multi-display layout, hardware hotkeys (these call powerd/audiod through aipc).
GUIP3SRC := src/gui/touchpad.c src/gui/display_layout.c src/gui/hotkeys.c src/ipc/aipc.c src/ipc/aperm.c
$(B)/aether-compositor: src/gui/compositor.c src/gui/wm.c src/gui/display.c src/gui/input.c src/gui/devopen.c src/seat/seat_client.c $(GUISRC_COMMON) $(GUIP3SRC) $(GUIHDR) $(IPCHDR) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -Isrc/gui -o $@ src/gui/compositor.c src/gui/wm.c src/gui/display.c src/gui/input.c src/gui/devopen.c src/seat/seat_client.c $(GUISRC_COMMON) $(GUIP3SRC) -lm
$(B)/aether-shell: src/gui/shell.c src/gui/appmeta.c src/gui/wallpaper.c src/gui/ctxmenu.c $(UICORE) $(GUIHDR) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -Isrc/gui -o $@ src/gui/shell.c src/gui/appmeta.c src/gui/wallpaper.c src/gui/ctxmenu.c $(UICORE) -lm
$(B)/aether-settings: src/gui/settings.c $(UICORE) $(GUIHDR) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -Isrc/gui -o $@ src/gui/settings.c $(UICORE) -lm
$(B)/aether-notify: src/gui/notify.c $(UICORE) $(GUIHDR) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -Isrc/gui -o $@ src/gui/notify.c $(UICORE) -lm

$(B)/aether-greeter: src/gui/greeter.c src/login/logincommon.c src/ipc/aipc.c src/ipc/aperm.c $(UICORE) $(GUIHDR) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -Isrc/gui -o $@ src/gui/greeter.c src/login/logincommon.c src/ipc/aipc.c src/ipc/aperm.c $(UICORE) -lm
$(B)/aether-terminal: src/gui/terminal.c src/gui/term_vt.c src/gui/input.c src/gui/touchpad.c src/gui/devopen.c src/seat/seat_client.c $(UICORE) $(GUIHDR) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -Isrc/gui -o $@ src/gui/terminal.c src/gui/term_vt.c src/gui/input.c src/gui/touchpad.c src/gui/devopen.c src/seat/seat_client.c $(UICORE) -lm
$(B)/aether-files: src/gui/files.c src/gui/fm_core.c src/gui/input.c src/gui/touchpad.c src/gui/devopen.c src/seat/seat_client.c $(UICORE) $(GUIHDR) | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -Isrc/gui -o $@ src/gui/files.c src/gui/fm_core.c src/gui/input.c src/gui/touchpad.c src/gui/devopen.c src/seat/seat_client.c $(UICORE) -lm

gui: $(GUIBINS)

gui-initramfs: all gui compat-runtime compat-tests-build
	tools/build-compat-repo.sh >/dev/null
	COMPAT=1 GUI=1 GUI_LEGACY_ROOT=1 ROOT=$(CURDIR)/build/rootfs-gui IMAGE=$(CURDIR)/build/aether-gui-initramfs.cpio.gz tools/build-rootfs.sh

# The supported desktop image: display manager + greeter, desktop as the signed-in user. Needs a human (or tests/gui/qemu-dm-test.sh) to type a password.
gui-dm-initramfs: all gui compat-runtime compat-tests-build
	tools/build-compat-repo.sh >/dev/null
	COMPAT=1 GUI=1 AETHER_FIRST_USER=$${AETHER_FIRST_USER-} AETHER_FIRST_USER_PASSWORD=$${AETHER_FIRST_USER_PASSWORD:-} ROOT=$(CURDIR)/build/rootfs-gui-dm IMAGE=$(GUI_DM_IMAGE) tools/build-rootfs.sh

gui-qemu-test: gui-initramfs
	tests/gui/qemu-gui-test.sh

# Supported non-root desktop cold boot, real greeter interaction and session identity check.
gui-dm-qemu-test: all gui compat-runtime
	@python3 tests/gui/qemu-dm-test.py --build-image

gui-dm-qemu-greeter: all gui compat-runtime
	@python3 tests/gui/qemu-dm-test.py --build-image --greeter-only

# Interactive-desktop test in QEMU: real pointer devices (PS/2 mouse, usb-tablet, virtio-tablet), launcher, windows, terminal, files.
gui-interactive-test: gui-initramfs
	python3 tests/gui/qemu_interactive_test.py

# Boot the desktop in a QEMU window (needs a display): tools/run-qemu-gui.sh
qemu-gui: gui-initramfs
	tools/run-qemu-gui.sh

# Desktop end-to-end test without QEMU: real compositor (software display) + real clients, pixel-checked. Needs only python3.
gui-headless-test: gui
	python3 tests/gui/headless_gui_test.py $(B) --shots build/gui-shots-headless

$(B)/aether-net: src/net/aether-net.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

$(B)/aether-netctl: src/net/netctl.c | $(B)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

# Test-only init: no mounts, reboot(2) replaced by a message, short grace.
$(T)/aether-init-test: $(INITSRC) $(INITHDR) | $(T)
	$(CC) $(CFLAGS) $(LDFLAGS) -DAETHER_TEST -DAETHER_GRACE_MS=700 -o $@ $(INITSRC)

# Test variant that performs the real boot mounts (only ever run inside the
# private mount namespace of tests/integration-init.sh).
$(T)/aether-init-test-mounts: $(INITSRC) $(INITHDR) | $(T)
	$(CC) $(CFLAGS) $(LDFLAGS) -DAETHER_TEST -DAETHER_TEST_REAL_MOUNTS -DAETHER_TEST_DEV_TYPE='"tmpfs"' -DAETHER_GRACE_MS=700 -o $@ $(INITSRC)

# Test variant that behaves as if signalfd() failed: exercises the emergency
# supervisor. Its recovery shell is a test helper instead of /bin/sh.
$(T)/aether-init-test-emerg: $(INITSRC) $(INITHDR) | $(T)
	$(CC) $(CFLAGS) $(LDFLAGS) -DAETHER_TEST -DAETHER_FORCE_EMERGENCY \
	    -DAETHER_RECOVERY_SHELL='"/bin/console-term"' -DAETHER_GRACE_MS=700 -o $@ $(INITSRC)

# Test variant whose recovery shell is a scriptable helper (rescue-target scenarios).
$(T)/aether-init-test-rescue: $(INITSRC) $(INITHDR) | $(T)
	$(CC) $(CFLAGS) $(LDFLAGS) -DAETHER_TEST -DAETHER_RECOVERY_SHELL='"/bin/rescue-shell"' -DAETHER_GRACE_MS=700 -o $@ $(INITSRC)

# Host unit tests of the PID 1-independent init helpers (no PID 1, no QEMU).
$(T)/test_initlib: tests/test_initlib.c $(C)/initlib.c $(C)/initlib.h | $(T)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-result -fsanitize=address,undefined -o $@ tests/test_initlib.c $(C)/initlib.c

$(T)/test_service_order: tests/test_service_order.c $(C)/service_order.c $(C)/service.h | $(T)
	$(CC) $(CFLAGS) $(SAN) -o $@ tests/test_service_order.c $(C)/service_order.c
$(T)/test_service_load: tests/test_service_load.c $(C)/service.c $(C)/service_order.c $(C)/service.h | $(T)
	$(CC) $(CFLAGS) $(SAN) -o $@ tests/test_service_load.c $(C)/service.c $(C)/service_order.c

$(T)/test_alog: tests/test_alog.c $(C)/alog.c $(C)/alog.h $(C)/config.h | $(T)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-result -fsanitize=address,undefined -o $@ tests/test_alog.c $(C)/alog.c
$(T)/test_bootstate: tests/test_bootstate.c $(C)/bootstate.c $(C)/bootstate.h $(C)/config.c $(C)/config.h | $(T)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-result -fsanitize=address,undefined -o $@ tests/test_bootstate.c $(C)/bootstate.c $(C)/config.c
$(T)/test_config_edit: tests/test_config_edit.c $(C)/config_edit.c $(C)/config.c $(C)/config.h | $(T)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-result -fsanitize=address,undefined -o $@ tests/test_config_edit.c $(C)/config_edit.c $(C)/config.c
$(T)/test_hw: tests/test_hw.c src/hw/hw.c src/hw/hw.h | $(T)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-result -fsanitize=address,undefined -Isrc/hw -o $@ tests/test_hw.c src/hw/hw.c

$(T)/test_config: tests/test_config.c $(C)/config.c $(C)/config.h $(C)/service.c $(C)/service_order.c $(C)/service.h | $(T)
	$(CC) $(CFLAGS) $(SAN) -o $@ tests/test_config.c $(C)/config.c $(C)/service.c $(C)/service_order.c

# Aether System Services unit tests (sanitizers; the manager suite runs real processes).
ASSTEST := $(T)/test_ass_def $(T)/test_ass_graph $(T)/test_ass_mgr
$(T)/test_ass_%: tests/test_ass_%.c $(ASSLIB) $(ASSHDR) | $(T)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-result -fsanitize=address,undefined -o $@ $< $(ASSLIB)

ass-unit: $(ASSTEST)
	$(T)/test_ass_def
	$(T)/test_ass_graph
	$(T)/test_ass_mgr


# --- Aether IPC (src/ipc): protocol library + permission/validation helpers (docs/ipc.md, docs/security.md) ---
$(T)/test_ipc: tests/test_ipc.c $(IPCSRC) $(IPCHDR) | $(T)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-result -fsanitize=address,undefined -o $@ tests/test_ipc.c $(IPCSRC)

$(T)/test_users: tests/test_users.c $(USERSRC) $(IPCSRC) $(SYSHDR) $(AUTHSRC) $(AUTHHDR) $(SODIUM) | $(T)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-result -fsanitize=address,undefined $(AUTHINC) -o $@ tests/test_users.c $(USERSRC) $(IPCSRC) $(AUTHSRC) $(SODIUM)
$(T)/test_auth: tests/test_auth.c $(AUTHSRC) $(AUTHHDR) src/ipc/aperm.c $(SODIUM) | $(T)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-result -fsanitize=address,undefined $(AUTHINC) -o $@ tests/test_auth.c $(AUTHSRC) src/ipc/aperm.c $(SODIUM)
$(T)/test_sessiond: tests/test_sessiond.c $(USERSRC) $(IPCSRC) $(SYSHDR) $(AUTHSRC) $(AUTHHDR) $(SODIUM) | $(T)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-result -fsanitize=address,undefined $(AUTHINC) -o $@ tests/test_sessiond.c $(USERSRC) $(IPCSRC) $(AUTHSRC) $(SODIUM)
SEATSRC := src/seat/seat.c
$(T)/test_priv: tests/test_priv.c src/priv/policy.c src/priv/policy.h | $(T)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-result -fsanitize=address,undefined -o $@ tests/test_priv.c src/priv/policy.c
$(T)/test_seat: tests/test_seat.c $(SEATSRC) src/seat/seat.h $(USERSRC) $(IPCSRC) $(SYSHDR) $(AUTHSRC) $(AUTHHDR) $(SODIUM) | $(T)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-result -fsanitize=address,undefined $(AUTHINC) -o $@ tests/test_seat.c $(SEATSRC) $(USERSRC) $(IPCSRC) $(AUTHSRC) $(SODIUM)
$(T)/test_environment: tests/test_environment.c src/netmgr/environment.c src/netmgr/environment.h | $(T)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-result -fsanitize=address,undefined -o $@ tests/test_environment.c src/netmgr/environment.c

$(T)/test_netmgr: tests/test_netmgr.c $(NETSRC) $(IPCSRC) $(SYSHDR) | $(T)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-result -fsanitize=address,undefined -o $@ tests/test_netmgr.c $(NETSRC) $(IPCSRC)
$(T)/test_storage: tests/test_storage.c $(STORSRC) $(IPCSRC) $(SYSHDR) | $(T)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-result -fsanitize=address,undefined -o $@ tests/test_storage.c $(STORSRC) $(IPCSRC)
$(T)/test_svcreg: tests/test_svcreg.c $(REGSRC) $(IPCSRC) src/svc/ass_util.c src/svc/ass_def.c $(SYSHDR) | $(T)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-result -fsanitize=address,undefined -o $@ tests/test_svcreg.c $(REGSRC) src/ipc/aperm.c src/svc/ass_util.c src/svc/ass_def.c

$(T)/test_storage_p1: tests/test_storage_p1.c $(STORSRC) $(IPCSRC) $(SYSHDR) | $(T)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Werror -Wno-unused-result -fsanitize=address,undefined -fno-sanitize-recover=undefined -o $@ tests/test_storage_p1.c $(STORSRC) $(IPCSRC)

# Phase 1 (P1.5-P1.9) unit tests. Run from the repository root: they read tests/golden/. All ASan+UBSan, -Werror.
P1FLAGS := -std=gnu11 -O1 -g $(WARN) -Werror -Wno-unused-result -fsanitize=address,undefined -fno-sanitize-recover=undefined
$(T)/test_boot: tests/test_boot.c $(BOOTSRC) $(BOOTHDR) $(STORSRC) $(IPCSRC) src/pkg/sha256.c $(SYSHDR) | $(T)
	$(CC) $(P1FLAGS) -o $@ tests/test_boot.c $(BOOTSRC) $(STORSRC) $(IPCSRC) src/pkg/sha256.c
$(T)/test_install: tests/test_install.c $(INSTSRC) $(INSTHDR) $(BOOTSRC) $(BOOTHDR) $(STORSRC) $(IPCSRC) src/pkg/sha256.c $(SYSHDR) | $(T)
	$(CC) $(P1FLAGS) -o $@ tests/test_install.c $(INSTSRC) $(BOOTSRC) $(STORSRC) $(IPCSRC) src/pkg/sha256.c
$(T)/test_swap: tests/test_swap.c $(SWAPSRC) src/storage/swap.h $(STORSRC) $(IPCSRC) $(SYSHDR) | $(T)
	$(CC) $(P1FLAGS) -o $@ tests/test_swap.c $(SWAPSRC) $(STORSRC) $(IPCSRC)
$(T)/test_state: tests/test_state.c $(STATESRC) src/state/state.h $(C)/config.c src/ipc/aperm.c | $(T)
	$(CC) $(P1FLAGS) -o $@ tests/test_state.c $(STATESRC) $(C)/config.c src/ipc/aperm.c

NEWTEST := $(T)/test_boot $(T)/test_install $(T)/test_swap $(T)/test_state $(T)/test_alog $(T)/test_bootstate $(T)/test_config_edit $(T)/test_hw $(T)/test_ipc $(T)/test_users $(T)/test_netmgr $(T)/test_environment $(T)/test_storage $(T)/test_storage_p1 $(T)/test_svcreg $(T)/test_auth $(T)/test_sessiond $(T)/test_seat $(T)/test_priv
unit: $(NEWTEST) $(T)/test_phase3 $(T)/test_service_order $(T)/test_service_load $(T)/test_config $(T)/test_initlib $(T)/test_pm_unit $(T)/test_gui_unit $(ASSTEST)
	$(T)/test_alog
	$(T)/test_bootstate
	$(T)/test_config_edit
	$(T)/test_hw
	$(T)/test_ipc
	$(T)/test_users
	$(T)/test_netmgr
	$(T)/test_environment
	$(T)/test_storage
	$(T)/test_storage_p1
	$(T)/test_boot
	$(T)/test_install
	$(T)/test_swap
	$(T)/test_state
	$(T)/test_svcreg
	$(T)/test_auth
	$(T)/test_sessiond
	$(T)/test_seat
	$(T)/test_priv
	$(T)/test_ass_def
	$(T)/test_ass_graph
	$(T)/test_ass_mgr
	$(T)/test_service_order
	$(T)/test_initlib
	$(T)/test_service_load
	$(T)/test_config
	$(T)/test_pm_unit
	$(T)/test_gui_unit
	$(T)/test_phase3

# unit-san: the whole unit suite rebuilt into build/test-san, with UBSan findings made fatal (the default
# -fsanitize build only prints "runtime error" and carries on, so a plain `make unit` can hide undefined behaviour).
unit-san:
	$(MAKE) T=build/test-san unit
	@echo "unit-san: no sanitizer report on any run"
unit-san: export UBSAN_OPTIONS = halt_on_error=1:print_stacktrace=1
unit-san: export ASAN_OPTIONS = detect_leaks=1:strict_string_checks=1

GUITEST_SRC := src/gui/gfx.c src/gui/font8x16.c src/gui/font.c src/gui/fontdata.c src/gui/icons.c src/gui/wallpaper.c src/gui/appmeta.c src/gui/proto.c src/gui/wm.c src/gui/input.c src/gui/touchpad.c src/gui/devopen.c src/seat/seat_client.c src/gui/term_vt.c src/gui/fm_core.c src/gui/ctxmenu.c src/gui/ui.c
# Phase 3 unit tests: hardware classes, power/audio/hotplug/SMART/touchpad/layout logic on fixtures (no hardware).
P3TEST_SRC := src/hw/hw.c src/power/power.c src/audio/audio.c src/hotplug/hotplug.c src/gui/touchpad.c src/gui/display_layout.c src/gui/hotkeys.c \
              src/cli/aether_hwctl.c $(STORSRC) $(IPCSRC)
$(T)/test_phase3: tests/test_phase3.c $(P3TEST_SRC) $(P3HDR) $(SYSHDR) src/gui/touchpad.h src/gui/display_layout.h src/gui/hotkeys.h src/cli/aether_hwctl.h | $(T)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-result -Isrc/gui -fsanitize=address,undefined -fno-sanitize-recover=undefined -o $@ tests/test_phase3.c $(P3TEST_SRC) -lm

$(T)/test_gui_unit: tests/test_gui_unit.c $(GUITEST_SRC) $(GUIHDR) | $(T)
	$(CC) -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-result -Wno-misleading-indentation -Isrc/gui -fsanitize=address,undefined -o $@ tests/test_gui_unit.c $(GUITEST_SRC) -lm

$(T)/test_pm_unit: tests/test_pm_unit.c $(PMSRC) $(PMHDR) $(SODIUM) | $(T)
	$(CC) -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-result -Wno-misleading-indentation -Wno-format-truncation $(PMINC) -fsanitize=address,undefined -o $@ tests/test_pm_unit.c $(PMSRC) $(SODIUM)

# aether-pm: end-to-end suite + parity suite for the retired legacy aether-pkg (docs/legacy-aether-pkg-retirement.md)
pm-test: $(B)/aether-pm
	tests/test_pm.sh
	tests/test_pm_legacy_parity.sh

# BusyBox (fetched + built from the pinned tarball) is a prerequisite: the init/daemon integration tests skip (exit 77) without it.
integration: all $(B)/busybox $(T)/aether-init-test $(T)/aether-init-test-mounts $(T)/aether-init-test-emerg $(T)/aether-init-test-rescue
	tests/test_fetch.sh
	tests/test_kernel_config.sh
	tests/test_kernel_select.sh
	tests/test_config_cli.sh
	tests/test_mkinitramfs.sh
	tests/test_net.sh
	tests/test_netctl.sh
	python3 tests/test_dnsd.py $(B)/aether-dnsd
	tests/integration-init.sh
	tests/integration-ass.sh
	bash tests/integration-core.sh
	bash tests/integration-sys.sh
	bash tests/integration-storage.sh
	bash tests/integration-boot.sh
	bash tests/integration-install.sh
	bash tests/integration-swap-state.sh
	bash tests/integration-daemons.sh
	bash tests/integration-isolation.sh

test: unit integration pm-test

storage-tools:
	tools/build-storage-tools.sh

busybox:
	tools/build-busybox.sh

# File target so that `make test` builds BusyBox once, from the pinned source, when it is missing.
$(B)/busybox: config/busybox.config tools/build-busybox.sh | $(B)
	tools/build-busybox.sh

rootfs initramfs: all
	tools/build-rootfs.sh

kernel:
	tools/build-kernel.sh

qemu: initramfs
	tools/run-qemu.sh

qemu-test: initramfs
	tests/qemu-boot-test.sh
	python3 tests/qemu-login-test.py

qemu-login-test: initramfs
	python3 tests/qemu-login-test.py

# QEMU boot test of the C init and of the preserved legacy fallback (needs QEMU + a kernel).
qemu-init-test: initramfs
	tests/qemu-init-test.sh

# QEMU test of Aether System Services (aether-svcd managing real services; needs QEMU + a kernel).
qemu-ass-test: all
	tests/qemu-ass-test.sh

# QEMU test of Aether Core v0.2 (boot targets, ASS services, hardware discovery, aether CLI, rescue).
qemu-core-test: all
	bash tests/qemu-core-test.sh

# QEMU virtio NIC, environment detection, netd apply, DHCPv4, local resolver (needs QEMU + a kernel).
qemu-network-test: all
	bash tests/qemu-network-test.sh

# Phase 1: persistent disk image (ext4 rootfs) + initramfs handoff.
disk-rootfs: all
	NO_IMAGE=1 ROOT=$(CURDIR)/build/rootfs-disk tools/build-rootfs.sh

disk-image: disk-rootfs
	ROOT=$(CURDIR)/build/rootfs-disk DISK=$(CURDIR)/build/aether-disk.img tools/mk-disk-image.sh

qemu-disk-test: initramfs disk-image
	tests/qemu-disk-test.sh

# P1.3/P1.4 on a real kernel (own kernel by default; KERNEL_FLAVOR=standin for the Ubuntu stand-in). Needs `make storage-tools`.
qemu-storage-test: all storage-tools
	tests/qemu-storage-test.sh

# Phase 1 (P1.5-P1.7): pinned upstream GRUB built from source into build/grub/prefix (needs gcc make bison flex python3 gawk).
grub:
	tools/build-grub.sh

# Installs onto an image and boots it under QEMU (BIOS, UEFI, recovery, fallback, read-only root, persistence). Needs root + loop devices;
# skips (exit 77) with a clear message otherwise.
qemu-install-test: all grub disk-rootfs
	tests/qemu-install-test.sh

# P1.1: which kernel would the QEMU tests boot, and does config/kernel.fragment satisfy a given .config? (make kernel-check CONFIG=path)
kernel-check:
	@tools/kernel-path.sh --describe
	@if [ -n "$(CONFIG)" ]; then tools/check-kernel-config.sh config/kernel.fragment "$(CONFIG)"; fi

compat-runtime:
	tools/fetch-compat-runtime.sh

compat-tests-build:
	tests/compat/build.sh

compat-initramfs: all compat-runtime compat-tests-build
	tools/build-compat-repo.sh >/dev/null
	COMPAT=1 ROOT=$(CURDIR)/build/rootfs-compat IMAGE=$(CURDIR)/build/aether-compat-initramfs.cpio.gz tools/build-rootfs.sh

compat-chroot-test: compat-initramfs
	tests/compat/chroot-test.sh

compat-qemu-test: compat-initramfs
	tests/compat/qemu-test.sh

# clean keeps the slow-to-build BusyBox (build/bin/busybox, build/busybox-obj).
clean:
	rm -f $(BINS)
	rm -rf build/test build/rootfs build/rootfs-compat build/rootfs-gui build/aether-gui-initramfs.cpio.gz build/aether-initramfs.cpio.gz build/aether-compat-initramfs.cpio.gz build/compat-tests

distclean: clean
	rm -rf build/bin build/busybox-obj build/kernel build/kernel-obj \
	       build/kernel-src build/logs

# Phase 3: stage the pinned device firmware (config/firmware.lock) into build/firmware; build-rootfs.sh copies it into the image.
firmware:
	tools/stage-firmware.sh
