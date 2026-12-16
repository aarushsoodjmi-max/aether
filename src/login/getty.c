/* aether-getty TTY - own a terminal (a VT or a serial line), print the banner, read a user name and hand over to
 * aether-login. It never authenticates: the password is only ever read by aether-login. ASS runs one instance per
 * terminal (config/ass/services/getty-*.service) and restarts it when the login session ends. */
#define _GNU_SOURCE
#include "logincommon.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>
#include <unistd.h>

#define LOGIN_BIN "/bin/aether-login"

static int valid_tty(const char *t)
{
    /* /dev/ttyN, /dev/ttySN, /dev/ttyAMAN, /dev/hvcN only: no traversal, no other nodes */
    static const char *const pre[] = { "/dev/tty", "/dev/ttyS", "/dev/ttyAMA", "/dev/hvc", NULL };
    for (int i = 0; pre[i]; i++) {
        size_t n = strlen(pre[i]);
        if (strncmp(t, pre[i], n) == 0 && t[n] >= '0' && t[n] <= '9') {
            for (const char *p = t + n; *p; p++)
                if (*p < '0' || *p > '9')
                    return 0;
            return 1;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *tty = NULL, *login = LOGIN_BIN, *root = "";
    char err[160], name[64];
    struct utsname u;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--login") == 0 && i + 1 < argc) login = argv[++i];   /* tests only */
        else if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) root = argv[++i];
        else if (argv[i][0] != '-' && !tty) tty = argv[i];
        else { fprintf(stderr, "usage: aether-getty /dev/ttyN|/dev/ttySN\n"); return 2; }
    }
    if (!tty || !valid_tty(tty)) {
        fprintf(stderr, "aether-getty: need a terminal path such as /dev/tty1 or /dev/ttyS0\n");
        return 2;
    }
    if (geteuid() != 0) {
        fprintf(stderr, "aether-getty: must run as root\n");
        return 1;
    }
    /* Own session, then the terminal: vhangup first so no process of an earlier login keeps it open. */
    if (getsid(0) != getpid() && setsid() < 0 && errno != EPERM) {
        perror("setsid");
        return 1;
    }
    signal(SIGHUP, SIG_IGN);
    if (tty_acquire(tty, 1, err, sizeof(err)) < 0) {
        fprintf(stderr, "aether-getty: %s\n", err);
        sleep(5);                       /* do not spin when ASS restarts us */
        return 1;
    }
    signal(SIGHUP, SIG_DFL);

    /* /etc/issue is deliberately not interpreted: a fixed banner leaks no more than the kernel name. */
    if (uname(&u) == 0)
        printf("\nAether OS (%s) %s\n\n", u.machine, tty + 5);
    (void)root;
    for (;;) {
        char host[65] = "aether";
        (void)gethostname(host, sizeof(host) - 1);
        host[sizeof(host) - 1] = 0;
        snprintf(name, sizeof(name), "%.40s", host);
        char prompt[96];
        snprintf(prompt, sizeof(prompt), "%s login: ", name);
        int n = tty_read_line(prompt, 1, name, sizeof(name), 300);
        if (n < 0) {
            /* EOF or idle timeout: restart so the line is reset */
            return 0;
        }
        if (n == 0)
            continue;
        /* a name starting with '-' would be read as an option by login */
        if (name[0] == '-') {
            fprintf(stderr, "Login incorrect\n");
            continue;
        }
        break;
    }
    {
        char *av[] = { (char *)login, (char *)"--tty", (char *)tty, (char *)"--", name, NULL };
        char *ev[] = { (char *)"PATH=/bin:/usr/bin:/sbin:/usr/sbin", (char *)"TERM=linux", NULL };
        execve(login, av, ev);
        perror("aether-getty: exec login");
    }
    sleep(5);
    return 1;
}
