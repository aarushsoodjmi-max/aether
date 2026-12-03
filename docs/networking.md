# Network management (v0.3)

Implemented in `src/netmgr/` (`netmgr.c` library, `netd.c` daemon). Tests: `tests/test_netmgr.c` (80 checks), `tests/integration-sys.sh`.

## What it is

`aether-netd` is an ASS service (`config/ass/services/netd.service`) serving the `netd` aipc service. It **observes** the network and manages connection **profiles**.
It does **not** configure live networking: bringing an interface up is still `aether-net` (`packages-and-network.md`), unchanged. netd never runs `ip`, `dhclient`, `udhcpc` or a shell.

## Observation (all read-only, any local user)

* `status`: overall state, default route, DNS servers, interface count. `interfaces`: table (name, state, MAC, MTU, addresses). `show IFACE`: one interface.
* Sources: `/sys/class/net`, `/proc/net/route`, `getifaddrs`, `/etc/resolv.conf`. Interface names are validated before they are used in any path.
* netd polls every 2 s; changes (link up/down, address change, default-route change) go to a ring of the last 16 events (`events [N]`). The event ring is in memory only.
* `diagnose`: read-only checks of interface state, default route and resolver configuration, each with a hint when it fails. It sends no packets.

## Profiles

Connection profiles are the existing `aether-net` files in `/etc/aether/network/*.conf` (`IFACE=`, `ADDRESS=`, `GATEWAY=`, `DNS=`, `DHCP=`, `METHOD=`), so `aether-net` and netd agree on one format.
`profile-set IFACE KEY=VALUE...` (root) validates every key and value (allowed keys: ADDRESS GATEWAY DNS DHCP METHOD; see `netmgr.c` for the value rules) and writes atomically; `profile-remove IFACE` (root) deletes the file.
Changing a profile does not change the running network; it is applied the next time `aether-net` runs.

## Probe

`probe ADDR PORT` (root): one non-blocking TCP connect to an **IPv4 literal** with a 2 s timeout. No name resolution, no data is sent. Root only because it makes the machine open a connection on request.

## CLI

```
aether network status | interfaces | show IFACE | events [N] | diagnose | profiles
aether network profile show IFACE | profile set IFACE KEY=VALUE... | profile remove IFACE | probe ADDR PORT
```

## Limitations

No DHCP client, no Wi-Fi, no VPN, no firewall, no IPv6 configuration, no live interface changes, no hotplug events from the kernel (polling only), no DNS resolver of its own.
Only QEMU/real-kernel behaviour of `sysfs` is assumed from the existing hardware layer; netd itself is **not tested in QEMU or on hardware**.
