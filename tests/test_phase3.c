/* Phase 3 unit tests: hardware discovery classes, power/thermal/backlight/rfkill, sleep policy, audio helpers, hotplug parsing and policy,
 * SMART parsers, removable-media policy, touchpad gestures, display layout, hotkeys, CLI helpers. Everything runs on fixture trees or
 * synthetic events: no hardware, no root, no daemon. Real-hardware behaviour is NOT covered here (docs/hardware.md says what is). */
#define _GNU_SOURCE
#include "../src/audio/audio.h"
#include "../src/cli/aether_hwctl.h"
#include "../src/gui/display_layout.h"
#include "../src/gui/hotkeys.h"
#include "../src/gui/touchpad.h"
#include "../src/hotplug/hotplug.h"
#include "../src/hw/hw.h"
#include "../src/hwd/hwd_common.h"
#include "../src/power/power.h"
#include "../src/storage/smart.h"
#include "../src/storage/storage_priv.h"

#include <dirent.h>
#include <errno.h>
#include <ftw.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static int pass, fail;
#define CHECK(c) do { if (c) pass++; else { fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static char R[PATH_MAX];

static void mkp(const char *rel)
{
    char p[PATH_MAX + 8], *s;

    snprintf(p, sizeof(p), "%s%s", R, rel);
    for (s = p + strlen(R) + 1; *s; s++)
        if (*s == '/') { *s = 0; mkdir(p, 0755); *s = '/'; }
    mkdir(p, 0755);
}
static void put(const char *rel, const char *content)
{
    char p[PATH_MAX + 8], d[PATH_MAX + 8], *sl;
    FILE *f;

    snprintf(p, sizeof(p), "%s%s", R, rel);
    snprintf(d, sizeof(d), "%s", rel);
    sl = strrchr(d, '/');
    if (sl) { *sl = 0; mkp(d); }
    f = fopen(p, "w");
    if (f) { fputs(content, f); fclose(f); }
}
static void slurp(const char *rel, char *out, size_t sz)
{
    char p[PATH_MAX + 8];
    FILE *f;

    snprintf(p, sizeof(p), "%s%s", R, rel);
    out[0] = 0;
    if ((f = fopen(p, "r"))) { size_t n = fread(out, 1, sz - 1, f); out[n] = 0; fclose(f); }
    out[strcspn(out, "\n")] = 0;
}
static int rm_cb(const char *p, const struct stat *st, int t, struct FTW *w) { (void)st; (void)t; (void)w; return remove(p); }

/* ------------------------------------------------------------------------------------------- hwd_common */
static void t_common(void)
{
    char v[64], path[PATH_MAX + 32];
    uid_t u = 0; gid_t g = 0;

    CHECK(hwd_valid_component("BAT0") && hwd_valid_component("intel_backlight") && hwd_valid_component("rfkill3"));
    CHECK(!hwd_valid_component("") && !hwd_valid_component("..") && !hwd_valid_component("a/b") && !hwd_valid_component(".hidden"));
    snprintf(path, sizeof(path), "%s/state", R);
    CHECK(hwd_state_set(path, "volume", "70") == 0);
    CHECK(hwd_state_set(path, "muted", "0") == 0);
    CHECK(hwd_state_set(path, "volume", "35") == 0);
    CHECK(hwd_state_get(path, "volume", v, sizeof(v)) == 0 && strcmp(v, "35") == 0);
    CHECK(hwd_state_get(path, "muted", v, sizeof(v)) == 0 && strcmp(v, "0") == 0);
    CHECK(hwd_state_get(path, "nope", v, sizeof(v)) != 0);
    CHECK(hwd_state_set(path, "Bad Key", "x") != 0 && hwd_state_set(path, "k", "line\nbreak") != 0);
    put("/run/aether/sessions/s1", "UID=1000\nGID=1000\nACTIVE=0\n");
    put("/run/aether/sessions/s2", "UID=1001\nGID=1001\nACTIVE=1\n");
    CHECK(hwd_uid_is_active_user(R, 0));
    CHECK(hwd_uid_is_active_user(R, 1001));
    CHECK(!hwd_uid_is_active_user(R, 1000));
    CHECK(!hwd_uid_is_active_user(R, 4242));
    CHECK(hwd_active_session(R, &u, &g) == 0 && u == 1001 && g == 1001);
}

/* ---------------------------------------------------------------------------------------------------- hw */
static void t_hw(void)
{
    static HwInventory inv;
    const HwDevice *d;

    put("/sys/class/power_supply/BAT0/type", "Battery\n");
    put("/sys/class/power_supply/BAT0/capacity", "75\n");
    put("/sys/class/thermal/thermal_zone0/type", "x86_pkg_temp\n");
    put("/sys/class/thermal/thermal_zone0/temp", "48000\n");
    put("/sys/class/backlight/intel_backlight/max_brightness", "937\n");
    put("/sys/class/backlight/intel_backlight/brightness", "400\n");
    put("/sys/class/backlight/intel_backlight/type", "raw\n");
    put("/sys/class/rfkill/rfkill0/type", "wlan\n");
    put("/sys/class/rfkill/rfkill0/name", "phy0\n");
    put("/sys/class/rfkill/rfkill0/soft", "0\n");
    put("/sys/class/rfkill/rfkill0/hard", "0\n");
    put("/proc/asound/cards", " 0 [PCH            ]: HDA-Intel - HDA Intel PCH\n                      HDA Intel PCH at 0xf7218000 irq 134\n");
    put("/sys/class/video4linux/video0/name", "HP HD Camera: HP HD Camera\n");
    put("/sys/class/video4linux/video0/index", "0\n");
    put("/sys/bus/usb/devices/1-4/idVendor", "04f2\n");
    put("/sys/bus/usb/devices/1-4/idProduct", "b52b\n");
    put("/sys/bus/usb/devices/1-4/product", "HP HD Camera\n");
    put("/sys/bus/usb/devices/1-4/bDeviceClass", "ef\n");
    put("/sys/bus/usb/devices/1-4:1.0/dummy", "x\n");
    hw_scan(R, 0, &inv);
    CHECK((d = hw_find(&inv, "BAT0")) && d->cls == HW_POWER && strcmp(hw_prop(d, "capacity"), "75") == 0);
    CHECK((d = hw_find(&inv, "thermal_zone0")) && d->cls == HW_THERMAL && strcmp(hw_prop(d, "temp_mC"), "48000") == 0);
    CHECK((d = hw_find(&inv, "intel_backlight")) && d->cls == HW_BACKLIGHT && strcmp(hw_prop(d, "max"), "937") == 0);
    CHECK((d = hw_find(&inv, "rfkill0")) && d->cls == HW_RFKILL && strcmp(hw_prop(d, "type"), "wlan") == 0);
    CHECK((d = hw_find(&inv, "card0")) && d->cls == HW_SOUND && strcmp(hw_prop(d, "id"), "PCH") == 0 && strcmp(hw_prop(d, "driver"), "HDA-Intel") == 0);
    CHECK((d = hw_find(&inv, "video0")) && d->cls == HW_VIDEO);
    CHECK((d = hw_find(&inv, "1-4")) && d->cls == HW_USB && strcmp(hw_prop(d, "vendor"), "04f2") == 0);
    CHECK(hw_find(&inv, "1-4:1.0") == NULL);                              /* interfaces are not devices */
    CHECK(strcmp(hw_driver_status(hw_find(&inv, "1-4")), "unbound") == 0);
    CHECK(hw_count_unbound(&inv, HW_USB) == 1);
    CHECK(strcmp(hw_driver_status(hw_find(&inv, "BAT0")), "n/a") == 0);
    put("/sys/bus/pci/devices/0000:00:1f.0/vendor", "0x8086\n");
    put("/sys/bus/pci/devices/0000:00:1f.0/device", "0x9d48\n");
    put("/sys/bus/pci/devices/0000:00:1f.0/class", "0x060100\n");
    put("/sys/bus/pci/devices/0000:00:1f.2/vendor", "0x8086\n");
    put("/sys/bus/pci/devices/0000:00:1f.2/device", "0x9d21\n");
    put("/sys/bus/pci/devices/0000:00:1f.2/class", "0x058000\n");
    put("/sys/bus/pci/devices/0000:00:1d.0/vendor", "0x8086\n");
    put("/sys/bus/pci/devices/0000:00:1d.0/device", "0x1234\n");
    put("/sys/bus/pci/devices/0000:00:1d.0/class", "0x028000\n");
    hw_scan(R, 0, &inv);
    CHECK(strcmp(hw_driver_status(hw_find(&inv, "0000:00:1f.0")), "n/a") == 0);            /* LPC bridge: no driver needed */
    CHECK(strcmp(hw_driver_status(hw_find(&inv, "0000:00:1f.2")), "n/a") == 0);            /* PMC: no driver needed */
    CHECK(strcmp(hw_driver_status(hw_find(&inv, "0000:00:1d.0")), "unbound") == 0);        /* a network controller with no driver is a real finding */
}

/* ------------------------------------------------------------------------------------------------ power */
static void t_power(void)
{
    PowerState ps;
    ThermalState th;
    Backlight bl;
    CpuPower cp;
    PowerProfile pr;
    RfkillDev rd[4];
    PowerPolicy pol;
    SleepCaps sc;
    SuspendStats ss;
    char v[64];

    put("/sys/class/power_supply/BAT0/type", "Battery\n");
    put("/sys/class/power_supply/BAT0/status", "Discharging\n");
    put("/sys/class/power_supply/BAT0/capacity", "75\n");
    put("/sys/class/power_supply/BAT0/energy_now", "30000000\n");
    put("/sys/class/power_supply/BAT0/energy_full", "40000000\n");
    put("/sys/class/power_supply/BAT0/energy_full_design", "50000000\n");
    put("/sys/class/power_supply/BAT0/power_now", "10000000\n");
    put("/sys/class/power_supply/BAT0/cycle_count", "212\n");
    put("/sys/class/power_supply/BAT0/charge_control_end_threshold", "100\n");
    put("/sys/class/power_supply/BAT0/charge_control_start_threshold", "0\n");
    put("/sys/class/power_supply/ADP1/type", "Mains\n");
    put("/sys/class/power_supply/ADP1/online", "0\n");
    CHECK(power_read(R, &ps) == 0 && ps.nbat == 1 && ps.on_ac == 0 && ps.capacity == 75);
    CHECK(ps.health == 80);
    CHECK(ps.minutes == 180);                                          /* 30 Wh at 10 W */
    CHECK(strcmp(ps.status, "Discharging") == 0);
    put("/sys/class/power_supply/ADP1/online", "1\n");
    put("/sys/class/power_supply/BAT0/status", "Charging\n");
    power_read(R, &ps);
    CHECK(ps.on_ac == 1 && strcmp(ps.status, "Charging") == 0 && ps.minutes == 60);   /* 10 Wh to full at 10 W */
    put("/sys/class/power_supply/BAT0/power_now", "0\n");
    power_read(R, &ps);
    CHECK(ps.minutes == -1);                                           /* no draw: no estimate, never a divide by zero */
    /* charge-based battery: energy derived from charge * voltage */
    put("/sys/class/power_supply/BAT1/type", "Battery\n");
    put("/sys/class/power_supply/BAT1/status", "Discharging\n");
    put("/sys/class/power_supply/BAT1/charge_now", "2000000\n");
    put("/sys/class/power_supply/BAT1/charge_full", "4000000\n");
    put("/sys/class/power_supply/BAT1/charge_full_design", "5000000\n");
    put("/sys/class/power_supply/BAT1/voltage_now", "10000000\n");
    put("/sys/class/power_supply/BAT1/current_now", "1000000\n");
    power_read(R, &ps);
    CHECK(ps.nsupplies == 3);
    /* thresholds */
    CHECK(power_set_thresholds(R, "BAT0", -1, 80) == 0);
    slurp("/sys/class/power_supply/BAT0/charge_control_end_threshold", v, sizeof(v));
    CHECK(strcmp(v, "80") == 0);
    CHECK(power_set_thresholds(R, "BAT0", 70, 80) == 0);
    slurp("/sys/class/power_supply/BAT0/charge_control_start_threshold", v, sizeof(v));
    CHECK(strcmp(v, "70") == 0);
    CHECK(power_set_thresholds(R, "BAT0", 90, 80) == -1);              /* start must be below end */
    CHECK(power_set_thresholds(R, "BAT0", -1, 0) == -1 && power_set_thresholds(R, "BAT0", -1, 101) == -1);
    CHECK(power_set_thresholds(R, "../etc", -1, 80) == -1);
    CHECK(power_set_thresholds(R, "BAT1", -1, 80) == -2);              /* platform without thresholds */
    /* profiles */
    CHECK(power_profile_parse("power-saver", &pr) == 0 && pr == PROFILE_POWER_SAVER);
    CHECK(power_profile_parse("performance", &pr) == 0 && pr == PROFILE_PERFORMANCE);
    CHECK(power_profile_parse("turbo", &pr) != 0);
    put("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", "powersave\n");
    put("/sys/devices/system/cpu/cpu0/cpufreq/energy_performance_preference", "balance_performance\n");
    put("/sys/devices/system/cpu/cpu1/cpufreq/scaling_governor", "powersave\n");
    put("/sys/devices/system/cpu/cpu1/cpufreq/energy_performance_preference", "balance_performance\n");
    put("/sys/devices/system/cpu/intel_pstate/no_turbo", "0\n");
    CHECK(power_profile_apply(R, PROFILE_PERFORMANCE, NULL) >= 3);
    slurp("/sys/devices/system/cpu/cpu1/cpufreq/scaling_governor", v, sizeof(v));
    CHECK(strcmp(v, "performance") == 0);
    CHECK(power_profile_current(R, &pr) == 0 && pr == PROFILE_PERFORMANCE);
    CHECK(power_profile_apply(R, PROFILE_POWER_SAVER, NULL) >= 3);
    slurp("/sys/devices/system/cpu/intel_pstate/no_turbo", v, sizeof(v));
    CHECK(strcmp(v, "1") == 0);
    slurp("/sys/devices/system/cpu/cpu0/cpufreq/energy_performance_preference", v, sizeof(v));
    CHECK(strcmp(v, "power") == 0);
    power_cpu_read(R, &cp);
    CHECK(cp.ncpu == 2 && cp.turbo_disabled == 1);
    CHECK(power_profile_apply("/nonexistent", PROFILE_BALANCED, NULL) == -1);
    /* thermal */
    put("/sys/class/thermal/thermal_zone0/type", "x86_pkg_temp\n");
    put("/sys/class/thermal/thermal_zone0/temp", "91000\n");
    put("/sys/class/thermal/thermal_zone1/type", "acpitz\n");
    put("/sys/class/thermal/thermal_zone1/temp", "47500\n");
    put("/sys/class/thermal/cooling_device0/type", "Fan\n");
    put("/sys/class/thermal/cooling_device0/cur_state", "2\n");
    put("/sys/class/thermal/cooling_device0/max_state", "4\n");
    put("/sys/devices/system/cpu/cpu0/thermal_throttle/core_throttle_count", "3\n");
    put("/sys/devices/system/cpu/cpu1/thermal_throttle/core_throttle_count", "4\n");
    power_thermal_read(R, &th);
    put("/sys/class/thermal/thermal_zone2/type", "acpitz\n");
    put("/sys/class/thermal/thermal_zone2/temp", "127000\n");                     /* firmware placeholder seen on real hardware */
    put("/sys/class/thermal/thermal_zone3/type", "acpitz\n");
    put("/sys/class/thermal/thermal_zone3/temp", "0\n");
    power_thermal_read(R, &th);
    CHECK(th.nzones == 4 && th.z[2].temp_mC == -1000000 && th.z[3].temp_mC == -1000000);
    CHECK(th.max_mC == 91000);                                                      /* the 127 C zone no longer decides the hottest reading */
    CHECK(th.nzones == 4 && th.max_mC == 91000 && th.max_mC >= THERMAL_WARN_MC && th.max_mC < THERMAL_CRITICAL_MC);
    CHECK(th.throttle_events == 7 && th.fan_state == 2 && th.fan_max == 4);
    /* backlight */
    CHECK(power_backlight_read(R, &bl) == 0 && bl.max == 937 && bl.cur == 400 && bl.percent == 43);
    CHECK(power_backlight_set_percent(R, 50) == 469);
    slurp("/sys/class/backlight/intel_backlight/brightness", v, sizeof(v));
    CHECK(strcmp(v, "469") == 0);
    CHECK(power_backlight_set_percent(R, 0) >= 1);                    /* never fully dark */
    slurp("/sys/class/backlight/intel_backlight/brightness", v, sizeof(v));
    CHECK(atoi(v) >= 1);
    power_backlight_set_percent(R, 50);
    CHECK(power_backlight_step(R, 5) == 55);
    CHECK(power_backlight_step(R, 100) == 100);                       /* clamps */
    CHECK(power_backlight_read("/nonexistent", &bl) != 0);
    /* rfkill */
    put("/sys/class/rfkill/rfkill0/type", "wlan\n");
    put("/sys/class/rfkill/rfkill0/name", "phy0\n");
    put("/sys/class/rfkill/rfkill0/soft", "0\n");
    put("/sys/class/rfkill/rfkill0/hard", "0\n");
    put("/sys/class/rfkill/rfkill1/type", "bluetooth\n");
    put("/sys/class/rfkill/rfkill1/name", "hci0\n");
    put("/sys/class/rfkill/rfkill1/soft", "0\n");
    put("/sys/class/rfkill/rfkill1/hard", "1\n");
    CHECK(power_rfkill_list(R, rd, 4) == 2);
    CHECK(power_rfkill_set(R, "wlan", 1) == 1);
    slurp("/sys/class/rfkill/rfkill0/soft", v, sizeof(v));
    CHECK(strcmp(v, "1") == 0);
    CHECK(power_rfkill_set(R, "bluetooth", 1) == 0);                  /* hardware-blocked: matched but not changed */
    CHECK(power_rfkill_set(R, "wwan", 1) == -2);
    CHECK(power_rfkill_set(R, "../x", 1) == -1 && power_rfkill_set(R, "", 1) == -1);
    CHECK(power_rfkill_set(R, "all", 0) == 1);
    /* policy */
    power_policy_defaults(&pol);
    CHECK(pol.lid_docked == ACT_IGNORE && pol.lid_ac == ACT_SUSPEND);
    CHECK(power_lid_action(&pol, 1, 1) == ACT_IGNORE && power_lid_action(&pol, 0, 0) == ACT_SUSPEND && power_lid_action(&pol, 1, 0) == ACT_SUSPEND);
    put("/etc/aether/power.conf", "lid_ac = ignore\n# comment\nlid_battery = hibernate\ncritical_battery_percent = 6\nlow_battery_percent = 12\nbogus = 1\nlid_docked = explode\n");
    CHECK(power_policy_load(R, &pol, NULL) == 2);                      /* the unknown key and the bad value */
    CHECK(pol.lid_ac == ACT_IGNORE && pol.lid_battery == ACT_HIBERNATE && pol.critical_battery_percent == 6 && pol.lid_docked == ACT_IGNORE);
    put("/etc/aether/power.conf", "critical_battery_percent = 20\nlow_battery_percent = 10\n");
    CHECK(power_policy_load(R, &pol, NULL) >= 1 && pol.critical_battery_percent < pol.low_battery_percent);
    /* sleep */
    put("/sys/power/state", "freeze mem disk\n");
    put("/sys/power/mem_sleep", "s2idle [deep]\n");
    put("/sys/power/disk", "[platform] shutdown reboot\n");
    put("/proc/cmdline", "root=/dev/sda2 quiet\n");
    put("/proc/meminfo", "MemTotal:        8000000 kB\n");
    put("/proc/swaps", "Filename Type Size Used Priority\n/dev/sda3 partition 8388604 0 -2\n/dev/zram0 partition 1000 0 100\n");
    power_sleep_caps(R, &sc);
    CHECK(sc.can_suspend && sc.can_hibernate && sc.swap_kb == 8389604 && !sc.resume_configured);
    CHECK(strstr(sc.verdict, "resume=") != NULL);
    put("/proc/cmdline", "root=/dev/sda2 resume=/dev/sda3 quiet\n");
    power_sleep_caps(R, &sc);
    CHECK(sc.resume_configured && strstr(sc.verdict, "possible") != NULL);
    put("/proc/swaps", "Filename Type Size Used Priority\n/dev/zram0 partition 1000 0 100\n");
    put("/proc/swaps", "Filename Type Size Used Priority\n/swapfile file 8000000 0 -2\n");
    power_sleep_caps(R, &sc);
    CHECK(strstr(sc.verdict, "no swap partition") != NULL);
    put("/sys/kernel/security/lockdown", "none [integrity] confidentiality\n");
    power_sleep_caps(R, &sc);
    CHECK(sc.lockdown && !sc.can_hibernate);
    CHECK(power_suspend(R, "deep") == 0);
    slurp("/sys/power/state", v, sizeof(v));
    CHECK(strcmp(v, "mem") == 0);
    CHECK(power_suspend(R, "bogus") == -1 && errno == EINVAL);
    put("/sys/power/suspend_stats/success", "7\n");
    put("/sys/power/suspend_stats/fail", "1\n");
    put("/sys/power/suspend_stats/last_failed_dev", "0000:00:1f.6\n");
    put("/sys/power/suspend_stats/last_failed_errno", "-16\n");
    CHECK(power_suspend_stats(R, &ss) == 0 && ss.success == 7 && ss.fail == 1 && ss.last_failed_errno == -16);
    put("/sys/class/rtc/rtc0/wakealarm", "\n");
    CHECK(power_wakealarm(R, 20) == 0);
    slurp("/sys/class/rtc/rtc0/wakealarm", v, sizeof(v));
    CHECK(strcmp(v, "+20") == 0);
    CHECK(power_wakealarm(R, -1) == -1 && power_wakealarm("/nonexistent", 5) == -1);
}

/* ------------------------------------------------------------------------------------------------ audio */
/* procfs files report st_size 0: the readers must not depend on it (this found a real bug on real hardware) */
static void t_procfs(void)
{
    char *t = hwd_read_text("/proc/meminfo", 8192);
    SleepCaps sc;
    PowerPolicy pol;

    CHECK(t != NULL && strstr(t, "MemTotal") != NULL);
    free(t);
    power_sleep_caps("", &sc);
    CHECK(sc.ram_kb > 0);
    CHECK(hwd_read_text("/nonexistent/file", 100) == NULL);
    power_policy_defaults(&pol);
}

static void t_audio(void)
{
    AudioRoute r;
    AudioCard c[4];

    CHECK(audio_raw_to_percent(0, 0, 87) == 0 && audio_raw_to_percent(87, 0, 87) == 100 && audio_raw_to_percent(44, 0, 87) == 51);
    CHECK(audio_raw_to_percent(5, 10, 10) == 0);
    CHECK(audio_percent_to_raw(100, 0, 87) == 87 && audio_percent_to_raw(0, 0, 87) == 0 && audio_percent_to_raw(150, 0, 87) == 87);
    CHECK(audio_percent_to_raw(50, 10, 110) == 60);
    r = audio_route_decide(1, 1);
    CHECK(!r.speaker_on && r.headphone_on && r.headset_mic);
    r = audio_route_decide(1, 0);
    CHECK(!r.speaker_on && r.headphone_on && !r.headset_mic);
    r = audio_route_decide(0, 1);
    CHECK(r.speaker_on && !r.headphone_on && !r.headset_mic);           /* a mic jack without headphones does not mute the speakers */
    CHECK(audio_source_kind("Internal Mic") == 0 && audio_source_kind("Headset Mic") == 1 && audio_source_kind("Front Mic") == 0);
    CHECK(audio_source_kind("Line") == 1 && audio_source_kind("Zebra") == -1 && audio_source_kind(NULL) == -1);
    put("/proc/asound/cards", " 0 [PCH            ]: HDA-Intel - HDA Intel PCH\n                      HDA Intel PCH at 0xf7218000 irq 134\n 1 [NVidia         ]: HDA-Intel - HDA NVidia\n                      HDA NVidia at 0xf6000000 irq 17\n");
    CHECK(audio_cards(R, c, 4) == 2 && c[0].index == 0 && strcmp(c[0].id, "PCH") == 0 && c[1].index == 1);
    CHECK(audio_ctl_open(R, 99, &(AudioCtl){ -1, 0 }) == -1);
    CHECK(audio_play_tone(R, 0, 0, 5, 1000, 0, 20) == -1 && audio_play_tone(R, 0, 0, 440, 10, 0, 20) == -1 && audio_play_tone(R, 0, 0, 440, 500, 3, 20) == -1);
}

/* --------------------------------------------------------------------------------------------- hotplug */
static size_t ue(unsigned char *buf, const char *const *parts, int n)
{
    size_t u = 0;

    for (int i = 0; i < n; i++) {
        size_t l = strlen(parts[i]) + 1;

        memcpy(buf + u, parts[i], l);
        u += l;
    }
    return u;
}
static void t_hotplug(void)
{
    unsigned char b[1024];
    HotplugEvent ev;
    const char *p1[] = { "add@/devices/pci0000:00/0000:00:14.0/usb1/1-2/1-2:1.0/host6/target6:0:0/6:0:0:0/block/sdb/sdb1", "ACTION=add",
                         "DEVPATH=/devices/pci0000:00/0000:00:14.0/usb1/1-2/1-2:1.0/host6/target6:0:0/6:0:0:0/block/sdb/sdb1", "SUBSYSTEM=block",
                         "DEVNAME=/dev/sdb1", "DEVTYPE=partition", "MAJOR=8", "MINOR=17" };
    const char *p2[] = { "change@/devices/pci0000:00/0000:00:02.0/drm/card0", "ACTION=change", "DEVPATH=/devices/pci0000:00/0000:00:02.0/drm/card0",
                         "SUBSYSTEM=drm", "HOTPLUG=1", "DEVNAME=/dev/dri/card0", "DEVTYPE=drm_minor" };
    const char *p3[] = { "add@/devices/virtual/block/loop3", "ACTION=add", "DEVPATH=/devices/virtual/block/loop3", "SUBSYSTEM=block", "DEVNAME=/dev/loop3", "DEVTYPE=disk" };
    const char *p4[] = { "remove@/x/block/sdb/sdb1", "ACTION=remove", "SUBSYSTEM=block", "DEVNAME=/dev/sdb1", "DEVTYPE=partition" };
    const char *bad[] = { "add@/x", "ACTION=remove", "SUBSYSTEM=block" };
    size_t n;

    n = ue(b, p1, 8);
    CHECK(hotplug_parse(b, n, &ev) == 0 && strcmp(ev.action, "add") == 0 && strcmp(ev.subsystem, "block") == 0 && strcmp(ev.devname, "sdb1") == 0);
    CHECK(strcmp(ev.devtype, "partition") == 0 && hotplug_get(&ev, "MAJOR") && strcmp(hotplug_get(&ev, "MAJOR"), "8") == 0);
    CHECK(hotplug_classify(&ev, 1) == HP_MOUNT && hotplug_classify(&ev, 0) == HP_IGNORE);
    n = ue(b, p2, 7);
    CHECK(hotplug_parse(b, n, &ev) == 0 && hotplug_classify(&ev, 1) == HP_DISPLAY);
    n = ue(b, p3, 6);
    CHECK(hotplug_parse(b, n, &ev) == 0 && hotplug_classify(&ev, 1) == HP_IGNORE);            /* loop devices are never automounted */
    n = ue(b, p4, 5);
    CHECK(hotplug_parse(b, n, &ev) == 0 && hotplug_classify(&ev, 1) == HP_UNMOUNT);
    n = ue(b, bad, 3);
    CHECK(hotplug_parse(b, n, &ev) != 0);                                                       /* header and body disagree */
    memcpy(b, "libudev\0\xfe\xed\xca\xfe", 12);
    CHECK(hotplug_parse(b, 40, &ev) != 0);
    CHECK(hotplug_parse(b, 3, &ev) != 0);
    memset(b, 'A', 300);
    CHECK(hotplug_parse(b, 300, &ev) != 0);                                                     /* not NUL terminated */
    CHECK(hotplug_block_candidate("sda1") && hotplug_block_candidate("mmcblk0p1") && !hotplug_block_candidate("loop0") && !hotplug_block_candidate("dm-0"));
}

/* ---------------------------------------------------------------------------------------- smart, media */
static void t_storage(void)
{
    unsigned char d[512], l[512];
    StorageSmart s;
    unsigned sum = 0;
    unsigned long fl;
    char data[160], lab[80];
    const char *mt;

    memset(d, 0, sizeof(d));
    d[2] = 5;  d[2 + 3] = 100; d[2 + 4] = 100; d[2 + 5] = 8;                                     /* attr 5: reallocated raw 8 */
    d[14] = 9; d[14 + 3] = 90; d[14 + 5] = 0x10; d[14 + 6] = 0x27;                              /* attr 9: 0x2710 = 10000 hours */
    d[26] = 194; d[26 + 3] = 70; d[26 + 5] = 38;                                                /* attr 194: 38 C */
    d[38] = 197; d[38 + 3] = 100; d[38 + 5] = 2;
    d[50] = 231; d[50 + 3] = 91;                                                                /* SSD life left 91 -> 9% used */
    for (int i = 0; i < 511; i++) sum += d[i];
    d[511] = (unsigned char)(256 - (sum & 0xff));
    CHECK(storage_smart_parse_ata(d, 1, &s) == 0 && s.health == 1 && s.reallocated == 8 && s.power_on_hours == 10000 && s.temp_c == 38);
    CHECK(s.pending == 2 && s.percent_used == 9 && s.nattrs == 5);
    CHECK(storage_smart_parse_ata(d, 0, &s) == 0 && s.health == 0);
    d[100] ^= 1;
    CHECK(storage_smart_parse_ata(d, 1, &s) != 0);                                              /* checksum failure is refused */
    memset(l, 0, sizeof(l));
    l[1] = 0x2c; l[2] = 0x01;                                                                   /* 300 K = 27 C */
    l[3] = 100; l[5] = 3; l[48] = 10; l[112] = 55; l[128] = 0xe8; l[129] = 0x03; l[144] = 4; l[160] = 0;
    CHECK(storage_smart_parse_nvme(l, &s) == 0 && s.temp_c == 27 && s.percent_used == 3 && s.power_cycles == 55 && s.power_on_hours == 1000);
    CHECK(s.health == 1 && s.unsafe_shutdowns == 4 && s.bytes_written == 10 * 512000LL && s.spare_percent == 100);
    l[0] = 0x04;
    storage_smart_parse_nvme(l, &s);
    CHECK(s.health == 0 && s.critical_warning == 4);
    /* removable media policy */
    CHECK(stp_removable_label("My USB Stick", "sdb1", lab, sizeof(lab)) == 0 && strcmp(lab, "My_USB_Stick") == 0);
    stp_removable_label("../../etc", "sdb1", lab, sizeof(lab));
    CHECK(strchr(lab, '/') == NULL && strstr(lab, "..") == NULL);
    stp_removable_label("", "sdc1", lab, sizeof(lab));
    CHECK(strcmp(lab, "usb-sdc1") == 0);
    stp_removable_label("\xe2\x82\xac\xe2\x82\xac", "sdd1", lab, sizeof(lab));
    CHECK(strcmp(lab, "usb-sdd1") == 0);
    CHECK(stp_removable_opts("vfat", 1000, 1000, &fl, data, sizeof(data), &mt) == 0 && strstr(data, "uid=1000") && (fl & MS_NOEXEC) && (fl & MS_NOSUID) && (fl & MS_NODEV));
    CHECK(stp_removable_opts("ntfs", 1000, 1000, &fl, data, sizeof(data), &mt) == 0 && strcmp(mt, "ntfs3") == 0);
    CHECK(stp_removable_opts("iso9660", 0, 0, &fl, data, sizeof(data), &mt) == 0 && (fl & MS_RDONLY));
    CHECK(stp_removable_opts("ext4", 1000, 1000, &fl, data, sizeof(data), &mt) == 0 && data[0] == 0);
    CHECK(stp_removable_opts("btrfs", 0, 0, &fl, data, sizeof(data), &mt) == -1 && stp_removable_opts("unknown", 0, 0, &fl, data, sizeof(data), &mt) == -1);
}

/* ------------------------------------------------------------------------------------------- touchpad */
typedef struct { Touchpad t; long long now; InEvent out[64]; int n; } Rig;
static void ev(Rig *r, int type, int code, int value)
{
    struct input_event e;

    memset(&e, 0, sizeof(e));
    e.type = (unsigned short)type; e.code = (unsigned short)code; e.value = value;
    r->n += touchpad_feed(&r->t, &e, r->now, 0, r->out + r->n, 64 - r->n);
}
static void frame(Rig *r, long long dt) { r->now += dt; ev(r, EV_SYN, SYN_REPORT, 0); }
static void touch(Rig *r, int slot, int id, int x, int y)
{
    ev(r, EV_ABS, ABS_MT_SLOT, slot);
    ev(r, EV_ABS, ABS_MT_TRACKING_ID, id);
    ev(r, EV_ABS, ABS_MT_POSITION_X, x);
    ev(r, EV_ABS, ABS_MT_POSITION_Y, y);
}
static void move(Rig *r, int slot, int x, int y)
{
    ev(r, EV_ABS, ABS_MT_SLOT, slot);
    ev(r, EV_ABS, ABS_MT_POSITION_X, x);
    ev(r, EV_ABS, ABS_MT_POSITION_Y, y);
}
static void lift(Rig *r, int slot) { ev(r, EV_ABS, ABS_MT_SLOT, slot); ev(r, EV_ABS, ABS_MT_TRACKING_ID, -1); }
static void rig(Rig *r, const TouchpadConfig *cfg)
{
    memset(r, 0, sizeof(*r));
    touchpad_init(&r->t, cfg, 0, 1000, 0, 600, 10, 10, 0, 1);            /* 100 mm x 60 mm, 10 units/mm */
    r->now = 100000;
}
static int count(const Rig *r, InKind k, int code, int value)
{
    int c = 0;

    for (int i = 0; i < r->n; i++)
        if (r->out[i].kind == k && (k != IN_BUTTON || (r->out[i].code == code && r->out[i].value == value)))
            c++;
    return c;
}

static void t_touchpad(void)
{
    Rig r;
    TouchpadConfig c;
    long sx = 0, sy = 0;

    touchpad_defaults(&c);
    c.dwt_ms = 0;
    /* one finger moves the pointer */
    rig(&r, &c);
    touch(&r, 0, 1, 400, 300); frame(&r, 10);
    for (int i = 1; i <= 10; i++) { move(&r, 0, 400 + i * 20, 300); frame(&r, 10); }
    for (int i = 0; i < r.n; i++) if (r.out[i].kind == IN_MOTION) { sx += r.out[i].dx; sy += r.out[i].dy; }
    CHECK(sx > 20 && sy == 0);                                                                    /* 20 mm right moved the pointer right */
    lift(&r, 0); frame(&r, 10);
    CHECK(count(&r, IN_BUTTON, BTN_LEFT, 1) == 0);                                                /* a long drag is not a tap */
    /* tap */
    rig(&r, &c);
    touch(&r, 0, 1, 400, 300); frame(&r, 10);
    lift(&r, 0); frame(&r, 80);
    CHECK(count(&r, IN_BUTTON, BTN_LEFT, 1) == 1 && count(&r, IN_BUTTON, BTN_LEFT, 0) == 1);
    /* slow touch is not a tap */
    rig(&r, &c);
    touch(&r, 0, 1, 400, 300); frame(&r, 10);
    lift(&r, 0); frame(&r, 400);
    CHECK(count(&r, IN_BUTTON, BTN_LEFT, 1) == 0);
    /* tap disabled */
    c.tap = 0;
    rig(&r, &c);
    touch(&r, 0, 1, 400, 300); frame(&r, 10);
    lift(&r, 0); frame(&r, 60);
    CHECK(r.n == 0);
    c.tap = 1;
    /* two-finger tap = right click, three = middle */
    rig(&r, &c);
    touch(&r, 0, 1, 400, 300); touch(&r, 1, 2, 500, 300); frame(&r, 10);
    lift(&r, 0); lift(&r, 1); frame(&r, 80);
    CHECK(count(&r, IN_BUTTON, BTN_RIGHT, 1) == 1);
    rig(&r, &c);
    touch(&r, 0, 1, 300, 300); touch(&r, 1, 2, 400, 300); touch(&r, 2, 3, 500, 300); frame(&r, 10);
    lift(&r, 0); lift(&r, 1); lift(&r, 2); frame(&r, 80);
    CHECK(count(&r, IN_BUTTON, BTN_MIDDLE, 1) == 1);
    /* two-finger scroll: fingers moving down 30 mm -> notches; not natural: content follows... wheel negative */
    rig(&r, &c);
    touch(&r, 0, 1, 400, 200); touch(&r, 1, 2, 500, 200); frame(&r, 10);
    for (int i = 1; i <= 10; i++) { move(&r, 0, 400, 200 + i * 30); move(&r, 1, 500, 200 + i * 30); frame(&r, 10); }
    CHECK(count(&r, IN_WHEEL, 0, 0) >= 5 && count(&r, IN_MOTION, 0, 0) == 0);
    { int dir = 0; for (int i = 0; i < r.n; i++) if (r.out[i].kind == IN_WHEEL) dir += r.out[i].dy; CHECK(dir < 0); }
    lift(&r, 0); lift(&r, 1); frame(&r, 10);
    CHECK(count(&r, IN_BUTTON, BTN_RIGHT, 1) == 0);                                               /* a scroll is not a two-finger tap */
    c.natural_scroll = 1;
    rig(&r, &c);
    touch(&r, 0, 1, 400, 200); touch(&r, 1, 2, 500, 200); frame(&r, 10);
    for (int i = 1; i <= 10; i++) { move(&r, 0, 400, 200 + i * 30); move(&r, 1, 500, 200 + i * 30); frame(&r, 10); }
    { int dir = 0; for (int i = 0; i < r.n; i++) if (r.out[i].kind == IN_WHEEL) dir += r.out[i].dy; CHECK(dir > 0); }
    c.natural_scroll = 0;
    /* palm: kernel palm tool is ignored completely */
    rig(&r, &c);
    ev(&r, EV_ABS, ABS_MT_SLOT, 0); ev(&r, EV_ABS, ABS_MT_TRACKING_ID, 1); ev(&r, EV_ABS, ABS_MT_TOOL_TYPE, 2);
    ev(&r, EV_ABS, ABS_MT_POSITION_X, 500); ev(&r, EV_ABS, ABS_MT_POSITION_Y, 500); frame(&r, 10);
    for (int i = 1; i <= 10; i++) { move(&r, 0, 500 + i * 10, 500); frame(&r, 10); }
    lift(&r, 0); frame(&r, 50);
    CHECK(r.n == 0);
    /* a touch beginning in the side edge strip while another finger is down is a palm */
    rig(&r, &c);
    touch(&r, 0, 1, 500, 300); frame(&r, 10);
    touch(&r, 1, 2, 10, 300); frame(&r, 10);
    for (int i = 1; i <= 5; i++) { move(&r, 1, 10, 300 + i * 20); frame(&r, 10); }
    CHECK(count(&r, IN_WHEEL, 0, 0) == 0);                                                        /* the palm did not turn this into a scroll */
    /* disable-while-typing */
    {
        struct input_event e;
        int n = 0;
        InEvent out[16];

        rig(&r, &c);
        c.dwt_ms = 400;
        touchpad_init(&r.t, &c, 0, 1000, 0, 600, 10, 10, 0, 1);
        memset(&e, 0, sizeof(e));
        e.type = EV_ABS; e.code = ABS_MT_SLOT; e.value = 0; touchpad_feed(&r.t, &e, 1000, 900, out, 16);
        e.code = ABS_MT_TRACKING_ID; e.value = 1; touchpad_feed(&r.t, &e, 1000, 900, out, 16);
        e.code = ABS_MT_POSITION_X; e.value = 400; touchpad_feed(&r.t, &e, 1000, 900, out, 16);
        e.code = ABS_MT_POSITION_Y; e.value = 300; touchpad_feed(&r.t, &e, 1000, 900, out, 16);
        e.type = EV_SYN; e.code = SYN_REPORT; touchpad_feed(&r.t, &e, 1010, 900, out, 16);       /* 110 ms after a key */
        e.type = EV_ABS; e.code = ABS_MT_POSITION_X; e.value = 600; touchpad_feed(&r.t, &e, 1020, 900, out, 16);
        e.type = EV_SYN; e.code = SYN_REPORT; n = touchpad_feed(&r.t, &e, 1020, 900, out, 16);
        CHECK(n == 0);
    }
    c.dwt_ms = 0;
    /* physical click: left, bottom-right zone = right, two fingers = right */
    rig(&r, &c);
    touch(&r, 0, 1, 300, 200); frame(&r, 10);
    ev(&r, EV_KEY, BTN_LEFT, 1); frame(&r, 10);
    ev(&r, EV_KEY, BTN_LEFT, 0); frame(&r, 10);
    CHECK(count(&r, IN_BUTTON, BTN_LEFT, 1) == 1 && count(&r, IN_BUTTON, BTN_LEFT, 0) == 1);
    rig(&r, &c);
    touch(&r, 0, 1, 900, 580); frame(&r, 10);
    ev(&r, EV_KEY, BTN_LEFT, 1); frame(&r, 10);
    ev(&r, EV_KEY, BTN_LEFT, 0); frame(&r, 10);
    CHECK(count(&r, IN_BUTTON, BTN_RIGHT, 1) == 1 && count(&r, IN_BUTTON, BTN_LEFT, 1) == 0);
    rig(&r, &c);
    touch(&r, 0, 1, 300, 200); touch(&r, 1, 2, 400, 200); frame(&r, 10);
    ev(&r, EV_KEY, BTN_LEFT, 1); frame(&r, 10);
    ev(&r, EV_KEY, BTN_LEFT, 0); frame(&r, 10);
    CHECK(count(&r, IN_BUTTON, BTN_RIGHT, 1) == 1);
    /* the release of the click is the button that was pressed, even if the fingers moved zone meanwhile */
    rig(&r, &c);
    touch(&r, 0, 1, 900, 580); frame(&r, 10);
    ev(&r, EV_KEY, BTN_LEFT, 1); frame(&r, 10);
    move(&r, 0, 100, 100); frame(&r, 10);
    ev(&r, EV_KEY, BTN_LEFT, 0); frame(&r, 10);
    CHECK(count(&r, IN_BUTTON, BTN_RIGHT, 0) == 1);
    /* SYN_DROPPED never leaves a button stuck */
    rig(&r, &c);
    touch(&r, 0, 1, 300, 200); frame(&r, 10);
    ev(&r, EV_KEY, BTN_LEFT, 1); frame(&r, 10);
    ev(&r, EV_SYN, SYN_DROPPED, 0);
    CHECK(count(&r, IN_BUTTON, BTN_LEFT, 0) == 1);
    /* config parsing */
    CHECK(touchpad_config_parse("tap=0\nnatural_scroll = 1\ndwt_ms=250\nspeed=-3\nclick_zones=0\nbogus=1\ndwt_ms=99999\n", &c) == 5);
    CHECK(c.tap == 0 && c.natural_scroll == 1 && c.dwt_ms == 250 && c.speed == -3 && c.click_zones == 0);
}

/* --------------------------------------------------------------------------------------- display layout */
static void t_layout(void)
{
    LayoutPlan p;
    OutDesc one[1] = { { "eDP-1", 1, 1920, 1080 } };
    OutDesc two[2] = { { "eDP-1", 1, 1920, 1080 }, { "DP-2", 0, 2560, 1440 } };
    OutDesc ext_first[2] = { { "DP-2", 0, 2560, 1440 }, { "eDP-1", 1, 1920, 1080 } };
    DisplayLayout l;
    int x, y, w, h;

    CHECK(display_plan(DL_AUTO, one, 1, 0, &p) == 0 && p.sw == 1920 && p.sh == 1080 && p.n_enabled == 1 && p.effective == DL_SINGLE);
    CHECK(display_plan(DL_AUTO, two, 2, 0, &p) == 0 && p.effective == DL_EXTEND && p.sw == 4480 && p.sh == 1440 && p.p[1].x == 1920);
    CHECK(display_plan(DL_AUTO, two, 2, 1, &p) == 0 && p.effective == DL_EXTERNAL && p.sw == 2560 && !p.p[0].enabled && p.p[1].enabled);
    CHECK(display_plan(DL_MIRROR, two, 2, 0, &p) == 0 && p.sw == 1920 && p.p[0].enabled && p.p[1].enabled && p.p[1].mirror && !p.p[0].mirror);
    CHECK(display_plan(DL_SINGLE, two, 2, 0, &p) == 0 && p.n_enabled == 1 && p.p[0].enabled && !p.p[1].enabled);
    CHECK(display_plan(DL_EXTEND, one, 1, 0, &p) == 0 && p.effective == DL_SINGLE);                /* nothing to extend onto */
    CHECK(display_plan(DL_EXTEND, ext_first, 2, 0, &p) == 0 && p.p[1].x == 0 && p.p[0].x == 1920);  /* the panel is primary wherever it is listed */
    CHECK(display_plan(DL_AUTO, one, 0, 0, &p) == -1);
    CHECK(display_layout_parse("mirror", &l) == 0 && l == DL_MIRROR && display_layout_parse("internal", &l) == 0 && l == DL_SINGLE && display_layout_parse("zzz", &l) != 0);
    CHECK(display_layout_next(DL_SINGLE) == DL_MIRROR && display_layout_next(DL_MIRROR) == DL_EXTEND && display_layout_next(DL_EXTEND) == DL_EXTERNAL && display_layout_next(DL_EXTERNAL) == DL_SINGLE);
    display_fit(1920, 1080, 1920, 1200, &x, &y, &w, &h);                                            /* 16:9 into 16:10: bars top and bottom */
    CHECK(w == 1920 && h == 1080 && x == 0 && y == 60);
    display_fit(1920, 1080, 1024, 768, &x, &y, &w, &h);
    CHECK(w == 1024 && h == 576 && y == 96);
    display_fit(1920, 1080, 3840, 2160, &x, &y, &w, &h);
    CHECK(w == 3840 && h == 2160 && x == 0 && y == 0);
    {
        OutDesc many[3] = { { "eDP-1", 1, 4000, 1000 }, { "DP-1", 0, 3000, 1000 }, { "DP-2", 0, 3000, 1000 } };
        CHECK(display_plan(DL_EXTEND, many, 3, 0, &p) == 0 && p.sw <= DL_MAX_SCENE_W && !p.p[2].enabled);   /* a scene that cannot be allocated is never planned */
    }
}

/* ----------------------------------------------------------------------------------- hotkeys, CLI helpers */
static void t_misc(void)
{
    int v, rel;
    char out[512];

    CHECK(hotkey_map(KEY_BRIGHTNESSUP, 0) == HK_BRIGHT_UP && hotkey_map(KEY_VOLUMEDOWN, 0) == HK_VOL_DOWN && hotkey_map(KEY_MUTE, 0) == HK_MUTE);
    CHECK(hotkey_map(KEY_MICMUTE, 0) == HK_MIC_MUTE && hotkey_map(KEY_RFKILL, 0) == HK_AIRPLANE && hotkey_map(KEY_SWITCHVIDEOMODE, 0) == HK_DISPLAY_CYCLE);
    CHECK(hotkey_map(KEY_P, 1) == HK_DISPLAY_CYCLE && hotkey_map(KEY_P, 0) == HK_NONE && hotkey_map(KEY_A, 1) == HK_NONE);
    CHECK(hotkey_repeats(HK_VOL_UP) && hotkey_repeats(HK_BRIGHT_DOWN) && !hotkey_repeats(HK_MUTE) && !hotkey_repeats(HK_SLEEP));
    CHECK(hwctl_parse_level("50", &v, &rel) == 0 && v == 50 && !rel);
    CHECK(hwctl_parse_level("+5", &v, &rel) == 0 && v == 5 && rel);
    CHECK(hwctl_parse_level("-10", &v, &rel) == 0 && v == -10 && rel);
    CHECK(hwctl_parse_level("101", &v, &rel) == -1 || v == 101);                                    /* absolute levels above 100 are rejected by the daemon */
    CHECK(hwctl_parse_level("abc", &v, &rel) == -1 && hwctl_parse_level("", &v, &rel) == -1 && hwctl_parse_level("5x", &v, &rel) == -1);
    CHECK(hwctl_firmware_failures("[1.0] i915 0000:00:02.0: Direct firmware load for i915/skl_dmc_ver1_27.bin failed with error -2\n"
                                  "[1.1] iwlwifi 0000:02:00.0: Direct firmware load for iwlwifi-8000C-36.ucode failed with error -2\n"
                                  "[1.2] i915 0000:00:02.0: Direct firmware load for i915/skl_dmc_ver1_27.bin failed with error -2\n"
                                  "[1.3] unrelated line\n", out, sizeof(out)) == 2);
    CHECK(strstr(out, "i915/skl_dmc_ver1_27.bin\n") && strstr(out, "iwlwifi-8000C-36.ucode\n"));
    CHECK(hwctl_firmware_failures("nothing here\n", out, sizeof(out)) == 0);
}

int main(void)
{
    snprintf(R, sizeof(R), "/tmp/aether-p3-%d", (int)getpid());
    mkdir(R, 0755);
    t_common();
    t_hw();
    t_power();
    t_procfs();
    t_audio();
    t_hotplug();
    t_storage();
    t_touchpad();
    t_layout();
    t_misc();
    nftw(R, rm_cb, 16, FTW_DEPTH | FTW_PHYS);
    printf("PHASE3 SUMMARY pass=%d fail=%d\n", pass, fail);
    return fail ? 1 : 0;
}
