/*
 * power - Aether power, thermal, backlight, rfkill and sleep control (Phase 3: P3.1 brightness, P3.4 rfkill, P3.5 power,
 * P3.6 suspend/hibernate, P3.8 thermal and power profiles). docs/power.md.
 *
 * A thin, validated layer over what the Linux kernel already exposes in sysfs: ACPI battery/AC (power_supply class),
 * intel_pstate / cpufreq, thermal zones, backlight and rfkill classes and /sys/power. Every function takes a `root`
 * prefix ("" = the real system) so the unit tests run against fixture trees. Writes only ever target a path whose
 * final component was validated and which already exists under the expected class directory.
 */
#ifndef AETHER_POWER_H
#define AETHER_POWER_H

#include <stdio.h>

#define POWER_MAX_SUPPLIES 8
#define POWER_MAX_ZONES    24
#define POWER_MAX_RFKILL   12

/* ------------------------------------------------------------ battery and AC (P3.5) */
typedef struct {
    char      name[32];                 /* BAT0, AC, ADP1 */
    char      type[16];                 /* Battery, Mains, USB */
    char      status[20];               /* Charging, Discharging, Full, Not charging, Unknown ("" for mains) */
    int       online;                   /* mains: 1/0, -1 unknown */
    int       capacity;                 /* percent, -1 unknown */
    long long energy_now, energy_full, energy_design;   /* uWh (charge_* in uAh are converted via voltage when needed), -1 unknown */
    long long power_now;                /* uW, -1 unknown */
    int       cycles;                   /* -1 unknown */
    int       thr_start, thr_end;       /* charge thresholds in percent, -1 when the platform has none */
} PowerSupply;

typedef struct {
    int  nsupplies;
    PowerSupply s[POWER_MAX_SUPPLIES];
    int  on_ac;                         /* 1 if any mains supply is online, 0 if none, -1 no mains supply known */
    int  nbat;
    int  capacity;                      /* mean of batteries that report one, -1 unknown */
    int  minutes;                       /* estimated minutes to empty (discharging) or full (charging); -1 unknown */
    int  health;                        /* full/design in percent over all batteries, -1 unknown */
    char status[20];                    /* aggregate: Charging / Discharging / Full / Not charging / Unknown / No battery */
} PowerState;

int  power_read(const char *root, PowerState *st);
/* Pure helper: minutes to empty/full from energy and power; -1 when it cannot be known (power ~ 0 or missing). */
int  power_eta_minutes(const PowerSupply *b);
/* Set charge thresholds on a battery (P3.5, "if supported"). end must be 1..100, start 0..end-1 (-1 = leave start).
 * Returns 0, -1 invalid argument (errno EINVAL), -2 not supported by this platform, -3 write failed. */
int  power_set_thresholds(const char *root, const char *battery, int start, int end);

/* ---------------------------------------------------- profiles, governor, thermal (P3.8) */
typedef enum { PROFILE_POWER_SAVER = 0, PROFILE_BALANCED, PROFILE_PERFORMANCE, PROFILE_COUNT } PowerProfile;
const char *power_profile_name(PowerProfile p);
int         power_profile_parse(const char *s, PowerProfile *p);      /* also "power-saver"/"powersave"/"performance"/"balanced" */

typedef struct {
    char governor[24];                  /* cpu0 scaling_governor, "" if no cpufreq */
    char epp[32];                       /* energy_performance_preference of cpu0, "" if absent */
    char driver[24];                    /* intel_pstate, acpi-cpufreq, ... */
    int  turbo_disabled;                /* intel_pstate no_turbo, -1 unknown */
    char platform_profile[24];          /* /sys/firmware/acpi/platform_profile, "" if absent */
    long long cur_khz, min_khz, max_khz;/* cpu0, -1 unknown */
    int  ncpu;
} CpuPower;
int  power_cpu_read(const char *root, CpuPower *c);
/* Apply a profile: governor + EPP on every CPU, turbo, platform_profile when present. Returns the number of
 * individual settings written (>= 1), or -1 when nothing could be changed. `detail` (may be NULL) receives one line per setting. */
int  power_profile_apply(const char *root, PowerProfile p, FILE *detail);
/* Best guess of the profile that is in effect (from platform_profile, else EPP/governor); returns 0 and sets *p, or -1. */
int  power_profile_current(const char *root, PowerProfile *p);

typedef struct { char name[32]; char type[32]; int temp_mC; } ThermalZone;   /* temp_mC -1000000 = unreadable or not a real reading */
typedef struct {
    int         nzones;
    ThermalZone z[POWER_MAX_ZONES];
    int         max_mC;                 /* hottest readable zone, -1000000 if none */
    long long   throttle_events;        /* sum of core_throttle_count over CPUs, -1 unknown */
    int         fan_state, fan_max;     /* first "Fan" cooling device, -1 unknown */
} ThermalState;
int  power_thermal_read(const char *root, ThermalState *t);
#define THERMAL_VALID_MIN_MC 0          /* readings at or below / at or above these are firmware placeholders, not temperatures */
#define THERMAL_VALID_MAX_MC 125000
#define THERMAL_WARN_MC     85000       /* warn from 85 C: well below the usual 100 C Skylake trip */
#define THERMAL_CRITICAL_MC 95000

/* --------------------------------------------------------------- backlight (P3.1) */
typedef struct { char name[32]; char type[16]; long long cur, max; int percent; } Backlight;
/* Pick the best backlight (firmware < platform < raw is the kernel's own preference order; we choose
 * raw > platform > firmware, i.e. the one whose range is finest). 0 found, -1 none. */
int  power_backlight_read(const char *root, Backlight *b);
/* Set an absolute percent 1..100 (never 0: a black panel is indistinguishable from a hang). Returns the raw value written, or -1. */
long long power_backlight_set_percent(const char *root, int percent);
/* Relative step in percent points (negative = darker); returns the new percent or -1. */
int  power_backlight_step(const char *root, int delta);

/* -------------------------------------------------------------------- rfkill (P3.4) */
typedef struct { char id[16]; char name[48]; char type[16]; int soft, hard; } RfkillDev;   /* soft/hard: 1 = blocked */
int  power_rfkill_list(const char *root, RfkillDev *out, int max);
/* Block/unblock every switch of `type` ("wlan", "bluetooth", "wwan", "all") or one switch by id ("rfkill0").
 * Hardware-blocked switches cannot be changed and are reported. Returns the number changed, -1 invalid, -2 nothing matched. */
int  power_rfkill_set(const char *root, const char *selector, int block);

/* ------------------------------------------------ lid, buttons and sleep policy (P3.5/P3.6) */
typedef enum { ACT_IGNORE = 0, ACT_LOCK, ACT_SUSPEND, ACT_HIBERNATE, ACT_POWEROFF, ACT_COUNT } PowerAction;
const char *power_action_name(PowerAction a);
int         power_action_parse(const char *s, PowerAction *a);

typedef struct {
    PowerAction lid_ac, lid_battery, lid_docked;     /* lid closed: on AC, on battery, with an external display attached */
    PowerAction power_button;
    int         suspend_then_hibernate_min;          /* 0 = off */
    int         low_battery_percent;                 /* warn at this level (default 10) */
    int         critical_battery_percent;            /* act at this level (default 4) */
    PowerAction critical_action;                     /* default hibernate if possible else poweroff */
    PowerProfile profile_ac, profile_battery;        /* applied automatically on AC changes */
    int         auto_profile;                        /* 1: powerd applies profile_ac/profile_battery on AC changes */
    int         charge_end;                          /* 0 = leave alone */
    char        mem_sleep[12];                       /* "", "s2idle", "deep" */
} PowerPolicy;
void power_policy_defaults(PowerPolicy *p);
/* Load <root>/etc/aether/power.conf over the defaults. Returns the number of unknown or invalid lines (0 = clean). */
int  power_policy_load(const char *root, PowerPolicy *p, FILE *warn);
/* The decision table, pure. */
PowerAction power_lid_action(const PowerPolicy *p, int on_ac, int docked);

typedef struct {
    int  can_suspend, can_hibernate;
    char states[64];                    /* /sys/power/state */
    char mem_sleep[48];                 /* /sys/power/mem_sleep, e.g. "s2idle [deep]" */
    char disk[64];                      /* /sys/power/disk */
    int  resume_configured;             /* resume= on the kernel command line */
    long long swap_kb, ram_kb;
    int  lockdown;                      /* kernel lockdown active (blocks hibernation) */
    char verdict[160];                  /* human-readable hibernation evaluation (P3.6) */
} SleepCaps;
int  power_sleep_caps(const char *root, SleepCaps *c);
/* Enter suspend-to-RAM. Returns 0 after resume, -1 on failure (errno set). `mem_sleep` may be "" to keep the current one. */
int  power_suspend(const char *root, const char *mem_sleep);
int  power_hibernate(const char *root);
typedef struct { long long success, fail; char last_failed_dev[48]; long long last_failed_errno; } SuspendStats;
int  power_suspend_stats(const char *root, SuspendStats *s);
/* Program the RTC wake alarm `seconds` from now (0 clears). 0 ok, -1 no RTC. */
int  power_wakealarm(const char *root, int seconds);

#endif
