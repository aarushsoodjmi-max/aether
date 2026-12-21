/*
 * aether - unified administration CLI (docs/cli.md).
 *
 * A thin front end over the documented component interfaces; it owns no state:
 *   service ...   init control socket (/run/aether.sock) and the ASS socket
 *   config ...    /etc/aether (core config library, config_edit.c)
 *   system/log    /run/aether/boot-status, /var/log/aether, ASS socket
 *   device ...    sysfs/procfs through src/hw
 * Exit codes: 0 ok, 1 failed, 2 usage, 3 a required component is unreachable.
 * `system health`: 0 healthy, 1 degraded, 3 unknown, 4 critical.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#include "../core/config.h"
#include "../core/service.h"
#include "../hw/hw.h"
#include "../svc/ass.h"
#include "aether_sys.h"

#define EX_FAIL 1
#define EX_USAGE 2
#define EX_UNREACH 3

static const char *g_root = "";
static int g_json;

static const char *p(char *buf, size_t n, const char *tail)
{
    snprintf(buf, n, "%s%s", g_root, tail);
    return buf;
}

static const char *cfg_dir(char *buf, size_t n)
{
    const char *e = getenv("AETHER_CONFIG_DIR");

    return e ? (snprintf(buf, n, "%s", e), buf) : p(buf, n, "/etc/aether");
}

static int valid_name(const char *s)
{
    size_t n = s ? strlen(s) : 0;

    if (n == 0 || n > 63)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)s[i]) && s[i] != '-' && s[i] != '_')
            return 0;
    return 1;
}

/* ---------------------------------------------------------------- sockets */

/* One request/reply on a unix socket. Returns 0 and the reply in out, or
 * -1 with errno set (ECONNREFUSED/ENOENT/EACCES = unreachable). */
static int rpc(const char *sock, const char *req, char *out, size_t outsz)
{
    struct sockaddr_un sa;
    struct timeval tv = { 5, 0 };
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    size_t got = 0;
    ssize_t n;

    if (fd < 0)
        return -1;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(sock) >= sizeof(sa.sun_path)) {
        close(fd);
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(sa.sun_path, sock);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        int e = errno;

        close(fd);
        errno = e;
        return -1;
    }
    if (write(fd, req, strlen(req)) < 0) {
        close(fd);
        return -1;
    }
    shutdown(fd, SHUT_WR);
    while (got + 1 < outsz && (n = read(fd, out + got, outsz - 1 - got)) > 0)
        got += (size_t)n;
    out[got] = '\0';
    close(fd);
    return 0;
}

static int ass_rpc(const char *req, char *out, size_t sz)
{
    char path[PATH_MAX], d[PATH_MAX];
    const char *run = getenv("AETHER_ASS_RUN");
    int n = snprintf(path, sizeof(path), "%s/ass.sock", run ? run : p(d, sizeof(d), "/run/aether/ass"));

    if (n < 0 || (size_t)n >= sizeof(path))
        return -1;                              /* path too long: treat as unreachable */
    return rpc(path, req, out, sz);
}

static int init_rpc(const char *req, char *out, size_t sz)
{
    char d[PATH_MAX];
    const char *s = getenv("AETHER_CTL_SOCK");

    return rpc(s ? s : p(d, sizeof(d), "/run/aether.sock"), req, out, sz);
}

static const char *why_unreachable(void)
{
    return (errno == EACCES || errno == EPERM) ? "permission denied (run as root)"
                                               : "not running or not reachable";
}

/* ---------------------------------------------------------------- helpers */

static void tail_file(const char *path, int lines, FILE *out)
{
    static char buf[65536];
    FILE *f = fopen(path, "r");
    long size;
    size_t n;
    char *start;
    int nl = 0;

    if (!f)
        return;
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    if (size > (long)sizeof(buf) - 1)
        size = (long)sizeof(buf) - 1;
    fseek(f, -size, SEEK_END);
    n = fread(buf, 1, (size_t)size, f);
    fclose(f);
    buf[n] = '\0';
    start = buf + n;
    while (start > buf) {
        if (start[-1] == '\n' && start != buf + n && ++nl >= lines)
            break;
        start--;
    }
    fputs(start, out);
    if (n && buf[n - 1] != '\n')
        fputc('\n', out);
}

static int read_kv(const char *path, const char *key, char *out, size_t sz)
{
    char line[256];
    size_t kl = strlen(key);
    FILE *f = fopen(path, "r");

    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f))
        if (strncmp(line, key, kl) == 0 && line[kl] == '=') {
            line[strcspn(line, "\n")] = '\0';
            snprintf(out, sz, "%s", line + kl + 1);
            fclose(f);
            return 0;
        }
    fclose(f);
    return -1;
}

static void fmt_uptime(char *o, size_t n)
{
    double up = 0;
    FILE *f = fopen("/proc/uptime", "r");
    long s;

    if (f) {
        if (fscanf(f, "%lf", &up) != 1)
            up = 0;
        fclose(f);
    }
    s = (long)up;
    snprintf(o, n, "%ldd %ldh %ldm %lds", s / 86400, s % 86400 / 3600, s % 3600 / 60, s % 60);
}

/* ---------------------------------------------------------------- service */

typedef struct { char name[64], mgr[8], state[16], pid[12], enabled[8], restarts[16]; } SvcRow;

static int tok(const char *line, const char *key, char *out, size_t sz)
{
    const char *k = strstr(line, key);
    size_t n;

    if (!k || (k != line && k[-1] != ' '))
        return -1;
    k += strlen(key);
    n = strcspn(k, " \n");
    snprintf(out, sz, "%.*s", (int)n, k);
    return 0;
}

static int parse_rows(const char *reply, const char *mgr, SvcRow *rows, int max, int n)
{
    char tmp[4096], *save = NULL, *line;

    snprintf(tmp, sizeof(tmp), "%s", reply);
    for (line = strtok_r(tmp, "\n", &save); line && n < max; line = strtok_r(NULL, "\n", &save)) {
        SvcRow *r = &rows[n];

        if (strncmp(line, "error:", 6) == 0)
            return n;
        memset(r, 0, sizeof(*r));
        if (sscanf(line, "%63s %15s", r->name, r->state) != 2)
            continue;
        snprintf(r->mgr, sizeof(r->mgr), "%s", mgr);
        if (tok(line, "pid=", r->pid, sizeof(r->pid)) != 0)
            snprintf(r->pid, sizeof(r->pid), "-");
        if (tok(line, "enabled=", r->enabled, sizeof(r->enabled)) != 0)
            snprintf(r->enabled, sizeof(r->enabled), "boot");
        if (tok(line, "restarts=", r->restarts, sizeof(r->restarts)) != 0)
            snprintf(r->restarts, sizeof(r->restarts), "-");
        n++;
    }
    return n;
}

/* Fill rows from both managers. *ass_ok / *init_ok say who answered. */
static int collect(SvcRow *rows, int max, int *ass_ok, int *init_ok)
{
    char buf[4096];
    int n = 0;

    *ass_ok = ass_rpc("list\n", buf, sizeof(buf)) == 0 && strncmp(buf, "error:", 6) != 0;
    if (*ass_ok)
        n = parse_rows(buf, "ass", rows, max, n);
    *init_ok = init_rpc("list\n", buf, sizeof(buf)) == 0 && strncmp(buf, "error:", 6) != 0;
    if (*init_ok)
        n = parse_rows(buf, "init", rows, max, n);
    return n;
}

static int cmd_service(int argc, char **argv)
{
    char buf[8192];
    const char *sub = argc > 0 ? argv[0] : "";

    if (strcmp(sub, "list") == 0) {
        SvcRow rows[160];
        int a, i, n = collect(rows, 160, &a, &i);

        if (!a && !i) {
            fprintf(stderr, "aether: no service manager reachable (%s)\n", why_unreachable());
            return EX_UNREACH;
        }
        printf("%-20s %-5s %-11s %-7s %-8s %s\n", "NAME", "MGR", "STATE", "PID", "ENABLED", "RESTARTS");
        for (int k = 0; k < n; k++)
            printf("%-20s %-5s %-11s %-7s %-8s %s\n", rows[k].name, rows[k].mgr, rows[k].state,
                   rows[k].pid, rows[k].enabled, rows[k].restarts);
        if (!a)
            fprintf(stderr, "aether: warning: Aether System Services not reachable; only init services shown\n");
        return 0;
    }
    {
        /* v0.3: package-provided services (register/unregister/available/check/sync), src/cli/aether_sys.c */
        int rc;

        if (strcmp(sub, "unregister") == 0 && argc == 2 && valid_name(argv[1]) && g_root[0] == '\0') {
            char req[128];

            /* never leave a running process whose definition is about to disappear */
            snprintf(req, sizeof(req), "stop %s\n", argv[1]);
            (void)ass_rpc(req, buf, sizeof(buf));
        }
        rc = aether_sys_service(g_root, argc, argv);
        if (rc >= 0)
            return rc;
    }
    if (argc != 2 || !valid_name(argv[1])) {
        fprintf(stderr, "usage: aether service list | status|start|stop|restart|enable|disable NAME\n"
                        "       aether service available | register NAME | unregister NAME | check | sync\n");
        return EX_USAGE;
    }
    {
        char req[128];
        int is_toggle = strcmp(sub, "enable") == 0 || strcmp(sub, "disable") == 0;
        int known = is_toggle || strcmp(sub, "status") == 0 || strcmp(sub, "start") == 0 ||
                    strcmp(sub, "stop") == 0 || strcmp(sub, "restart") == 0;

        if (!known) {
            fprintf(stderr, "aether: unknown service command '%s'\n", sub);
            return EX_USAGE;
        }
        snprintf(req, sizeof(req), "%s %s\n", sub, argv[1]);
        if (ass_rpc(req, buf, sizeof(buf)) == 0 && strncmp(buf, "error: unknown service", 22) != 0) {
            int bad = strncmp(buf, "error:", 6) == 0;

            fputs(buf, bad ? stderr : stdout);
            return bad ? EX_FAIL : 0;
        }
        /* not an ASS service (or ASS down): try init's own services */
        if (is_toggle) {
            fprintf(stderr, "aether: %s: not an ASS service; init-managed services are fixed by "
                            "/etc/aether/services and the boot target\n", argv[1]);
            return EX_FAIL;
        }
        if (init_rpc(req, buf, sizeof(buf)) != 0) {
            fprintf(stderr, "aether: cannot reach any service manager (%s)\n", why_unreachable());
            return EX_UNREACH;
        }
        if (strncmp(buf, "error:", 6) == 0) {
            fputs(buf, stderr);
            return EX_FAIL;
        }
        fputs(buf, stdout);
        return 0;
    }
}

/* ----------------------------------------------------------------- config */

static void ass_issue(void *ctx, const char *file, const char *msg)
{
    (*(int *)ctx)++;
    fprintf(stderr, "ass: %s: %s\n", file, msg);
}

static int cmd_config(int argc, char **argv)
{
    char dir[PATH_MAX], bak[PATH_MAX], err[256];
    const char *sub = argc > 0 ? argv[0] : "";
    AetherConfig cfg;
    AetherConfigReport rep;

    cfg_dir(dir, sizeof(dir));
    p(bak, sizeof(bak), "/var/lib/aether/config-backup");
    if (strcmp(sub, "show") == 0) {
        static char text[8192];

        aether_config_load(dir, &cfg, &rep);
        aether_config_format(&cfg, text, sizeof(text));
        fputs(text, stdout);
        aether_config_print_issues(stderr, &rep, "aether: ");
        return 0;
    }
    if (strcmp(sub, "validate") == 0) {
        int problems, rejected = 0, ass_bad = 0, nsvc;
        char sd[PATH_MAX], ad[PATH_MAX];
        AetherService *svcs = calloc(MAX_SERVICES, sizeof(*svcs));
        AssDef *defs = calloc(ASS_MAX_SERVICES, sizeof(*defs));
        AssGraph *g = calloc(1, sizeof(*g));
        int con = -1, nd;

        if (!svcs || !defs || !g)
            return EX_FAIL;
        problems = aether_config_load(dir, &cfg, &rep);
        aether_config_print_issues(stderr, &rep, "core: ");
        printf("core configuration: %s\n", problems ? "PROBLEMS" : "ok");

        nsvc = service_load_dir(p(sd, sizeof(sd), "/etc/aether/services"), svcs, MAX_SERVICES, &con, &rejected);
        printf("init services: %d valid, %d rejected%s\n", nsvc < 0 ? 0 : nsvc, rejected,
               nsvc < 0 ? " (directory unreadable)" : "");
        if (nsvc > 0 && service_order(svcs, nsvc, &con) < 0) {
            printf("init services: dependency problem (cycle or missing dependency)\n");
            rejected++;
        }
        nd = ass_load_dir(p(ad, sizeof(ad), "/etc/aether/ass/services"), defs, ASS_MAX_SERVICES, ass_issue, &ass_bad, &rejected);
        if (nd >= 0) {
            int unusable = ass_graph_build(defs, nd, g);

            for (int i = 0; i < nd; i++)
                if (g->status[i] != ASS_NODE_OK)
                    fprintf(stderr, "ass: %s: %s\n", defs[i].name, g->message[i]);
            printf("ASS services: %d loaded, %d invalid file(s), %d with dependency problems\n", nd, ass_bad, unusable);
            ass_bad += unusable;
        } else {
            printf("ASS services: definitions directory not present\n");
        }
        free(svcs);
        free(defs);
        free(g);
        return (problems || rejected || ass_bad) ? EX_FAIL : 0;
    }
    if (strcmp(sub, "set") == 0 && argc == 3) {
        int r = aether_config_set(dir, argv[1], argv[2], err, sizeof(err));

        if (r < 0) {
            fprintf(stderr, "aether: config set: %s\n", err);
            return EX_FAIL;
        }
        printf("%s = %s%s\n", argv[1], argv[2], r == 1 ? " (unchanged)" : "");
        if (r == 0)
            printf("takes effect at next boot (previous file kept as *.bak)\n");
        return 0;
    }
    if (strcmp(sub, "backup") == 0) {
        int r = aether_config_backup(dir, bak, err, sizeof(err));

        if (r < 0) {
            fprintf(stderr, "aether: config backup: %s\n", err);
            return EX_FAIL;
        }
        printf("backed up %d file(s) to %s\n", r, bak);
        return 0;
    }
    if (strcmp(sub, "restore") == 0) {
        int r;

        if (argc != 2 || strcmp(argv[1], "--yes") != 0) {
            fprintf(stderr, "aether: config restore replaces the files in %s with those in %s;\n"
                            "current files are kept as *.pre-restore. Repeat with --yes to proceed.\n", dir, bak);
            return EX_USAGE;
        }
        r = aether_config_restore(dir, bak, err, sizeof(err));
        if (r < 0) {
            fprintf(stderr, "aether: config restore: %s\n", err);
            return EX_FAIL;
        }
        printf("restored %d file(s) from %s\n", r, bak);
        return 0;
    }
    fprintf(stderr, "usage: aether config show | validate | set KEY VALUE | backup | restore --yes\n");
    return EX_USAGE;
}

/* ----------------------------------------------------------------- device */

static int cmd_device(int argc, char **argv)
{
    static HwInventory inv;
    static char buf[65536];
    const char *sub = argc > 0 ? argv[0] : "";
    unsigned classes = 0, flags = 0;
    int n;

    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "--all") == 0)
            flags |= HW_SCAN_VIRTUAL;
    hw_scan(g_root, flags, &inv);
    if (strcmp(sub, "list") == 0) {
        for (int i = 1; i < argc; i++) {
            HwClass c;

            if (argv[i][0] == '-')
                continue;
            if (hw_class_parse(argv[i], &c) != 0) {
                fprintf(stderr, "aether: unknown device class '%s' (block net input graphics pci power thermal backlight rfkill sound video usb)\n", argv[i]);
                return EX_USAGE;
            }
            classes |= 1u << c;
        }
        n = g_json ? hw_format_json(&inv, classes, buf, sizeof(buf))
                   : hw_format_text(&inv, classes, buf, sizeof(buf));
        if (n < 0) {
            fprintf(stderr, "aether: device list too large\n");
            return EX_FAIL;
        }
        fputs(buf, stdout);
        return 0;
    }
    if (strcmp(sub, "info") == 0 && argc >= 2) {
        const HwDevice *d = hw_find(&inv, argv[1]);

        if (!d) {
            fprintf(stderr, "aether: no such device '%s' (try CLASS:ID if the id is ambiguous)\n", argv[1]);
            return EX_FAIL;
        }
        hw_format_device(d, buf, sizeof(buf));
        fputs(buf, stdout);
        return 0;
    }
    if (strcmp(sub, "snapshot") == 0) {
        char path[PATH_MAX], tmp[PATH_MAX + 8];
        FILE *f;

        p(path, sizeof(path), "/run/aether/devices.json");
        snprintf(tmp, sizeof(tmp), "%s.tmp", path);
        n = hw_format_json(&inv, 0, buf, sizeof(buf));
        f = n > 0 ? fopen(tmp, "w") : NULL;
        if (!f || fwrite(buf, 1, (size_t)n, f) != (size_t)n || fclose(f) != 0 || rename(tmp, path) != 0) {
            fprintf(stderr, "aether: cannot write %s: %s\n", path, strerror(errno));
            return EX_FAIL;
        }
        chmod(path, 0644);
        printf("%d device(s) written to %s\n", inv.ndevices, path);
        return 0;
    }
    fprintf(stderr, "usage: aether device list [CLASS] [--json] [--all] | info DEVICE | snapshot\n");
    return EX_USAGE;
}

/* -------------------------------------------------------------------- log */

static int opt_lines(int argc, char **argv, int from)
{
    int n = 50;

    for (int i = from; i + 1 < argc; i++)
        if (strcmp(argv[i], "-n") == 0) {
            n = atoi(argv[i + 1]);
            if (n < 1) n = 1;
            if (n > 1000) n = 1000;
        }
    return n;
}

static int cmd_log(int argc, char **argv)
{
    char path[PATH_MAX], d[PATH_MAX];
    const char *sub = argc > 0 ? argv[0] : "";

    if (strcmp(sub, "boot") == 0) {
        p(path, sizeof(path), "/var/log/aether/boot.log");
        if (access(path, R_OK) != 0) {
            fprintf(stderr, "aether: no boot log (%s): %s\n", path, strerror(errno));
            return EX_FAIL;
        }
        tail_file(path, opt_lines(argc, argv, 1), stdout);
        return 0;
    }
    if (strcmp(sub, "service") == 0 && argc >= 2) {
        char req[128], buf[16384];
        int lines = opt_lines(argc, argv, 2);

        if (!valid_name(argv[1])) {
            fprintf(stderr, "aether: invalid service name\n");
            return EX_USAGE;
        }
        snprintf(req, sizeof(req), "logs %s %d\n", argv[1], lines);
        if (ass_rpc(req, buf, sizeof(buf)) == 0 && strncmp(buf, "error:", 6) != 0) {
            fputs(buf, stdout);
            return 0;
        }
        /* ASS down or not an ASS service: the per-service file, else init's shared log */
        int pn = snprintf(path, sizeof(path), "%s/%s.log", p(d, sizeof(d), "/var/log/aether/ass"), argv[1]);

        if (pn > 0 && (size_t)pn < sizeof(path) && access(path, R_OK) == 0) {
            tail_file(path, lines, stdout);
            return 0;
        }
        {
            AetherConfig cfg;
            char dir[PATH_MAX], lf[PATH_MAX];

            aether_config_load(cfg_dir(dir, sizeof(dir)), &cfg, NULL);
            p(lf, sizeof(lf), cfg.logging.file);
            if (access(lf, R_OK) == 0) {
                fprintf(stderr, "aether: %s has no log of its own; init-managed services share %s\n", argv[1], lf);
                tail_file(lf, lines, stdout);
                return 0;
            }
        }
        fprintf(stderr, "aether: no log for service '%s'\n", argv[1]);
        return EX_FAIL;
    }
    fprintf(stderr, "usage: aether log boot [-n N] | service NAME [-n N]\n");
    return EX_USAGE;
}

/* ----------------------------------------------------------------- system */

static void print_info(FILE *o)
{
    AetherConfig cfg;
    char dir[PATH_MAX], host[64] = "?", up[64], rel[256] = "";
    struct utsname u;
    static HwInventory inv;

    aether_config_load(cfg_dir(dir, sizeof(dir)), &cfg, NULL);
    gethostname(host, sizeof(host));
    fmt_uptime(up, sizeof(up));
    hw_scan(g_root, 0, &inv);
    if (uname(&u) == 0)
        snprintf(rel, sizeof(rel), "%.64s %.64s (%.64s)", u.sysname, u.release, u.machine);
    fprintf(o, "system:   %s\nhostname: %s (configured: %s)\nkernel:   %s\nuptime:   %s\n",
            cfg.system.system_name, host, cfg.system.hostname, rel, up);
    fprintf(o, "cpu:      %s (%d logical)\n", inv.cpu.model[0] ? inv.cpu.model : "unknown", inv.cpu.logical);
    if (inv.memory.total_kb >= 0)
        fprintf(o, "memory:   %lld MiB total, %lld MiB available\n", inv.memory.total_kb / 1024,
                inv.memory.available_kb >= 0 ? inv.memory.available_kb / 1024 : -1LL);
    if (inv.system.product[0])
        fprintf(o, "hardware: %s %s\n", inv.system.vendor, inv.system.product);
}

static void rootfs_line(FILE *o, int *warn)
{
    struct statvfs sv;
    char fs[64] = "?", line[256];
    FILE *f = fopen("/proc/mounts", "r");

    if (f) {
        while (fgets(line, sizeof(line), f)) {
            char dev[64], mp[64], type[32];

            if (sscanf(line, "%63s %63s %31s", dev, mp, type) == 3 && strcmp(mp, "/") == 0)
                snprintf(fs, sizeof(fs), "%s", type);   /* last "/" entry wins */
        }
        fclose(f);
    }
    if (statvfs(g_root[0] ? g_root : "/", &sv) != 0) {
        fprintf(o, "rootfs:   unavailable\n");
        return;
    }
    {
        unsigned long long total = (unsigned long long)sv.f_blocks * sv.f_frsize;
        unsigned long long avail = (unsigned long long)sv.f_bavail * sv.f_frsize;

        fprintf(o, "rootfs:   %s, %llu MiB total, %llu MiB free%s\n", fs, total >> 20, avail >> 20,
                (sv.f_flag & ST_RDONLY) ? ", READ-ONLY" : "");
        if (total && (avail * 20 < total) && fs[0] != 't')   /* <5% free; tmpfs/ramfs sizes are elastic */
            *warn = 1;
    }
}

static void print_status(FILE *o)
{
    char d[PATH_MAX], bs[PATH_MAX], v[128], buf[4096], up[64];
    SvcRow rows[160];
    int a, i, n, running = 0, bad = 0, w = 0;

    p(bs, sizeof(bs), "/run/aether/boot-status");
    if (read_kv(bs, "target", v, sizeof(v)) == 0) {
        char src[32] = "?", stg[32] = "?", deg[8] = "?";

        read_kv(bs, "target_source", src, sizeof(src));
        read_kv(bs, "stage", stg, sizeof(stg));
        read_kv(bs, "degraded", deg, sizeof(deg));
        fprintf(o, "boot:     target %s (from %s), stage %s, degraded: %s\n", v, src, stg, deg);
    } else {
        fprintf(o, "boot:     status unavailable (%s)\n", bs);
    }
    fmt_uptime(up, sizeof(up));
    fprintf(o, "uptime:   %s\n", up);
    aether_sys_status(g_root, o);
    n = collect(rows, 160, &a, &i);
    for (int k = 0; k < n; k++) {
        if (strcmp(rows[k].state, "running") == 0 || strcmp(rows[k].state, "exited") == 0 ||
            strcmp(rows[k].state, "active") == 0)
            running++;
        else
            bad++;
    }
    fprintf(o, "services: %d listed (init %s, ASS %s)\n", n, i ? "ok" : "unreachable", a ? "ok" : "unreachable");
    for (int k = 0; k < n; k++)
        if (strncmp(rows[k].state, "fail", 4) == 0 || strcmp(rows[k].state, "unusable") == 0 ||
            strcmp(rows[k].state, "restarting") == 0)
            fprintf(o, "  attention: %s (%s) %s\n", rows[k].name, rows[k].mgr, rows[k].state);
    (void)running; (void)bad;
    if (a && ass_rpc("health\n", buf, sizeof(buf)) == 0)
        fputs(buf, o);
    rootfs_line(o, &w);
    (void)d;
}

static int cmd_health(void)
{
    char bs[PATH_MAX], v[128], buf[4096];
    SvcRow rows[160];
    int a, i, n, degraded = 0, critical = 0, known = 0, warn = 0;
    static HwInventory inv;
    char target[32] = "multi-user";

    p(bs, sizeof(bs), "/run/aether/boot-status");
    if (read_kv(bs, "degraded", v, sizeof(v)) == 0) {
        known = 1;
        read_kv(bs, "target", target, sizeof(target));
        printf("[%s] boot: %s\n", strcmp(v, "yes") == 0 ? "warn" : " ok", strcmp(v, "yes") == 0 ? "degraded" : "clean");
        if (strcmp(v, "yes") == 0) {
            degraded = 1;
            if (read_kv(bs, "first_problem", v, sizeof(v)) == 0)
                printf("       first problem: %s\n", v);
        }
    } else {
        printf("[ ? ] boot: status unavailable\n");
    }
    n = collect(rows, 160, &a, &i);
    if (!i && !a) {
        printf("[ ? ] services: no manager reachable (%s)\n", why_unreachable());
    } else {
        known = 1;
        for (int k = 0; k < n; k++)
            if (strcmp(rows[k].mgr, "init") == 0 && strcmp(rows[k].state, "running") != 0 &&
                strcmp(rows[k].state, "stopped") != 0 && strcmp(rows[k].state, "exited") != 0 &&
                strcmp(rows[k].state, "inactive") != 0) {
                printf("[warn] init service %s is %s\n", rows[k].name, rows[k].state);
                degraded = 1;
            }
        if (a && ass_rpc("health\n", buf, sizeof(buf)) == 0) {
            int ok = strstr(buf, "health: ok") != NULL;

            printf("[%s] ASS: %s", ok ? " ok" : "warn", ok ? "healthy\n" : "degraded\n");
            if (!ok) {
                char *at = strstr(buf, "attention: ");

                if (at)
                    printf("       %.*s\n", (int)strcspn(at, "\n"), at);
                degraded = 1;
            }
        } else if (strcmp(target, "rescue") != 0) {
            printf("[FAIL] ASS: not reachable (expected in target %s)\n", target);
            critical = 1;
        }
    }
    hw_scan(g_root, 0, &inv);
    if (inv.memory.total_kb > 0 && inv.memory.available_kb >= 0) {
        int low = inv.memory.available_kb * 20 < inv.memory.total_kb;

        printf("[%s] memory: %lld of %lld MiB available\n", low ? "warn" : " ok",
               inv.memory.available_kb / 1024, inv.memory.total_kb / 1024);
        degraded |= low;
    }
    {
        struct statvfs sv;

        if (statvfs(g_root[0] ? g_root : "/", &sv) == 0) {
            unsigned long long total = (unsigned long long)sv.f_blocks * sv.f_frsize;
            unsigned long long avail = (unsigned long long)sv.f_bavail * sv.f_frsize;

            warn = (sv.f_flag & ST_RDONLY) ? 1 : 0;
            (void)total; (void)avail;
            printf("[%s] rootfs: %s\n", warn ? "warn" : " ok", warn ? "read-only" : "writable");
            degraded |= warn;
        }
    }
    if (critical) { puts("health: critical"); return 4; }
    if (degraded) { puts("health: degraded"); return 1; }
    if (!known) { puts("health: unknown"); return 3; }
    puts("health: healthy");
    return 0;
}

static int cmd_diag(int argc, char **argv)
{
    char buf[16384], path[PATH_MAX], tmp[PATH_MAX + 8];
    static HwInventory inv;
    static char text[65536];
    const char *outp = NULL;
    FILE *o = stdout;
    time_t now = time(NULL);
    struct tm tm;
    char ts[40];

    for (int i = 0; i + 1 < argc; i++)
        if (strcmp(argv[i], "-o") == 0)
            outp = argv[i + 1];
    if (outp) {
        snprintf(tmp, sizeof(tmp), "%s.tmp", outp);
        o = fopen(tmp, "w");
        if (!o) {
            fprintf(stderr, "aether: cannot write %s: %s\n", tmp, strerror(errno));
            return EX_FAIL;
        }
        fchmod(fileno(o), 0600);        /* contains MAC addresses and logs */
    }
    gmtime_r(&now, &tm);
    strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tm);
    fprintf(o, "== Aether diagnostics (%s) ==\n\n== identity ==\n", now >= 1704067200L ? ts : "clock not set");
    print_info(o);
    fprintf(o, "\n== status ==\n");
    print_status(o);
    p(path, sizeof(path), "/run/aether/boot-status");
    fprintf(o, "\n== boot-status file ==\n");
    {
        FILE *f = fopen(path, "r");
        char line[256];

        if (!f)
            fprintf(o, "(unavailable)\n");
        else {
            while (fgets(line, sizeof(line), f))
                fputs(line, o);
            fclose(f);
        }
    }
    fprintf(o, "\n== services ==\n");
    {
        SvcRow rows[160];
        int a, i, n = collect(rows, 160, &a, &i);

        for (int k = 0; k < n; k++)
            fprintf(o, "%-20s %-5s %-11s pid=%s enabled=%s restarts=%s\n", rows[k].name, rows[k].mgr,
                    rows[k].state, rows[k].pid, rows[k].enabled, rows[k].restarts);
        if (n == 0)
            fprintf(o, "(no manager reachable)\n");
    }
    if (ass_rpc("events 40\n", buf, sizeof(buf)) == 0 && strncmp(buf, "error:", 6) != 0)
        fprintf(o, "\n== ASS events (last 40) ==\n%s", buf);
    fprintf(o, "\n== devices ==\n");
    hw_scan(g_root, 0, &inv);
    if (hw_format_text(&inv, 0, text, sizeof(text)) > 0)
        fputs(text, o);
    p(path, sizeof(path), "/var/log/aether/boot.log");
    fprintf(o, "\n== boot log: warnings and errors (last 20) ==\n");
    {
        FILE *f = fopen(path, "r");
        char line[600], *ring[20] = { 0 };
        int cnt = 0;

        if (f) {
            while (fgets(line, sizeof(line), f))
                if (strstr(line, " ERROR ") || strstr(line, " WARN ")) {
                    free(ring[cnt % 20]);
                    ring[cnt % 20] = strdup(line);
                    cnt++;
                }
            fclose(f);
            for (int k = cnt > 20 ? cnt - 20 : 0; k < cnt; k++)
                if (ring[k % 20])
                    fputs(ring[k % 20], o);
            if (cnt == 0)
                fprintf(o, "(none)\n");
            for (int k = 0; k < 20; k++)
                free(ring[k]);
        } else {
            fprintf(o, "(boot log unavailable)\n");
        }
    }
    if (outp) {
        if (fclose(o) != 0 || rename(tmp, outp) != 0) {
            fprintf(stderr, "aether: cannot finish %s: %s\n", outp, strerror(errno));
            return EX_FAIL;
        }
        printf("diagnostics written to %s\n", outp);
    }
    return 0;
}

static int cmd_system(int argc, char **argv)
{
    const char *sub = argc > 0 ? argv[0] : "";

    if (strcmp(sub, "info") == 0) { print_info(stdout); return 0; }
    if (strcmp(sub, "status") == 0) { print_status(stdout); return 0; }
    if (strcmp(sub, "health") == 0) return cmd_health();
    if (strcmp(sub, "diag") == 0) return cmd_diag(argc, argv);
    if (strcmp(sub, "audit") == 0 && argc == 1) return aether_sys_audit(g_root, stdout);
    fprintf(stderr, "usage: aether system info | status | health | diag [-o FILE] | audit\n");
    return EX_USAGE;
}

static int usage(FILE *o, int rc)
{
    fprintf(o,
        "Usage: aether [--root DIR] [--json] COMMAND\n\n"
        "  system info | status | health | diag [-o FILE]\n"
        "  service list | status|start|stop|restart|enable|disable NAME\n"
        "  config show | validate | set KEY VALUE | backup | restore --yes\n"
        "  log boot [-n N] | service NAME [-n N]\n"
        "  device list [block|net|input|graphics|pci] [--all] | info DEVICE | snapshot\n");
    aether_sys_usage(o);
    fprintf(o, "\n"
        "Exit: 0 ok, 1 failed, 2 usage, 3 unreachable. health: 0 healthy, 1 degraded, 3 unknown, 4 critical.\n"
        "See docs/cli.md.\n");
    return rc;
}

int main(int argc, char **argv)
{
    int i = 1;

    while (i < argc && argv[i][0] == '-') {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
            g_root = argv[i + 1];
            i += 2;
        } else if (strcmp(argv[i], "--json") == 0) {
            g_json = 1;
            i++;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            return usage(stdout, 0);
        } else {
            fprintf(stderr, "aether: unknown option '%s'\n", argv[i]);
            return usage(stderr, EX_USAGE);
        }
    }
    if (i >= argc)
        return usage(stderr, EX_USAGE);
    if (strcmp(argv[i], "help") == 0)
        return usage(stdout, 0);
    if (strcmp(argv[i], "system") == 0)  return cmd_system(argc - i - 1, argv + i + 1);
    if (strcmp(argv[i], "service") == 0) return cmd_service(argc - i - 1, argv + i + 1);
    if (strcmp(argv[i], "config") == 0)  return cmd_config(argc - i - 1, argv + i + 1);
    if (strcmp(argv[i], "log") == 0)     return cmd_log(argc - i - 1, argv + i + 1);
    if (strcmp(argv[i], "device") == 0)  return cmd_device(argc - i - 1, argv + i + 1);
    {
        int rc = aether_sys_command(g_root, argv[i], argc - i - 1, argv + i + 1);

        if (rc >= 0)
            return rc;
    }
    fprintf(stderr, "aether: unknown command '%s'\n", argv[i]);
    return usage(stderr, EX_USAGE);
}
