#define _GNU_SOURCE
#include "power.h"
#include "../hwd/hwd_common.h"
#include "../ipc/aperm.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void cpy(char *dst, size_t sz, const char *src)
{
    size_t n = strlen(src);

    if (n >= sz)
        n = sz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* read <root>/<dir>/<name>/<file> as long long, def when absent */
static long long rd_ll(const char *root, const char *dir, const char *name, const char *file, long long def)
{
    char p[PATH_MAX];
    long long v;

    if (hwd_path(p, sizeof(p), root, "%s/%s/%s", dir, name, file) != 0 || hwd_read_ll(p, &v) != 0)
        return def;
    return v;
}

static int rd_str(const char *root, const char *dir, const char *name, const char *file, char *out, size_t sz)
{
    char p[PATH_MAX];

    out[0] = '\0';
    if (hwd_path(p, sizeof(p), root, "%s/%s/%s", dir, name, file) != 0)
        return -1;
    return hwd_read_str(p, out, sz);
}

/* ------------------------------------------------------------------ power supplies */

#define PS_DIR "/sys/class/power_supply"

int power_eta_minutes(const PowerSupply *b)
{
    long long remaining;

    if (!b || b->power_now <= 1000 || b->energy_full <= 0 || b->energy_now < 0)       /* under 1 mW: noise */
        return -1;
    if (strcmp(b->status, "Discharging") == 0)
        remaining = b->energy_now;
    else if (strcmp(b->status, "Charging") == 0)
        remaining = b->energy_full > b->energy_now ? b->energy_full - b->energy_now : 0;
    else
        return -1;
    return (int)((remaining * 60) / b->power_now);
}

int power_read(const char *root, PowerState *st)
{
    char dir[PATH_MAX], (*names)[48];
    int n, capsum = 0, capn = 0, anymains = 0, anyonline = 0;
    long long full = 0, design = 0, power = 0, now = 0, fulla = 0;
    int ndis = 0, nchg = 0, nfull = 0, nnot = 0, etaok = 1;

    memset(st, 0, sizeof(*st));
    st->on_ac = st->capacity = st->minutes = st->health = -1;
    cpy(st->status, sizeof(st->status), "No battery");
    names = malloc((size_t)POWER_MAX_SUPPLIES * 2 * 48);
    if (!names || hwd_path(dir, sizeof(dir), root, PS_DIR) != 0) {
        free(names);
        return -1;
    }
    n = hwd_list(dir, names, POWER_MAX_SUPPLIES * 2);
    for (int i = 0; i < n && st->nsupplies < POWER_MAX_SUPPLIES; i++) {
        PowerSupply *s = &st->s[st->nsupplies];
        long long v;
        char type[16];

        if (rd_str(root, PS_DIR, names[i], "type", type, sizeof(type)) != 0)
            continue;
        memset(s, 0, sizeof(*s));
        cpy(s->name, sizeof(s->name), names[i]);
        cpy(s->type, sizeof(s->type), type);
        rd_str(root, PS_DIR, names[i], "status", s->status, sizeof(s->status));
        s->online = (int)rd_ll(root, PS_DIR, names[i], "online", -1);
        s->capacity = (int)rd_ll(root, PS_DIR, names[i], "capacity", -1);
        s->cycles = (int)rd_ll(root, PS_DIR, names[i], "cycle_count", -1);
        s->thr_start = (int)rd_ll(root, PS_DIR, names[i], "charge_control_start_threshold", -1);
        s->thr_end = (int)rd_ll(root, PS_DIR, names[i], "charge_control_end_threshold", -1);
        s->energy_now = rd_ll(root, PS_DIR, names[i], "energy_now", -1);
        s->energy_full = rd_ll(root, PS_DIR, names[i], "energy_full", -1);
        s->energy_design = rd_ll(root, PS_DIR, names[i], "energy_full_design", -1);
        s->power_now = rd_ll(root, PS_DIR, names[i], "power_now", -1);
        if (s->energy_now < 0 && (v = rd_ll(root, PS_DIR, names[i], "charge_now", -1)) >= 0) {
            /* charge_* (uAh) -> energy (uWh) using the present voltage; ACPI batteries that report charge also report voltage */
            long long volt = rd_ll(root, PS_DIR, names[i], "voltage_now", -1);

            if (volt > 0) {
                s->energy_now = v * volt / 1000000;
                s->energy_full = rd_ll(root, PS_DIR, names[i], "charge_full", -1) * volt / 1000000;
                s->energy_design = rd_ll(root, PS_DIR, names[i], "charge_full_design", -1) * volt / 1000000;
                if (s->power_now < 0) {
                    long long cur = rd_ll(root, PS_DIR, names[i], "current_now", -1);

                    s->power_now = cur >= 0 ? cur * volt / 1000000 : -1;
                }
            }
        }
        st->nsupplies++;
        if (strcmp(s->type, "Mains") == 0 || strcmp(s->type, "USB") == 0) {
            anymains = 1;
            if (s->online == 1)
                anyonline = 1;
        } else if (strcmp(s->type, "Battery") == 0) {
            st->nbat++;
            if (s->capacity >= 0) {
                capsum += s->capacity;
                capn++;
            }
            if (s->energy_full > 0 && s->energy_design > 0) {
                full += s->energy_full;
                design += s->energy_design;
            }
            if (strcmp(s->status, "Discharging") == 0)
                ndis++;
            else if (strcmp(s->status, "Charging") == 0)
                nchg++;
            else if (strcmp(s->status, "Full") == 0)
                nfull++;
            else if (strcmp(s->status, "Not charging") == 0)
                nnot++;
            if (s->power_now > 0 && s->energy_now >= 0 && s->energy_full > 0) {
                power += s->power_now;
                now += s->energy_now;
                fulla += s->energy_full;
            } else if (strcmp(s->status, "Discharging") == 0 || strcmp(s->status, "Charging") == 0) {
                etaok = 0;
            }
        }
    }
    free(names);
    st->on_ac = anymains ? anyonline : -1;
    if (capn)
        st->capacity = capsum / capn;
    if (design > 0)
        st->health = (int)(full * 100 / design);
    if (st->nbat > 0) {
        if (ndis)
            cpy(st->status, sizeof(st->status), "Discharging");
        else if (nchg)
            cpy(st->status, sizeof(st->status), "Charging");
        else if (nnot)
            cpy(st->status, sizeof(st->status), "Not charging");
        else if (nfull)
            cpy(st->status, sizeof(st->status), "Full");
        else
            cpy(st->status, sizeof(st->status), "Unknown");
        if (etaok && power > 1000 && (ndis || nchg)) {
            PowerSupply sum;

            memset(&sum, 0, sizeof(sum));
            cpy(sum.status, sizeof(sum.status), ndis ? "Discharging" : "Charging");
            sum.power_now = power;
            sum.energy_now = now;
            sum.energy_full = fulla;
            st->minutes = power_eta_minutes(&sum);
        }
    }
    return 0;
}

int power_set_thresholds(const char *root, const char *battery, int start, int end)
{
    char p[PATH_MAX];
    long long cur;

    if (!hwd_valid_component(battery) || end < 1 || end > 100 || start < -1 || start >= end) {
        errno = EINVAL;
        return -1;
    }
    /* the end threshold file is the one every platform that supports thresholds has */
    if (hwd_path(p, sizeof(p), root, PS_DIR "/%s/charge_control_end_threshold", battery) != 0 || hwd_read_ll(p, &cur) != 0)
        return -2;
    /* order matters when moving the window: widen first so start < end holds at every step */
    if (start >= 0) {
        char ps[PATH_MAX];

        if (hwd_path(ps, sizeof(ps), root, PS_DIR "/%s/charge_control_start_threshold", battery) == 0 &&
            hwd_read_ll(ps, &cur) == 0) {
            long long cend = 0;

            hwd_read_ll(p, &cend);
            if (start > cend) {                       /* raising start past the old end: raise end first */
                if (hwd_write_ll(p, end) != 0)
                    return -3;
                return hwd_write_ll(ps, start) == 0 ? 0 : -3;
            }
            if (hwd_write_ll(ps, start) != 0)
                return -3;
        }
    }
    return hwd_write_ll(p, end) == 0 ? 0 : -3;
}

/* ------------------------------------------------------------------- profiles */

static const char *const kProfile[PROFILE_COUNT] = { "power-saver", "balanced", "performance" };

const char *power_profile_name(PowerProfile p)
{
    return (p >= 0 && p < PROFILE_COUNT) ? kProfile[p] : "?";
}

int power_profile_parse(const char *s, PowerProfile *p)
{
    if (!s)
        return -1;
    if (strcmp(s, "power-saver") == 0 || strcmp(s, "powersave") == 0 || strcmp(s, "low-power") == 0 || strcmp(s, "saver") == 0)
        *p = PROFILE_POWER_SAVER;
    else if (strcmp(s, "balanced") == 0 || strcmp(s, "balance") == 0)
        *p = PROFILE_BALANCED;
    else if (strcmp(s, "performance") == 0)
        *p = PROFILE_PERFORMANCE;
    else
        return -1;
    return 0;
}

#define CPU_DIR "/sys/devices/system/cpu"

static int cpu_count(const char *root, int *idx, int max)
{
    char dir[PATH_MAX], (*names)[48];
    int n, c = 0;

    names = malloc(256 * 48);
    if (!names || hwd_path(dir, sizeof(dir), root, CPU_DIR) != 0) {
        free(names);
        return 0;
    }
    n = hwd_list(dir, names, 256);
    for (int i = 0; i < n && c < max; i++) {
        char *end;
        long v;

        if (strncmp(names[i], "cpu", 3) != 0 || !isdigit((unsigned char)names[i][3]))
            continue;
        v = strtol(names[i] + 3, &end, 10);
        if (*end == '\0' && v >= 0 && v < 100000)
            idx[c++] = (int)v;
    }
    free(names);
    return c;
}

int power_cpu_read(const char *root, CpuPower *c)
{
    int idx[512], n;
    char p[PATH_MAX], v[64];

    memset(c, 0, sizeof(*c));
    c->turbo_disabled = -1;
    c->cur_khz = c->min_khz = c->max_khz = -1;
    n = cpu_count(root, idx, 512);
    c->ncpu = n;
    if (hwd_path(p, sizeof(p), root, CPU_DIR "/cpu0/cpufreq/scaling_governor") == 0)
        hwd_read_str(p, c->governor, sizeof(c->governor));
    if (hwd_path(p, sizeof(p), root, CPU_DIR "/cpu0/cpufreq/energy_performance_preference") == 0)
        hwd_read_str(p, c->epp, sizeof(c->epp));
    if (hwd_path(p, sizeof(p), root, CPU_DIR "/cpu0/cpufreq/scaling_driver") == 0)
        hwd_read_str(p, c->driver, sizeof(c->driver));
    if (hwd_path(p, sizeof(p), root, CPU_DIR "/intel_pstate/no_turbo") == 0) {
        long long x;

        if (hwd_read_ll(p, &x) == 0)
            c->turbo_disabled = x ? 1 : 0;
    }
    if (hwd_path(p, sizeof(p), root, "/sys/firmware/acpi/platform_profile") == 0 &&
        hwd_read_str(p, v, sizeof(v)) == 0)
        cpy(c->platform_profile, sizeof(c->platform_profile), v);
    c->cur_khz = rd_ll(root, CPU_DIR, "cpu0", "cpufreq/scaling_cur_freq", -1);
    c->min_khz = rd_ll(root, CPU_DIR, "cpu0", "cpufreq/scaling_min_freq", -1);
    c->max_khz = rd_ll(root, CPU_DIR, "cpu0", "cpufreq/scaling_max_freq", -1);
    return 0;
}

/* per-CPU write; counts successes */
static int cpu_write_all(const char *root, const char *file, const char *val, FILE *detail)
{
    int idx[512], n = cpu_count(root, idx, 512), ok = 0;

    for (int i = 0; i < n; i++) {
        char p[PATH_MAX];

        if (hwd_path(p, sizeof(p), root, CPU_DIR "/cpu%d/cpufreq/%s", idx[i], file) != 0 || access(p, W_OK) != 0)
            continue;
        if (hwd_write_str(p, val) == 0)
            ok++;
    }
    if (ok && detail)
        fprintf(detail, "%s=%s on %d cpu(s)\n", file, val, ok);
    return ok;
}

/* The three profiles. EPP strings are the kernel's own for intel_pstate in HWP mode; platform_profile names are ACPI's. */
int power_profile_apply(const char *root, PowerProfile p, FILE *detail)
{
    static const char *const gov[PROFILE_COUNT] = { "powersave", "powersave", "performance" };
    static const char *const epp[PROFILE_COUNT] = { "power", "balance_performance", "performance" };
    static const char *const plat[PROFILE_COUNT] = { "low-power", "balanced", "performance" };
    static const int noturbo[PROFILE_COUNT] = { 1, 0, 0 };
    char path[PATH_MAX];
    int done = 0;

    if (p < 0 || p >= PROFILE_COUNT)
        return -1;
    done += cpu_write_all(root, "scaling_governor", gov[p], detail) ? 1 : 0;
    done += cpu_write_all(root, "energy_performance_preference", epp[p], detail) ? 1 : 0;
    if (hwd_path(path, sizeof(path), root, CPU_DIR "/intel_pstate/no_turbo") == 0 && access(path, W_OK) == 0 &&
        hwd_write_ll(path, noturbo[p]) == 0) {
        done++;
        if (detail)
            fprintf(detail, "no_turbo=%d\n", noturbo[p]);
    }
    if (hwd_path(path, sizeof(path), root, "/sys/firmware/acpi/platform_profile") == 0 && access(path, W_OK) == 0) {
        /* a platform may not offer every name: try the ACPI name, then the closest alternative */
        const char *alt = p == PROFILE_POWER_SAVER ? "quiet" : (p == PROFILE_PERFORMANCE ? "balanced-performance" : "balanced");

        if (hwd_write_str(path, plat[p]) == 0 || hwd_write_str(path, alt) == 0) {
            done++;
            if (detail)
                fprintf(detail, "platform_profile=%s\n", plat[p]);
        }
    }
    return done ? done : -1;
}

int power_profile_current(const char *root, PowerProfile *p)
{
    CpuPower c;

    power_cpu_read(root, &c);
    if (c.platform_profile[0]) {
        if (strcmp(c.platform_profile, "low-power") == 0 || strcmp(c.platform_profile, "quiet") == 0)
            *p = PROFILE_POWER_SAVER;
        else if (strcmp(c.platform_profile, "performance") == 0)
            *p = PROFILE_PERFORMANCE;
        else
            *p = PROFILE_BALANCED;
        return 0;
    }
    if (c.epp[0]) {
        if (strcmp(c.epp, "power") == 0 || strcmp(c.epp, "balance_power") == 0)
            *p = PROFILE_POWER_SAVER;
        else if (strcmp(c.epp, "performance") == 0)
            *p = PROFILE_PERFORMANCE;
        else
            *p = PROFILE_BALANCED;
        return 0;
    }
    if (c.governor[0]) {
        *p = strcmp(c.governor, "performance") == 0 ? PROFILE_PERFORMANCE
             : strcmp(c.governor, "powersave") == 0 ? PROFILE_POWER_SAVER : PROFILE_BALANCED;
        return 0;
    }
    return -1;
}

/* -------------------------------------------------------------------- thermal */

#define TH_DIR "/sys/class/thermal"

int power_thermal_read(const char *root, ThermalState *t)
{
    char dir[PATH_MAX], (*names)[48];
    int n, idx[512], nc;
    long long thr = 0;
    int have_thr = 0;

    memset(t, 0, sizeof(*t));
    t->max_mC = -1000000;
    t->fan_state = t->fan_max = -1;
    t->throttle_events = -1;
    names = malloc((size_t)128 * 48);
    if (!names || hwd_path(dir, sizeof(dir), root, TH_DIR) != 0) {
        free(names);
        return -1;
    }
    n = hwd_list(dir, names, 128);
    for (int i = 0; i < n; i++) {
        if (strncmp(names[i], "thermal_zone", 12) == 0 && t->nzones < POWER_MAX_ZONES) {
            ThermalZone *z = &t->z[t->nzones];
            long long v = rd_ll(root, TH_DIR, names[i], "temp", -1000000);

            cpy(z->name, sizeof(z->name), names[i]);
            rd_str(root, TH_DIR, names[i], "type", z->type, sizeof(z->type));
            /* ACPI firmware reports unused zones as 0 C or as 127 C (seen on real hardware): neither is a temperature.
             * A CPU is never in service above ~110 C, so >= 125 C and <= 0 C are treated as "no reading". */
            if (v <= THERMAL_VALID_MIN_MC || v >= THERMAL_VALID_MAX_MC)
                v = -1000000;
            z->temp_mC = (int)v;
            if (v > t->max_mC)
                t->max_mC = (int)v;
            t->nzones++;
        } else if (strncmp(names[i], "cooling_device", 14) == 0 && t->fan_max < 0) {
            char type[32];

            rd_str(root, TH_DIR, names[i], "type", type, sizeof(type));
            if (strcmp(type, "Fan") == 0) {
                t->fan_state = (int)rd_ll(root, TH_DIR, names[i], "cur_state", -1);
                t->fan_max = (int)rd_ll(root, TH_DIR, names[i], "max_state", -1);
            }
        }
    }
    free(names);
    nc = cpu_count(root, idx, 512);
    for (int i = 0; i < nc; i++) {
        char p[PATH_MAX];

        if (hwd_path(p, sizeof(p), root, CPU_DIR "/cpu%d/thermal_throttle/core_throttle_count", idx[i]) == 0) {
            long long x;

            if (hwd_read_ll(p, &x) == 0) {
                thr += x;
                have_thr = 1;
            }
        }
    }
    if (have_thr)
        t->throttle_events = thr;
    return 0;
}

/* ------------------------------------------------------------------ backlight */

#define BL_DIR "/sys/class/backlight"

static int bl_rank(const char *type)
{
    return strcmp(type, "raw") == 0 ? 3 : strcmp(type, "platform") == 0 ? 2 : strcmp(type, "firmware") == 0 ? 1 : 0;
}

static int bl_pick(const char *root, char *name, size_t nsz, char *type, size_t tsz, long long *max)
{
    char dir[PATH_MAX], (*names)[48];
    int n, best = -1, bestrank = -1;

    names = malloc((size_t)16 * 48);
    if (!names || hwd_path(dir, sizeof(dir), root, BL_DIR) != 0) {
        free(names);
        return -1;
    }
    n = hwd_list(dir, names, 16);
    for (int i = 0; i < n; i++) {
        char t[16];
        long long m = rd_ll(root, BL_DIR, names[i], "max_brightness", -1);
        int r;

        if (m < 1)
            continue;
        rd_str(root, BL_DIR, names[i], "type", t, sizeof(t));
        r = bl_rank(t);
        if (r > bestrank) {
            bestrank = r;
            best = i;
            cpy(type, tsz, t);
            *max = m;
        }
    }
    if (best >= 0)
        cpy(name, nsz, names[best]);
    free(names);
    return best >= 0 ? 0 : -1;
}

int power_backlight_read(const char *root, Backlight *b)
{
    long long cur;

    memset(b, 0, sizeof(*b));
    if (bl_pick(root, b->name, sizeof(b->name), b->type, sizeof(b->type), &b->max) != 0)
        return -1;
    cur = rd_ll(root, BL_DIR, b->name, "actual_brightness", -1);
    if (cur < 0)
        cur = rd_ll(root, BL_DIR, b->name, "brightness", -1);
    if (cur < 0)
        return -1;
    b->cur = cur;
    b->percent = (int)((cur * 100 + b->max / 2) / b->max);
    return 0;
}

long long power_backlight_set_percent(const char *root, int percent)
{
    Backlight b;
    char p[PATH_MAX];
    long long raw;

    if (percent < 1)
        percent = 1;
    if (percent > 100)
        percent = 100;
    if (power_backlight_read(root, &b) != 0)
        return -1;
    raw = (b.max * percent + 50) / 100;
    if (raw < 1)
        raw = 1;                               /* never raw 0: many panels go fully dark */
    if (hwd_path(p, sizeof(p), root, BL_DIR "/%s/brightness", b.name) != 0 || hwd_write_ll(p, raw) != 0)
        return -1;
    return raw;
}

int power_backlight_step(const char *root, int delta)
{
    Backlight b;
    int np;

    if (power_backlight_read(root, &b) != 0)
        return -1;
    np = b.percent + delta;
    /* at low levels a 5 point step is a big jump on a 100-100000 range, but it is what the keys promise: keep it linear,
     * but make sure a step always changes the raw value */
    if (power_backlight_set_percent(root, np < 1 ? 1 : np) < 0)
        return -1;
    return np < 1 ? 1 : (np > 100 ? 100 : np);
}

/* --------------------------------------------------------------------- rfkill */

#define RF_DIR "/sys/class/rfkill"

int power_rfkill_list(const char *root, RfkillDev *out, int max)
{
    char dir[PATH_MAX], (*names)[48];
    int n, c = 0;

    names = malloc((size_t)POWER_MAX_RFKILL * 2 * 48);
    if (!names || hwd_path(dir, sizeof(dir), root, RF_DIR) != 0) {
        free(names);
        return 0;
    }
    n = hwd_list(dir, names, POWER_MAX_RFKILL * 2);
    for (int i = 0; i < n && c < max; i++) {
        RfkillDev *r = &out[c];

        if (strncmp(names[i], "rfkill", 6) != 0 || rd_str(root, RF_DIR, names[i], "type", r->type, sizeof(r->type)) != 0)
            continue;
        cpy(r->id, sizeof(r->id), names[i]);
        rd_str(root, RF_DIR, names[i], "name", r->name, sizeof(r->name));
        r->soft = (int)rd_ll(root, RF_DIR, names[i], "soft", 0);
        r->hard = (int)rd_ll(root, RF_DIR, names[i], "hard", 0);
        c++;
    }
    free(names);
    return c;
}

int power_rfkill_set(const char *root, const char *selector, int block)
{
    RfkillDev d[POWER_MAX_RFKILL];
    int n, changed = 0, matched = 0;

    if (!selector || !selector[0])
        return -1;
    if (strcmp(selector, "all") != 0 && strncmp(selector, "rfkill", 6) != 0) {
        static const char *const ok[] = { "wlan", "bluetooth", "wwan", "uwb", "wimax", "gps", "fm", "nfc" };
        int known = 0;

        for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++)
            if (strcmp(selector, ok[i]) == 0)
                known = 1;
        if (!known)
            return -1;
    } else if (strncmp(selector, "rfkill", 6) == 0 && !hwd_valid_component(selector)) {
        return -1;
    }
    n = power_rfkill_list(root, d, POWER_MAX_RFKILL);
    for (int i = 0; i < n; i++) {
        char p[PATH_MAX];

        if (strcmp(selector, "all") != 0 && strcmp(selector, d[i].id) != 0 && strcmp(selector, d[i].type) != 0)
            continue;
        matched++;
        if (d[i].hard || d[i].soft == block)
            continue;
        if (hwd_path(p, sizeof(p), root, RF_DIR "/%s/soft", d[i].id) == 0 && hwd_write_ll(p, block ? 1 : 0) == 0)
            changed++;
    }
    return matched ? changed : -2;
}

/* --------------------------------------------------------------- policy, sleep */

static const char *const kAction[ACT_COUNT] = { "ignore", "lock", "suspend", "hibernate", "poweroff" };

const char *power_action_name(PowerAction a)
{
    return (a >= 0 && a < ACT_COUNT) ? kAction[a] : "?";
}

int power_action_parse(const char *s, PowerAction *a)
{
    for (int i = 0; s && i < ACT_COUNT; i++)
        if (strcmp(s, kAction[i]) == 0) {
            *a = (PowerAction)i;
            return 0;
        }
    return -1;
}

void power_policy_defaults(PowerPolicy *p)
{
    memset(p, 0, sizeof(*p));
    p->lid_ac = ACT_SUSPEND;
    p->lid_battery = ACT_SUSPEND;
    p->lid_docked = ACT_IGNORE;
    p->power_button = ACT_SUSPEND;
    p->low_battery_percent = 10;
    p->critical_battery_percent = 4;
    p->critical_action = ACT_HIBERNATE;
    p->profile_ac = PROFILE_BALANCED;
    p->profile_battery = PROFILE_POWER_SAVER;
    p->auto_profile = 1;
}

typedef struct { PowerPolicy *p; FILE *warn; int bad; } PolCtx;

static void pol_line(const char *k, const char *v, void *vctx)
{
    PolCtx *c = vctx;
    PowerPolicy *p = c->p;
    PowerAction a;
    PowerProfile pr;
    char *end;
    long n = strtol(v, &end, 10);
    int isnum = *v && *end == '\0';

#define BADLINE() do { c->bad++; if (c->warn) fprintf(c->warn, "power.conf: ignored invalid '%s=%s'\n", k, v); } while (0)
    if (strcmp(k, "lid_ac") == 0) { if (power_action_parse(v, &a) == 0) p->lid_ac = a; else BADLINE(); }
    else if (strcmp(k, "lid_battery") == 0) { if (power_action_parse(v, &a) == 0) p->lid_battery = a; else BADLINE(); }
    else if (strcmp(k, "lid_docked") == 0) { if (power_action_parse(v, &a) == 0) p->lid_docked = a; else BADLINE(); }
    else if (strcmp(k, "power_button") == 0) { if (power_action_parse(v, &a) == 0) p->power_button = a; else BADLINE(); }
    else if (strcmp(k, "critical_action") == 0) { if (power_action_parse(v, &a) == 0 && a != ACT_IGNORE && a != ACT_LOCK) p->critical_action = a; else BADLINE(); }
    else if (strcmp(k, "profile_ac") == 0) { if (power_profile_parse(v, &pr) == 0) p->profile_ac = pr; else BADLINE(); }
    else if (strcmp(k, "profile_battery") == 0) { if (power_profile_parse(v, &pr) == 0) p->profile_battery = pr; else BADLINE(); }
    else if (strcmp(k, "auto_profile") == 0) { if (isnum && (n == 0 || n == 1)) p->auto_profile = (int)n; else BADLINE(); }
    else if (strcmp(k, "low_battery_percent") == 0) { if (isnum && n >= 2 && n <= 50) p->low_battery_percent = (int)n; else BADLINE(); }
    else if (strcmp(k, "critical_battery_percent") == 0) { if (isnum && n >= 1 && n <= 30) p->critical_battery_percent = (int)n; else BADLINE(); }
    else if (strcmp(k, "suspend_then_hibernate_min") == 0) { if (isnum && n >= 0 && n <= 1440) p->suspend_then_hibernate_min = (int)n; else BADLINE(); }
    else if (strcmp(k, "charge_end") == 0) { if (isnum && n >= 0 && n <= 100) p->charge_end = (int)n; else BADLINE(); }
    else if (strcmp(k, "mem_sleep") == 0) {
        if (v[0] == '\0' || strcmp(v, "s2idle") == 0 || strcmp(v, "deep") == 0) cpy(p->mem_sleep, sizeof(p->mem_sleep), v);
        else BADLINE();
    } else BADLINE();
#undef BADLINE
}

int power_policy_load(const char *root, PowerPolicy *p, FILE *warn)
{
    char path[PATH_MAX], *txt;
    PolCtx c;

    power_policy_defaults(p);
    c.p = p;
    c.warn = warn;
    c.bad = 0;
    if (hwd_path(path, sizeof(path), root, "/etc/aether/power.conf") != 0)
        return 0;
    txt = aperm_read_file(path, 8192, NULL, NULL, 0);
    if (!txt)
        return 0;
    hwd_parse_conf(txt, pol_line, &c);
    free(txt);
    if (p->critical_battery_percent >= p->low_battery_percent) {
        if (warn)
            fprintf(warn, "power.conf: critical_battery_percent must be below low_battery_percent; defaults restored\n");
        p->critical_battery_percent = 4;
        p->low_battery_percent = 10;
        c.bad++;
    }
    return c.bad;
}

PowerAction power_lid_action(const PowerPolicy *p, int on_ac, int docked)
{
    if (docked)
        return p->lid_docked;
    return on_ac == 1 ? p->lid_ac : p->lid_battery;
}

int power_sleep_caps(const char *root, SleepCaps *c)
{
    char path[PATH_MAX], cmd[1024], buf[96];
    char *txt;
    long long sw = 0;

    memset(c, 0, sizeof(*c));
    c->swap_kb = c->ram_kb = -1;
    if (hwd_path(path, sizeof(path), root, "/sys/power/state") == 0)
        hwd_read_str(path, c->states, sizeof(c->states));
    if (hwd_path(path, sizeof(path), root, "/sys/power/mem_sleep") == 0)
        hwd_read_str(path, c->mem_sleep, sizeof(c->mem_sleep));
    if (hwd_path(path, sizeof(path), root, "/sys/power/disk") == 0)
        hwd_read_str(path, c->disk, sizeof(c->disk));
    c->can_suspend = strstr(c->states, "mem") != NULL || strstr(c->mem_sleep, "s2idle") != NULL;
    if (hwd_path(path, sizeof(path), root, "/proc/cmdline") == 0 && (txt = hwd_read_text(path, 4096))) {
        c->resume_configured = strstr(txt, " resume=") != NULL || strncmp(txt, "resume=", 7) == 0;
        snprintf(cmd, sizeof(cmd), "%s", txt);
        free(txt);
    }
    if (hwd_path(path, sizeof(path), root, "/proc/meminfo") == 0 && (txt = hwd_read_text(path, 8192))) {
        char *p = strstr(txt, "MemTotal:");

        if (p)
            c->ram_kb = strtoll(p + 9, NULL, 10);
        free(txt);
    }
    if (hwd_path(path, sizeof(path), root, "/proc/swaps") == 0 && (txt = hwd_read_text(path, 8192))) {
        char *save = NULL, *ln;

        for (ln = strtok_r(txt, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
            char name[128], type[24];
            long long size;

            if (sscanf(ln, "%127s %23s %lld", name, type, &size) == 3 && strcmp(type, "partition") == 0)
                sw += size;                     /* zram and swap files cannot hold a hibernation image reliably */
        }
        free(txt);
        c->swap_kb = sw;
    }
    if (hwd_path(path, sizeof(path), root, "/sys/kernel/security/lockdown") == 0 && hwd_read_str(path, buf, sizeof(buf)) == 0)
        c->lockdown = strstr(buf, "[none]") == NULL;
    c->can_hibernate = strstr(c->states, "disk") != NULL && c->disk[0] && !c->lockdown;
    if (!c->can_suspend && !c->can_hibernate)
        snprintf(c->verdict, sizeof(c->verdict), "no sleep state offered by the kernel");
    else if (!strstr(c->states, "disk"))
        snprintf(c->verdict, sizeof(c->verdict), "hibernate unavailable: kernel built without hibernation");
    else if (c->lockdown)
        snprintf(c->verdict, sizeof(c->verdict), "hibernate blocked: kernel lockdown is active");
    else if (c->swap_kb <= 0)
        snprintf(c->verdict, sizeof(c->verdict), "hibernate not usable: no swap partition (zram and swap files do not count)");
    else if (c->ram_kb > 0 && c->swap_kb < c->ram_kb / 2)
        snprintf(c->verdict, sizeof(c->verdict), "hibernate risky: swap (%lld MiB) is under half of RAM (%lld MiB)", c->swap_kb / 1024, c->ram_kb / 1024);
    else if (!c->resume_configured)
        snprintf(c->verdict, sizeof(c->verdict), "hibernate needs resume=<swap device> on the kernel command line (aether boot)");
    else
        snprintf(c->verdict, sizeof(c->verdict), "hibernate looks possible (swap %lld MiB, resume= set); not verified until it has been run", c->swap_kb / 1024);
    return 0;
}

int power_suspend(const char *root, const char *mem_sleep)
{
    char path[PATH_MAX];

    if (mem_sleep && mem_sleep[0]) {
        if (strcmp(mem_sleep, "s2idle") != 0 && strcmp(mem_sleep, "deep") != 0) {
            errno = EINVAL;
            return -1;
        }
        if (hwd_path(path, sizeof(path), root, "/sys/power/mem_sleep") == 0 && access(path, W_OK) == 0)
            hwd_write_str(path, mem_sleep);        /* a platform without "deep" refuses: s2idle stays, which is fine */
    }
    sync();
    if (hwd_path(path, sizeof(path), root, "/sys/power/state") != 0)
        return -1;
    return hwd_write_str(path, "mem");
}

int power_hibernate(const char *root)
{
    SleepCaps c;
    char path[PATH_MAX];

    power_sleep_caps(root, &c);
    if (!c.can_hibernate || c.swap_kb <= 0 || !c.resume_configured) {
        errno = ENOTSUP;
        return -1;
    }
    sync();
    if (hwd_path(path, sizeof(path), root, "/sys/power/disk") == 0 && access(path, W_OK) == 0)
        hwd_write_str(path, "platform");
    if (hwd_path(path, sizeof(path), root, "/sys/power/state") != 0)
        return -1;
    return hwd_write_str(path, "disk");
}

int power_suspend_stats(const char *root, SuspendStats *s)
{
    char dir[PATH_MAX], p[PATH_MAX];

    memset(s, 0, sizeof(*s));
    s->success = s->fail = s->last_failed_errno = -1;
    if (hwd_path(dir, sizeof(dir), root, "/sys/power/suspend_stats") != 0)
        return -1;
    if (hwd_path(p, sizeof(p), root, "/sys/power/suspend_stats/success") == 0)
        hwd_read_ll(p, &s->success);
    if (hwd_path(p, sizeof(p), root, "/sys/power/suspend_stats/fail") == 0)
        hwd_read_ll(p, &s->fail);
    if (hwd_path(p, sizeof(p), root, "/sys/power/suspend_stats/last_failed_dev") == 0)
        hwd_read_str(p, s->last_failed_dev, sizeof(s->last_failed_dev));
    if (hwd_path(p, sizeof(p), root, "/sys/power/suspend_stats/last_failed_errno") == 0)
        hwd_read_ll(p, &s->last_failed_errno);
    return s->success < 0 && s->fail < 0 ? -1 : 0;
}

int power_wakealarm(const char *root, int seconds)
{
    char p[PATH_MAX];

    if (seconds < 0 || seconds > 86400 || hwd_path(p, sizeof(p), root, "/sys/class/rtc/rtc0/wakealarm") != 0 ||
        access(p, W_OK) != 0)
        return -1;
    hwd_write_str(p, "0");                         /* an armed alarm must be cleared before a new one is accepted */
    if (seconds == 0)
        return 0;
    {
        char rel[24];

        snprintf(rel, sizeof(rel), "+%d", seconds);
        return hwd_write_str(p, rel);
    }
}
