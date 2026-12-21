# Hotplug, USB storage, docking and external displays (`aether-hotplugd`, `src/hotplug`, `stored`, compositor)

**hotplugd** listens on the kernel's uevent multicast group (no udev; only datagrams whose sender is the kernel are used; libudev-format datagrams are rejected).
- block add (sd*, sr*, mmcblk*, nvme*, vd*; never loop/ram/dm/zram) -> after a settle delay asks `stored` to `usb-mount` it; block remove -> `usb-umount`.
  At start it mounts removable media that is already present. `/etc/aether/hotplug.conf`: `automount = yes|no`.
- drm change -> counter in `/run/aether/hotplug/display`; the compositor detects connector changes itself once a second, this is the record.
- usb/input/sound/net/video4linux add/remove -> `aether hotplug events` (last 50).
**stored `usb-mount`** (root or active user) refuses anything that is not removable or behind USB, identifies the filesystem itself, allows only vfat, exfat, ntfs (ntfs3), ext2/3/4,
iso9660, udf, mounts **nosuid,nodev,noexec** (optical read-only), FAT-family owned by the active-session user with mode 0600/0700, under `/media/<label>` (label sanitised, `-<dev>` on a
clash). A failing read-write mount is retried read-only. `usb-umount DEV|MOUNTPOINT [eject]` only touches `/media/*`; `eject` also powers the device down (`device/delete`). Everything under `/media` is unmounted at shutdown.
`aether usb [list|mount|umount|eject]`. **Weekly TRIM** runs inside stored (`/etc/aether/storage.conf: trim = weekly|off`).
**Displays (compositor).** Layouts: `auto`, `single`, `mirror` (scaled copy, letterboxed), `extend` (side by side, panel left), `external` (panel off; chosen automatically when the lid
is closed and an external output exists). Super+P / the video-switch key cycle; `aether display mode X` requests one. Plug/unplug and lid changes re-plan within a second, buffers are
allocated before the old setup is released (a failure keeps the working layout). Limits: at most 3 outputs, a scene of at most 8192 x 4320, no per-output scaling or rotation, no
remembered layout across sessions, the layout code has run only against synthetic outputs (no real dock or monitor).
