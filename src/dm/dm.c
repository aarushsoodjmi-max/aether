/* aether-dm: the display manager. A small ROOT supervisor - the compositor, greeter and desktop it starts never run as root.
 *
 *   1. start a greeter session as the unprivileged system user (default "aether-greeter") through sessiond;
 *   2. the greeter sends user + password over /run/aether/dm/greeter.sock; the dm checks the caller's uid, applies the account
 *      rules (a real login account, not root) and authenticates through src/auth (service "greeter");
 *   3. on success it ends the greeter session and opens the user's graphical session through sessiond, started as that user
 *      with its own XDG_RUNTIME_DIR; when it ends (logout, crash, lock-out by terminate) the greeter returns.
 * The session itself is `session-run` (config/gui/session-run): compositor + shell + per-user ASS as the user.
 * See docs/greeter.md. Options: --root DIR --vt N --greeter-user NAME --session-script PATH --min-uid N (tests/image config). */
#define _GNU_SOURCE
#include "../auth/auth.h"
#include "../ipc/aipc_daemon.h"
#include "../login/logincommon.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <sodium.h>

enum { K_NONE = 0, K_GREETER, K_USER };

typedef struct {
    int kind; pid_t leader; char sid[32]; time_t started; char name[40];
} Run;

typedef struct {
    const char *root, *script, *greeter_user;
    int vt; unsigned min_uid;
    Run cur;
    char pend_user[40]; int pend;
    time_t next_try;
    unsigned greeter_uid;
} Dm;

static Dm G;

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fputc('\n', stderr);
}

static int bad_shell(const char *sh)
{
    const char *b = strrchr(sh, '/'); b = b ? b + 1 : sh;
    return !*sh || strcmp(b, "nologin") == 0 || strcmp(b, "false") == 0 || strcmp(b, "true") == 0;
}

/* Fork a session leader as `pw`, register it with sessiond, then let it run the session script. The child waits for the
 * session id on a pipe so it never runs before sessiond has created its runtime directory. */
static int spawn(int kind, const PwEnt *pw)
{
    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return -1; }
    if (pid == 0) {
        char sid[40] = ""; ssize_t n;
        setsid();
        n = read(p[0], sid, sizeof sid - 1);
        if (n <= 0) _exit(1);
        sid[n] = 0;
        gid_t gl[32]; int ng = pw_groups(G.root, pw->name, pw->gid, gl, 32);
        if (ng < 1) { gl[0] = (gid_t)pw->gid; ng = 1; }
        if (setgroups((size_t)ng, gl) < 0 || setgid(pw->gid) < 0 || setuid(pw->uid) < 0) _exit(126);
        if (pw->uid == 0 || setuid(0) == 0 || geteuid() == 0) _exit(126);       /* never root, and the drop is irreversible */
        for (int fd = 3; fd < 1024; fd++) close(fd);
        char home[300], user[64], logn[64], shell[300], rt[200], se[64], vt[32], kd[40], seat[] = "XDG_SEAT=seat0", path[] = "PATH=/bin:/usr/bin";
        snprintf(home, sizeof home, "HOME=%s", pw->home); snprintf(user, sizeof user, "USER=%s", pw->name);
        snprintf(logn, sizeof logn, "LOGNAME=%s", pw->name); snprintf(shell, sizeof shell, "SHELL=%s", pw->shell[0] ? pw->shell : "/bin/sh");
        snprintf(rt, sizeof rt, "XDG_RUNTIME_DIR=%s/run/user/%u", G.root, pw->uid);
        snprintf(se, sizeof se, "AETHER_SESSION=%.30s", sid); snprintf(vt, sizeof vt, "XDG_VTNR=%d", G.vt);
        snprintf(kd, sizeof kd, "AETHER_SESSION_KIND=%s", kind == K_GREETER ? "greeter" : "user");
        char *ev[] = { home, user, logn, shell, rt, se, vt, kd, seat, path, NULL };
        (void)!chdir(pw->home); if (chdir(pw->home) != 0) (void)!chdir("/");
        umask(077);
        char *av[] = { (char *)G.script, kind == K_GREETER ? (char *)"greeter" : (char *)"user", NULL };
        execve(G.script, av, ev);
        _exit(127);
    }
    close(p[0]);
    char a1[64], a2[32], a3[32], a4[40], out[200] = "";
    snprintf(a1, sizeof a1, "pid=%d", (int)pid); snprintf(a2, sizeof a2, "vt=%d", G.vt);
    snprintf(a3, sizeof a3, "service=dm"); snprintf(a4, sizeof a4, "seat=seat0");
    const char *a[] = { pw->name, kind == K_GREETER ? "greeter" : "graphical", a1, a2, a3, a4, "authenticated=yes" };
    if (sessiond_call("session-open", a, 7, out, sizeof out) != 0) {
        logf_("dm: sessiond refused the %s session for %s: %s", kind == K_GREETER ? "greeter" : "user", pw->name, out);
        close(p[1]); kill(pid, SIGKILL); (void)!waitpid(pid, NULL, 0);
        return -1;
    }
    for (char *q = out; *q; q++) if (*q == ' ' || *q == '\n') { *q = 0; break; }
    if (write(p[1], out, strlen(out)) < 0) { close(p[1]); kill(pid, SIGKILL); (void)!waitpid(pid, NULL, 0); return -1; }
    close(p[1]);
    memset(&G.cur, 0, sizeof G.cur);
    G.cur.kind = kind; G.cur.leader = pid; G.cur.started = time(NULL);
    snprintf(G.cur.sid, sizeof G.cur.sid, "%s", out); snprintf(G.cur.name, sizeof G.cur.name, "%s", pw->name);
    logf_("dm: %s session %s started for %s (pid %d, vt %d)", kind == K_GREETER ? "greeter" : "user", G.cur.sid, pw->name, (int)pid, G.vt);
    return 0;
}

static void end_run(int already_dead)
{
    if (!G.cur.kind) return;
    if (!already_dead) {
        kill(-G.cur.leader, SIGTERM);
        for (int i = 0; i < 20; i++) { if (waitpid(G.cur.leader, NULL, WNOHANG) != 0) { already_dead = 1; break; } struct timespec ts = { 0, 100000000 }; nanosleep(&ts, NULL); }
        if (!already_dead) { kill(-G.cur.leader, SIGKILL); (void)!waitpid(G.cur.leader, NULL, 0); }
    }
    kill(-G.cur.leader, SIGKILL);                                  /* stragglers in the group */
    char out[160]; const char *a[1] = { G.cur.sid };
    (void)sessiond_call("session-close", a, 1, out, sizeof out);
    logf_("dm: session %s (%s) ended", G.cur.sid, G.cur.name);
    memset(&G.cur, 0, sizeof G.cur);
}

static int h_login(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    (void)ctx; (void)argc;
    const char *user = argv[0], *pwd = argv[1];
    PwEnt pw; AuthOutcome o;
    if (who->uid != G.greeter_uid || G.cur.kind != K_GREETER)
        return aipc_fail(r, AIPC_E_DENIED, "only the greeter may log in");
    if (G.pend) return aipc_fail(r, AIPC_E_BUSY, "a sign-in is already in progress");
    int ok_acct = pw_by_name(G.root, user, &pw) == 0 && pw.uid >= G.min_uid && pw.uid != G.greeter_uid && !bad_shell(pw.shell);
    AuthRequest rq = { G.root, "greeter", user, user, "dm", 0 };
    AuthResult rc = auth_authenticate(&rq, pwd, &o);          /* always run: same timing whether or not the account is eligible */
    if (!ok_acct || (rc != AUTH_OK)) {
        struct timespec ts = { 1, 0 }; nanosleep(&ts, NULL);
        if (ok_acct && rc == AUTH_E_PW_EXPIRED) return aipc_fail(r, AIPC_E_DENIED, "password expired: change it on a text console (login)");
        if (ok_acct && rc == AUTH_E_LOCKED) return aipc_fail(r, AIPC_E_DENIED, "account locked");
        if (!ok_acct && rc == AUTH_OK) auth_audit(G.root, "dm: user=%s refused: not an eligible login account (root, system user or no shell)", user);
        return aipc_fail(r, AIPC_E_DENIED, "login incorrect");
    }
    snprintf(G.pend_user, sizeof G.pend_user, "%s", user); G.pend = 1;
    aipc_reply_line(r, "ok");
    return 0;
}

static const AipcMethod methods[] = {
    { "login", AIPC_ACL_ANY, 2, 2, h_login, "login USER PASSWORD - greeter only: authenticate and start USER's session" },
};
static const AipcService svc = { "dm", methods, sizeof methods / sizeof methods[0], 0 };

static void tick(void *ctx)
{
    (void)ctx;
    time_t now = time(NULL);
    if (G.cur.kind && waitpid(G.cur.leader, NULL, WNOHANG) == G.cur.leader) {
        int was_user = G.cur.kind == K_USER; time_t life = now - G.cur.started;
        end_run(1);
        G.pend = 0;
        if (!was_user && life < 5) G.next_try = now + 5;           /* a greeter that dies at once must not spin */
    }
    if (G.pend) {
        PwEnt pw;
        end_run(0);                                                  /* the greeter goes first: one session per VT */
        G.pend = 0;
        if (pw_by_name(G.root, G.pend_user, &pw) == 0 && spawn(K_USER, &pw) == 0) { auth_audit(G.root, "dm: session %s opened for user=%s", G.cur.sid, pw.name); return; }
        G.next_try = now + 2;
    }
    if (!G.cur.kind && now >= G.next_try) {
        PwEnt gp;
        if (pw_by_name(G.root, G.greeter_user, &gp) != 0 || gp.uid == 0 || gp.uid >= G.min_uid) { logf_("dm: greeter user '%s' is missing or not an unprivileged system user", G.greeter_user); G.next_try = now + 30; return; }
        G.greeter_uid = gp.uid;
        if (spawn(K_GREETER, &gp) != 0) G.next_try = now + 3;
    }
}
static void stopping(void *ctx) { (void)ctx; end_run(0); }

int main(int argc, char **argv)
{
    G.root = ""; G.script = "/usr/lib/aether/session-run"; G.greeter_user = "aether-greeter"; G.vt = 7; G.min_uid = 1000;
    const char *dir = "/run/aether/dm";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--root") && i + 1 < argc) G.root = argv[++i];
        else if (!strcmp(argv[i], "--vt") && i + 1 < argc) G.vt = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--greeter-user") && i + 1 < argc) G.greeter_user = argv[++i];
        else if (!strcmp(argv[i], "--session-script") && i + 1 < argc) G.script = argv[++i];
        else if (!strcmp(argv[i], "--min-uid") && i + 1 < argc) G.min_uid = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--ipc-dir") && i + 1 < argc) dir = argv[++i];
        else { fprintf(stderr, "usage: aether-dm [--root DIR] [--vt N] [--greeter-user NAME] [--session-script PATH] [--min-uid N] [--ipc-dir DIR]\n"); return 2; }
    }
    if (geteuid() != 0) { fprintf(stderr, "aether-dm: must run as root (it is a supervisor; the desktop never runs as root)\n"); return 1; }
    if (sodium_init() < 0 || G.vt < 1 || G.vt > 63) return 1;
    signal(SIGCHLD, SIG_DFL);
    AipcDaemon d; memset(&d, 0, sizeof d);
    d.name = "greeter"; d.svc = &svc; d.sock_mode = 0666; d.tick_ms = 200; d.tick = tick; d.stopping = stopping;
    return aipc_daemon_run(&d, dir);
}
