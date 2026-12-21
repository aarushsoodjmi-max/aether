# Swap and zram (Phase 1: P1.9)

Status: **implemented, written tests not yet executed.**

`config/ass/services/swap.service` runs `aether swap serve` after `stored`: at start it enables every `swap` entry of `/etc/aether/fstab`
(`swapon`; already-enabled is not an error), then sets up zram; on SIGTERM it tears zram down and runs `swapoff`. Swap lines are *unmanaged by
stored* and skipped by init's mounter, so there is one owner. `aether swap status|on|off|zram-setup|zram-teardown|serve`.

## zram policy (`/etc/aether/zram.conf`, strict KEY=VALUE)
| key | default | rule |
|---|---|---|
| `ENABLE` | yes | `no` disables zram |
| `SIZE_PERCENT` | 50 | 1-200 % of `MemTotal` |
| `MIN_MB` / `MAX_MB` | 64 / 8192 | size = clamp(MemTotal x percent / 100, MIN, MAX); `MAX_MB=0` means no upper limit |
| `ALGORITHM` | lzo-rle | one of lzo-rle, lzo, lz4, zstd |
| `PRIORITY` | 100 | above disk swap, so compressed RAM fills first |

Setup writes `reset`, `comp_algorithm`, `disksize` under `/sys/block/zram0` and then `mkswap` + the `swapon` syscall with the priority. If zram is missing in the kernel, the
service prints why and carries on with disk swap only. The kernel fragment now builds `ZRAM`, `ZSMALLOC`, `ZRAM_BACKEND_LZO`, `CRYPTO_LZO` in
(70 options at the time; Phase 3 raised the fragment to 152, see `hardware.md`; `tools/check-kernel-config.sh --expect-count 70`). Algorithms other than lzo/lzo-rle need their compressor in the kernel; they are not added.

Not verified: a real zram setup (the stand-in kernel has `ZRAM=m` and the tests do not load modules), memory behaviour under pressure, suspend/hibernate (no resume= support).
