/*
 * aether-powerd - power, lid/button, sleep, thermal, brightness and rfkill daemon (ASS service "powerd"). docs/power.md.
 *
 * - IPC service "powerd" (/run/aether/ipc/powerd.sock). Read methods are public; methods that change hardware are allowed
 *   to root and to the owner of the ACTIVE session only (a background or other-VT user cannot dim the screen or suspend).
 * - Watches input event devices that report a lid switch or the power/sleep keys (read-only, not exclusive: the compositor keeps
 *   its own handle on keyboards) and applies /etc/aether/power.conf.
 * - Every 2 s: samples battery/AC, applies the AC/battery profile on a change, warns at the low level, acts at the critical level
 *   (hibernate when it can work, else power off) and publishes /run/aether/power/state for the desktop.
 * - Sleep runs hooks in /etc/aether/power.d/pre and /post, locks the active session first, and counts results in
 *   /var/lib/aether/power/stats.
 * Sleep is never executed inside an IPC handler (the write to /sys/power/state returns only after resume): the handler queues it
 * and answers; the loop performs it.
 */
#define _GNU_SOURCE
#include "power.h"
#include "../hw/hw.h"
#include "../hwd/hwd_common.h"
#include "../ipc/aipc_daemon.h"
#include "../ipc/aperm.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdarg.h>
#include <limits.h>
#include <linux/input.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_EV 12

typedef struct {
    const char *root;
    PowerPolicy pol;
    int         evfd[MAX_EV];
    unsigned long evdev[MAX_EV];
    int         nev;
    int         lid_closed;
    int         last_ac;                 /* -2 = not sampled yet */
    int         warned_low, acted_critical;
    PowerAction pending;                 /* queued by IPC or an event; executed in tick() */
    int         in_sleep;
    time_t      last_sample, last_scan;
    long long   suspends, suspend_fail, resumes;
} Powerd;

static Powerd G;

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    fputs("powerd: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static void state_path(char *out, size_t sz, const char *tail)
{
    hwd_path(out, sz, G.root, "%s", tail);
}

/* ---------------------------------------------------------------------------- hooks and lock */

static void run_dir(const char *dir, const char *phase)
{
    char path[PATH_MAX], (*names)[48];
    int n;

    names = malloc(32 * 48);
    if (!names)
        return;
    n = hwd_list(dir, names, 32);
    for (int i = 0; i < n; i++) {
        struct stat st;
        pid_t pid;
        int status = 0, waited = 0;

        if (snprintf(path, sizeof(path), "%s/%s", dir, names[i]) >= (int)sizeof(path))
            continue;
        /* only root-owned, non-writable-by-others regular executables are run */
        if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 022) || !(st.st_mode & 0100))
            continue;
        pid = fork();
        if (pid == 0) {
            setenv("AETHER_POWER_PHASE", phase, 1);
            execl(path, path, phase, (char *)NULL);
            _exit(127);
        }
        if (pid < 0)
            continue;
        for (int t = 0; t < 100 && !waited; t++) {                  /* 10 s cap per hook */
            if (waitpid(pid, &status, WNOHANG) == pid)
                waited = 1;
            else
                usleep(100000);
        }
        if (!waited) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            logf_("hook %s timed out and was killed", path);
        } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            logf_("hook %s exited abnormally", path);
        }
    }
    free(names);
}

/* Lock the active session's screen before sleeping: run aether-lock as that user, give it a moment to create the lock window. */
static void lock_active(void)
{
    uid_t uid;
    gid_t gid;
    pid_t pid;
    char rt[64];

    if (hwd_active_session(G.root, &uid, &gid) != 0 || G.root[0])
        return;                                                      /* nobody to lock (or a test root) */
    pid = fork();
    if (pid == 0) {
        if (setgroups(0, NULL) != 0 || setgid(gid) != 0 || setuid(uid) != 0)
            _exit(126);
        snprintf(rt, sizeof(rt), "/run/user/%u", (unsigned)uid);
        setenv("XDG_RUNTIME_DIR", rt, 1);
        execl("/bin/aether-lock", "aether-lock", (char *)NULL);
        _exit(127);
    }
    if (pid > 0) {
        usleep(700000);                                             /* the locker's window exists once the compositor has it */
        waitpid(pid, NULL, WNOHANG);
    }
}

/* ---------------------------------------------------------------------------- sleep execution */

static void bump(const char *key, long long *counter)
{
    char p[PATH_MAX], v[32];

    (*counter)++;
    snprintf(v, sizeof(v), "%lld", *counter);
    state_path(p, sizeof(p), "/var/lib/aether/power/stats");
    hwd_state_set(p, key, v);
}

static void publish(void);

static void do_sleep(PowerAction a)
{
    char dir[PATH_MAX];
    int rc;

    if (G.in_sleep)
        return;
    G.in_sleep = 1;
    if (a == ACT_POWEROFF) {
        logf_("power off requested");
        sync();
        if (!G.root[0] && fork() == 0) {
            execl("/bin/aether", "aether", "system", "poweroff", (char *)NULL);
            execl("/bin/poweroff", "poweroff", (char *)NULL);
            _exit(127);
        }
        G.in_sleep = 0;
        return;
    }
    logf_("%s: locking and running pre hooks", power_action_name(a));
    lock_active();
    state_path(dir, sizeof(dir), "/etc/aether/power.d/pre");
    run_dir(dir, "pre");
    if (a == ACT_HIBERNATE)
        rc = power_hibernate(G.root);
    else
        rc = power_suspend(G.root, G.pol.mem_sleep);
    if (rc != 0) {
        logf_("%s failed: %s", power_action_name(a), strerror(errno));
        bump("suspend_fail", &G.suspend_fail);
        if (a == ACT_HIBERNATE && G.pol.critical_action == ACT_HIBERNATE && G.acted_critical)
            G.pending = ACT_POWEROFF;                             /* a critical battery must never end in "nothing happened" */
    } else {
        SuspendStats s;

        logf_("resumed from %s", power_action_name(a));
        bump("resumes", &G.resumes);
        if (power_suspend_stats(G.root, &s) == 0)
            logf_("kernel suspend_stats: success=%lld fail=%lld last_failed_dev=%s errno=%lld", s.success, s.fail,
                  s.last_failed_dev[0] ? s.last_failed_dev : "-", s.last_failed_errno);
    }
    state_path(dir, sizeof(dir), "/etc/aether/power.d/post");
    run_dir(dir, "post");
    G.last_ac = -2;                                               /* AC may have changed while asleep: resample and re-apply the profile */
    G.in_sleep = 0;
    publish();
}

/* ---------------------------------------------------------------------------- state, docked */

static int docked(void)
{
    char dir[PATH_MAX], (*names)[48];
    int n, ext = 0, internal = 0;

    names = malloc(64 * 48);
    if (!names || hwd_path(dir, sizeof(dir), G.root, "/sys/class/drm") != 0) {
        free(names);
        return 0;
    }
    n = hwd_list(dir, names, 64);
    for (int i = 0; i < n; i++) {
        char p[PATH_MAX], st[24];
        int is_internal;

        if (!strchr(names[i], '-'))
            continue;
        is_internal = strstr(names[i], "eDP") || strstr(names[i], "LVDS") || strstr(names[i], "DSI");
        if (is_internal)
            internal = 1;                      /* the machine has a built-in panel: only then can anything be "docked" */
        else if (hwd_path(p, sizeof(p), G.root, "/sys/class/drm/%s/status", names[i]) == 0 && hwd_read_str(p, st, sizeof(st)) == 0 &&
                 strcmp(st, "connected") == 0)
            ext = 1;
    }
    free(names);
    return internal && ext;                    /* a VM's virtual display or a desktop is not a docked laptop */
}

static void publish(void)
{
    PowerState ps;
    ThermalState th;
    Backlight bl;
    PowerProfile pr;
    char path[PATH_MAX], tmp[PATH_MAX + 8], dir[PATH_MAX];
    FILE *f;

    power_read(G.root, &ps);
    power_thermal_read(G.root, &th);
    state_path(dir, sizeof(dir), "/run/aether/power");
    aperm_ensure_dir(dir, 0755, 0, 0, NULL, 0);
    state_path(path, sizeof(path), "/run/aether/power/state");
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = fopen(tmp, "w");
    if (!f)
        return;
    fprintf(f, "ac=%d\nbattery_count=%d\nbattery_percent=%d\nbattery_status=%s\nbattery_minutes=%d\nbattery_health=%d\n",
            ps.on_ac, ps.nbat, ps.capacity, ps.status, ps.minutes, ps.health);
    fprintf(f, "temp_max_mC=%d\nlid=%s\ndocked=%d\n", th.max_mC, G.lid_closed ? "closed" : "open", docked());
    if (power_backlight_read(G.root, &bl) == 0)
        fprintf(f, "brightness_percent=%d\n", bl.percent);
    if (power_profile_current(G.root, &pr) == 0)
        fprintf(f, "profile=%s\n", power_profile_name(pr));
    fprintf(f, "suspends=%lld\nresumes=%lld\nsuspend_failures=%lld\n", G.suspends, G.resumes, G.suspend_fail);
    if (fclose(f) == 0)
        rename(tmp, path);
}

static void load_counters(void)
{
    char p[PATH_MAX], v[32];

    state_path(p, sizeof(p), "/var/lib/aether/power/stats");
    if (hwd_state_get(p, "resumes", v, sizeof(v)) == 0)
        G.resumes = strtoll(v, NULL, 10);
    if (hwd_state_get(p, "suspend_fail", v, sizeof(v)) == 0)
        G.suspend_fail = strtoll(v, NULL, 10);
}

/* ---------------------------------------------------------------------------- input events */

static int test_bit_(int bit, const unsigned long *a)
{
    return (int)((a[(size_t)bit / (8 * sizeof(long))] >> ((size_t)bit % (8 * sizeof(long)))) & 1);
}

static void scan_events(void)
{
    char dir[PATH_MAX];
    DIR *d;
    struct dirent *e;

    if (hwd_path(dir, sizeof(dir), G.root, "/dev/input") != 0 || !(d = opendir(dir)))
        return;
    while (G.nev < MAX_EV && (e = readdir(d))) {
        char p[PATH_MAX];
        struct stat st;
        unsigned long ev[(EV_MAX + 63) / 64], sw[(SW_MAX + 63) / 64], key[(KEY_MAX + 63) / 64];
        int fd, known = 0, want = 0;

        if (strncmp(e->d_name, "event", 5) != 0 || snprintf(p, sizeof(p), "%s/%.40s", dir, e->d_name) >= (int)sizeof(p))
            continue;
        if (stat(p, &st) != 0)
            continue;
        for (int i = 0; i < G.nev; i++)
            if (G.evdev[i] == (unsigned long)st.st_rdev)
                known = 1;
        if (known)
            continue;
        fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        memset(ev, 0, sizeof(ev));
        memset(sw, 0, sizeof(sw));
        memset(key, 0, sizeof(key));
        if (ioctl(fd, EVIOCGBIT(0, sizeof(ev)), ev) >= 0) {
            if (test_bit_(EV_SW, ev) && ioctl(fd, EVIOCGBIT(EV_SW, sizeof(sw)), sw) >= 0 && test_bit_(SW_LID, sw)) {
                unsigned long cur[(SW_MAX + 63) / 64];

                want = 1;
                memset(cur, 0, sizeof(cur));
                if (ioctl(fd, EVIOCGSW(sizeof(cur)), cur) >= 0)
                    G.lid_closed = test_bit_(SW_LID, cur);
            }
            if (test_bit_(EV_KEY, ev) && ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key)), key) >= 0 &&
                (test_bit_(KEY_POWER, key) || test_bit_(KEY_SLEEP, key)) && !test_bit_(KEY_A, key))
                want = 1;                                          /* keyboards are the compositor's; only the dedicated button devices */
        }
        if (!want) {
            close(fd);
            continue;
        }
        G.evfd[G.nev] = fd;
        G.evdev[G.nev] = (unsigned long)st.st_rdev;
        G.nev++;
        logf_("watching %s", p);
    }
    closedir(d);
}

static void on_lid(int closed)
{
    PowerState ps;
    PowerAction a;
    int dk;

    G.lid_closed = closed;
    if (!closed) {
        logf_("lid opened");
        publish();
        return;
    }
    power_read(G.root, &ps);
    dk = docked();
    a = power_lid_action(&G.pol, ps.on_ac, dk);
    logf_("lid closed (ac=%d docked=%d) -> %s", ps.on_ac, dk, power_action_name(a));
    if (a != ACT_IGNORE)
        G.pending = a;
    publish();
}

static void read_events(int idx)
{
    struct input_event ev[16];
    ssize_t r = read(G.evfd[idx], ev, sizeof(ev));

    if (r < 0) {
        if (errno == EAGAIN || errno == EINTR)
            return;
        close(G.evfd[idx]);                                         /* device gone */
        for (int i = idx; i + 1 < G.nev; i++) {
            G.evfd[i] = G.evfd[i + 1];
            G.evdev[i] = G.evdev[i + 1];
        }
        G.nev--;
        return;
    }
    for (size_t i = 0; i < (size_t)r / sizeof(ev[0]); i++) {
        if (ev[i].type == EV_SW && ev[i].code == SW_LID)
            on_lid(ev[i].value != 0);
        else if (ev[i].type == EV_KEY && ev[i].value == 1) {
            if (ev[i].code == KEY_POWER) {
                logf_("power button -> %s", power_action_name(G.pol.power_button));
                if (G.pol.power_button != ACT_IGNORE)
                    G.pending = G.pol.power_button;
            } else if (ev[i].code == KEY_SLEEP || ev[i].code == KEY_SUSPEND) {
                G.pending = ACT_SUSPEND;
            }
        }
    }
}

/* ---------------------------------------------------------------------------- periodic work */

static void sample(void)
{
    PowerState ps;
    ThermalState th;
    static int last_thermal_level;
    int level;

    power_read(G.root, &ps);
    if (ps.on_ac != G.last_ac) {
        if (G.last_ac != -2 && ps.on_ac >= 0)
            logf_("power source: %s", ps.on_ac ? "AC" : "battery");
        if (G.pol.auto_profile && ps.on_ac >= 0) {
            PowerProfile p = ps.on_ac ? G.pol.profile_ac : G.pol.profile_battery;
            int n = power_profile_apply(G.root, p, NULL);

            logf_("profile %s (%d setting(s) applied)", power_profile_name(p), n < 0 ? 0 : n);
        }
        G.last_ac = ps.on_ac;
        G.warned_low = G.acted_critical = 0;
    }
    if (ps.nbat > 0 && ps.on_ac != 1 && ps.capacity >= 0 && strcmp(ps.status, "Discharging") == 0) {
        if (ps.capacity <= G.pol.critical_battery_percent && !G.acted_critical) {
            G.acted_critical = 1;
            logf_("battery critical (%d%%) -> %s", ps.capacity, power_action_name(G.pol.critical_action));
            G.pending = G.pol.critical_action;
        } else if (ps.capacity <= G.pol.low_battery_percent && !G.warned_low) {
            G.warned_low = 1;
            logf_("battery low (%d%%)", ps.capacity);
        }
    }
    power_thermal_read(G.root, &th);
    level = th.max_mC >= THERMAL_CRITICAL_MC ? 2 : th.max_mC >= THERMAL_WARN_MC ? 1 : 0;
    if (level != last_thermal_level) {
        if (level)
            logf_("thermal %s: %d.%d C", level == 2 ? "CRITICAL" : "warning", th.max_mC / 1000, (th.max_mC % 1000) / 100);
        else
            logf_("thermal back to normal");
        last_thermal_level = level;
    }
    publish();
}

static void tick(void *ctx)
{
    time_t now = time(NULL);

    (void)ctx;
    if (G.pending != ACT_IGNORE) {
        PowerAction a = G.pending;

        G.pending = ACT_IGNORE;
        if (a == ACT_LOCK) {
            lock_active();
        } else {
            bump("suspends", &G.suspends);
            do_sleep(a);
        }
    }
    if (now != G.last_scan && now - G.last_scan >= 2) {
        G.last_scan = now;
        scan_events();
    }
    if (now - G.last_sample >= 2) {
        G.last_sample = now;
        sample();
    }
}

static int extra_fds(void *ctx, struct pollfd *pf, int max)
{
    int n = 0;

    (void)ctx;
    for (int i = 0; i < G.nev && n < max; i++) {
        pf[n].fd = G.evfd[i];
        pf[n].events = POLLIN;
        pf[n].revents = 0;
        n++;
    }
    return n;
}

static void extra_ready(void *ctx, const struct pollfd *pf, int n)
{
    (void)ctx;
    for (int i = n - 1; i >= 0; i--)
        if (pf[i].revents & (POLLIN | POLLERR | POLLHUP))
            for (int k = 0; k < G.nev; k++)
                if (G.evfd[k] == pf[i].fd) {
                    read_events(k);
                    break;
                }
}

/* ---------------------------------------------------------------------------- IPC */

#define NEED_USER(who, r) do { if (!hwd_uid_is_active_user(G.root, (who)->uid)) \
        return aipc_fail((r), AIPC_E_DENIED, "only root or the user at the keyboard (the active session) may do this"); } while (0)

static int h_status(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    PowerState ps;
    ThermalState th;
    Backlight bl;
    PowerProfile pr;
    CpuPower cp;

    (void)c; (void)w; (void)argc; (void)argv;
    power_read(G.root, &ps);
    power_thermal_read(G.root, &th);
    power_cpu_read(G.root, &cp);
    aipc_reply_line(r, "ac %d", ps.on_ac);
    aipc_reply_line(r, "battery %d %s %d %d", ps.capacity, ps.status, ps.minutes, ps.health);
    aipc_reply_line(r, "lid %s", G.lid_closed ? "closed" : "open");
    aipc_reply_line(r, "docked %d", docked());
    aipc_reply_line(r, "temp_max_mC %d", th.max_mC);
    if (power_backlight_read(G.root, &bl) == 0)
        aipc_reply_line(r, "brightness %d", bl.percent);
    if (power_profile_current(G.root, &pr) == 0)
        aipc_reply_line(r, "profile %s", power_profile_name(pr));
    aipc_reply_line(r, "governor %s epp %s", cp.governor[0] ? cp.governor : "-", cp.epp[0] ? cp.epp : "-");
    return 0;
}

static int h_battery(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    PowerState ps;

    (void)c; (void)w; (void)argc; (void)argv;
    power_read(G.root, &ps);
    for (int i = 0; i < ps.nsupplies; i++) {
        const PowerSupply *s = &ps.s[i];

        aipc_reply_line(r, "%s type=%s status=%s online=%d capacity=%d energy_now=%lld energy_full=%lld energy_design=%lld power_now=%lld cycles=%d thr_start=%d thr_end=%d",
                        s->name, s->type, s->status[0] ? s->status : "-", s->online, s->capacity, s->energy_now, s->energy_full,
                        s->energy_design, s->power_now, s->cycles, s->thr_start, s->thr_end);
    }
    aipc_reply_line(r, "summary ac=%d batteries=%d capacity=%d status=%s minutes=%d health=%d", ps.on_ac, ps.nbat, ps.capacity,
                    ps.status, ps.minutes, ps.health);
    return 0;
}

static int h_thermal(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    ThermalState th;

    (void)c; (void)w; (void)argc; (void)argv;
    power_thermal_read(G.root, &th);
    for (int i = 0; i < th.nzones; i++)
        aipc_reply_line(r, "%s type=%s temp_mC=%d", th.z[i].name, th.z[i].type[0] ? th.z[i].type : "-", th.z[i].temp_mC);
    aipc_reply_line(r, "summary max_mC=%d throttle_events=%lld fan=%d/%d", th.max_mC, th.throttle_events, th.fan_state, th.fan_max);
    return 0;
}

static int h_backlight(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    Backlight b;

    (void)c; (void)w; (void)argc; (void)argv;
    if (power_backlight_read(G.root, &b) != 0)
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no controllable backlight");
    aipc_reply_line(r, "%s type=%s cur=%lld max=%lld percent=%d", b.name, b.type, b.cur, b.max, b.percent);
    return 0;
}

static int parse_int(const char *s, int lo, int hi, int *out)
{
    char *end;
    long v = strtol(s, &end, 10);

    if (!*s || *end || v < lo || v > hi)
        return -1;
    *out = (int)v;
    return 0;
}

static int h_bright_set(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    int pct;

    (void)c; (void)argc;
    NEED_USER(w, r);
    if (parse_int(argv[0], 1, 100, &pct) != 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "percent must be 1..100");
    if (power_backlight_set_percent(G.root, pct) < 0)
        return aipc_fail(r, AIPC_E_FAILED, "no backlight or write refused");
    aipc_reply_line(r, "brightness %d", pct);
    return 0;
}

static int h_bright_step(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    int d, np;

    (void)c; (void)argc;
    NEED_USER(w, r);
    if (parse_int(argv[0], -100, 100, &d) != 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "delta must be -100..100");
    np = power_backlight_step(G.root, d);
    if (np < 0)
        return aipc_fail(r, AIPC_E_FAILED, "no backlight or write refused");
    aipc_reply_line(r, "brightness %d", np);
    return 0;
}

static int h_profile(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    PowerProfile p;
    int n;

    (void)c; (void)argc;
    NEED_USER(w, r);
    if (power_profile_parse(argv[0], &p) != 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "profile: power-saver, balanced or performance");
    n = power_profile_apply(G.root, p, NULL);
    if (n < 0)
        return aipc_fail(r, AIPC_E_FAILED, "this platform exposes no writable power controls");
    G.pol.auto_profile = 0;                                          /* an explicit choice stops AC/battery switching until powerd restarts */
    aipc_reply_line(r, "profile %s (%d setting(s))", power_profile_name(p), n);
    return 0;
}

static int h_sleep(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    SleepCaps sc;

    (void)c; (void)argc; (void)argv;
    NEED_USER(w, r);
    power_sleep_caps(G.root, &sc);
    if (!sc.can_suspend)
        return aipc_fail(r, AIPC_E_FAILED, "this kernel offers no suspend state");
    G.pending = ACT_SUSPEND;
    aipc_reply_line(r, "suspending");
    return 0;
}

static int h_hibernate(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    SleepCaps sc;

    (void)c; (void)argc; (void)argv;
    NEED_USER(w, r);
    power_sleep_caps(G.root, &sc);
    if (!sc.can_hibernate || sc.swap_kb <= 0 || !sc.resume_configured)
        return aipc_fail(r, AIPC_E_FAILED, "%s", sc.verdict);
    G.pending = ACT_HIBERNATE;
    aipc_reply_line(r, "hibernating");
    return 0;
}

static int h_sleepcaps(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    SleepCaps sc;
    SuspendStats ss;

    (void)c; (void)w; (void)argc; (void)argv;
    power_sleep_caps(G.root, &sc);
    aipc_reply_line(r, "suspend %s", sc.can_suspend ? "yes" : "no");
    aipc_reply_line(r, "hibernate %s", sc.can_hibernate ? "yes" : "no");
    aipc_reply_line(r, "states %s", sc.states[0] ? sc.states : "-");
    aipc_reply_line(r, "mem_sleep %s", sc.mem_sleep[0] ? sc.mem_sleep : "-");
    aipc_reply_line(r, "verdict %s", sc.verdict);
    if (power_suspend_stats(G.root, &ss) == 0)
        aipc_reply_line(r, "stats success=%lld fail=%lld last_failed_dev=%s errno=%lld", ss.success, ss.fail,
                        ss.last_failed_dev[0] ? ss.last_failed_dev : "-", ss.last_failed_errno);
    return 0;
}

static int h_rfkill(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    RfkillDev d[POWER_MAX_RFKILL];
    int n = power_rfkill_list(G.root, d, POWER_MAX_RFKILL);

    (void)c; (void)w; (void)argc; (void)argv;
    for (int i = 0; i < n; i++)
        aipc_reply_line(r, "%s type=%s name=%s soft=%d hard=%d", d[i].id, d[i].type, d[i].name[0] ? d[i].name : "-", d[i].soft, d[i].hard);
    return 0;
}

static int h_rfkill_set(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    int block, n;

    (void)c; (void)argc;
    NEED_USER(w, r);
    if (strcmp(argv[1], "block") == 0)
        block = 1;
    else if (strcmp(argv[1], "unblock") == 0)
        block = 0;
    else
        return aipc_fail(r, AIPC_E_INVALID_ARG, "block or unblock");
    n = power_rfkill_set(G.root, argv[0], block);
    if (n == -1)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "selector: wlan, bluetooth, wwan, all or rfkillN");
    if (n == -2)
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no such radio switch");
    aipc_reply_line(r, "%s %s: %d changed", argv[0], argv[1], n);
    return 0;
}

static int h_thresholds(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    int s = -1, e, rc;

    (void)c; (void)w;
    if (parse_int(argv[1], 1, 100, &e) != 0 || (argc > 2 && parse_int(argv[2], -1, 99, &s) != 0))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "thresholds BAT END [START]: END 1..100, START 0..END-1");
    rc = power_set_thresholds(G.root, argv[0], s, e);
    if (rc == -1)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid battery name or threshold values");
    if (rc == -2)
        return aipc_fail(r, AIPC_E_FAILED, "this battery has no charge-control thresholds on this platform");
    if (rc == -3)
        return aipc_fail(r, AIPC_E_FAILED, "the firmware refused the thresholds");
    aipc_reply_line(r, "%s charge end %d%s", argv[0], e, s >= 0 ? " (start set)" : "");
    return 0;
}

static int h_policy(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    (void)c; (void)w; (void)argc; (void)argv;
    aipc_reply_line(r, "lid_ac %s", power_action_name(G.pol.lid_ac));
    aipc_reply_line(r, "lid_battery %s", power_action_name(G.pol.lid_battery));
    aipc_reply_line(r, "lid_docked %s", power_action_name(G.pol.lid_docked));
    aipc_reply_line(r, "power_button %s", power_action_name(G.pol.power_button));
    aipc_reply_line(r, "low_battery_percent %d", G.pol.low_battery_percent);
    aipc_reply_line(r, "critical_battery_percent %d", G.pol.critical_battery_percent);
    aipc_reply_line(r, "critical_action %s", power_action_name(G.pol.critical_action));
    aipc_reply_line(r, "auto_profile %d", G.pol.auto_profile);
    return 0;
}

static int h_reload(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    int bad;

    (void)c; (void)w; (void)argc; (void)argv;
    bad = power_policy_load(G.root, &G.pol, stderr);
    aipc_reply_line(r, "reloaded, %d invalid line(s)", bad);
    return 0;
}

static const AipcMethod kMethods[] = {
    { "status",        AIPC_ACL_ANY,  0, 0, h_status,     "one-screen power summary" },
    { "battery",       AIPC_ACL_ANY,  0, 0, h_battery,    "power supplies" },
    { "thermal",       AIPC_ACL_ANY,  0, 0, h_thermal,    "thermal zones, throttle count, fan" },
    { "backlight",     AIPC_ACL_ANY,  0, 0, h_backlight,  "panel brightness" },
    { "sleepcaps",     AIPC_ACL_ANY,  0, 0, h_sleepcaps,  "suspend/hibernate capability and suspend statistics" },
    { "rfkill",        AIPC_ACL_ANY,  0, 0, h_rfkill,     "radio switches" },
    { "policy",        AIPC_ACL_ANY,  0, 0, h_policy,     "effective lid/button/battery policy" },
    { "brightness",    AIPC_ACL_ANY,  1, 1, h_bright_set, "brightness PERCENT (active user or root)" },
    { "brightness-step", AIPC_ACL_ANY, 1, 1, h_bright_step, "brightness-step DELTA (active user or root)" },
    { "profile",       AIPC_ACL_ANY,  1, 1, h_profile,    "profile power-saver|balanced|performance (active user or root)" },
    { "suspend",       AIPC_ACL_ANY,  0, 0, h_sleep,      "suspend to RAM (active user or root)" },
    { "hibernate",     AIPC_ACL_ANY,  0, 0, h_hibernate,  "hibernate (active user or root)" },
    { "rfkill-set",    AIPC_ACL_ANY,  2, 2, h_rfkill_set, "rfkill-set wlan|bluetooth|wwan|all|rfkillN block|unblock (active user or root)" },
    { "thresholds",    AIPC_ACL_ROOT, 2, 3, h_thresholds, "thresholds BAT END [START]" },
    { "reload",        AIPC_ACL_ROOT, 0, 0, h_reload,     "re-read /etc/aether/power.conf" },
};
static const AipcService kService = { "powerd", kMethods, sizeof(kMethods) / sizeof(kMethods[0]), 0 };

static void started(void *ctx)
{
    (void)ctx;
    G.last_ac = -2;
    load_counters();
    scan_events();
    if (G.pol.charge_end > 0) {
        PowerState ps;

        power_read(G.root, &ps);
        for (int i = 0; i < ps.nsupplies; i++)
            if (strcmp(ps.s[i].type, "Battery") == 0 && ps.s[i].thr_end >= 0) {
                int rc = power_set_thresholds(G.root, ps.s[i].name, -1, G.pol.charge_end);

                logf_("charge end threshold %d%% on %s: %s", G.pol.charge_end, ps.s[i].name, rc == 0 ? "applied" : "refused");
            }
    }
    sample();
    logf_("ready (lid %s, %d button device(s))", G.lid_closed ? "closed" : "open", G.nev);
}

static void stopping(void *ctx)
{
    (void)ctx;
    for (int i = 0; i < G.nev; i++)
        close(G.evfd[i]);
}

int main(int argc, char **argv)
{
    const char *ipc = NULL;
    AipcDaemon d;
    int bad;

    G.root = "";
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc)
            G.root = argv[++i];
        else if (strcmp(argv[i], "--ipc-dir") == 0 && i + 1 < argc)
            ipc = argv[++i];
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            puts("usage: aether-powerd [--root DIR] [--ipc-dir DIR]\n"
                 "  Power, lid/button, sleep, thermal, brightness and rfkill service \"powerd\" (docs/power.md).");
            return 0;
        } else {
            fprintf(stderr, "aether-powerd: unknown argument '%s'\n", argv[i]);
            return 2;
        }
    }
    bad = power_policy_load(G.root, &G.pol, stderr);
    if (bad)
        logf_("%d invalid line(s) in power.conf ignored", bad);
    memset(&d, 0, sizeof(d));
    d.name = "powerd";
    d.svc = &kService;
    d.sock_mode = 0666;
    d.tick_ms = 1000;
    d.tick = tick;
    d.started = started;
    d.extra_fds = extra_fds;
    d.extra_ready = extra_ready;
    d.stopping = stopping;
    return aipc_daemon_run(&d, ipc);
}
