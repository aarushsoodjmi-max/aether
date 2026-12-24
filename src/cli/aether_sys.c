/*
 * aether CLI - v0.3 userland commands. A thin client: every command is one aipc call to the
 * matching daemon (sessiond, netd, stored), or the same handler run in-process:
 *   - with --root DIR, always in-process against that tree (tests, image builds; needs the privilege
 *     the method needs, exactly as if the daemon had been asked by this user);
 *   - on the real system, read-only (ACL "any") methods fall back to in-process when the daemon is
 *     not running, so `aether user list` works before sessiond starts. Mutating methods never
 *     fall back: they need the daemon (exit 3) so the privilege check is the daemon's.
 * Exit codes follow aipc_exit_status: 0 ok, 1 failed, 2 usage, 3 unreachable.
 */
#define _GNU_SOURCE
#include "aether_sys.h"

#include <errno.h>
#include <fcntl.h>
#include <termios.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "aether_hwctl.h"
#include "../boot/boot.h"
#include "../install/install.h"
#include "../ipc/aipc.h"
#include "../ipc/aperm.h"
#include "../netmgr/netmgr.h"
#include "../state/state.h"
#include "../storage/storage.h"
#include "../storage/swap.h"
#include "../svcreg/svcreg.h"
#include "../users/users.h"

#define EX_OK 0
#define EX_FAIL 1
#define EX_USAGE 2
#define EX_UNREACH 3

/* ------------------------------------------------------------- module table */

typedef struct {
    const char *name;
    const AipcService *(*svc)(void);
    void *(*mk)(const char *root);
    void (*fr)(void *);
} Mod;

static void *mk_users(const char *r) { return users_new(r); }
static void fr_users(void *c) { users_free(c); }
static void *mk_net(const char *r)
{
    NetMgr *nm = netmgr_new(r);

    if (nm)
        netmgr_adopt_environment(nm);      /* report the same result netd published */
    return nm;
}
static void fr_net(void *c) { netmgr_free(c); }
static void *mk_stor(const char *r) { return storage_new(r, NULL); }
static void fr_stor(void *c) { storage_free(c); }

static const Mod M_USERS = { "sessiond", users_service, mk_users, fr_users };
static const Mod M_NET = { "netd", netmgr_service, mk_net, fr_net };
static const Mod M_STOR = { "stored", storage_service, mk_stor, fr_stor };

static const char *ipc_dir(void)
{
    const char *e = getenv("AETHER_IPC_DIR");

    return e && *e ? e : AIPC_DEFAULT_DIR;
}

static const AipcMethod *find_method(const AipcService *s, const char *name)
{
    for (size_t i = 0; i < s->nmethods; i++)
        if (strcmp(s->methods[i].name, name) == 0)
            return &s->methods[i];
    return NULL;
}

/* Runs the handler in-process; converts the wire-form reply to what aipc_call would have returned. */
static AipcCode local_call(const Mod *m, const char *root, const char *method, const char *const *args, int nargs,
                           char *out, size_t outsz, AipcResult *res)
{
    static char wire[AIPC_REPLY_MAX + 64];
    char line[AIPC_REQ_MAX + 2];
    AipcCaller who = { geteuid(), getegid(), getpid() };
    void *ctx = m->mk(root);
    AipcCode c;
    size_t used = 0;

    memset(res, 0, sizeof(*res));
    if (!ctx) {
        res->code = AIPC_E_FAILED;
        snprintf(res->message, sizeof(res->message), "out of memory or path too long");
        return res->code;
    }
    if (aipc_request_format(line, sizeof(line), method, args, nargs) < 0) {
        m->fr(ctx);
        res->code = AIPC_E_INVALID_ARG;
        snprintf(res->message, sizeof(res->message), "request too long or malformed");
        return res->code;
    }
    line[strcspn(line, "\n")] = '\0';
    c = aipc_handle_request(m->svc(), ctx, &who, line, wire, sizeof(wire));
    m->fr(ctx);
    res->code = c;
    if (out && outsz)
        out[0] = '\0';
    if (c == AIPC_OK) {
        for (char *p = wire; *p;) {
            char *nl = strchr(p, '\n');
            size_t n = nl ? (size_t)(nl - p) : strlen(p);

            if (n >= 2 && p[0] == 'd' && p[1] == ' ' && out && used + n < outsz) {
                memcpy(out + used, p + 2, n - 2);
                used += n - 2;
                out[used++] = '\n';
                out[used] = '\0';
            }
            if (!nl)
                break;
            p = nl + 1;
        }
    } else {
        /* "aipc1 err CODE MSG" */
        char *p = strstr(wire, " err ");

        if (p) {
            p += 5;
            p = strchr(p, ' ');
            if (p) {
                char tmp[AIPC_MSG_MAX * 3 + 8];

                snprintf(tmp, sizeof(tmp), "%s", p + 1);
                tmp[strcspn(tmp, "\n")] = '\0';
                aipc_unescape(tmp);
                snprintf(res->message, sizeof(res->message), "%.*s", AIPC_MSG_MAX, tmp);
            }
        }
    }
    return c;
}

static char g_out[AIPC_REPLY_MAX];

/* One call through the right transport. Prints data lines on success, the error otherwise. */
/* Client-side wait for one call. 0 = the aipc default (5 s); fsck, mkfs and partitioning can legitimately take minutes. */
static int g_call_timeout_ms;

static int do_call(const Mod *m, const char *root, const char *method, const char *const *args, int nargs)
{
    AipcResult res;
    AipcCode c;

    if (root[0]) {
        c = local_call(m, root, method, args, nargs, g_out, sizeof(g_out), &res);
    } else {
        char path[256];
        const AipcMethod *meth = find_method(m->svc(), method);

        if (aipc_socket_path(path, sizeof(path), ipc_dir(), m->name) < 0) {
            fprintf(stderr, "aether: bad IPC directory\n");
            return EX_FAIL;
        }
        c = aipc_call(path, method, args, nargs, g_call_timeout_ms, g_out, sizeof(g_out), &res);
        if (c == AIPC_E_UNAVAILABLE && meth && meth->acl == AIPC_ACL_ANY) {
            fprintf(stderr, "aether: note: %s is not running; reading directly\n", m->name);
            c = local_call(m, "", method, args, nargs, g_out, sizeof(g_out), &res);
        }
    }
    if (c != AIPC_OK) {
        fprintf(stderr, "aether: %s: %s%s%s\n", method, aipc_code_name(c), res.message[0] ? ": " : "", res.message);
        if (c == AIPC_E_UNAVAILABLE)
            fprintf(stderr, "aether: the %s service is not running; start it with `aether service start %s`\n", m->name, m->name);
        return aipc_exit_status(c);
    }
    fputs(g_out, stdout);
    return EX_OK;
}

/* ------------------------------------------------------------- argument helpers */

static int usage_err(const char *text)
{
    fprintf(stderr, "usage: %s\n", text);
    return EX_USAGE;
}

/* Splits a trailing "--yes"/"--remove-home"/"--all" style flag out of argv (flags may appear anywhere). */
static int take_flag(int *argc, char **argv, const char *flag)
{
    int found = 0, w = 0;

    for (int i = 0; i < *argc; i++) {
        if (strcmp(argv[i], flag) == 0)
            found = 1;
        else
            argv[w++] = argv[i];
    }
    *argc = w;
    return found;
}

static int call_with(const Mod *m, const char *root, const char *method, const char *pre, int argc, char **argv, const char *post)
{
    const char *args[AIPC_MAX_ARGS];
    int n = 0;

    if (pre)
        args[n++] = pre;
    for (int i = 0; i < argc && n < AIPC_MAX_ARGS - 2; i++)
        args[n++] = argv[i];
    if (argc > AIPC_MAX_ARGS - 3)
        return usage_err("too many arguments");
    if (post)
        args[n++] = post;
    return do_call(m, root, method, args, n);
}

/* ------------------------------------------------------------- user / group / session */

/* ---- secrets: never on the command line (visible in `ps`, kept in shell history) ---- */
static int read_secret(const char *prompt, int from_stdin, char *buf, size_t sz)
{
    struct termios t, o; int tty = 0, fd = 0; size_t n = 0; char c;
    if (!from_stdin) { fd = open("/dev/tty", O_RDWR | O_NOCTTY); if (fd < 0) fd = 0; }
    if (fd >= 0 && tcgetattr(fd, &o) == 0) { t = o; t.c_lflag &= ~(tcflag_t)ECHO; tcsetattr(fd, TCSAFLUSH, &t); tty = 1; }
    if (tty) { (void)!write(fd == 0 ? 2 : fd, prompt, strlen(prompt)); }
    while (read(fd, &c, 1) == 1 && c != '\n') { if (n + 1 < sz) buf[n++] = c; }
    buf[n] = 0;
    if (tty) { tcsetattr(fd, TCSAFLUSH, &o); (void)!write(fd == 0 ? 2 : fd, "\n", 1); }
    if (fd > 0) close(fd);
    return n ? 0 : -1;
}
static void wipe(char *b, size_t n) { volatile char *p = b; while (n--) *p++ = 0; }

static int cmd_user_passwd(const char *root, int argc, char **argv)
{
    int from_stdin = take_flag(&argc, argv, "--stdin");
    if (argc != 1) return usage_err("aether user passwd NAME [--stdin]   (the password is prompted for, never taken from the command line)");
    char old[300] = "", n1[300], n2[300], a1[320], a2[320];
    const char *args[3]; int na = 0, rc;
    args[na++] = argv[0];
    if (geteuid() != 0) {                                    /* an ordinary user must prove the current password */
        if (read_secret("Current password: ", from_stdin, old, sizeof old) != 0) { fprintf(stderr, "aether: no password given\n"); return EX_FAIL; }
    }
    if (read_secret("New password: ", from_stdin, n1, sizeof n1) != 0) { fprintf(stderr, "aether: no password given\n"); wipe(old, sizeof old); return EX_FAIL; }
    if (!from_stdin) {
        if (read_secret("Retype new password: ", 0, n2, sizeof n2) != 0 || strcmp(n1, n2) != 0) { fprintf(stderr, "aether: the passwords do not match\n"); wipe(old, sizeof old); wipe(n1, sizeof n1); wipe(n2, sizeof n2); return EX_FAIL; }
        wipe(n2, sizeof n2);
    }
    snprintf(a1, sizeof a1, "password=%s", n1); args[na++] = a1;
    if (old[0]) { snprintf(a2, sizeof a2, "old=%s", old); args[na++] = a2; }
    rc = do_call(&M_USERS, root, "user-passwd", args, na);
    wipe(old, sizeof old); wipe(n1, sizeof n1); wipe(a1, sizeof a1); wipe(a2, sizeof a2);
    return rc;
}

static int cmd_session_unlock(const char *root, int argc, char **argv)
{
    int from_stdin = take_flag(&argc, argv, "--stdin");
    if (argc != 1) return usage_err("aether session unlock ID [--stdin]");
    char pw[300], a1[320]; const char *args[2] = { argv[0], a1 }; int rc;
    if (read_secret("Password: ", from_stdin, pw, sizeof pw) != 0) { fprintf(stderr, "aether: no password given\n"); return EX_FAIL; }
    snprintf(a1, sizeof a1, "password=%s", pw);
    rc = do_call(&M_USERS, root, "session-unlock", args, 2);
    wipe(pw, sizeof pw); wipe(a1, sizeof a1);
    return rc;
}

static int cmd_user(const char *root, int argc, char **argv)
{
    const char *sub = argc > 0 ? argv[0] : "";
    static const char *U = "aether user list | show NAME | create NAME [uid=N] [shell=PATH] [comment=TEXT] | delete NAME --yes [--remove-home] | passwd NAME [--stdin] | lock NAME | unlock NAME | aging NAME [min=D] [max=D] [warn=D] [inactive=D] [expire=D] | expire NAME | failreset NAME";

    if (strcmp(sub, "list") == 0 && argc == 1)
        return do_call(&M_USERS, root, "users", NULL, 0);
    if (strcmp(sub, "show") == 0 && argc == 2)
        return call_with(&M_USERS, root, "user", NULL, 1, argv + 1, NULL);
    if (strcmp(sub, "create") == 0 && argc >= 2)
        return call_with(&M_USERS, root, "user-create", NULL, argc - 1, argv + 1, NULL);
    if (strcmp(sub, "passwd") == 0)
        return cmd_user_passwd(root, argc - 1, argv + 1);
    if (strcmp(sub, "lock") == 0 && argc == 2)      return call_with(&M_USERS, root, "user-lock", NULL, 1, argv + 1, NULL);
    if (strcmp(sub, "unlock") == 0 && argc == 2)    return call_with(&M_USERS, root, "user-unlock", NULL, 1, argv + 1, NULL);
    if (strcmp(sub, "expire") == 0 && argc == 2)    return call_with(&M_USERS, root, "user-expire", NULL, 1, argv + 1, NULL);
    if (strcmp(sub, "failreset") == 0 && argc == 2) return call_with(&M_USERS, root, "user-failreset", NULL, 1, argv + 1, NULL);
    if (strcmp(sub, "aging") == 0 && argc >= 2)     return call_with(&M_USERS, root, "user-aging", NULL, argc - 1, argv + 1, NULL);
    if (strcmp(sub, "delete") == 0 && argc >= 2) {
        int rm, yes, n = argc - 1;
        char **a = argv + 1;

        rm = take_flag(&n, a, "--remove-home");
        yes = take_flag(&n, a, "--yes");
        if (n != 1)
            return usage_err(U);
        if (!yes) {
            fprintf(stderr, "aether: refusing to delete user '%s' without --yes%s\n", a[0],
                    rm ? " (--remove-home also deletes the home directory)" : "");
            return EX_USAGE;
        }
        {
            const char *args[3] = { a[0], "confirm=yes", "remove-home" };

            return do_call(&M_USERS, root, "user-delete", args, rm ? 3 : 2);
        }
    }
    return usage_err(U);
}

static int cmd_group(const char *root, int argc, char **argv)
{
    const char *sub = argc > 0 ? argv[0] : "";
    static const char *U = "aether group list | show NAME | create NAME [gid=N] | delete NAME --yes | add USER GROUP | remove USER GROUP";

    if (strcmp(sub, "list") == 0 && argc == 1)
        return do_call(&M_USERS, root, "groups", NULL, 0);
    if (strcmp(sub, "show") == 0 && argc == 2)
        return call_with(&M_USERS, root, "group", NULL, 1, argv + 1, NULL);
    if (strcmp(sub, "create") == 0 && argc >= 2)
        return call_with(&M_USERS, root, "group-create", NULL, argc - 1, argv + 1, NULL);
    if (strcmp(sub, "delete") == 0 && argc >= 2) {
        int n = argc - 1, yes;
        char **a = argv + 1;

        yes = take_flag(&n, a, "--yes");
        if (n != 1)
            return usage_err(U);
        if (!yes) {
            fprintf(stderr, "aether: refusing to delete group '%s' without --yes\n", a[0]);
            return EX_USAGE;
        }
        {
            const char *args[2] = { a[0], "confirm=yes" };

            return do_call(&M_USERS, root, "group-delete", args, 2);
        }
    }
    if (strcmp(sub, "add") == 0 && argc == 3)
        return call_with(&M_USERS, root, "group-add", NULL, 2, argv + 1, NULL);
    if (strcmp(sub, "remove") == 0 && argc == 3)
        return call_with(&M_USERS, root, "group-remove", NULL, 2, argv + 1, NULL);
    return usage_err(U);
}

static int cmd_session(const char *root, int argc, char **argv)
{
    const char *sub = argc > 0 ? argv[0] : "";
    static const char *U = "aether session list | status [ID] | open USER graphical|console|service|greeter [pid=N] [vt=N] [tty=DEV] [authenticated=yes] | close ID | lock [ID] | unlock ID [--stdin] | terminate ID | activate ID";

    if (strcmp(sub, "list") == 0 && argc == 1)
        return do_call(&M_USERS, root, "sessions", NULL, 0);
    if (strcmp(sub, "status") == 0 && argc == 1)
        return do_call(&M_USERS, root, "status", NULL, 0);
    if (strcmp(sub, "status") == 0 && argc == 2)
        return call_with(&M_USERS, root, "session", NULL, 1, argv + 1, NULL);
    if (strcmp(sub, "open") == 0 && argc >= 3)
        return call_with(&M_USERS, root, "session-open", NULL, argc - 1, argv + 1, NULL);
    if (strcmp(sub, "close") == 0 && argc == 2)
        return call_with(&M_USERS, root, "session-close", NULL, 1, argv + 1, NULL);
    if (strcmp(sub, "terminate") == 0 && argc == 2) return call_with(&M_USERS, root, "session-terminate", NULL, 1, argv + 1, NULL);
    if (strcmp(sub, "activate") == 0 && argc == 2)  return call_with(&M_USERS, root, "session-activate", NULL, 1, argv + 1, NULL);
    if (strcmp(sub, "unlock") == 0)                  return cmd_session_unlock(root, argc - 1, argv + 1);
    if (strcmp(sub, "lock") == 0 && argc <= 2) {
        const char *id = argc == 2 ? argv[1] : getenv("AETHER_SESSION");
        if (!id || !*id) return usage_err(U);
        return call_with(&M_USERS, root, "session-lock", NULL, 1, (char **)&id, NULL);
    }
    return usage_err(U);
}

/* ------------------------------------------------------------- network / storage */

static int run_netctl(int argc, char **argv)
{
    char *av[16];
    pid_t pid;
    int st = 0;
    if (argc < 1 || argc > 13) return EX_USAGE;
    av[0] = (char *)"/bin/aether-netctl";
    for (int i = 0; i < argc; i++) av[i + 1] = argv[i];
    av[argc + 1] = NULL;
    pid = fork();
    if (pid < 0) { perror("aether: fork"); return EX_FAIL; }
    if (!pid) { execv(av[0], av); perror("aether: aether-netctl"); _exit(127); }
    while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) { perror("aether: waitpid"); return EX_FAIL; }
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    return EX_FAIL;
}

static int cmd_network(const char *root, int argc, char **argv)
{
    static const char *const admin[] = { "wifi", "firewall", "wireguard", "openvpn", "ssh", "cert", "time", "captive" };
    const char *sub = argc > 0 ? argv[0] : "";

    for (size_t i = 0; i < sizeof(admin) / sizeof(admin[0]); i++) {
        if (strcmp(sub, admin[i]) != 0)
            continue;
        if (root[0]) {
            fprintf(stderr, "aether: network administration is unavailable with --root; refusing to touch the host system\n");
            return EX_USAGE;
        }
        return run_netctl(argc, argv);
    }
    if (strcmp(sub, "environment") == 0 && argc == 1)
        return do_call(&M_NET, root, "environment", NULL, 0);
    static const char *U = "aether network environment | capabilities | apply | status | interfaces | show IFACE | events [N] | diagnose | profiles | "
                           "profile show IFACE | profile set IFACE KEY=VALUE... | profile remove IFACE | probe ADDR PORT | "
                           "wifi ... | firewall apply | wireguard ... | openvpn ... | ssh ... | cert ... | time ... | captive";

    if (strcmp(sub, "capabilities") == 0 && argc == 1)
        return do_call(&M_NET, root, "capabilities", NULL, 0);
    if (strcmp(sub, "apply") == 0 && argc == 1)
        return do_call(&M_NET, root, "apply", NULL, 0);
    if (strcmp(sub, "status") == 0 && argc == 1)
        return do_call(&M_NET, root, "status", NULL, 0);
    if (strcmp(sub, "interfaces") == 0 && argc == 1)
        return do_call(&M_NET, root, "interfaces", NULL, 0);
    if (strcmp(sub, "show") == 0 && argc == 2)
        return call_with(&M_NET, root, "show", NULL, 1, argv + 1, NULL);
    if (strcmp(sub, "events") == 0 && argc <= 2)
        return call_with(&M_NET, root, "events", NULL, argc - 1, argv + 1, NULL);
    if (strcmp(sub, "diagnose") == 0 && argc == 1)
        return do_call(&M_NET, root, "diagnose", NULL, 0);
    if (strcmp(sub, "profiles") == 0 && argc == 1)
        return do_call(&M_NET, root, "profiles", NULL, 0);
    if (strcmp(sub, "profile") == 0 && argc >= 3) {
        if (strcmp(argv[1], "show") == 0 && argc == 3)
            return call_with(&M_NET, root, "profile", NULL, 1, argv + 2, NULL);
        if (strcmp(argv[1], "set") == 0 && argc >= 4)
            return call_with(&M_NET, root, "profile-set", NULL, argc - 2, argv + 2, NULL);
        if (strcmp(argv[1], "remove") == 0 && argc == 3)
            return call_with(&M_NET, root, "profile-remove", NULL, 1, argv + 2, NULL);
    }
    if (strcmp(sub, "probe") == 0 && argc == 3)
        return call_with(&M_NET, root, "probe", NULL, 2, argv + 1, NULL);
    return usage_err(U);
}

/* fsck / partition / mkfs: translate --flags into the key=value tokens of the IPC methods. `positional` leading arguments
 * are passed through unchanged (the device or target). Partitioning and formatting are DRY RUNS unless --execute AND
 * --confirm DEVICE are both given; the daemon enforces that, the CLI only forwards. */
static int stor_long(const char *root, const char *method, int argc, char **argv, int kind)
{
    static char bufs[8][300];
    const char *args[AIPC_MAX_ARGS];
    int n = 0, nb = 0, rc;
    int positional = kind == 2 ? 2 : 1;

    for (int i = 0; i < argc; i++) {
        const char *a = argv[i], *key = NULL;
        int want_val = 0;

        if (i < positional) { if (n >= AIPC_MAX_ARGS) return usage_err("too many arguments"); args[n++] = a; continue; }
        if (strcmp(a, "--execute") == 0) key = "execute";
        else if (strcmp(a, "--wipe-existing") == 0) key = "wipe-existing";
        else if (strcmp(a, "--force") == 0 && kind == 0) key = "force";
        else if (strcmp(a, "--no-repair") == 0 && kind == 0) key = "no-repair";
        else if (strcmp(a, "--confirm") == 0 && kind != 0) { key = "confirm="; want_val = 1; }
        else if (strcmp(a, "--timeout") == 0 && kind == 0) { key = "timeout="; want_val = 1; }
        else if (strcmp(a, "--esp") == 0 && kind == 1) { key = "esp="; want_val = 1; }
        else if (strcmp(a, "--swap") == 0 && kind == 1) { key = "swap="; want_val = 1; }
        else if (strcmp(a, "--home") == 0 && kind == 1) { key = "home="; want_val = 1; }
        else if (strcmp(a, "--bios-grub") == 0 && kind == 1) key = "bios-grub";
        else if (strcmp(a, "--label") == 0 && kind == 2) { key = "label="; want_val = 1; }
        else { fprintf(stderr, "aether: storage %s: unknown option '%s'\n", method, a); return EX_USAGE; }
        if (n >= AIPC_MAX_ARGS || nb >= 8) return usage_err("too many arguments");
        if (want_val) {
            if (i + 1 >= argc) { fprintf(stderr, "aether: storage %s: %s needs a value\n", method, a); return EX_USAGE; }
            if (snprintf(bufs[nb], sizeof(bufs[nb]), "%s%s", key, argv[++i]) >= (int)sizeof(bufs[nb])) return usage_err("value too long");
            args[n++] = bufs[nb++];
        } else {
            args[n++] = key;
        }
    }
    g_call_timeout_ms = 900000;
    rc = do_call(&M_STOR, root, method, args, n);
    g_call_timeout_ms = 0;
    return rc;
}

static int cmd_storage(const char *root, int argc, char **argv)
{
    const char *sub = argc > 0 ? argv[0] : "";
    static const char *U = "aether storage devices | filesystems | mounts [--all] | status | defs | check | "
                           "define NAME SOURCE TARGET TYPE [OPTIONS] | undefine NAME | mount NAME|/TARGET | umount NAME|/TARGET | \n"
                           "fstab | degraded | mount-all | umount-all | fsck NAME|/TARGET|/dev/X [--force] [--no-repair] [--timeout SEC] | \n"
                           "partition DEVICE [--bios-grub] [--esp SIZE] [--swap SIZE] [--home SIZE] [--execute --confirm DEVICE] [--wipe-existing] | \n"
                           "mkfs ext4|esp|swap DEVICE [--label NAME] [--execute --confirm DEVICE] [--wipe-existing] | \n"
                           "smart DEVICE | trim [MOUNTPOINT] | removable";

    if (strcmp(sub, "devices") == 0 && argc == 1)
        return do_call(&M_STOR, root, "devices", NULL, 0);
    if (strcmp(sub, "filesystems") == 0 && argc == 1)
        return do_call(&M_STOR, root, "filesystems", NULL, 0);
    if (strcmp(sub, "mounts") == 0 && argc == 1)
        return do_call(&M_STOR, root, "mounts", NULL, 0);
    if (strcmp(sub, "mounts") == 0 && argc == 2 && strcmp(argv[1], "--all") == 0) {
        const char *a[1] = { "all" };

        return do_call(&M_STOR, root, "mounts", a, 1);
    }
    if (strcmp(sub, "status") == 0 && argc == 1)
        return do_call(&M_STOR, root, "status", NULL, 0);
    if (strcmp(sub, "defs") == 0 && argc == 1)
        return do_call(&M_STOR, root, "defs", NULL, 0);
    if (strcmp(sub, "check") == 0 && argc == 1)
        return do_call(&M_STOR, root, "check", NULL, 0);
    if (strcmp(sub, "define") == 0 && argc >= 5)
        return call_with(&M_STOR, root, "define", NULL, argc - 1, argv + 1, NULL);
    if (strcmp(sub, "undefine") == 0 && argc == 2)
        return call_with(&M_STOR, root, "undefine", NULL, 1, argv + 1, NULL);
    if (strcmp(sub, "mount") == 0 && argc == 2)
        return call_with(&M_STOR, root, "mount", NULL, 1, argv + 1, NULL);
    if (strcmp(sub, "umount") == 0 && argc == 2)
        return call_with(&M_STOR, root, "umount", NULL, 1, argv + 1, NULL);
    if (strcmp(sub, "fstab") == 0 && argc == 1)
        return do_call(&M_STOR, root, "fstab", NULL, 0);
    if (strcmp(sub, "degraded") == 0 && argc == 1)
        return do_call(&M_STOR, root, "degraded", NULL, 0);
    if ((strcmp(sub, "mount-all") == 0 || strcmp(sub, "umount-all") == 0) && argc == 1) {
        int rc;

        g_call_timeout_ms = 900000;
        rc = do_call(&M_STOR, root, sub, NULL, 0);
        g_call_timeout_ms = 0;
        return rc;
    }
    if (strcmp(sub, "fsck") == 0 && argc >= 2)
        return stor_long(root, "fsck", argc - 1, argv + 1, 0);
    if (strcmp(sub, "partition") == 0 && argc >= 2)
        return stor_long(root, "partition", argc - 1, argv + 1, 1);
    if (strcmp(sub, "mkfs") == 0 && argc >= 3)
        return stor_long(root, "mkfs", argc - 1, argv + 1, 2);
    if (strcmp(sub, "smart") == 0 && argc == 2)                      /* Phase 3: SATA/NVMe health */
        return call_with(&M_STOR, root, "smart", NULL, 1, argv + 1, NULL);
    if (strcmp(sub, "trim") == 0 && (argc == 1 || argc == 2))         /* Phase 3: discard free blocks on SSDs */
        return argc == 1 ? do_call(&M_STOR, root, "trim", NULL, 0) : call_with(&M_STOR, root, "trim", NULL, 1, argv + 1, NULL);
    if (strcmp(sub, "removable") == 0 && argc == 1)
        return do_call(&M_STOR, root, "removable", NULL, 0);
    return usage_err(U);
}

/* ------------------------------------------------------------- ipc diagnostics */

static int cmd_ipc(const char *root, int argc, char **argv)
{
    const char *sub = argc > 0 ? argv[0] : "";
    static const char *U = "aether ipc list | ping SERVICE | methods SERVICE";
    char dir[300];

    if (root[0])
        snprintf(dir, sizeof(dir), "%s%s", root, AIPC_DEFAULT_DIR);
    else
        snprintf(dir, sizeof(dir), "%s", ipc_dir());
    if (strcmp(sub, "list") == 0 && argc == 1) {
        char names[16][AIPC_SERVICE_MAX + 1];
        int n = aipc_discover(dir, names, 16);

        if (n < 0) {
            fprintf(stderr, "aether: cannot read %s\n", dir);
            return EX_UNREACH;
        }
        for (int i = 0; i < n; i++)
            printf("%s\n", names[i]);
        if (n == 0)
            printf("(no IPC services listening in %s)\n", dir);
        return EX_OK;
    }
    if ((strcmp(sub, "ping") == 0 || strcmp(sub, "methods") == 0) && argc == 2) {
        char path[400];
        AipcResult res;
        AipcCode c;

        if (!aipc_valid_service(argv[1]) || aipc_socket_path(path, sizeof(path), dir, argv[1]) < 0) {
            fprintf(stderr, "aether: invalid service name\n");
            return EX_USAGE;
        }
        c = aipc_call(path, sub, NULL, 0, 0, g_out, sizeof(g_out), &res);
        if (c != AIPC_OK) {
            fprintf(stderr, "aether: %s: %s%s%s\n", argv[1], aipc_code_name(c), res.message[0] ? ": " : "", res.message);
            return aipc_exit_status(c);
        }
        fputs(g_out, stdout);
        return EX_OK;
    }
    return usage_err(U);
}

/* ------------------------------------------------------------- package services */

static int need_root_for(const char *root, const char *what)
{
    if (root[0] == '\0' && geteuid() != 0) {
        fprintf(stderr, "aether: %s needs root\n", what);
        return 1;
    }
    return 0;
}

int aether_sys_service(const char *root, int argc, char **argv)
{
    const char *sub = argc > 0 ? argv[0] : "";
    char msg[600], err[300];

    if (strcmp(sub, "available") == 0 && argc == 1) {
        SvcAvail av[64];
        int n = svcreg_available(root, av, 64, err, sizeof(err));

        if (n < 0) {
            fprintf(stderr, "aether: %s\n", err);
            return EX_FAIL;
        }
        printf("%-20s %-18s %-12s %s\n", "NAME", "PACKAGE", "VERSION", "REGISTERED");
        for (int i = 0; i < n; i++)
            printf("%-20s %-18s %-12s %s\n", av[i].name, av[i].package[0] ? av[i].package : "(none)",
                   av[i].version[0] ? av[i].version : "-", av[i].registered ? "yes" : "no");
        if (n == 0)
            printf("(no package ships a service definition)\n");
        return EX_OK;
    }
    if (strcmp(sub, "register") == 0 && argc == 2) {
        if (need_root_for(root, "service register"))
            return EX_FAIL;
        if (svcreg_register(root, argv[1], msg, sizeof(msg)) < 0) {
            fprintf(stderr, "aether: %s\n", msg);
            return EX_FAIL;
        }
        printf("%s\n", msg);
        return EX_OK;
    }
    if (strcmp(sub, "unregister") == 0 && argc == 2) {
        if (need_root_for(root, "service unregister"))
            return EX_FAIL;
        if (svcreg_unregister(root, argv[1], msg, sizeof(msg)) < 0) {
            fprintf(stderr, "aether: %s\n", msg);
            return EX_FAIL;
        }
        printf("%s\n", msg);
        return EX_OK;
    }
    if (strcmp(sub, "check") == 0 && argc == 1) {
        SvcFinding f[64];
        int n = svcreg_check(root, f, 64, err, sizeof(err)), bad = 0;

        if (n < 0) {
            fprintf(stderr, "aether: %s\n", err);
            return EX_FAIL;
        }
        for (int i = 0; i < n; i++) {
            printf("%-9s %-20s %s\n", f[i].status == SVCREG_OK ? "ok" : f[i].status == SVCREG_ORPHAN ? "ORPHAN" :
                   f[i].status == SVCREG_MODIFIED ? "MODIFIED" : f[i].status == SVCREG_MISSING ? "MISSING" : "STALE", f[i].name, f[i].text);
            bad += f[i].status != SVCREG_OK;
        }
        if (n == 0)
            printf("(no registered package services)\n");
        return bad ? EX_FAIL : EX_OK;
    }
    if (strcmp(sub, "sync") == 0 && argc == 1) {
        char names[16][64];
        int n;

        if (need_root_for(root, "service sync"))
            return EX_FAIL;
        n = svcreg_sync(root, names, 16, err, sizeof(err));
        if (n < 0) {
            fprintf(stderr, "aether: %s\n", err);
            return EX_FAIL;
        }
        for (int i = 0; i < n && i < 16; i++)
            printf("removed stale registration: %s\n", names[i]);
        if (n == 0)
            printf("nothing to do\n");
        return EX_OK;
    }
    return -1;
}

/* ------------------------------------------------------------- audit and status */

static int audit_finding(FILE *o, int *bad, const char *level, const char *what, const char *why)
{
    fprintf(o, "%-5s %s: %s\n", level, what, why);
    if (strcmp(level, "OK") != 0)
        (*bad)++;
    return 0;
}

/* One path: must exist or be absent (absent = note), with the owner/mode rules from docs/security.md. */
static void audit_path(FILE *o, int *bad, const char *root, const char *rel, int is_dir, mode_t forbid, int must_exist)
{
    char path[600], err[200];
    struct stat st;
    int rc;

    snprintf(path, sizeof(path), "%s%s", root, rel);
    if (lstat(path, &st) != 0) {
        if (must_exist)
            audit_finding(o, bad, "WARN", rel, "missing");
        else
            fprintf(o, "%-5s %s: not present\n", "-", rel);
        return;
    }
    rc = is_dir ? aperm_check_dir(path, (uid_t)-1, forbid, err, sizeof(err))
                : aperm_check_file(path, (uid_t)-1, forbid, err, sizeof(err));
    if (rc < 0)
        audit_finding(o, bad, "FAIL", rel, err);
    else
        audit_finding(o, bad, "OK", rel, is_dir ? "directory ownership/mode ok" : "file ownership/mode ok");
}

int aether_sys_audit(const char *root, FILE *o)
{
    int bad = 0;
    char buf[200];
    char path[600];
    FILE *f;

    fprintf(o, "Aether permission audit (read-only; changes nothing)\n");
    audit_path(o, &bad, root, "/etc/passwd", 0, 022, 0);
    audit_path(o, &bad, root, "/etc/group", 0, 022, 0);
    audit_path(o, &bad, root, "/etc/shadow", 0, 077, 0);       /* root-only: no group/other access at all */
    audit_path(o, &bad, root, "/etc/aether", 1, 022, 0);
    audit_path(o, &bad, root, "/etc/aether/ass/services", 1, 022, 0);
    audit_path(o, &bad, root, "/etc/aether/mounts.d", 1, 022, 0);
    audit_path(o, &bad, root, "/var/lib/aether/ass", 1, 022, 0);
    audit_path(o, &bad, root, "/var/lib/aether/ass/registry", 1, 022, 0);
    audit_path(o, &bad, root, "/run/aether/ipc", 1, 022, 0);
    audit_path(o, &bad, root, "/run/aether/sessions", 1, 022, 0);

    /* accounts: no Aether-created account may have a usable password hash */
    snprintf(path, sizeof(path), "%s/etc/shadow", root);
    f = fopen(path, "r");
    if (f) {
        while (fgets(buf, sizeof(buf), f)) {
            char *c1 = strchr(buf, ':'), *c2;

            if (!c1)
                continue;
            *c1++ = '\0';
            c2 = strchr(c1, ':');
            if (!c2)
                continue;
            *c2 = '\0';
            if (strcmp(buf, "root") != 0 && c1[0] != '!' && c1[0] != '*') {
                char what[100];

                snprintf(what, sizeof(what), "account %.60s", buf);
                audit_finding(o, &bad, "WARN", what, "has a password hash (not created by Aether; Aether never sets one)");
            }
        }
        fclose(f);
    }
    {
        SvcFinding fi[64];
        char err[200];
        int n = svcreg_check(root, fi, 64, err, sizeof(err));

        for (int i = 0; i < n; i++)
            if (fi[i].status != SVCREG_OK) {
                char what[100];

                snprintf(what, sizeof(what), "service %.60s", fi[i].name);
                audit_finding(o, &bad, "WARN", what, fi[i].text);
            }
    }
    fprintf(o, "%s\n", bad ? "audit: findings above need attention" : "audit: no findings");
    return bad ? EX_FAIL : EX_OK;
}

void aether_sys_status(const char *root, FILE *o)
{
    AipcResult res;
    char out[4096];

    if (local_call(&M_USERS, root, "status", NULL, 0, out, sizeof(out), &res) == AIPC_OK) {
        char *nl = strchr(out, '\n');

        if (nl)
            *nl = '\0';
        fprintf(o, "sessions: %s\n", out);
    }
}

/* ------------------------------------------------------------- dispatch */

void aether_sys_usage(FILE *o)
{
    fprintf(o,
        "  system audit                    permission audit (read-only)\n"
        "  user list | show NAME | create NAME [uid=N] [shell=PATH] [comment=TEXT] | delete NAME --yes [--remove-home]\n"
        "       passwd NAME [--stdin] | lock NAME | unlock NAME | aging NAME [min= max= warn= inactive= expire=] | expire NAME | failreset NAME\n"
        "  group list | show NAME | create NAME [gid=N] | delete NAME --yes | add USER GROUP | remove USER GROUP\n"
        "  session list | status [ID] | open USER graphical|console|service|greeter [pid=N] [vt=N] [tty=DEV] | close ID\n"
        "          lock [ID] | unlock ID [--stdin] | terminate ID | activate ID      (ID defaults to $AETHER_SESSION for lock; `aether lock` starts the lock screen)\n"
        "  network environment | capabilities | apply | status | interfaces | show IFACE | events [N] | diagnose | profiles\n"
        "          profile show IFACE | profile set IFACE KEY=VALUE... | profile remove IFACE | probe ADDR PORT\n"
        "          wifi | firewall apply | wireguard | openvpn | ssh | cert | time | captive      (see docs/networking.md)\n"
        "  storage devices | filesystems | mounts [--all] | status | defs | check | fstab | degraded\n"
        "          define NAME SOURCE TARGET TYPE [OPTIONS] | undefine NAME | mount NAME|/TARGET | umount NAME|/TARGET\n"
        "          mount-all | umount-all | fsck NAME|/TARGET|/dev/X [--force] [--no-repair] [--timeout SEC]\n"
        "          partition DEVICE [--bios-grub] [--esp SIZE] [--swap SIZE] [--home SIZE] [--execute --confirm DEVICE] [--wipe-existing]   (dry run by default)\n"
        "          mkfs ext4|esp|swap DEVICE [--label NAME] [--execute --confirm DEVICE] [--wipe-existing]     (dry run by default)\n"
        "          smart DEVICE | trim [MOUNTPOINT] | removable     (drive health, SSD TRIM, USB media; see `aether usb`)\n"
        "  boot status | entries | cmdline ... | default | timeout | root | serial | update-kernel | regenerate | install   (see `aether boot`)\n"
        "  swap status | on | off | zram-setup | zram-teardown | serve     (swap partitions from fstab, zram from zram.conf)\n"
        "  state init | status | rotate-logs [--max-kb N] [--keep N]     (persistent state, first boot, clean-shutdown record)\n"
        "  install TARGET --firmware bios|uefi|both --rootfs DIR --kernel FILE --initramfs FILE [...]   (dry run by default)\n"
        "  service available | register NAME | unregister NAME | check | sync\n"
        "  ipc list | ping SERVICE | methods SERVICE\n");
    aether_hwctl_usage(o);
}

int aether_sys_command(const char *root, const char *cmd, int argc, char **argv)
{
    int rc;

    if (!root)
        root = "";
    if (strcmp(cmd, "lock") == 0 && argc == 0) { execl("/bin/aether-lock", "aether-lock", (char *)NULL); fprintf(stderr, "aether: cannot start /bin/aether-lock: %s\n", strerror(errno)); return EX_FAIL; }
    if (strcmp(cmd, "user") == 0)    return cmd_user(root, argc, argv);
    if (strcmp(cmd, "group") == 0)   return cmd_group(root, argc, argv);
    if (strcmp(cmd, "session") == 0) return cmd_session(root, argc, argv);
    if (strcmp(cmd, "network") == 0) return cmd_network(root, argc, argv);
    if (strcmp(cmd, "storage") == 0) return cmd_storage(root, argc, argv);
    if (strcmp(cmd, "ipc") == 0)     return cmd_ipc(root, argc, argv);
    if ((rc = aether_hwctl_command(root, cmd, argc, argv)) >= 0) return rc;
    if ((rc = aether_boot_command(root, cmd, argc, argv)) >= 0) return rc;
    if ((rc = aether_swap_command(root, cmd, argc, argv)) >= 0) return rc;
    if ((rc = aether_state_command(root, cmd, argc, argv)) >= 0) return rc;
    if ((rc = aether_install_command(root, cmd, argc, argv)) >= 0) return rc;
    return -1;
}
