# Network management (Phase 4, partial)

Code: `src/netmgr/` (manager, `netd`, environment detection, `dnsd`), `src/net/` (`aether-net`, `aether-netctl`).
Validation steps and evidence: [networking-validation.md](networking-validation.md).

## Pieces

| Program | Job |
|---|---|
| `aether-netd` | ASS service. Detects the environment once, reports live interfaces, edits profiles, runs `aether-net up` on `apply` (root). |
| `aether-net` | The only bring-up engine: IPv4/IPv6 static, DHCPv4, DHCPv6 (IA_NA), SLAAC, WPA personal via `wpa_supplicant`. |
| `aether-dnsd` | UDP caching forwarder on 127.0.0.1:53. Upstreams from `/etc/aether/resolv.upstream`, re-read when it changes. |
| `aether-netctl` | rfkill, portal check, time, and wrappers for tools that are not in the image. |
| `ntpd` | BusyBox NTP client service. |

## Environment selection

`AETHER_ENV=auto|qemu|hardware` (default `auto`). To override, add `ENV=AETHER_ENV=...` to `netd.service`.

`auto` uses DMI identity, the CPUID `hypervisor` flag and virtio devices:

- QEMU/KVM DMI, or hypervisor flag plus virtio with no physical identity: `qemu`.
- Physical DMI identity and no hypervisor flag: `hardware`.
- Another hypervisor, or missing/conflicting evidence: `unknown`.

An invalid override, or one that contradicts the evidence, is rejected: the result is `unknown`, the reason is
logged, and networking still starts. `netd` publishes the result to `/run/aether/environment`; the CLI reads it
when `netd` is not reachable. The label is information only. Interfaces, drivers and rfkill state always come
from the live kernel, so no label can create a capability, and there are no separate QEMU and hardware code paths.

## Profiles

`/etc/aether/network/IFACE.conf`, one `KEY=VALUE` per line:

`IFACE ADDRESS GATEWAY DHCP ADDRESS6 GATEWAY6 DHCP6 SLAAC DNS WIFI_SSID WIFI_PSK WIFI_COUNTRY`

`DNS` takes up to 3 IPv4 and 3 IPv6 servers. A file with `WIFI_PSK` must be mode 0600. `profile set` cannot
set Wi-Fi keys (edit the file), but keeps existing ones. A 64-character PSK must be hex.

## CLI

```
aether network environment | capabilities | status | interfaces | show IFACE | events [N] | diagnose
aether network profiles | profile show IFACE | profile set IFACE KEY=VALUE... | profile remove IFACE
aether network apply | probe ADDR PORT | captive [HOST [PORT]]
aether network wifi scan IFACE | connect IFACE PROFILE | disconnect IFACE | block | unblock
aether network time zone set AREA/CITY | time rtc read|write | time sync
aether network firewall apply | wireguard up|down P | openvpn start|stop P | ssh ... | cert ...
```

## What works in the image as built, and what does not

Works without extra software: environment, inventory, profiles, static/DHCP addressing, DNS forwarding,
NTP service, rfkill, portal check, RTC.

**Needs programs the image does not ship:** Wi-Fi (`wpa_supplicant`; scan needs `iw`, which also covers the
WPA3-only and 802.1X templates), firewall (`nft`), VPN (`wg-quick`, `openvpn`), SSH (`ssh`, `dropbear`),
certificate management (`openssl`), verified HTTPS repositories (`curl` and a CA store), time zones
(`/usr/share/zoneinfo`). Each needs pinned packaging before the matching roadmap item can be called done.
`https://` repositories now fail closed without `curl`; before, BusyBox `wget` fetched them without
certificate validation.

## Other limitations

- DHCP runs once (`-n -q`): leases are not renewed, and nothing re-applies after link loss or resume.
- `apply` is not transactional (no rollback) and blocks `netd` while it runs.
- `dnsd` is UDP only, serves one query at a time, and has no TCP fallback, DNSSEC or encryption.
- Observation is by polling; `diagnose` sends no packets; `probe` takes IPv4 literals only.
