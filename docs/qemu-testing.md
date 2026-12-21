# QEMU testing on a development host

The normal interactive desktop command must use the **display-manager image**, not
`GUI_LEGACY_ROOT=1`. The legacy root desktop remains available only to the existing
unattended GUI regression tests.

## Interactive launch

- `aqemu`: boot the Aether display manager, native greeter and authenticated user desktop.
- `aqemu rebuild`: rebuild that image and prompt for the user credentials.
- `aqemu text`: boot the serial/text image.
- `aqemu usb`: boot the authenticated desktop with a 64 MiB FAT removable USB disk attached.

The first graphical launch builds `build/aether-gui-user-initramfs.cpio.gz`. Its account
password is hashed by Aether's authentication code during image creation. The image and
USB disk live under `build/`, which is ignored by Git. QEMU receives an emulated Intel
HDA device with a null host audio backend: the guest can enumerate and exercise the
ALSA path, but this does not produce audible host sound.

Inside the graphical guest, open Terminal (Ctrl+Alt+T) and inspect:

```sh
aether service list
aether hw
aether power status
aether power thermal
aether hotplug status
aether hotplug events
aether usb list
aether audio cards
aether audio status
aether audio tone
aether display status
```

With `aqemu usb`, wait for the USB event and check `aether hotplug events` and
`aether usb list`; the FAT volume should be mounted below `/media/` when the guest
kernel and services support it. QEMU does not emulate the laptop's battery, lid,
backlight, Wi-Fi adapter, touchpad controller, suspend/resume or Intel HD 520. These
remain hardware-only checks.

## Automated suites

`tools/aether-test.sh` runs the existing Makefile targets and stores one log per target
under `/tmp/aether-test-report/<timestamp>/`. Exit code 77 is reported as SKIP only
when the test itself returns 77; other nonzero results remain FAIL. The QEMU tests are
bounded by their own harnesses. The interactive `aqemu` launcher is not used as an
automated test.

The `qemu-ass-test` now builds a disposable image with a random temporary root password,
logs in on the serial console, and then exercises ASS. The test target is run through
`sudo` because creating the temporary authenticated rootfs requires root.
