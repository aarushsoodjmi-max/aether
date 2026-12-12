/* runner.c - run an upstream tool (e2fsck, sfdisk, mke2fs, mkswap, mkfs.fat) with a timeout and no shell.
 * Used by the fsck policy and the partition/format wrappers. No custom filesystem or partition code lives here. */
#define _GNU_SOURCE
#include "storage_priv.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static long long now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Keep the LAST bytes (the error is at the end of a long fsck report) and strip control characters. */
static void keep_tail(StorageRunResult *r, size_t *len, const char *buf, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)buf[i];

        if (*len + 1 >= sizeof(r->output)) {
            memmove(r->output, r->output + 1, sizeof(r->output) - 2);
            *len = sizeof(r->output) - 2;
        }
        r->output[(*len)++] = (c == '\n' || (c >= 0x20 && c < 0x7f)) ? (char)c : '?';
    }
    r->output[*len] = '\0';
}

int storage_run_program(const char *const *argv, const char *input, int timeout_ms, StorageRunResult *res)
{
    static char *const env[] = { (char *)"PATH=/usr/sbin:/sbin:/usr/bin:/bin", (char *)"LC_ALL=C", (char *)"E2FSPROGS_SKIP_PROGRESS=1", NULL };
    int inp[2] = { -1, -1 }, outp[2] = { -1, -1 }, status = 0, killed = 0;
    size_t olen = 0, ilen = input ? strlen(input) : 0, ioff = 0;
    long long deadline, term_at = 0;
    struct sigaction ign, old;
    pid_t pid;

    memset(res, 0, sizeof(*res));
    res->exit_code = -1;
    if (!argv || !argv[0] || argv[0][0] != '/' || timeout_ms < 1 || timeout_ms > 3600000) {
        res->spawn_errno = EINVAL;
        return -1;
    }
    if (pipe2(outp, O_CLOEXEC) < 0 || pipe2(inp, O_CLOEXEC) < 0) {
        res->spawn_errno = errno;
        if (outp[0] >= 0) { close(outp[0]); close(outp[1]); }
        return -1;
    }
    memset(&ign, 0, sizeof(ign));
    ign.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &ign, &old);
    pid = fork();
    if (pid < 0) {
        res->spawn_errno = errno;
        close(inp[0]); close(inp[1]); close(outp[0]); close(outp[1]);
        sigaction(SIGPIPE, &old, NULL);
        return -1;
    }
    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR);

        setpgid(0, 0);
        signal(SIGPIPE, SIG_DFL);
        dup2(inp[0], 0);
        dup2(outp[1], 1);
        dup2(outp[1], 2);
        if (nul >= 0) close(nul);
        for (int fd = 3; fd < 256; fd++)
            close(fd);
        execve(argv[0], (char *const *)argv, env);
        /* exec failed: tell the parent through the exit status (127 = not executable) */
        _exit(127);
    }
    setpgid(pid, pid);
    close(inp[0]);
    close(outp[1]);
    fcntl(inp[1], F_SETFL, O_NONBLOCK);
    if (ilen == 0) { close(inp[1]); inp[1] = -1; }
    deadline = now_ms() + timeout_ms;
    for (;;) {
        struct pollfd pf[2];
        int np = 0, rc;
        long long now = now_ms();
        int wait_ms;

        if (!killed && now >= deadline) {
            killed = 1;
            res->timed_out = 1;
            kill(-pid, SIGTERM);
            term_at = now;
        }
        if (killed == 1 && now - term_at >= 2000) {
            killed = 2;
            kill(-pid, SIGKILL);
        }
        pf[np].fd = outp[0]; pf[np].events = POLLIN; np++;
        if (inp[1] >= 0) { pf[np].fd = inp[1]; pf[np].events = POLLOUT; np++; }
        wait_ms = killed ? 200 : (int)((deadline - now) > 500 ? 500 : (deadline - now));
        if (wait_ms < 1) wait_ms = 1;
        rc = poll(pf, (nfds_t)np, wait_ms);
        if (rc < 0 && errno != EINTR)
            break;
        if (rc > 0) {
            if (pf[0].revents & (POLLIN | POLLHUP | POLLERR)) {
                char buf[512];
                ssize_t n = read(outp[0], buf, sizeof(buf));

                if (n > 0)
                    keep_tail(res, &olen, buf, (size_t)n);
                else if (n == 0)
                    break;                      /* EOF: every writer closed */
            }
            if (np > 1 && (pf[1].revents & (POLLOUT | POLLERR | POLLHUP))) {
                ssize_t n = write(inp[1], input + ioff, ilen - ioff);

                if (n > 0) ioff += (size_t)n;
                if (n < 0 && errno != EAGAIN && errno != EINTR) ioff = ilen;
                if (ioff >= ilen) { close(inp[1]); inp[1] = -1; }
            }
        }
        if (killed == 2 && now_ms() - term_at > 6000)
            break;                              /* a stuck D-state child must not hang the daemon forever */
    }
    if (inp[1] >= 0) close(inp[1]);
    close(outp[0]);
    if (killed) kill(-pid, SIGKILL);
    /* Reap. Bounded by the same deadline: a tool that closed its output but keeps running is killed too. */
    for (int i = 0;; i++) {
        pid_t w = waitpid(pid, &status, WNOHANG);

        if (w == pid)
            break;
        if (w < 0 && errno != EINTR) {
            status = 0;
            break;
        }
        if (!killed && now_ms() >= deadline) {
            killed = 1;
            res->timed_out = 1;
            kill(-pid, SIGKILL);
        }
        if (killed && i > 100000) {             /* cannot be reaped (uninterruptible sleep): give up on it */
            status = 0;
            break;
        }
        usleep(10000);
    }
    sigaction(SIGPIPE, &old, NULL);
    if (WIFEXITED(status)) {
        res->exit_code = WEXITSTATUS(status);
        if (res->exit_code == 127 && olen == 0) {
            /* 127 with no output from the program itself: execve failed */
            struct stat sb;

            if (stat(argv[0], &sb) < 0) res->spawn_errno = errno;
            else if (access(argv[0], X_OK) < 0) res->spawn_errno = errno;
        }
    } else if (WIFSIGNALED(status)) {
        res->term_signal = WTERMSIG(status);
    }
    return res->spawn_errno ? -1 : 0;
}

int stp_run(const Storage *st, const char *const *argv, const char *input, int timeout_ms, StorageRunResult *res)
{
    if (st->ops.run)
        return st->ops.run(argv, input, timeout_ms, res);
    return storage_run_program(argv, input, timeout_ms, res);
}

static int tool_in_dir(const char *dir, size_t dl, const char *name, char *out, size_t sz)
{
    char p[PATH_MAX];
    struct stat sb;

    if (dl == 0 || dl >= sizeof(p) || dir[0] != '/')
        return -1;
    if ((size_t)snprintf(p, sizeof(p), "%.*s/%s", (int)dl, dir, name) >= sizeof(p))
        return -1;
    if (stat(p, &sb) < 0 || !S_ISREG(sb.st_mode) || access(p, X_OK) < 0)
        return -1;
    stp_scpy(out, sz, p);
    return 0;
}

int stp_find_tool(const Storage *st, const char *name, char *out, size_t sz)
{
    static const char *const sys[] = { "/usr/sbin", "/sbin", "/usr/bin", "/bin", NULL };
    const char *extra = (st->root[0] != '\0') ? getenv("AETHER_STORAGE_TOOLS") : NULL;

    if (!name || !*name || strlen(name) > 32)
        return -1;
    for (const char *c = name; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '.' || *c == '-' || *c == '_'))
            return -1;
    if (extra && *extra) {
        /* Test trees: the override REPLACES the system directories, so a host's own e2fsck/sfdisk can never be picked up by accident. */
        for (const char *p = extra; p && *p;) {
            const char *e = strchr(p, ':');
            size_t l = e ? (size_t)(e - p) : strlen(p);

            if (tool_in_dir(p, l, name, out, sz) == 0)
                return 0;
            if (!e)
                break;
            p = e + 1;
        }
        return -1;
    }
    for (int i = 0; sys[i]; i++)
        if (tool_in_dir(sys[i], strlen(sys[i]), name, out, sz) == 0)
            return 0;
    return -1;
}
