/* aether-priv - sudo, su and doas in one setuid-root binary (argv[0] selects the personality).
 *
 *   sudo [-u USER] [-n] [-S] [--] COMMAND [ARG...]   run COMMAND as USER (default root) if /etc/aether/priv.conf permits
 *   doas [-u USER] ...                               same
 *   su [-] [USER]                                    login shell as USER after USER's password; only root or members of
 *                                                    group "wheel" may su to root
 *
 * Authentication is src/auth (services "sudo" and "su"); the policy is src/priv/policy.c. Every decision is written
 * to audit.log. The caller's identity is the REAL uid (never an environment variable); the environment of the new
 * process is built from scratch; the policy file must be root-owned and not group/other-writable; no policy = deny.
 * There is no credential cache: every elevation without `nopass` asks for the password again. */
#define _GNU_SOURCE
#include "../auth/auth.h"
#include "../login/logincommon.h"
#include "policy.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <sodium.h>

#define SAFE_PATH "/bin:/usr/bin:/sbin:/usr/sbin"
#define TRIES 3

static const char *g_root = "";
static PwEnt g_caller;

static int in_group_cb(void *ctx, const char *g) { (void)ctx; return pw_in_group(g_root, &g_caller, g); }

static void fail_delay(void) { struct timespec ts = { 2, 0 }; nanosleep(&ts, NULL); }

/* Sanitised terminal name for the log. */
static const char *tty_label(char *buf, size_t sz)
{
    const char *t = ttyname(0);
    snprintf(buf, sz, "%s", t ? t : "-");
    return buf;
}

static int ask_password(const char *user, const char *service, const char *prompt, const char *origin, int quiet_denial)
{
    char pw[300];
    for (int i = 0; i < TRIES; i++) {
        AuthOutcome o;
        AuthRequest rq = { g_root, service, user, g_caller.name, origin, 0 };
        if (tty_read_line(prompt, 0, pw, sizeof(pw), 120) < 0)
            return -1;
        AuthResult rc = auth_authenticate(&rq, pw, &o);
        sodium_memzero(pw, sizeof(pw));
        if (rc == AUTH_OK || rc == AUTH_E_PW_EXPIRED)       /* an expired password still proves identity */
            return 0;
        fail_delay();
        if (rc == AUTH_E_LOCKED) { fprintf(stderr, "%s\n", o.msg); return -1; }
        if (i + 1 < TRIES) fprintf(stderr, "Sorry, try again.\n");
    }
    if (!quiet_denial) fprintf(stderr, "authentication failed\n");
    return -1;
}

/* Resolve a command to an absolute path with the SAFE_PATH only: never the caller's PATH, never the cwd. */
static int resolve(const char *cmd, char *out, size_t sz)
{
    char cand[PATH_MAX], real[PATH_MAX];
    struct stat st;
    if (strchr(cmd, '/')) {
        snprintf(cand, sizeof(cand), "%s", cmd);
        if (cmd[0] != '/') return -1;                         /* relative paths are ambiguous: refuse */
    } else {
        char path[] = SAFE_PATH, *sv = NULL;
        int found = 0;
        for (char *d = strtok_r(path, ":", &sv); d; d = strtok_r(NULL, ":", &sv)) {
            snprintf(cand, sizeof(cand), "%s/%s", d, cmd);
            if (stat(cand, &st) == 0 && S_ISREG(st.st_mode) && access(cand, X_OK) == 0) { found = 1; break; }
        }
        if (!found) return -1;
    }
    if (!realpath(cand, real)) return -1;                     /* policy matches the canonical path: symlinks cannot alias */
    if (stat(real, &st) < 0 || !S_ISREG(st.st_mode) || access(real, X_OK) != 0) return -1;
    snprintf(out, sz, "%s", real);
    return 0;
}

static void close_fds(void)
{
    long mx = sysconf(_SC_OPEN_MAX);
    if (mx < 0 || mx > 65536) mx = 65536;
    for (int fd = 3; fd < mx; fd++) close(fd);
}

/* Become `t` and exec. Never returns on success. */
static void become_exec(const PwEnt *t, const char *path, char *const *argv, int login_shell, const PwEnt *caller)
{
    gid_t gl[32];
    int ng = pw_groups(g_root, t->name, t->gid, gl, 32);
    if (ng < 1) { gl[0] = (gid_t)t->gid; ng = 1; }
    if (setgroups((size_t)ng, gl) < 0 || setgid(t->gid) < 0 || setuid(t->uid) < 0) {
        fprintf(stderr, "aether-priv: cannot change identity: %s\n", strerror(errno));
        _exit(126);
    }
    if (t->uid != 0 && (setuid(0) == 0)) _exit(126);          /* the drop must be irreversible */
    char home[300], shell[300], user[64], logn[64], term[64], su[64], suu[32], sug[32], path_e[] = "PATH=" SAFE_PATH;
    const char *tm = getenv("TERM");
    snprintf(term, sizeof(term), "TERM=%s", (tm && strlen(tm) < 40 && strspn(tm, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") == strlen(tm)) ? tm : "linux");
    snprintf(home, sizeof(home), "HOME=%s", t->home);
    snprintf(shell, sizeof(shell), "SHELL=%s", t->shell[0] ? t->shell : "/bin/sh");
    snprintf(user, sizeof(user), "USER=%s", t->name);
    snprintf(logn, sizeof(logn), "LOGNAME=%s", t->name);
    snprintf(su, sizeof(su), "SUDO_USER=%s", caller->name);
    snprintf(suu, sizeof(suu), "SUDO_UID=%u", caller->uid);
    snprintf(sug, sizeof(sug), "SUDO_GID=%u", caller->gid);
    char *ev[] = { path_e, home, shell, user, logn, term, su, suu, sug, NULL };
    (void)login_shell;
    umask(022);
    if (chdir(t->home) < 0 && login_shell && chdir("/") < 0) _exit(126);
    execve(path, argv, ev);
    fprintf(stderr, "aether-priv: cannot execute %s: %s\n", path, strerror(errno));
    _exit(errno == ENOENT ? 127 : 126);
}

static int run_and_wait(const PwEnt *t, const char *path, char *const *argv, int login_shell)
{
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 1; }
    if (pid == 0) become_exec(t, path, argv, login_shell, &g_caller);
    int st = 0;
    signal(SIGINT, SIG_IGN); signal(SIGQUIT, SIG_IGN);
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
}

static int do_sudo(int argc, char **argv, int ai, const char *target_name, int nonint)
{
    char tl[64], resolved[PATH_MAX], logcmd[300];
    PwEnt target;
    Policy pol;
    char err[POLICY_ERR_MAX + 64];
    int nopass = 0, rule = 0;
    const char *label = tty_label(tl, sizeof(tl));

    if (ai >= argc) { fprintf(stderr, "usage: sudo [-u USER] [-n] [-S] [--] COMMAND [ARG...]\n"); return 2; }
    if (pw_by_name(g_root, target_name, &target) != 0) { fprintf(stderr, "sudo: unknown user\n"); return 1; }
    snprintf(logcmd, sizeof(logcmd), "%s", argv[ai]);
    for (int i = ai + 1; i < argc && strlen(logcmd) < 200; i++) { strncat(logcmd, " ", sizeof(logcmd) - strlen(logcmd) - 1); strncat(logcmd, argv[i], sizeof(logcmd) - strlen(logcmd) - 1); }

    if (policy_load(g_root, &pol, err, sizeof(err)) != 0) {
        auth_audit(g_root, "priv: sudo user=%s uid=%u tty=%s target=%s cmd=\"%s\" result=deny reason=policy-unusable (%s)", g_caller.name, g_caller.uid, label, target.name, logcmd, err);
        fprintf(stderr, "sudo: the policy cannot be used (%s); refusing\n", err);
        return 1;
    }
    if (resolve(argv[ai], resolved, sizeof(resolved)) != 0) {
        policy_free(&pol);
        auth_audit(g_root, "priv: sudo user=%s uid=%u tty=%s target=%s cmd=\"%s\" result=deny reason=command-not-found", g_caller.name, g_caller.uid, label, target.name, logcmd);
        fprintf(stderr, "sudo: %s: command not found (absolute path or one in %s)\n", argv[ai], SAFE_PATH);
        return 127;
    }
    PolicyWho who = { g_caller.name, in_group_cb, NULL };
    int permit = policy_decide(&pol, &who, target.name, resolved, (const char *const *)(argv + ai + 1), argc - ai - 1, &nopass, &rule);
    policy_free(&pol);
    if (!permit) {
        auth_audit(g_root, "priv: sudo user=%s uid=%u tty=%s target=%s cmd=\"%s\" result=deny reason=policy", g_caller.name, g_caller.uid, label, target.name, logcmd);
        fprintf(stderr, "sudo: %s is not permitted to run that command as %s (this incident is logged)\n", g_caller.name, target.name);
        return 1;
    }
    if (!nopass && g_caller.uid != 0) {
        if (nonint) {
            auth_audit(g_root, "priv: sudo user=%s uid=%u tty=%s target=%s cmd=\"%s\" result=deny reason=password-required-with--n", g_caller.name, g_caller.uid, label, target.name, logcmd);
            fprintf(stderr, "sudo: a password is required\n");
            return 1;
        }
        char prompt[96];
        snprintf(prompt, sizeof(prompt), "[sudo] password for %s: ", g_caller.name);
        if (ask_password(g_caller.name, "sudo", prompt, label, 0) != 0) {
            auth_audit(g_root, "priv: sudo user=%s uid=%u tty=%s target=%s cmd=\"%s\" result=deny reason=authentication", g_caller.name, g_caller.uid, label, target.name, logcmd);
            return 1;
        }
    }
    auth_audit(g_root, "priv: sudo user=%s uid=%u tty=%s target=%s cmd=\"%s\" result=permit rule=%d%s", g_caller.name, g_caller.uid, label, target.name, logcmd, rule, nopass ? " nopass" : "");
    close_fds();
    return run_and_wait(&target, resolved, argv + ai, 0);
}

static int do_su(int argc, char **argv, int ai)
{
    char tl[64];
    int login_shell = 0;
    const char *tname = "root";
    PwEnt target;
    const char *label = tty_label(tl, sizeof(tl));

    if (ai < argc && strcmp(argv[ai], "-") == 0) { login_shell = 1; ai++; }
    if (ai < argc) tname = argv[ai++];
    if (ai < argc) { fprintf(stderr, "usage: su [-] [USER]\n"); return 2; }
    if (pw_by_name(g_root, tname, &target) != 0) {
        auth_audit(g_root, "priv: su user=%s uid=%u tty=%s target=%s result=deny reason=unknown-user", g_caller.name, g_caller.uid, label, "?");
        fail_delay();
        fprintf(stderr, "su: Authentication failure\n");
        return 1;
    }
    if (g_caller.uid != 0 && target.uid == 0 && !pw_in_group(g_root, &g_caller, "wheel")) {
        auth_audit(g_root, "priv: su user=%s uid=%u tty=%s target=%s result=deny reason=not-in-wheel", g_caller.name, g_caller.uid, label, target.name);
        fail_delay();
        fprintf(stderr, "su: Authentication failure\n");       /* same text as a bad password: no group enumeration */
        return 1;
    }
    if (g_caller.uid != 0 && ask_password(target.name, "su", "Password: ", label, 1) != 0) {
        auth_audit(g_root, "priv: su user=%s uid=%u tty=%s target=%s result=deny reason=authentication", g_caller.name, g_caller.uid, label, target.name);
        fprintf(stderr, "su: Authentication failure\n");
        return 1;
    }
    auth_audit(g_root, "priv: su user=%s uid=%u tty=%s target=%s result=permit", g_caller.name, g_caller.uid, label, target.name);
    const char *sh = target.shell[0] ? target.shell : "/bin/sh";
    const char *base = strrchr(sh, '/');
    char arg0[80];
    snprintf(arg0, sizeof(arg0), "%s%.70s", login_shell ? "-" : "", base ? base + 1 : sh);
    char *av[] = { arg0, NULL };
    close_fds();
    return run_and_wait(&target, sh, av, login_shell);
}

int main(int argc, char **argv)
{
    const char *me = strrchr(argv[0], '/');
    me = me ? me + 1 : argv[0];
    int is_su = strcmp(me, "su") == 0;
    const char *target = "root";
    int ai = 1, nonint = 0;

    /* hostile-caller hygiene: sane fds, no core dumps, default signals, umask */
    for (int fd = 0; fd < 3; fd++) if (fcntl(fd, F_GETFD) < 0) { int n = open("/dev/null", O_RDWR); (void)n; }
    struct rlimit rl = { 0, 0 };
    setrlimit(RLIMIT_CORE, &rl);
    umask(077);
    if (sodium_init() < 0) return 1;

    uid_t ruid = getuid();
    if (geteuid() != 0) { fprintf(stderr, "%s: not installed setuid root\n", me); return 1; }
    /* test hook: a different root is honoured only when the caller already is root (it then gains nothing) */
    if (argc > 2 && strcmp(argv[1], "--root") == 0) {
        if (ruid != 0) { fprintf(stderr, "%s: --root is for root only\n", me); return 1; }
        g_root = argv[2]; ai = 3;
    }
    if (pw_by_uid(g_root, ruid, &g_caller) != 0) {
        auth_audit(g_root, "priv: %s uid=%u result=deny reason=caller-has-no-passwd-entry", me, (unsigned)ruid);
        fprintf(stderr, "%s: you do not exist in the user database\n", me);
        return 1;
    }
    if (is_su)
        return do_su(argc, argv, ai);
    for (; ai < argc && argv[ai][0] == '-' && argv[ai][1]; ai++) {
        if (strcmp(argv[ai], "--") == 0) { ai++; break; }
        if (strcmp(argv[ai], "-u") == 0 && ai + 1 < argc) target = argv[++ai];
        else if (strcmp(argv[ai], "-n") == 0) nonint = 1;
        else if (strcmp(argv[ai], "-S") == 0) { /* password from stdin: the default reader already does that */ }
        else { fprintf(stderr, "%s: unsupported option %s (no -E, -s, -i: an environment or shell is never inherited)\n", me, argv[ai]); return 2; }
    }
    return do_sudo(argc, argv, ai, target, nonint);
}
