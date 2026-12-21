# Power, lid, sleep, thermal, brightness, rfkill (`aether-powerd`, `src/power`)

Library `src/power/power.c` reads and writes sysfs under a root prefix (fixture-testable). Daemon `aether-powerd` = ASS service `powerd`.

**Battery/AC (P3.5).** `power_supply` class: status, capacity, energy (or charge x voltage), power draw, cycles, health = full/design. ETA minutes = remaining
energy / draw, `-1` when the draw is under 1 mW (no estimate rather than a division by noise). Charge thresholds
(`aether power thresholds BAT END [START]`, root) are only written where the platform exposes `charge_control_*_threshold`; otherwise "no thresholds on this platform".
**Lid and buttons.** powerd reads the lid switch (`SW_LID`) and `KEY_POWER`/`KEY_SLEEP` from input event devices that are *not* keyboards. Policy in
`/etc/aether/power.conf`: `lid_ac`, `lid_battery`, `lid_docked` (lid closed with an external display attached: default ignore), `power_button`, battery levels and
`critical_action`. Actions: ignore, lock, suspend, hibernate, poweroff. Invalid lines are ignored and reported; critical must be below low.
**Sleep (P3.6).** Suspend writes `mem` to `/sys/power/state` (`mem_sleep` optional). Before sleeping powerd locks the active session (runs `/bin/aether-lock` as that
user), then runs root-owned executables in `/etc/aether/power.d/pre`; after resume `post`. Sleep is queued by the IPC handler and run by the loop (the write returns only
after resume). After resume the AC state is re-read and the profile re-applied. A failed critical-battery hibernate falls back to power off.
Hibernate: `aether power sleep` explains whether it can work (swap *partition* >= half of RAM, `resume=` on the command line, no lockdown). Never observed working.
`aether power suspend-test [N] [SECS] --yes` (root): N cycles with an RTC wake alarm, compares device counts per class before/after, prints the kernel's `suspend_stats`.
**Thermal and profiles (P3.8).** Zones, hottest temperature (warning from 85 C, critical from 95 C, logged once per transition), throttle events, fan. Profiles
`power-saver|balanced|performance` set governor + energy-performance preference on every CPU, `no_turbo`, and `platform_profile` when present; powerd applies the AC or
battery profile on a power-source change (`auto_profile`); an explicit `aether power profile X` pauses that until powerd restarts. powerd does **not** throttle or power off for heat itself: the kernel's thermal governor does that.
**Brightness (P3.1).** The best backlight (raw > platform > firmware); `aether display brightness [N|+N|-N]`; never below raw 1.
**rfkill (P3.4).** `aether rfkill list|block|unblock wlan|bluetooth|wwan|all|rfkillN`; hardware-blocked switches are reported, not changed.
`/run/aether/power/state` (key=value) is published every 2 s for the desktop.
**Limits:** no per-application inhibitors, no idle-time suspend, no suspend-then-hibernate (the config key is parsed and ignored), thresholds only where the firmware offers them.
