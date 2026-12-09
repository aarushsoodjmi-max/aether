> The legacy `aether-pkg` (`.apkg`) bootstrap package manager was **retired in Phase 0 (P0.8)**. The only package manager is `aether-pm` (`.aether`): see `aether-package-manager.md`. How each legacy check maps to an `aether-pm` test: `legacy-aether-pkg-retirement.md`.

# Packages and networking

## Packages
See `aether-package-manager.md`. The old `.apkg` format (newc cpio, unsigned, checksums only) is no longer built, shipped in the image or tested.
Existing `ROOT/var/lib/aether/pkg/NAME.list` ownership records written by `aether-pkg` are not read by `aether-pm`; no shipped image used them.

## aether-net
`aether-net up|check [DIR] | status`; DIR defaults to `/etc/aether/network` (one
`*.conf` per interface). Keys: `IFACE`, `ADDRESS=a.b.c.d/len`, `GATEWAY`,
`DNS` (up to 3, written to /etc/resolv.conf), `DHCP=yes`. Loopback is always
configured. Static configuration uses ioctl directly. `DHCP=yes` runs BusyBox
`udhcpc` with `/etc/aether/udhcpc.script` - this path is **untested**. The
`network` service (`/bin/aether-net-up`) runs it at boot.
Example QEMU user-mode network (`config/network/eth0.conf`, not shipped):
`IFACE=eth0`, `ADDRESS=10.0.2.15/24`, `GATEWAY=10.0.2.2`, `DNS=10.0.2.3`.
