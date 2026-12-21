# Hardware discovery (`src/hw/hw.{c,h}`)

Reads `/sys` and `/proc` below a configurable root prefix (the unit tests build fake trees); nothing is probed or modified.

| Class | Source | Properties |
|---|---|---|
| system | `/sys/class/dmi/id` | vendor, product, board |
| cpu | `/proc/cpuinfo`, `/sys/devices/system/cpu` | arch, vendor, model, logical count |
| memory | `/proc/meminfo` | total, available, swap |
| block | `/sys/block` | dev, size_bytes, removable, readonly, rotational, vendor, model, partitions, `/dev` node |
| net | `/sys/class/net` | type, operstate, mac, mtu, bus-backed |
| input | `/sys/class/input` | name, phys, bus/vendor/product, event node |
| graphics | `/sys/class/drm`, `/sys/class/graphics` | DRM cards and framebuffers with their `/dev` nodes |
| pci | `/sys/bus/pci/devices` | vendor, device, class, driver |
| power | `/sys/class/power_supply` | type, status, online, capacity, technology, manufacturer, model, cycles, full/design energy, charge thresholds |
| thermal | `/sys/class/thermal` | zones: type, temp_mC, policy; cooling devices: type, cur/max state |
| backlight | `/sys/class/backlight` | type, brightness, max |
| rfkill | `/sys/class/rfkill` | name, type, soft, hard |
| sound | `/proc/asound/cards`, `/sys/class/sound` | id, driver, name, playback/capture stream counts, `/dev/snd/controlC<n>` |
| video | `/sys/class/video4linux` | name, index, driver, `/dev` node |
| usb | `/sys/bus/usb/devices` | vendor, product, manufacturer, name, speed, class, removable, driver (interfaces are skipped) |

Phase 3 additions: block devices also report `transport` (nvme, sata, usb, virtio, mmc) and `trim` (discard support); graphics report `modes` (the first mode of each connected connector). `hw_driver_status()` says `bound`/`unbound`/`n/a`: only PCI and USB devices can be *unbound* (seen by the kernel, no driver attached); `aether hw` lists them.

Loop, ram and zram block devices are hidden unless `--all` (`HW_SCAN_VIRTUAL`). Devices that vanish during a scan are skipped; up to 192 devices are kept (`truncated` is reported). Values are sanitised (control characters replaced). Output: text (`class id key=value ...`) or JSON. Verified against the real kernel in QEMU (`tests/qemu-core-test.sh`) and against fake trees in `tests/test_hw.c`.
