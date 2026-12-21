# Hardware compatibility notes (P3.12)

Every device ID tested on the target machine and the result. **No row below has been tested**: this table is the template. Fill it from `aether hw report` on the laptop and from
`docs/evidence/phase3-elitebook-checklist.md`; record failures as they are.

Machine: **HP EliteBook Folio 1040 G3 (board 80FA)**, Intel Core i5-6300U, 8 GB RAM, 2560x1440 panel.

**Two kinds of evidence are kept apart here.** "Observed" rows come from `aether hw report` and the read-only commands run on this laptop **under Arch Linux (kernel 7.3.7-arch1-1), not under Aether**
(test log of 2026-12-19). They prove which hardware is present and which Linux drivers bind to it, and that the Aether discovery code reads it correctly. They say nothing about whether Aether's own
kernel and services work. The "Aether result" column is **untested** everywhere until the laptop has booted an Aether install.

| Function | Observed device (vendor:device) | Linux driver (Arch kernel) | Firmware needed | Aether result |
|---|---|---|---|---|
| GPU | 8086:1916 Intel HD 520, 2560x1440 eDP panel, 4 unused DP/HDMI connectors | i915 | DMC/GuC/HuC: loaded fine on Arch; pinned `skl_dmc_ver1_27`, `skl_guc_70.1.1`, `skl_huc_2.0.0` | untested |
| Wi-Fi | 8086:24f3 Intel Wireless 8260 | iwlwifi | `iwlwifi-8000C-36.ucode` (pinned; the 8265 blob is not needed here) | untested |
| Ethernet | 8086:156f Intel I219-LM | e1000e | none | untested |
| Audio | 8086:9d70 Intel PCH HD-audio, ALSA card `PCH`, 4 playback + 1 capture streams; codec not recorded | snd_hda_intel | none | untested |
| Webcam | USB 04f2:b530 Chicony HP HD Camera (`/dev/video0`, `video1`) | uvcvideo | none | untested |
| Storage | SATA AHCI controller 8086:9d03; disk `MTFDDAV256MBF-1A` 256 GB SSD (transport sata, discard supported) with a device-mapper volume on it | ahci | none | untested (SMART, TRIM) |
| Battery / AC | BAT0 (Hewlett-Packard, Li-ion, full 49.4 Wh, firmware reports 0 cycles), AC | ACPI | none | untested |
| Backlight | `intel_backlight`, raw, 937 steps | i915 | none | untested |
| Thermal | 9 zones; `thermal_zone5` reports 127 C and `thermal_zone1` 0 C (firmware placeholders, now ignored); package 40-42 C idle | acpitz, pch_skylake, x86_pkg_temp, iwlwifi | none | untested |
| rfkill | `phy0` (wlan), `hci0` (bluetooth), both unblocked | - | none | untested |
| Bluetooth | USB 8087:0a2b Intel | btusb | not pinned | **not in the Aether kernel** (separate roadmap item) |
| Fingerprint reader | USB 138a:003f Validity | none | - | **unsupported**, nothing planned |
| Touchpad | **ALPS GlidePoint**, visible twice: PS/2 `AlpsPS/2 ALPS GlidePoint` and I2C-HID `ALP000D:00` (044E:120C); also an Atmel I2C touchscreen `ATML1000:00` (03EB:8A5F) | psmouse (alps), i2c_hid | none | untested; fragment needed `MOUSE_PS2_ALPS` (added) |
| Keyboard + hotkeys | AT keyboard, `HP WMI hotkeys`, `Wireless hotkeys` (HPQ6001), ACPI Video Bus, Lid Switch, Power/Sleep buttons | atkbd, hp_wmi, hp_wireless, button | none | untested; fragment needed `HP_WMI` (added); the HPQ6001 wireless-button device has no enabled driver |
| SD card reader | **none seen** (no Realtek/Ricoh PCI device): the `MISC_RTSX_PCI`/`MMC_*` options in the fragment are probably dead weight on this machine | - | - | n/a |
| Suspend/resume | - | - | - | untested (target: 50 cycles) |
| USB-C dock / external display | not tested | - | - | untested |

Other PCI devices present (no Aether action): LPC bridge 9d48 and power-management controller 9d21 have no Linux driver by design; Intel MEI, serial-over-LAN, SMBus, LPSS I2C 9d60/9d61 (likely behind the touchpad).
