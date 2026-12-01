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

Loop, ram and zram block devices are hidden unless `--all` (`HW_SCAN_VIRTUAL`). Devices that vanish during a scan are skipped; up to 128 devices are kept (`truncated` is reported). Values are sanitised (control characters replaced). Output: text (`class id key=value ...`) or JSON. Verified against the real kernel in QEMU (`tests/qemu-core-test.sh`) and against fake trees in `tests/test_hw.c`.
