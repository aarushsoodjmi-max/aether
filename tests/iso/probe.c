/* probe: a tiny static program for tests/integration-isolation.sh. It reports what the kernel says about the calling
 * process (uid, gid, groups, capabilities, environment, tty ownership) and attempts file/socket operations on request, so
 * the test can assert on REAL permission checks instead of trusting the code under test. It is test tooling only.
 *   probe id | env | caps | caps-of PID | tty | cat FILE | write FILE TEXT | ls DIR | connect SOCK | stat FILE
 *   probe session KIND OUTDIR      (what aether-dm's session script does: record identity, then wait until OUTDIR/exit exists)
 *   probe hold                     (record identity to stdout, then sleep: a long-running process of the user)
 *   probe shell                    (a login shell stand-in: print identity and the environment, run lines from stdin: `id`, `exit`) */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <unistd.h>

extern char **environ;

static void ident(FILE *f)
{
    uid_t r, e, s; gid_t rg, eg, sg; gid_t gl[64]; int n = getgroups(64, gl);
    getresuid(&r, &e, &s); getresgid(&rg, &eg, &sg);
    fprintf(f, "uid=%u euid=%u suid=%u gid=%u egid=%u groups=", r, e, s, rg, eg);
    for (int i = 0; i < n; i++) fprintf(f, "%s%u", i ? "," : "", gl[i]);
    fprintf(f, "\n");
}
static void caps(FILE *f, const char *pid)
{
    char p[64], line[256]; snprintf(p, sizeof p, "/proc/%s/status", pid);
    FILE *s = fopen(p, "r"); if (!s) { fprintf(f, "caps: unreadable\n"); return; }
    while (fgets(line, sizeof line, s)) if (!strncmp(line, "Cap", 3) || !strncmp(line, "Uid", 3)) fputs(line, f);
    fclose(s);
}

int main(int argc, char **argv)
{
    const char *b0 = strrchr(argv[0], '/'); b0 = b0 ? b0 + 1 : argv[0]; if (*b0 == '-') b0++;
    const char *m = !strcmp(b0, "psh") ? "shell" : (argc > 1 ? argv[1] : "id");
    if (!strcmp(m, "id")) { ident(stdout); return 0; }
    if (!strcmp(m, "env")) { for (char **e = environ; *e; e++) puts(*e); return 0; }
    if (!strcmp(m, "caps")) { caps(stdout, "self"); return 0; }
    if (!strcmp(m, "caps-of") && argc > 2) { caps(stdout, argv[2]); return 0; }
    if (!strcmp(m, "tty")) {
        struct stat st; if (fstat(0, &st) != 0) { puts("tty: none"); return 1; }
        printf("tty uid=%u gid=%u mode=%o\n", st.st_uid, st.st_gid, st.st_mode & 07777); return 0;
    }
    if (!strcmp(m, "cat") && argc > 2) {
        int fd = open(argv[2], O_RDONLY); if (fd < 0) { printf("ERR %s\n", strerror(errno)); return 1; }
        char b[512]; ssize_t n; while ((n = read(fd, b, sizeof b)) > 0) fwrite(b, 1, (size_t)n, stdout); close(fd); return 0;
    }
    if (!strcmp(m, "write") && argc > 3) {
        int fd = open(argv[2], O_WRONLY | O_APPEND); if (fd < 0) { printf("ERR %s\n", strerror(errno)); return 1; }
        if (write(fd, argv[3], strlen(argv[3])) < 0) { printf("ERR %s\n", strerror(errno)); return 1; } close(fd); puts("OK"); return 0;
    }
    if (!strcmp(m, "ls") && argc > 2) {
        DIR *d = opendir(argv[2]); if (!d) { printf("ERR %s\n", strerror(errno)); return 1; }
        struct dirent *e; while ((e = readdir(d))) puts(e->d_name); closedir(d); return 0;
    }
    if (!strcmp(m, "stat") && argc > 2) {
        struct stat st; if (stat(argv[2], &st) != 0) { printf("ERR %s\n", strerror(errno)); return 1; }
        printf("uid=%u gid=%u mode=%o\n", st.st_uid, st.st_gid, st.st_mode & 07777); return 0;
    }
    if (!strcmp(m, "connect") && argc > 2) {
        int s = socket(AF_UNIX, SOCK_STREAM, 0); struct sockaddr_un a; memset(&a, 0, sizeof a); a.sun_family = AF_UNIX; snprintf(a.sun_path, sizeof a.sun_path, "%s", argv[2]);
        if (connect(s, (struct sockaddr *)&a, sizeof a) != 0) { printf("ERR %s\n", strerror(errno)); return 1; } puts("OK"); return 0;
    }
    if (!strcmp(m, "session") && argc > 3) {
        char p[300]; snprintf(p, sizeof p, "%s/%s.out", argv[3], argv[2]);
        FILE *f = fopen(p, "w"); if (!f) return 1;
        ident(f); fprintf(f, "pid=%d sid=%d pgid=%d\n", getpid(), getsid(0), getpgid(0));
        const char *k[] = { "HOME", "USER", "LOGNAME", "XDG_RUNTIME_DIR", "AETHER_SESSION", "XDG_VTNR", "XDG_SEAT", "AETHER_SESSION_KIND", "PATH", NULL };
        for (int i = 0; k[i]; i++) fprintf(f, "%s=%s\n", k[i], getenv(k[i]) ? getenv(k[i]) : "(unset)");
        caps(f, "self"); fclose(f);
        char x[300]; snprintf(x, sizeof x, "%s/exit", argv[3]);
        for (;;) { if (access(x, F_OK) == 0) return 0; usleep(100000); }
    }
    if (!strcmp(m, "hold")) { ident(stdout); fflush(stdout); for (;;) sleep(1); }
    if (!strcmp(m, "shell")) {
        ident(stdout); printf("HOME=%s USER=%s LOGNAME=%s XDG_RUNTIME_DIR=%s AETHER_SESSION=%s\n", getenv("HOME"), getenv("USER"), getenv("LOGNAME"), getenv("XDG_RUNTIME_DIR"), getenv("AETHER_SESSION"));
        printf("argv0=%s\n", argv[0]); fflush(stdout);
        char l[200]; while (fgets(l, sizeof l, stdin)) {
            l[strcspn(l, "\n")] = 0;
            if (!strcmp(l, "exit")) return 0;
            if (!strcmp(l, "id")) ident(stdout);
            if (!strcmp(l, "tty")) { struct stat st; if (fstat(0, &st) == 0) printf("tty uid=%u mode=%o\n", st.st_uid, st.st_mode & 07777); }
            if (!strcmp(l, "caps")) caps(stdout, "self");
            if (!strcmp(l, "bg")) { pid_t c = fork(); if (c == 0) { setsid(); for (;;) sleep(1); } printf("BG %d\n", (int)c); }
            if (!strcmp(l, "hold")) { printf("HOLD\n"); fflush(stdout); for (;;) sleep(1); }
            fflush(stdout);
        }
        return 0;
    }
    fprintf(stderr, "probe: bad arguments\n"); return 2;
}
