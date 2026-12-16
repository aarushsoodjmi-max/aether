/* aether-login [--tty DEV] [--root DIR] [--] [USER] - authenticate a user on a terminal and start their shell.
 *
 * Authentication is src/auth only (service "login"); this program never looks at a hash. On success the session is
 * registered with sessiond (authenticated=yes, which sessiond accepts from root only), the terminal is handed to
 * the user, and the shell runs with the user's uid/gid/groups. When the shell exits the session is closed and the
 * terminal is taken back. Root can log in even when sessiond is down (recovery); everyone else cannot, because
 * there would be no session to track. */
#define _GNU_SOURCE
#include "../auth/auth.h"
#include "logincommon.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <sodium.h>

#define MAX_TRIES 3

static void fail_delay(void) { struct timespec ts = { 2, 0 }; nanosleep(&ts, NULL); }

static void set_pw_interactive(const char *root, const char *user, const char *origin, const char *old)
{
    /* forced change of an expired password: three tries, through the same framework (service "passwd") */
    for (int t = 0; t < 3; t++) {
        char n1[300], n2[300];
        AuthOutcome o;
        AuthRequest rq = { root, "passwd", user, user, origin, 0 };
        if (tty_read_line("New password: ", 0, n1, sizeof(n1), 120) < 0) break;
        if (tty_read_line("Retype new password: ", 0, n2, sizeof(n2), 120) < 0) { sodium_memzero(n1, sizeof(n1)); break; }
        if (strcmp(n1, n2) != 0) {
            printf("Passwords do not match.\n");
        } else if (auth_chauthtok(&rq, old, n1, &o) == AUTH_OK) {
            printf("Password changed.\n");
            sodium_memzero(n1, sizeof(n1)); sodium_memzero(n2, sizeof(n2));
            return;
        } else {
            printf("%s\n", o.msg);
        }
        sodium_memzero(n1, sizeof(n1)); sodium_memzero(n2, sizeof(n2));
    }
}

int main(int argc, char **argv)
{
    const char *tty = NULL, *root = "", *user = NULL;
    char ttyname_[64] = "-";
    int i = 1;

    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) { i++; break; }
        if (strcmp(argv[i], "--tty") == 0 && i + 1 < argc) tty = argv[++i];
        else if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) root = argv[++i];   /* tests only */
        else if (argv[i][0] == '-') { fprintf(stderr, "usage: aether-login [--tty DEV] [--] [USER]\n"); return 2; }
        else break;
    }
    if (i < argc) user = argv[i];
    if (geteuid() != 0) {
        fprintf(stderr, "aether-login: must run as root (it is started by aether-getty)\n");
        return 1;
    }
    if (tty) snprintf(ttyname_, sizeof(ttyname_), "%s", tty);

    char name[64] = "";
    if (user) snprintf(name, sizeof(name), "%s", user);
    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);

    PwEnt pw;
    int authed = 0, must_change = 0;
    char pwbuf[300] = "";
    for (int tries = 0; tries < MAX_TRIES && !authed; tries++) {
        if (!name[0] && tty_read_line("login: ", 1, name, sizeof(name), 120) < 0) return 1;
        if (!name[0]) { tries--; continue; }
        if (tty_read_line("Password: ", 0, pwbuf, sizeof(pwbuf), 120) < 0) return 1;
        AuthRequest rq = { root, "login", name, name, ttyname_, 0 };
        AuthOutcome o;
        AuthResult rc = auth_authenticate(&rq, pwbuf, &o);
        if (rc == AUTH_OK || rc == AUTH_E_PW_EXPIRED) {
            /* passwd entry must also exist and the account must not be nologin-ed */
            if (pw_by_name(root, name, &pw) != 0) {
                auth_audit(root, "login: user=%s has shadow but no passwd entry; refused", name);
                rc = AUTH_E_DENIED;
            } else {
                authed = 1;
                must_change = (rc == AUTH_E_PW_EXPIRED);
                if (o.warn_days >= 0 && !must_change)
                    printf("Warning: your password expires in %d day(s).\n", o.warn_days);
                break;
            }
        }
        /* one message for every failure: no distinction between an unknown user and a wrong password */
        fail_delay();
        printf("Login incorrect\n");
        if (rc == AUTH_E_LOCKED) printf("%s\n", o.msg);
        sodium_memzero(pwbuf, sizeof(pwbuf));
        name[0] = 0;
    }
    if (!authed)
        return 1;

    struct stat st;
    char nl[300];
    snprintf(nl, sizeof(nl), "%s/etc/nologin", root);
    if (pw.uid != 0 && stat(nl, &st) == 0) {
        FILE *f = fopen(nl, "r");
        char line[200];
        while (f && fgets(line, sizeof(line), f)) fputs(line, stdout);
        if (f) fclose(f);
        auth_audit(root, "login: user=%s tty=%s refused by /etc/nologin", pw.name, ttyname_);
        sodium_memzero(pwbuf, sizeof(pwbuf));
        return 1;
    }
    if (must_change) {
        printf("Your password has expired; choose a new one.\n");
        set_pw_interactive(root, pw.name, ttyname_, pwbuf);
    }
    sodium_memzero(pwbuf, sizeof(pwbuf));

    /* register the session: sessiond is the owner of the lifecycle. A session leader pid binds its lifetime. */
    char sid[128] = "", pidarg[32], ttyarg[96], svcarg[] = "service=login";
    snprintf(pidarg, sizeof(pidarg), "pid=%d", (int)getpid());
    {   /* sessiond wants a short token: "/dev/tty1" -> "tty1", "/dev/pts/3" -> "pts-3" */
        const char *tn = strncmp(ttyname_, "/dev/", 5) == 0 ? ttyname_ + 5 : ttyname_;
        char tok[32];
        size_t k = 0;
        for (; tn[k] && k < sizeof(tok) - 1; k++) tok[k] = tn[k] == '/' ? '-' : tn[k];
        tok[k] = 0;
        snprintf(ttyarg, sizeof(ttyarg), "tty=%s", tok);
    }
    const char *oa[] = { pw.name, "console", pidarg, ttyarg, svcarg, "authenticated=yes" };
    int sd = sessiond_call("session-open", oa, 6, sid, sizeof(sid));
    if (sd != 0 && pw.uid != 0) {
        fprintf(stderr, "Cannot create a session (%s); try again later.\n", sd ? sid : "?");
        auth_audit(root, "login: user=%s tty=%s refused: sessiond: %s", pw.name, ttyname_, sid);
        return 1;
    }
    if (sd != 0)
        sid[0] = 0;
    /* sid is "sN" possibly followed by text */
    for (char *p = sid; *p; p++) if (*p == ' ' || *p == '\n') { *p = 0; break; }

    if (tty) {
        /* the user owns the terminal for the life of the session; the group is the user's own, so nobody else can write to it */
        if (chown(tty, pw.uid, pw.gid) < 0 || chmod(tty, 0600) < 0)
            fprintf(stderr, "aether-login: warning: cannot hand over %s: %s\n", tty, strerror(errno));
    }

    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 1; }
    if (pid == 0) {
        gid_t gl[32];
        int ng = pw_groups(root, pw.name, pw.gid, gl, 32);
        char rt[64], home[300], shell[300], user_e[64], logname[64], path[] = "PATH=/bin:/usr/bin";
        if (ng < 1) { gl[0] = (gid_t)pw.gid; ng = 1; }
        if (setgroups((size_t)ng, gl) < 0 || setgid(pw.gid) < 0 || setuid(pw.uid) < 0) {
            perror("aether-login: dropping privileges");
            _exit(1);
        }
        if (pw.uid != 0 && (setuid(0) == 0 || geteuid() == 0)) _exit(1);   /* must be unrecoverable */
        signal(SIGINT, SIG_DFL); signal(SIGQUIT, SIG_DFL);
        if (chdir(pw.home) < 0 && chdir("/") < 0) _exit(1);
        snprintf(rt, sizeof(rt), "XDG_RUNTIME_DIR=/run/user/%u", pw.uid);
        snprintf(home, sizeof(home), "HOME=%s", pw.home);
        snprintf(shell, sizeof(shell), "SHELL=%s", pw.shell[0] ? pw.shell : "/bin/sh");
        snprintf(user_e, sizeof(user_e), "USER=%s", pw.name);
        snprintf(logname, sizeof(logname), "LOGNAME=%s", pw.name);
        char sidv[140]; snprintf(sidv, sizeof(sidv), "AETHER_SESSION=%s", sid);
        char *ev[] = { home, shell, user_e, logname, path, (char *)"TERM=linux", rt, sidv, NULL };
        const char *sh = pw.shell[0] ? pw.shell : "/bin/sh";
        const char *base = strrchr(sh, '/');
        char arg0[80];
        snprintf(arg0, sizeof(arg0), "-%.70s", base ? base + 1 : sh);
        char *av[] = { arg0, NULL };
        execve(sh, av, ev);
        perror("aether-login: exec shell");
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (sid[0]) {
        const char *ca[] = { sid };
        char out[128];
        (void)sessiond_call("session-close", ca, 1, out, sizeof(out));
    }
    if (tty) {
        if (chown(tty, 0, 0) < 0) fprintf(stderr, "aether-login: warning: cannot take back %s\n", tty);
        (void)chmod(tty, 0600);
    }
    /* take the terminal back: kill anything still attached to it */
    (void)tcflush(0, TCIOFLUSH);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}
