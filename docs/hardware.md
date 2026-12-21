# Phase 3 - EliteBook hardware bring-up (P3.1-P3.12)

**Evidence level of everything in this document: implemented, compiled (`-Werror`), unit-tested on fixture trees. Nothing has run on the
EliteBook, in QEMU, or against a real kernel with these drivers.** M2 ("Real laptop") is therefore **not** reached by this change; it needs
the hardware run described in `docs/evidence/phase3-elitebook-checklist.md`. See `STATUS.md` ("Phase 3") for exact test counts.

## What was added, per task

| Task | Delivered | Where | Real-hardware dependency |
|---|---|---|---|
| P3.1 i915, brightness, resolution | i915 + fbdev emulation + ACPI video + backlight class in the kernel fragment; i915 DMC/GuC/HuC firmware pinned and staged; backlight control (`aether display brightness`, hotkeys); multi-head KMS with the connector's preferred mode | `config/kernel.fragment`, `config/firmware.lock`, `src/power`, `src/gui/display.c` | kernel build with i915; firmware in the initramfs; a real panel |
| P3.2 keyboard, touchpad | i2c-hid/LPSS/pinctrl/Synaptics/Elan/RMI4/multitouch drivers in the fragment; **own** touchpad gesture engine (tap, two-finger scroll, palm rejection, disable-while-typing, clickpad zones); media/brightness/volume/mic/airplane/sleep hotkeys | `src/gui/touchpad.c`, `hotkeys.c`, `docs/input.md` | which of the drivers the laptop's touchpad actually needs |
| P3.3 storage | transport (nvme/sata/usb/virtio/mmc) and discard support in discovery; SMART for SATA (SG_IO) and NVMe (admin log page); TRIM (`FITRIM`, weekly); `aether storage smart|trim|removable` | `src/storage/smart.c`, `removable.c` | a real SATA/NVMe drive |
| P3.4 Wi-Fi, rfkill | Intel iwlwifi/mac80211 in the fragment, iwlwifi 8000C/8265 firmware pinned; rfkill list/block/unblock | `src/power`, `aether rfkill` | the laptop's real adapter (unknown here, see below) |
| P3.5 power | battery/AC/cycles/health/ETA, lid and power button policy, charge thresholds where the platform has them | `src/power/power.c`, `powerd.c`, `docs/power.md` | ACPI behaviour of the machine |
| P3.6 suspend, hibernate | suspend to RAM via `/sys/power/state`, pre/post hooks, screen lock first, hibernate *evaluation* (swap partition, `resume=`, lockdown), `aether power suspend-test N` | same | the machine's firmware; 50-cycle exit criterion |
| P3.7 audio | HD-audio + USB audio in the fragment; ALSA control daemon: mixer, jack detection, speaker/headphone/mic routing, persistence, test tone | `src/audio`, `docs/audio.md` | codec quirks; **no sound server** (see limits) |
| P3.8 thermal, profiles | thermal zones, throttle count, fan, CPU governor/EPP/turbo profiles (power-saver/balanced/performance), automatic AC/battery switching | `src/power` | intel_pstate behaviour |
| P3.9 webcam | `USB_VIDEO_CLASS` in the fragment; v4l2 devices in discovery; seat access already allow-listed | fragment, `src/hw` | the camera |
| P3.10 USB, docking, displays | `aether-hotplugd` (kernel uevents, no udev), automount through `stored` (nosuid,nodev,noexec), safe eject; compositor mirror/extend/external layouts and hotplug | `src/hotplug`, `src/storage/removable.c`, `src/gui/display*.c`, `docs/hotplug.md` | USB-C dock/DisplayPort behaviour |
| P3.11 discovery | seven new classes (power thermal backlight rfkill sound video usb), driver status; `aether hw`, `hw firmware`, `hw report` | `src/hw`, `src/cli/aether_hwctl.c` | - |
| P3.12 compat notes | the table and the procedure that fills it | `docs/hardware-compat.md` | every row is "untested" |

## Deviations and gaps (read these)

1. **libinput is not used.** DEV_STAGES.md names libinput for P3.2 and says libinput stays upstream. Building libinput needs libevdev, mtdev and a
   udev substitute, none of which exist in this tree, and I could not build or verify them here. I wrote a small in-tree gesture engine instead
   (`touchpad.c`, unit-tested on synthetic event streams). It lacks tap-and-drag, kinetic/horizontal/edge scrolling and multi-finger swipes. This is a
   decision for the project owner: keep it for Phase 3 and replace it with libinput later, or make libinput the Phase 3 follow-up now.
2. **No sound server.** P3.7 lists "a sound server". Only the ALSA control path exists (mixer, routing, tone). Applications cannot yet share the
   sound device; PipeWire (or an ALSA dmix setup) belongs with Phase 5 application compatibility.
3. **Firmware is a proprietary-blob input, not Aether code.** `config/firmware.lock` pins seven files (i915 Skylake DMC/GuC/HuC, iwlwifi 8000C and 8265,
   two licence texts) from commit `15fadb6da305` of github.com/endlessm/linux-firmware, SHA-256 verified. The laptop is an EliteBook Folio 1040 G3 with an Intel 8260 Wi-Fi
   adapter (8086:24f3, observed under Arch): the `8000C-36` blob is the right one, the `8265-36` blob is not needed here. Run `aether hw firmware` on the laptop
   and add whatever else it asks for (under Arch it reported only `regulatory.db`, which comes from the wireless-regdb project, is not pinned, and only affects the default regulatory domain). Drivers are built in (no modules); built-in drivers read firmware from the initramfs, so `build-rootfs.sh` copies
   `build/firmware` into `/lib/firmware` of the image (`make firmware` stages it).
4. **The kernel fragment grew from 70 to 156 options** (all `=y`) and **has not been built.** `tools/check-kernel-config.sh` (run by `make kernel`) will say
   which options the pinned 7.2.10 tree dropped or renamed. Expect to fix some. Until it passes, nothing here boots on the laptop.
5. **Hibernate is evaluated, not proven.** `aether power sleep` reports whether the preconditions hold (swap partition at least half of RAM, `resume=`,
   no lockdown); `aether power hibernate` refuses when they do not. A successful resume from disk has never been observed.
6. **Not done:** Bluetooth (its own roadmap item), Thunderbolt/USB-C alternate-mode configuration beyond what the kernel does by itself, fingerprint reader,
   card-reader hardware verification, per-application inhibit locks for sleep, kinetic scrolling, display scaling for HiDPI panels, saving the chosen display
   layout across sessions (it is per compositor run).

## Services

`powerd`, `audiod` and `hotplugd` are ASS services (`config/ass/services/*.service`, installed by `tools/build-rootfs.sh`), each speaking aipc over
`/run/aether/ipc/<name>.sock` (mode 0666; the daemon decides). **Hardware-changing methods are allowed to root and to the owner of the active session only**
(`hwd_uid_is_active_user`, read from `/run/aether/sessions`): another user, or a user on another VT, cannot dim the screen, change the volume or suspend the
machine. Read methods are public. Configuration: `/etc/aether/power.conf`, `hotplug.conf`, `input.conf`, `storage.conf` (defaults in `config/`).

## Commands

`aether hw [status|report|firmware]`, `power [...]`, `thermal`, `display [...]`, `audio [...]`, `rfkill [...]`, `usb [...]`, `hotplug [...]`,
`storage smart|trim|removable` - `aether help` lists them. Read-only commands work without the daemons (they read sysfs); changes need the daemon.

## Hardware test procedure

`docs/evidence/phase3-elitebook-checklist.md`. The exit criteria (a day of ordinary use, **50 consecutive suspend/resume cycles**, correct battery and
thermal readings) are measured there; `aether power suspend-test 50 20 --yes` is the 50-cycle tool.
