#define _GNU_SOURCE
#include "aether_hwctl.h"
#include "../audio/audio.h"
#include "../hw/hw.h"
#include "../hwd/hwd_common.h"
#include "../ipc/aipc.h"
#include "../power/power.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#define EX_OK 0
#define EX_FAIL 1
#define EX_USAGE 2
#define EX_UNREACH 3

/* ----------------------------------------------------------------------------------------- helpers */

int hwctl_parse_level(const char *s, int *value, int *relative)
{
    char *end;
    long v;

    if (!s || !*s)
        return -1;
    *relative = (s[0] == '+' || s[0] == '-');
    v = strtol(s, &end, 10);
    if (*end || end == s || v < -100 || v > 100 || (!*relative && v < 0))
        return -1;
    *value = (int)v;
    return 0;
}

int hwctl_firmware_failures(const char *kmsg, char *out, size_t outsz)
{
    int n = 0;
    size_t used = 0;
    char *copy = strdup(kmsg ? kmsg : ""), *save = NULL, *ln;

    if (!copy || outsz == 0)
        return 0;
    out[0] = '\0';
    for (ln = strtok_r(copy, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        const char *p = strstr(ln, "Direct firmware load for ");
        char name[96];
        size_t l;

        if (p) {
            p += 25;
        } else if ((p = strstr(ln, "firmware: failed to load "))) {
            p += 25;
        } else if ((p = strstr(ln, "Failed to load firmware "))) {
            p += 24;
            if (*p == '"')
                p++;
        } else {
            continue;
        }
        l = strcspn(p, " \"\n:");
        if (l == 0 || l >= sizeof(name))
            continue;
        memcpy(name, p, l);
        name[l] = '\0';
        for (size_t i = 0; i < l; i++)
            if (!(isalnum((unsigned char)name[i]) || strchr("._-/+", name[i])))
                goto next;
        {
            char needle[100];

            snprintf(needle, sizeof(needle), "%s\n", name);
            if (strstr(out, needle))
                continue;                                      /* unique names only */
            if (used + l + 2 >= outsz)
                break;
            used += (size_t)snprintf(out + used, outsz - used, "%s\n", needle[0] ? name : "");
            n++;
        }
next:   ;
    }
    free(copy);
    return n;
}

static int usage_err(const char *t)
{
    fprintf(stderr, "usage: %s\n", t);
    return EX_USAGE;
}

static const char *ipc_dir_for(const char *root)
{
    static char d[300];
    const char *e = getenv("AETHER_IPC_DIR");

    if (root[0]) {
        snprintf(d, sizeof(d), "%s%s", root, AIPC_DEFAULT_DIR);
        return d;
    }
    return e && *e ? e : AIPC_DEFAULT_DIR;
}

/* One call to a daemon; prints its data lines. */
static int svc(const char *root, const char *service, const char *method, const char *a0, const char *a1, const char *a2)
{
    static char out[AIPC_REPLY_MAX];
    const char *args[3];
    int n = 0;
    char sock[300];
    AipcResult res;
    AipcCode c;

    if (a0) args[n++] = a0;
    if (a1) args[n++] = a1;
    if (a2) args[n++] = a2;
    if (aipc_socket_path(sock, sizeof(sock), ipc_dir_for(root), service) != 0) {
        fprintf(stderr, "aether: bad IPC directory\n");
        return EX_FAIL;
    }
    c = aipc_call(sock, method, args, n, 0, out, sizeof(out), &res);
    if (c != AIPC_OK) {
        fprintf(stderr, "aether: %s %s: %s%s%s\n", service, method, aipc_code_name(c), res.message[0] ? ": " : "", res.message);
        if (c == AIPC_E_UNAVAILABLE)
            fprintf(stderr, "aether: the %s service is not running; start it with `aether service start %s`\n", service, service);
        return aipc_exit_status(c);
    }
    fputs(out, stdout);
    return EX_OK;
}

/* ---------------------------------------------------------------------------------------------- hw */

static const char *prop_or(const HwDevice *d, const char *k, const char *def)
{
    const char *v = hw_prop(d, k);

    return v ? v : def;
}

static int hw_status(const char *root, int report)
{
    static HwInventory inv;
    struct utsname u;

    hw_scan(root, 0, &inv);
    if (report) {
        printf("# Aether hardware report\n");
        printf("system: %s %s%s%s\n", inv.system.vendor[0] ? inv.system.vendor : "?", inv.system.product[0] ? inv.system.product : "?",
               inv.system.board[0] ? " board " : "", inv.system.board);
        printf("cpu: %s (%d logical)\n", inv.cpu.model[0] ? inv.cpu.model : "?", inv.cpu.logical);
        if (uname(&u) == 0)
            printf("kernel: %s %s\n", u.release, u.machine);
        printf("memory_kb: %lld\n", inv.memory.total_kb);
    }
    printf("%-10s %5s %8s\n", "CLASS", "COUNT", "UNBOUND");
    for (int c = 0; c < HW_CLASS_COUNT; c++) {
        int cnt = 0;

        for (int i = 0; i < inv.ndevices; i++)
            if ((int)inv.devices[i].cls == c)
                cnt++;
        printf("%-10s %5d %8d\n", hw_class_name((HwClass)c), cnt, hw_count_unbound(&inv, (HwClass)c));
    }
    {
        int shown = 0;

        for (int i = 0; i < inv.ndevices; i++) {
            const HwDevice *d = &inv.devices[i];

            if (strcmp(hw_driver_status(d), "unbound") != 0)
                continue;
            if (!shown++)
                printf("\nDevices the kernel saw but no driver claimed:\n");
            printf("  %s %s  %s:%s  class %s  %s\n", hw_class_name(d->cls), d->id, prop_or(d, "vendor", "?"), prop_or(d, "device", prop_or(d, "product", "?")),
                   prop_or(d, "class", "?"), prop_or(d, "name", ""));
        }
        if (!shown)
            printf("\nEvery PCI and USB device the kernel saw has a driver bound.\n");
    }
    if (report) {
        printf("\n## devices\n");
        for (int i = 0; i < inv.ndevices; i++) {
            const HwDevice *d = &inv.devices[i];

            if (d->cls != HW_PCI && d->cls != HW_USB && d->cls != HW_GRAPHICS && d->cls != HW_NET && d->cls != HW_SOUND && d->cls != HW_VIDEO)
                continue;
            printf("%s %s ids=%s:%s driver=%s status=%s %s\n", hw_class_name(d->cls), d->id, prop_or(d, "vendor", "-"),
                   prop_or(d, "device", prop_or(d, "product", "-")), prop_or(d, "driver", "-"), hw_driver_status(d), prop_or(d, "name", ""));
        }
    }
    return EX_OK;
}

static int hw_firmware(const char *root)
{
    char path[PATH_MAX], *buf, names[4096];
    int fd, n;
    size_t used = 0, cap = 1 << 20;

    snprintf(path, sizeof(path), "%s/dev/kmsg", root);
    fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "aether: cannot read the kernel log (%s): %s (run as root)\n", path, strerror(errno));
        return EX_FAIL;
    }
    buf = malloc(cap);
    if (!buf) {
        close(fd);
        return EX_FAIL;
    }
    for (;;) {                                     /* /dev/kmsg returns one record per read; stop when it would block */
        ssize_t r;

        if (used + 8192 > cap)
            break;
        r = read(fd, buf + used, 8192);
        if (r <= 0)
            break;
        used += (size_t)r;
        buf[used++] = '\n';
    }
    buf[used < cap ? used : cap - 1] = '\0';
    close(fd);
    n = hwctl_firmware_failures(buf, names, sizeof(names));
    free(buf);
    if (n == 0) {
        printf("No firmware load failures in the kernel log.\n");
        return EX_OK;
    }
    printf("Firmware the kernel asked for and could not load (%d):\n%s", n, names);
    printf("Put the files in /lib/firmware (see docs/hardware.md: tools/stage-firmware.sh) and reboot.\n");
    return EX_FAIL;
}

static int cmd_hw(const char *root, int argc, char **argv)
{
    const char *sub = argc > 0 ? argv[0] : "status";

    if (strcmp(sub, "status") == 0 && argc <= 1) return hw_status(root, 0);
    if (strcmp(sub, "report") == 0 && argc == 1) return hw_status(root, 1);
    if (strcmp(sub, "firmware") == 0 && argc == 1) return hw_firmware(root);
    return usage_err("aether hw [status | report | firmware]     (device lists: `aether device list [CLASS]`)");
}

/* ---------------------------------------------------------------------------------------------- power */

static void print_power(const char *root)
{
    PowerState ps;
    ThermalState th;
    Backlight bl;
    PowerProfile pr;
    CpuPower cp;
    SleepCaps sc;

    power_read(root, &ps);
    power_thermal_read(root, &th);
    power_cpu_read(root, &cp);
    power_sleep_caps(root, &sc);
    printf("power source: %s\n", ps.on_ac == 1 ? "AC" : ps.on_ac == 0 ? "battery" : "unknown");
    if (ps.nbat) {
        printf("battery: %d%% %s", ps.capacity, ps.status);
        if (ps.minutes >= 0)
            printf(", about %dh%02dm %s", ps.minutes / 60, ps.minutes % 60, strcmp(ps.status, "Charging") == 0 ? "to full" : "left");
        if (ps.health >= 0)
            printf(", health %d%% of design capacity", ps.health);
        printf("\n");
    } else {
        printf("battery: none\n");
    }
    if (th.max_mC > -1000000)
        printf("temperature: %d.%d C (hottest of %d zone(s))%s\n", th.max_mC / 1000, (th.max_mC % 1000) / 100, th.nzones,
               th.max_mC >= THERMAL_CRITICAL_MC ? "  CRITICAL" : th.max_mC >= THERMAL_WARN_MC ? "  hot" : "");
    if (power_profile_current(root, &pr) == 0)
        printf("profile: %s (governor %s, epp %s)\n", power_profile_name(pr), cp.governor[0] ? cp.governor : "-", cp.epp[0] ? cp.epp : "-");
    if (power_backlight_read(root, &bl) == 0)
        printf("brightness: %d%% (%s)\n", bl.percent, bl.name);
    printf("sleep: suspend %s, hibernate %s - %s\n", sc.can_suspend ? "yes" : "no", sc.can_hibernate ? "yes" : "no", sc.verdict);
}

/* Devices whose disappearance after a resume is a bug: count per class and compare. */
static int snapshot_counts(const char *root, int *counts)
{
    static HwInventory inv;
    static const HwClass watch[] = { HW_BLOCK, HW_NET, HW_INPUT, HW_GRAPHICS, HW_SOUND, HW_VIDEO, HW_BACKLIGHT, HW_POWER, HW_RFKILL };

    hw_scan(root, 0, &inv);
    for (size_t k = 0; k < sizeof(watch) / sizeof(watch[0]); k++) {
        counts[k] = 0;
        for (int i = 0; i < inv.ndevices; i++)
            if (inv.devices[i].cls == watch[k])
                counts[k]++;
    }
    return (int)(sizeof(watch) / sizeof(watch[0]));
}

static int suspend_test(const char *root, int cycles, int secs)
{
    static const char *const names[] = { "block", "net", "input", "graphics", "sound", "video", "backlight", "power", "rfkill" };
    int pass = 0, fail = 0, before[16], after[16], nk;
    SuspendStats s0, s1;

    if (geteuid() != 0) {
        fprintf(stderr, "aether: power suspend-test must run as root\n");
        return EX_FAIL;
    }
    printf("Suspend test: %d cycle(s), wake alarm %d s. The machine WILL suspend.\n", cycles, secs);
    power_suspend_stats(root, &s0);
    for (int c = 1; c <= cycles; c++) {
        int ok = 1;

        nk = snapshot_counts(root, before);
        if (power_wakealarm(root, secs) != 0) {
            fprintf(stderr, "aether: no RTC wake alarm (/sys/class/rtc/rtc0/wakealarm): the machine would not wake by itself\n");
            return EX_FAIL;
        }
        fflush(stdout);
        if (power_suspend(root, NULL) != 0) {
            printf("cycle %d: FAIL suspend refused: %s\n", c, strerror(errno));
            fail++;
            continue;
        }
        sleep(3);                                    /* let drivers re-probe before comparing */
        snapshot_counts(root, after);
        for (int k = 0; k < nk; k++)
            if (after[k] < before[k]) {
                printf("cycle %d: FAIL %s devices %d -> %d after resume\n", c, names[k], before[k], after[k]);
                ok = 0;
            }
        if (ok) {
            printf("cycle %d: ok\n", c);
            pass++;
        } else {
            fail++;
        }
    }
    power_wakealarm(root, 0);
    power_suspend_stats(root, &s1);
    printf("\n%d/%d cycles passed", pass, cycles);
    if (s1.success >= 0 && s0.success >= 0)
        printf("; kernel suspend_stats: +%lld success, +%lld fail", s1.success - s0.success, s1.fail - s0.fail);
    if (s1.last_failed_dev[0])
        printf("; last failed device: %s (errno %lld)", s1.last_failed_dev, s1.last_failed_errno);
    printf("\nThis is a measurement on THIS machine only; it is not a general claim.\n");
    return fail ? EX_FAIL : EX_OK;
}

static int cmd_power(const char *root, int argc, char **argv)
{
    const char *sub = argc > 0 ? argv[0] : "status";
    static const char *U = "aether power [status | battery | thermal | profile [power-saver|balanced|performance] | policy | sleep |\n"
                           "              thresholds BAT END [START] | suspend | hibernate | suspend-test [N] [SECS] --yes]";

    if (strcmp(sub, "status") == 0 && argc <= 1) {
        print_power(root);
        return EX_OK;
    }
    if (strcmp(sub, "battery") == 0 && argc == 1) {
        PowerState ps;

        power_read(root, &ps);
        for (int i = 0; i < ps.nsupplies; i++) {
            const PowerSupply *s = &ps.s[i];

            printf("%s: %s", s->name, s->type);
            if (s->status[0]) printf(" %s", s->status);
            if (s->online >= 0) printf(" online=%d", s->online);
            if (s->capacity >= 0) printf(" %d%%", s->capacity);
            if (s->energy_full > 0 && s->energy_design > 0) printf(" full=%lld/%lld mWh", s->energy_full / 1000, s->energy_design / 1000);
            if (s->power_now > 0) printf(" draw=%lld mW", s->power_now / 1000);
            if (s->cycles >= 0) printf(" cycles=%d", s->cycles);
            if (s->thr_end >= 0) printf(" charge-limit=%d..%d%%", s->thr_start >= 0 ? s->thr_start : 0, s->thr_end);
            printf("\n");
        }
        if (ps.nsupplies == 0)
            printf("no power supplies exposed by the kernel\n");
        return EX_OK;
    }
    if ((strcmp(sub, "thermal") == 0) && argc == 1) {
        ThermalState th;

        power_thermal_read(root, &th);
        for (int i = 0; i < th.nzones; i++)
        {
            if (th.z[i].temp_mC == -1000000)
                printf("%s %-16s no valid reading (firmware placeholder)\n", th.z[i].name, th.z[i].type[0] ? th.z[i].type : "-");
            else
                printf("%s %-16s %d.%d C\n", th.z[i].name, th.z[i].type[0] ? th.z[i].type : "-", th.z[i].temp_mC / 1000, abs(th.z[i].temp_mC % 1000) / 100);
        }
        if (th.nzones == 0)
            printf("no thermal zones exposed by the kernel\n");
        if (th.throttle_events >= 0)
            printf("CPU thermal throttle events since boot: %lld\n", th.throttle_events);
        if (th.fan_max >= 0)
            printf("fan: state %d of %d\n", th.fan_state, th.fan_max);
        return EX_OK;
    }
    if (strcmp(sub, "profile") == 0 && argc == 1) {
        PowerProfile p;
        CpuPower c;

        power_cpu_read(root, &c);
        if (power_profile_current(root, &p) != 0) {
            printf("no cpufreq or platform profile interface on this machine\n");
            return EX_FAIL;
        }
        printf("%s\n", power_profile_name(p));
        return EX_OK;
    }
    if (strcmp(sub, "profile") == 0 && argc == 2) {
        PowerProfile p;

        if (power_profile_parse(argv[1], &p) != 0)
            return usage_err(U);
        return svc(root, "powerd", "profile", argv[1], NULL, NULL);
    }
    if (strcmp(sub, "policy") == 0 && argc == 1) return svc(root, "powerd", "policy", NULL, NULL, NULL);
    if (strcmp(sub, "sleep") == 0 && argc == 1) return svc(root, "powerd", "sleepcaps", NULL, NULL, NULL);
    if (strcmp(sub, "suspend") == 0 && argc == 1) return svc(root, "powerd", "suspend", NULL, NULL, NULL);
    if (strcmp(sub, "hibernate") == 0 && argc == 1) return svc(root, "powerd", "hibernate", NULL, NULL, NULL);
    if (strcmp(sub, "thresholds") == 0 && (argc == 3 || argc == 4))
        return svc(root, "powerd", "thresholds", argv[1], argv[2], argc == 4 ? argv[3] : NULL);
    if (strcmp(sub, "suspend-test") == 0) {
        int cycles = 5, secs = 15, yes = 0, k = 0;

        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--yes") == 0) { yes = 1; continue; }
            if (k == 0) cycles = atoi(argv[i]);
            else if (k == 1) secs = atoi(argv[i]);
            k++;
        }
        if (!yes || cycles < 1 || cycles > 500 || secs < 5 || secs > 600)
            return usage_err("aether power suspend-test [CYCLES 1..500] [SECS 5..600] --yes   (suspends this machine and wakes it by RTC alarm)");
        return suspend_test(root, cycles, secs);
    }
    return usage_err(U);
}

/* ------------------------------------------------------------------------------------------- display */

static int cmd_display(const char *root, int argc, char **argv)
{
    const char *sub = argc > 0 ? argv[0] : "status";
    static const char *U = "aether display [status | brightness [N|+N|-N] | mode [auto|single|mirror|extend|external]]";

    if (strcmp(sub, "brightness") == 0 && argc == 1) {
        Backlight b;

        if (power_backlight_read(root, &b) != 0) {
            fprintf(stderr, "aether: no controllable backlight\n");
            return EX_FAIL;
        }
        printf("%d%% (%lld of %lld, %s, %s)\n", b.percent, b.cur, b.max, b.name, b.type);
        return EX_OK;
    }
    if (strcmp(sub, "brightness") == 0 && argc == 2) {
        int v, rel;

        if (hwctl_parse_level(argv[1], &v, &rel) != 0)
            return usage_err(U);
        if (rel) {
            char s[16];

            snprintf(s, sizeof(s), "%d", v);
            return svc(root, "powerd", "brightness-step", s, NULL, NULL);
        }
        return svc(root, "powerd", "brightness", argv[1], NULL, NULL);
    }
    if (strcmp(sub, "mode") == 0 && argc == 2) {
        const char *rt = getenv("XDG_RUNTIME_DIR");
        char path[PATH_MAX], tmp[PATH_MAX + 8];
        FILE *f;
        static const char *const ok[] = { "auto", "single", "internal", "mirror", "extend", "external" };
        int good = 0;

        for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++)
            if (strcmp(argv[1], ok[i]) == 0)
                good = 1;
        if (!good)
            return usage_err(U);
        if (!rt || !*rt) {
            fprintf(stderr, "aether: XDG_RUNTIME_DIR is not set: run this from inside the graphical session\n");
            return EX_FAIL;
        }
        snprintf(path, sizeof(path), "%s/aether-display-request", rt);
        snprintf(tmp, sizeof(tmp), "%s.tmp", path);
        f = fopen(tmp, "w");
        if (!f || fprintf(f, "%s\n", argv[1]) < 0 || fclose(f) != 0 || rename(tmp, path) != 0) {
            fprintf(stderr, "aether: cannot write %s: %s\n", path, strerror(errno));
            return EX_FAIL;
        }
        printf("requested display mode '%s' (the compositor applies it within a second)\n", argv[1]);
        return EX_OK;
    }
    if (strcmp(sub, "status") == 0 && argc <= 1) {
        const char *rt = getenv("XDG_RUNTIME_DIR");
        char path[PATH_MAX], buf[1024];
        static HwInventory inv;

        if (rt && *rt) {
            snprintf(path, sizeof(path), "%s/aether-display-state", rt);
            if (hwd_read_str(path, buf, sizeof(buf)) == 0) {
                FILE *f = fopen(path, "r");
                int ch;

                while (f && (ch = fgetc(f)) != EOF)
                    putchar(ch);
                if (f)
                    fclose(f);
            } else {
                printf("(the compositor has not published its display state in this session)\n");
            }
        }
        hw_scan(root, 0, &inv);
        for (int i = 0; i < inv.ndevices; i++)
            if (inv.devices[i].cls == HW_GRAPHICS) {
                const char *m = hw_prop(&inv.devices[i], "modes");

                printf("%s driver=%s connected=%s modes=%s\n", inv.devices[i].id, prop_or(&inv.devices[i], "driver", "-"),
                       prop_or(&inv.devices[i], "connectors", "-"), m ? m : "-");
            }
        {
            Backlight b;

            if (power_backlight_read(root, &b) == 0)
                printf("brightness %d%%\n", b.percent);
        }
        return EX_OK;
    }
    return usage_err(U);
}

/* --------------------------------------------------------------------------------------------- audio */

static int cmd_audio(const char *root, int argc, char **argv)
{
    const char *sub = argc > 0 ? argv[0] : "status";
    static const char *U = "aether audio [status | cards | controls | route | volume N|+N|-N | mute [on|off|toggle] | mic-mute [on|off|toggle] | tone [left|right|both]]";

    if (strcmp(sub, "cards") == 0 && argc == 1) {
        AudioCard c[AUDIO_MAX_CARDS];
        int n = audio_cards(root, c, AUDIO_MAX_CARDS);

        for (int i = 0; i < n; i++)
            printf("card%d id=%s %s\n", c[i].index, c[i].id, c[i].name);
        if (n == 0)
            printf("no sound cards (kernel sound drivers did not bind a device)\n");
        return EX_OK;
    }
    if (strcmp(sub, "status") == 0 && argc == 1) return svc(root, "audiod", "status", NULL, NULL, NULL);
    if (strcmp(sub, "controls") == 0 && argc == 1) return svc(root, "audiod", "controls", NULL, NULL, NULL);
    if (strcmp(sub, "route") == 0 && argc == 1) return svc(root, "audiod", "route", NULL, NULL, NULL);
    if (strcmp(sub, "volume") == 0 && argc == 2) {
        int v, rel;

        if (hwctl_parse_level(argv[1], &v, &rel) != 0)
            return usage_err(U);
        if (rel) {
            char s[16];

            snprintf(s, sizeof(s), "%d", v);
            return svc(root, "audiod", "volume-step", s, NULL, NULL);
        }
        return svc(root, "audiod", "volume", argv[1], NULL, NULL);
    }
    if (strcmp(sub, "mute") == 0 && argc <= 2) return svc(root, "audiod", "mute", argc == 2 ? argv[1] : "toggle", NULL, NULL);
    if (strcmp(sub, "mic-mute") == 0 && argc <= 2) return svc(root, "audiod", "mic-mute", argc == 2 ? argv[1] : "toggle", NULL, NULL);
    if (strcmp(sub, "tone") == 0 && argc <= 2) return svc(root, "audiod", "tone", argc == 2 ? argv[1] : NULL, NULL, NULL);
    return usage_err(U);
}

/* --------------------------------------------------------------------------------------------- rfkill */

static int cmd_rfkill(const char *root, int argc, char **argv)
{
    const char *sub = argc > 0 ? argv[0] : "list";

    if (strcmp(sub, "list") == 0 && argc <= 1) {
        RfkillDev d[POWER_MAX_RFKILL];
        int n = power_rfkill_list(root, d, POWER_MAX_RFKILL);

        for (int i = 0; i < n; i++)
            printf("%s %-10s %-24s soft=%s hard=%s\n", d[i].id, d[i].type, d[i].name, d[i].soft ? "blocked" : "unblocked", d[i].hard ? "BLOCKED (hardware switch)" : "unblocked");
        if (n == 0)
            printf("no radio switches exposed by the kernel\n");
        return EX_OK;
    }
    if ((strcmp(sub, "block") == 0 || strcmp(sub, "unblock") == 0) && argc == 2)
        return svc(root, "powerd", "rfkill-set", argv[1], sub, NULL);
    return usage_err("aether rfkill [list | block wlan|bluetooth|wwan|all|rfkillN | unblock wlan|bluetooth|wwan|all|rfkillN]");
}

/* ------------------------------------------------------------------------------------------- usb, hotplug */

static int cmd_usb(const char *root, int argc, char **argv)
{
    const char *sub = argc > 0 ? argv[0] : "list";
    static const char *U = "aether usb [list | mount DEVICE | umount DEVICE|MOUNTPOINT | eject DEVICE]";

    if (strcmp(sub, "list") == 0 && argc <= 1) {
        static HwInventory inv;
        int n = 0;

        hw_scan(root, 0, &inv);
        for (int i = 0; i < inv.ndevices; i++) {
            const HwDevice *d = &inv.devices[i];

            if (d->cls != HW_USB)
                continue;
            printf("usb %-8s %s:%s %-5s %s driver=%s %s\n", d->id, prop_or(d, "vendor", "?"), prop_or(d, "product", "?"), prop_or(d, "speed", "?"),
                   prop_or(d, "name", ""), prop_or(d, "driver", "-"), hw_driver_status(d));
            n++;
        }
        if (!n)
            printf("no USB devices\n");
        printf("\nRemovable storage:\n");
        return svc(root, "stored", "removable", NULL, NULL, NULL);
    }
    if (strcmp(sub, "mount") == 0 && argc == 2) return svc(root, "stored", "usb-mount", argv[1], NULL, NULL);
    if (strcmp(sub, "umount") == 0 && argc == 2) return svc(root, "stored", "usb-umount", argv[1], NULL, NULL);
    if (strcmp(sub, "eject") == 0 && argc == 2) return svc(root, "stored", "usb-umount", argv[1], "eject", NULL);
    return usage_err(U);
}

static int cmd_hotplug(const char *root, int argc, char **argv)
{
    const char *sub = argc > 0 ? argv[0] : "status";

    if (strcmp(sub, "status") == 0 && argc <= 1) return svc(root, "hotplugd", "status", NULL, NULL, NULL);
    if (strcmp(sub, "events") == 0 && argc == 1) return svc(root, "hotplugd", "events", NULL, NULL, NULL);
    if (strcmp(sub, "rescan") == 0 && argc == 1) return svc(root, "hotplugd", "rescan", NULL, NULL, NULL);
    return usage_err("aether hotplug [status | events | rescan]");
}

int aether_hwctl_command(const char *root, const char *cmd, int argc, char **argv)
{
    if (!root)
        root = "";
    if (strcmp(cmd, "hw") == 0) return cmd_hw(root, argc, argv);
    if (strcmp(cmd, "power") == 0) return cmd_power(root, argc, argv);
    if (strcmp(cmd, "thermal") == 0 && argc == 0) { char *a[1] = { (char *)"thermal" }; return cmd_power(root, 1, a); }
    if (strcmp(cmd, "display") == 0) return cmd_display(root, argc, argv);
    if (strcmp(cmd, "audio") == 0) return cmd_audio(root, argc, argv);
    if (strcmp(cmd, "rfkill") == 0) return cmd_rfkill(root, argc, argv);
    if (strcmp(cmd, "usb") == 0) return cmd_usb(root, argc, argv);
    if (strcmp(cmd, "hotplug") == 0) return cmd_hotplug(root, argc, argv);
    return -1;
}

void aether_hwctl_usage(FILE *o)
{
    fprintf(o,
        "  hw [status | report | firmware]     devices by class, which have no driver, kernel firmware failures, a paste-able report\n"
        "  power [status | battery | thermal | profile [NAME] | policy | sleep | thresholds BAT END [START] | suspend | hibernate]\n"
        "        suspend-test [N] [SECS] --yes     N suspend/resume cycles with an RTC wake, checking devices come back\n"
        "  thermal                             temperatures, throttle events, fan\n"
        "  display [status | brightness [N|+N|-N] | mode [auto|single|mirror|extend|external]]\n"
        "  audio [status | cards | controls | route | volume N|+N|-N | mute | mic-mute | tone [left|right|both]]\n"
        "  rfkill [list | block|unblock wlan|bluetooth|wwan|all|rfkillN]\n"
        "  usb [list | mount DEV | umount DEV|MOUNTPOINT | eject DEV]\n"
        "  hotplug [status | events | rescan]\n");
}
