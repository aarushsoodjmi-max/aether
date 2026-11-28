/*
 * assctl: command line client of Aether System Services.
 *
 *   assctl [--run DIR] [--no-wait] list | status N | start N | stop N |
 *                      restart N | enable N | disable N | logs N [LINES] |
 *                      events [LINES]
 *   assctl check [DIR]       validate definitions offline (no daemon needed)
 *
 * start/stop/restart wait (up to 10 s) until the service has settled and
 * report failure with its diagnostic; --no-wait returns immediately.
 * Socket: $AETHER_ASS_RUN or --run DIR + /ass.sock (default /run/aether/ass).
 * Exit status: 0 ok, 1 operation failed / invalid configuration, 2 usage.
 */
#define _GNU_SOURCE
#include "ass.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_RUN  "/run/aether/ass"
#define DEFAULT_DEFS "/etc/aether/ass/services"
#define WAIT_MS      10000

static char sockpath[PATH_MAX + 16];

/* One request, whole reply into buf. 0 ok; 1 error: reply; -1 no daemon. */
static int request(const char *req, char *buf, size_t sz)
{
    struct sockaddr_un sa;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    size_t used = 0;
    ssize_t n;

    buf[0] = '\0';
    if (fd < 0)
        return -1;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(sockpath) >= sizeof(sa.sun_path)) {
        close(fd);
        return -1;
    }
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", sockpath);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        snprintf(buf, sz, "cannot reach the service manager (%s): %s\n",
                 sockpath, strerror(errno));
        close(fd);
        return -1;
    }
    if (write(fd, req, strlen(req)) < 0) {
        close(fd);
        return -1;
    }
    shutdown(fd, SHUT_WR);
    while (used + 1 < sz && (n = read(fd, buf + used, sz - used - 1)) > 0)
        used += (size_t)n;
    buf[used] = '\0';
    close(fd);
    return strncmp(buf, "error:", 6) == 0 ? 1 : 0;
}

static void msleep(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

/* Parse "name: state" and "pid: N" from a status reply. */
static void parse_status(const char *reply, char *state, size_t ssz, int *pid)
{
    const char *p = strstr(reply, ": ");

    state[0] = '\0';
    *pid = 0;
    if (p) {
        p += 2;
        size_t n = strcspn(p, " \n");

        snprintf(state, ssz, "%.*s", (int)(n < ssz - 1 ? n : ssz - 1), p);
        if (strstr(p, "(pending)") && strstr(p, "(pending)") < strchr(p, '\n'))
            snprintf(state, ssz, "starting");
    }
    p = strstr(reply, "\n  pid: ");
    if (p)
        *pid = atoi(p + 8);
}

static int op_with_wait(const char *verb, const char *name, int wait)
{
    char req[160], reply[ASS_REPLY_MAX], state[32];
    int rc, old_pid = 0, pid, waited = 0;

    if (strcmp(verb, "restart") == 0) {
        snprintf(req, sizeof(req), "status %s\n", name);
        if (request(req, reply, sizeof(reply)) == 0)
            parse_status(reply, state, sizeof(state), &old_pid);
    }
    snprintf(req, sizeof(req), "%s %s\n", verb, name);
    rc = request(req, reply, sizeof(reply));
    if (rc != 0) {
        fputs(reply, stderr);
        return 1;
    }
    if (!wait || strcmp(verb, "enable") == 0 || strcmp(verb, "disable") == 0) {
        fputs(reply, stdout);
        return 0;
    }
    snprintf(req, sizeof(req), "status %s\n", name);
    for (;;) {
        rc = request(req, reply, sizeof(reply));
        if (rc != 0) {
            fputs(reply, stderr);
            return 1;
        }
        parse_status(reply, state, sizeof(state), &pid);
        int settled;

        if (strcmp(verb, "stop") == 0)      /* only a stopped service is done */
            settled = strcmp(state, "inactive") == 0 ||
                      strcmp(state, "failed") == 0 ||
                      strcmp(state, "exited") == 0;
        else
            settled = strcmp(state, "starting") != 0 &&
                      strcmp(state, "stopping") != 0;

        if (settled && strcmp(verb, "restart") == 0 && old_pid &&
            strcmp(state, "running") == 0 && pid == old_pid)
            settled = 0;                    /* still the old process */
        if (settled || waited >= WAIT_MS)
            break;
        msleep(50);
        waited += 50;
    }
    if (strcmp(state, "failed") == 0 || waited >= WAIT_MS) {
        fputs(reply, stderr);
        if (waited >= WAIT_MS)
            fprintf(stderr, "assctl: timed out waiting for %s\n", name);
        return 1;
    }
    fputs(reply, stdout);
    return 0;
}

/* ---- offline check ---- */

static int bad_files;

static void report_issue(void *ctx, const char *file, const char *msg)
{
    (void)ctx;
    fprintf(stderr, "REJECTED %s: %s\n", file, msg);
    bad_files++;
}

static int check(const char *dir)
{
    AssDef *defs = calloc(ASS_MAX_SERVICES, sizeof(*defs));
    AssGraph *g = calloc(1, sizeof(*g));
    int n, unusable, warnings = 0, rejected = 0, failed;

    if (!defs || !g) {
        fprintf(stderr, "assctl: out of memory\n");
        return 1;
    }
    n = ass_load_dir(dir, defs, ASS_MAX_SERVICES, report_issue, NULL, &rejected);
    if (n < 0) {
        fprintf(stderr, "assctl: cannot read %s: %s\n", dir, strerror(errno));
        return 1;
    }
    unusable = ass_graph_build(defs, n, g);
    for (int i = 0; i < n; i++) {
        char e[256];

        if (g->status[i] != ASS_NODE_OK)
            fprintf(stderr, "UNUSABLE %s: %s\n", defs[i].name, g->message[i]);
        if (ass_def_check_exec(&defs[i], e, sizeof(e)) != 0) {
            fprintf(stderr, "warning: %s: %s\n", defs[i].name, e);
            warnings++;
        }
    }
    if (g->order_count) {
        printf("start order:");
        for (int k = 0; k < g->order_count; k++)
            printf(" %s", defs[g->order[k]].name);
        printf("\n");
    }
    failed = rejected > 0 || unusable > 0;
    printf("check: %d service(s), %d rejected file(s), %d unusable, "
           "%d warning(s): %s\n", n, rejected, unusable, warnings,
           failed ? "FAILED" : "ok");
    free(defs);
    free(g);
    return failed ? 1 : 0;
}

static int usage(FILE *f, int rc)
{
    fprintf(f, "Usage: assctl [--run DIR] [--no-wait] list | status NAME | "
               "start NAME |\n"
               "              stop NAME | restart NAME | enable NAME | "
               "disable NAME |\n"
               "              logs NAME [LINES] | events [LINES]\n"
               "       assctl check [DIR]\n");
    return rc;
}

int main(int argc, char **argv)
{
    const char *run = getenv("AETHER_ASS_RUN");
    int wait = 1, i = 1;
    const char *cmd;
    char req[200], reply[ASS_REPLY_MAX];
    int rc;

    if (!run)
        run = DEFAULT_RUN;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (strcmp(argv[i], "--no-wait") == 0)
            wait = 0;
        else if (strcmp(argv[i], "--run") == 0 && i + 1 < argc)
            run = argv[++i];
        else if (strcmp(argv[i], "--help") == 0)
            return usage(stdout, 0);
        else
            return usage(stderr, 2);
    }
    if (i >= argc)
        return usage(stderr, 2);
    cmd = argv[i++];
    snprintf(sockpath, sizeof(sockpath), "%s/ass.sock", run);

    if (strcmp(cmd, "check") == 0 && argc - i <= 1)
        return check(i < argc ? argv[i] : DEFAULT_DEFS);
    if ((strcmp(cmd, "start") == 0 || strcmp(cmd, "stop") == 0 ||
         strcmp(cmd, "restart") == 0 || strcmp(cmd, "enable") == 0 ||
         strcmp(cmd, "disable") == 0) && argc - i == 1) {
        if (!ass_valid_name(argv[i])) {
            fprintf(stderr, "assctl: invalid service name\n");
            return 2;
        }
        return op_with_wait(cmd, argv[i], wait);
    }
    if (strcmp(cmd, "status") == 0 && argc - i == 1 && ass_valid_name(argv[i]))
        snprintf(req, sizeof(req), "status %s\n", argv[i]);
    else if (strcmp(cmd, "list") == 0 && argc == i)
        snprintf(req, sizeof(req), "list\n");
    else if (strcmp(cmd, "events") == 0 && argc - i <= 1)
        snprintf(req, sizeof(req), "events %s\n", i < argc ? argv[i] : "");
    else if (strcmp(cmd, "logs") == 0 && argc - i >= 1 && argc - i <= 2 &&
             ass_valid_name(argv[i]))
        snprintf(req, sizeof(req), "logs %s %s\n", argv[i],
                 i + 1 < argc ? argv[i + 1] : "");
    else
        return usage(stderr, 2);

    rc = request(req, reply, sizeof(reply));
    fputs(reply, rc ? stderr : stdout);
    return rc ? 1 : 0;
}
