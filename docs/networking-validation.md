# Networking validation

## Automated

```sh
make unit
make all && sudo tests/test_net.sh                          # live cases need root and a network namespace
tests/test_netctl.sh
python3 tests/test_dnsd.py build/bin/aether-dnsd
make qemu-network-test                 # or KERNEL_FLAVOR=standin make qemu-network-test
```

## Recorded evidence (2026-12-24)

`tests/qemu-network-test.sh`: 14 passed, 0 failed, under QEMU without KVM, with **stand-ins**: Ubuntu kernel
6.8.0-163 and Ubuntu BusyBox 1.36.1, not Aether's 7.2.10 kernel or pinned BusyBox. That BusyBox has no `ntpd`,
so NTP was not tested. An external DNS lookup through `dnsd` did not succeed in the test sandbox and is not
counted. No physical hardware test has been run.

## Laptop procedure (HP EliteBook Folio 1040 G3)

From a local console:

1. `uname -a; cat /sys/class/dmi/id/sys_vendor /sys/class/dmi/id/product_name`
2. `aether network environment` (expect `hardware`), `aether network capabilities`, `aether network interfaces`.
3. Ethernet: `aether network profile set IFACE METHOD=dhcp`, `aether network apply`, `aether network status`,
   `aether network captive`, `nslookup example.com 127.0.0.1`, `aether service status ntpd`, `date`.
4. `aether network wifi block`, then `capabilities` (soft_blocked=yes), then `wifi unblock`.
5. Wi-Fi association only once `wpa_supplicant` is installed: record driver, firmware messages from `dmesg`,
   and the result for WPA2 and WPA3.
6. Repeat after a cold boot and after suspend/resume. Save outputs with `tools/record-hw-evidence.sh`.
