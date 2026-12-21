# Phase 3 hardware checklist: HP EliteBook

**This is a procedure, not a result. None of it has been run.** Each step writes a record through `tools/record-hw-evidence.sh`; commit the records, then update
`STATUS.md` only for what passed. Prerequisites: `make firmware all disk-rootfs initramfs kernel` (read the kernel verifier output: the 156-option fragment is unbuilt), install per the Phase 1 checklist,
boot the installed system, log in as a normal user for GUI steps, as root for the rest. Services `powerd audiod hotplugd stored` must be running (`aether service list`).

1. Inventory: `tools/record-hw-evidence.sh hw-report -- aether hw report`; `... hw-firmware -- aether hw firmware` (add any missing blobs to `config/firmware.lock`, rebuild, repeat until none are missing). Fill `docs/hardware-compat.md`.
2. Display: `aether display status`; resolution/refresh correct? `aether display brightness 30` then `+20`; Fn brightness keys.
3. Input: touchpad tap/scroll/right-click zone/palm while typing; media, volume, mic-mute, airplane, display-switch keys; Super+P. Note anything wrong with `aether hw` input class lines.
4. Storage: `aether storage smart /dev/sdX` (or nvme0n1), `aether storage trim`; compare with `smartctl -a` if available.
5. Wi-Fi: `aether rfkill list`, block/unblock wlan; (association is Phase 4).
6. Power: `aether power status`, `aether power battery`, unplug/plug AC and watch `aether power`; close the lid on AC and on battery (policy in `/etc/aether/power.conf`); power button; `aether power sleep` (hibernate verdict).
7. Suspend: `tools/record-hw-evidence.sh suspend1 -- aether power suspend-test 5 20 --yes`, then `suspend50 -- aether power suspend-test 50 20 --yes`. Exit criterion: 50 of 50 with no device missing.
8. Audio: `aether audio status`; `aether audio tone` on speakers, plug headphones (route must flip: `aether audio route`), `tone left`/`right`; record the mic with whatever tool exists (none ships yet).
9. Webcam: `aether device list video` shows the node; capture needs an application (none ships yet): record only that the node exists.
10. USB: insert a FAT and an ext4 stick: auto-mounted under `/media`, `aether usb eject`; dock + external monitor: `aether display mode mirror|extend|external`, unplug while running, close the lid docked.
11. Thermal: `aether power thermal` idle and under load (`yes > /dev/null` x cores for 5 minutes), throttle count, fan.
12. A full day of ordinary use: list every missing function.
