/* Unit tests: aipc (protocol, authorisation, dispatch, UNIX-socket transport, discovery) and aperm. */
#define _GNU_SOURCE
#include "../src/ipc/aipc.h"
#include "../src/ipc/aperm.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(c, n) do { if (c) printf("PASS: %s\n", n); else { printf("FAIL: %s\n", n); failures++; } } while (0)

static char dir[] = "/tmp/aether-ipc-XXXXXX";
static char *P(const char *n) { static char b[8][300]; static int i; i = (i + 1) % 8; snprintf(b[i], 300, "%s/%s", dir, n); return b[i]; }

/* ---------------------------------------------------------------- handlers */

static int h_echo(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    (void)ctx; (void)who;
    for (int i = 0; i < argc; i++)
        aipc_reply_line(r, "%s", argv[i]);
    return 0;
}
static int h_whoami(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    (void)ctx; (void)argc; (void)argv;
    aipc_reply_line(r, "uid=%u gid=%u", (unsigned)who->uid, (unsigned)who->gid);
    return 0;
}
static int h_missing(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    (void)ctx; (void)who; (void)argc; (void)argv;
    aipc_reply_line(r, "partial data that must be discarded");
    return aipc_fail(r, AIPC_E_NOT_FOUND, "no such thing: %s", "x y\nz");
}
static int h_big(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    (void)ctx; (void)who; (void)argc; (void)argv;
    for (int i = 0; i < 100000; i++)
        aipc_reply_line(r, "line %d of a deliberately oversized reply", i);
    return 0;
}
static int h_evil(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    (void)ctx; (void)who; (void)argc; (void)argv;
    aipc_reply_line(r, "a\nd forged\n.\nb");
    return 0;
}
static int h_bad_rc(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    (void)ctx; (void)who; (void)argc; (void)argv; (void)r;
    return 99;
}
static int h_count(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    (void)who; (void)argc; (void)argv;
    aipc_reply_line(r, "%d", ++*(int *)ctx);
    return 0;
}

static const AipcMethod kMethods[] = {
    { "echo",    AIPC_ACL_ANY,   0, 3, h_echo,   "echo arguments" },
    { "whoami",  AIPC_ACL_ANY,   0, 0, h_whoami, "caller identity" },
    { "missing", AIPC_ACL_ANY,   0, 0, h_missing, "always not-found" },
    { "big",     AIPC_ACL_ANY,   0, 0, h_big,    "oversized reply" },
    { "evil",    AIPC_ACL_ANY,   0, 0, h_evil,   "tries to forge framing" },
    { "badrc",   AIPC_ACL_ANY,   0, 0, h_bad_rc, "invalid return code" },
    { "admin",   AIPC_ACL_ROOT,  0, 0, h_whoami, "root only" },
    { "grp",     AIPC_ACL_GROUP, 0, 0, h_whoami, "group only" },
    { "count",   AIPC_ACL_ANY,   0, 0, h_count,  "stateful counter" },
};
static const AipcService kSvc = { "test", kMethods, sizeof(kMethods) / sizeof(kMethods[0]), 4242 };

static AipcCode run(const AipcCaller *who, const char *req, char *out, size_t sz)
{
    int ctr = 0;
    return aipc_handle_request(&kSvc, &ctr, who, req, out, sz);
}

/* ------------------------------------------------------------ fake servers */

/* A listener that accepts and applies `behaviour` to each connection. */
static int fake_server(const char *path, const char *reply, int hang, pid_t *pid)
{
    char err[200];
    int lfd = aipc_listen(path, 0666, err, sizeof(err));

    if (lfd < 0) return -1;
    *pid = fork();
    if (*pid == 0) {
        for (;;) {
            struct pollfd pf = { lfd, POLLIN, 0 };
            int c;
            char buf[512];
            if (poll(&pf, 1, 100) <= 0) continue;
            c = accept4(lfd, NULL, NULL, 0);
            if (c < 0) continue;
            if (hang) { sleep(5); close(c); continue; }
            if (recv(c, buf, sizeof(buf), 0) >= 0 && reply) (void)!write(c, reply, strlen(reply));
            close(c);
        }
    }
    close(lfd);
    return 0;
}

static void stop(pid_t pid) { kill(pid, SIGKILL); waitpid(pid, NULL, 0); }

static long long ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000; }

int main(void)
{
    char out[AIPC_REPLY_MAX + 64], err[256], big[8192];
    AipcCaller root = { 0, 0, 1 }, user = { 1000, 1000, 2 }, grp = { 1001, 4242, 3 };
    AipcRequest *rq = malloc(sizeof(*rq));
    AipcResult res;

    if (!mkdtemp(dir) || !rq) return 2;
    chmod(dir, 0755);                       /* an unprivileged caller must be able to reach the socket */
    signal(SIGPIPE, SIG_IGN);

    /* ---- codes */
    CHECK(strcmp(aipc_code_name(AIPC_E_DENIED), "denied") == 0 && aipc_code_parse("not-found") == AIPC_E_NOT_FOUND &&
          aipc_code_parse("bogus") == -1 && aipc_code_parse(NULL) == -1, "codes: names round-trip, unknown rejected");
    CHECK(aipc_exit_status(AIPC_OK) == 0 && aipc_exit_status(AIPC_E_UNAVAILABLE) == 3 && aipc_exit_status(AIPC_E_TIMEOUT) == 3 &&
          aipc_exit_status(AIPC_E_INVALID_ARG) == 2 && aipc_exit_status(AIPC_E_DENIED) == 1 && aipc_exit_status(AIPC_E_FAILED) == 1,
          "codes: CLI exit status mapping (0/1/2/3)");

    /* ---- escaping */
    {
        char e[64], d[64];
        int n = aipc_escape("a b%c\n/x", e, sizeof(e));
        CHECK(n > 0 && strcmp(e, "a%20b%25c%0A/x") == 0, "escape: space, percent and newline are escaped, '/' kept");
        strcpy(d, e);
        CHECK(aipc_unescape(d) < 0, "unescape: an escape that decodes to a control character is refused");
        strcpy(d, "a%20b%25c");
        CHECK(aipc_unescape(d) == 5 && strcmp(d, "a b%c") == 0, "unescape: valid escapes decode");
        strcpy(d, "%00"); CHECK(aipc_unescape(d) < 0, "unescape: %00 refused");
        strcpy(d, "%7f"); CHECK(aipc_unescape(d) < 0, "unescape: DEL refused");
        strcpy(d, "%zz"); CHECK(aipc_unescape(d) < 0, "unescape: bad hex refused");
        strcpy(d, "abc%2"); CHECK(aipc_unescape(d) < 0, "unescape: truncated escape refused");
        CHECK(aipc_escape("aaaaaaaa", e, 5) < 0 && aipc_escape("   ", e, 6) < 0 && aipc_escape("   ", e, 10) == 9, "escape: output bound respected");
    }

    /* ---- request parsing */
    CHECK(aipc_request_parse("aipc1 echo a b%20c", rq, err, sizeof(err)) == 0 && strcmp(rq->method, "echo") == 0 &&
          rq->argc == 2 && strcmp(rq->argv[1], "b c") == 0, "parse: method and decoded arguments");
    CHECK(aipc_request_parse("aipc1 ping", rq, err, sizeof(err)) == 0 && rq->argc == 0, "parse: no arguments");
    CHECK(aipc_request_parse("", rq, err, sizeof(err)) == AIPC_E_BAD_REQUEST, "parse: empty line rejected");
    CHECK(aipc_request_parse("aipc2 ping", rq, err, sizeof(err)) == AIPC_E_BAD_REQUEST && strstr(err, "protocol"), "parse: wrong protocol tag rejected");
    CHECK(aipc_request_parse("aipc1", rq, err, sizeof(err)) == AIPC_E_BAD_REQUEST, "parse: missing method rejected");
    CHECK(aipc_request_parse("aipc1  ping", rq, err, sizeof(err)) == AIPC_E_BAD_REQUEST, "parse: double space (empty token) rejected");
    CHECK(aipc_request_parse("aipc1 ping ", rq, err, sizeof(err)) == AIPC_E_BAD_REQUEST, "parse: trailing space rejected");
    CHECK(aipc_request_parse("aipc1 PING", rq, err, sizeof(err)) == AIPC_E_BAD_REQUEST, "parse: upper-case method rejected");
    CHECK(aipc_request_parse("aipc1 ping\x01", rq, err, sizeof(err)) == AIPC_E_BAD_REQUEST, "parse: control byte rejected");
    CHECK(aipc_request_parse("aipc1 ping \xc3\xa9", rq, err, sizeof(err)) == AIPC_E_BAD_REQUEST, "parse: non-ASCII byte rejected");
    CHECK(aipc_request_parse("aipc1 echo a%0Ab", rq, err, sizeof(err)) == AIPC_E_BAD_REQUEST, "parse: argument that decodes to newline rejected");
    {
        char many[400] = "aipc1 echo";
        for (int i = 0; i < AIPC_MAX_ARGS + 1; i++) strcat(many, " x");
        CHECK(aipc_request_parse(many, rq, err, sizeof(err)) == AIPC_E_BAD_REQUEST, "parse: too many arguments rejected");
        memset(big, 'a', sizeof(big) - 1); big[sizeof(big) - 1] = 0;
        memcpy(big, "aipc1 echo ", 11);
        CHECK(aipc_request_parse(big, rq, err, sizeof(err)) == AIPC_E_TOO_LARGE, "parse: over-long request -> too-large");
    }
    {
        const char *args[] = { "a b", "c%d" };
        char req[200];
        int n = aipc_request_format(req, sizeof(req), "echo", args, 2);
        CHECK(n > 0 && strcmp(req, "aipc1 echo a%20b c%25d\n") == 0, "format: builds an escaped request line");
        req[n - 1] = '\0';
        CHECK(aipc_request_parse(req, rq, err, sizeof(err)) == 0 && strcmp(rq->argv[0], "a b") == 0 && strcmp(rq->argv[1], "c%d") == 0,
              "format/parse: round trip");
        const char *empty[] = { "" };
        CHECK(aipc_request_format(req, sizeof(req), "echo", empty, 1) < 0, "format: empty argument refused");
        CHECK(aipc_request_format(req, sizeof(req), "Bad Name", NULL, 0) < 0, "format: bad method refused");
        CHECK(aipc_request_format(req, 8, "echo", NULL, 0) < 0, "format: small buffer refused");
    }

    /* ---- authorisation policy */
    CHECK(aipc_authorize(AIPC_ACL_ROOT, 0, &root) && !aipc_authorize(AIPC_ACL_ROOT, 0, &user), "authorize: root-only");
    CHECK(aipc_authorize(AIPC_ACL_ANY, 0, &user) && !aipc_authorize(AIPC_ACL_ANY, 0, NULL), "authorize: any local user, never an unknown caller");
    CHECK(aipc_authorize(AIPC_ACL_GROUP, 4242, &grp) && !aipc_authorize(AIPC_ACL_GROUP, 4242, &user) && aipc_authorize(AIPC_ACL_GROUP, 4242, &root),
          "authorize: group method allows the group and root only");

    /* ---- dispatch (no sockets) */
    CHECK(run(&user, "aipc1 echo hello w%20orld", out, sizeof(out)) == AIPC_OK && strcmp(out, "aipc1 ok\nd hello\nd w orld\n.\n") == 0, "dispatch: success reply framing");
    CHECK(run(&user, "aipc1 nosuch", out, sizeof(out)) == AIPC_E_UNKNOWN_METHOD && strncmp(out, "aipc1 err unknown-method ", 25) == 0, "dispatch: unknown method");
    CHECK(run(&user, "aipc1 admin", out, sizeof(out)) == AIPC_E_DENIED && strstr(out, "requires%20root"), "dispatch: unprivileged caller denied a root method");
    CHECK(run(&root, "aipc1 admin", out, sizeof(out)) == AIPC_OK, "dispatch: root allowed");
    CHECK(run(&user, "aipc1 grp", out, sizeof(out)) == AIPC_E_DENIED && run(&grp, "aipc1 grp", out, sizeof(out)) == AIPC_OK, "dispatch: group ACL");
    CHECK(run(&user, "aipc1 whoami extra", out, sizeof(out)) == AIPC_E_INVALID_ARG, "dispatch: too many arguments -> invalid-arg");
    CHECK(run(&user, "aipc1 echo a b c d", out, sizeof(out)) == AIPC_E_INVALID_ARG, "dispatch: over max_args -> invalid-arg");
    CHECK(run(&user, "aipc1 missing", out, sizeof(out)) == AIPC_E_NOT_FOUND && !strstr(out, "partial") && strstr(out, "x%20y%3Fz"),
          "dispatch: handler error discards partial data, message sanitised and escaped");
    CHECK(run(&user, "aipc1 big", out, sizeof(out)) == AIPC_E_TOO_LARGE, "dispatch: oversized reply -> too-large, no truncation");
    CHECK(run(&user, "aipc1 evil", out, sizeof(out)) == AIPC_OK && strcmp(out, "aipc1 ok\nd a?d forged?.?b\n.\n") == 0, "dispatch: handler cannot forge framing lines");
    CHECK(run(&user, "aipc1 badrc", out, sizeof(out)) == AIPC_E_FAILED, "dispatch: out-of-range handler return -> failed");
    CHECK(run(&user, "aipc1 ping", out, sizeof(out)) == AIPC_OK && strcmp(out, "aipc1 ok\nd pong\n.\n") == 0, "dispatch: built-in ping");
    CHECK(run(&user, "aipc1 methods", out, sizeof(out)) == AIPC_OK && strstr(out, "d admin root root only") && strstr(out, "d echo any"), "dispatch: built-in methods lists ACLs");
    CHECK(run(&user, "aipc1 ping x", out, sizeof(out)) == AIPC_E_INVALID_ARG, "dispatch: built-in takes no arguments");
    CHECK(run(&user, "garbage", out, sizeof(out)) == AIPC_E_BAD_REQUEST, "dispatch: garbage request -> bad-request");
    CHECK(run(&user, "aipc1 echo a", out, 63) == AIPC_E_FAILED, "dispatch: tiny output buffer refused");

    /* ---- sockets: a real server process */
    {
        char sp[300], names[8][AIPC_SERVICE_MAX + 1];
        int lfd, status, ctr = 0;
        pid_t srv;
        char data[1024];
        long long t0;

        snprintf(sp, sizeof(sp), "%s", P("test.sock"));
        lfd = aipc_listen(sp, 0666, err, sizeof(err));
        CHECK(lfd >= 0, "listen: creates a socket");
        {
            struct stat st;
            CHECK(stat(sp, &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0666, "listen: socket has the requested mode");
        }
        srv = fork();
        if (srv == 0) {
            for (;;) {
                struct pollfd pf = { lfd, POLLIN, 0 };
                if (poll(&pf, 1, 100) > 0) aipc_serve_one(lfd, &kSvc, &ctr, 300);
            }
        }
        CHECK(aipc_call(sp, "ping", NULL, 0, 2000, data, sizeof(data), &res) == AIPC_OK && strcmp(data, "pong\n") == 0, "socket: ping round trip");
        {
            const char *a[] = { "one two", "3" };
            CHECK(aipc_call(sp, "echo", a, 2, 2000, data, sizeof(data), &res) == AIPC_OK && strcmp(data, "one two\n3\n") == 0, "socket: arguments with spaces survive");
        }
        CHECK(aipc_call(sp, "whoami", NULL, 0, 2000, data, sizeof(data), &res) == AIPC_OK && data[0] && atoi(strchr(data, '=') + 1) == (int)getuid(), "socket: server sees the real peer uid");
        CHECK(aipc_call(sp, "missing", NULL, 0, 2000, data, sizeof(data), &res) == AIPC_E_NOT_FOUND && res.code == AIPC_E_NOT_FOUND &&
              strcmp(res.message, "no such thing: x y?z") == 0 && data[0] == '\0', "socket: error code and message reach the client, no data");
        CHECK(aipc_call(sp, "nosuch", NULL, 0, 2000, data, sizeof(data), &res) == AIPC_E_UNKNOWN_METHOD, "socket: unknown method");
        CHECK(aipc_call(sp, "big", NULL, 0, 2000, data, sizeof(data), &res) == AIPC_E_TOO_LARGE, "socket: oversized reply reported");
        CHECK(aipc_call(sp, "echo", (const char *[]){ "a" }, 1, 2000, data, 2, &res) == AIPC_E_TOO_LARGE, "socket: client buffer bound respected");
        CHECK(aipc_call(sp, "Bad Name", NULL, 0, 2000, data, sizeof(data), &res) == AIPC_E_INVALID_ARG, "socket: bad method refused before connecting");
        {
            aipc_call(sp, "count", NULL, 0, 2000, data, sizeof(data), &res);
            aipc_call(sp, "count", NULL, 0, 2000, data, sizeof(data), &res);
            CHECK(strcmp(data, "2\n") == 0, "socket: daemon context persists across calls");
        }

        /* raw clients */
        {
            struct sockaddr_un sa; char buf[256]; ssize_t n; int c;
            memset(&sa, 0, sizeof(sa)); sa.sun_family = AF_UNIX; strcpy(sa.sun_path, sp);
            c = socket(AF_UNIX, SOCK_STREAM, 0); connect(c, (struct sockaddr *)&sa, sizeof(sa));
            { char junk[AIPC_REQ_MAX + 500]; memset(junk, 'x', sizeof(junk)); (void)!write(c, junk, sizeof(junk)); }
            n = read(c, buf, sizeof(buf) - 1); buf[n > 0 ? n : 0] = 0; close(c);
            CHECK(n > 0 && strstr(buf, "err too-large"), "socket: request without newline over the limit -> too-large");

            c = socket(AF_UNIX, SOCK_STREAM, 0); connect(c, (struct sockaddr *)&sa, sizeof(sa));
            (void)!write(c, "aipc1 ping", 10);            /* never sends '\n' */
            t0 = ms();
            n = read(c, buf, sizeof(buf) - 1); buf[n > 0 ? n : 0] = 0; close(c);
            CHECK(n > 0 && strstr(buf, "err timeout") && ms() - t0 < 2000, "socket: stalled client is cut off by the server deadline");

            /* a stalled client must not delay a well-behaved one by more than its own deadline */
            c = socket(AF_UNIX, SOCK_STREAM, 0); connect(c, (struct sockaddr *)&sa, sizeof(sa));
            t0 = ms();
            CHECK(aipc_call(sp, "ping", NULL, 0, 3000, data, sizeof(data), &res) == AIPC_OK && ms() - t0 < 1500, "socket: service recovers after a stalled client");
            close(c);

            c = socket(AF_UNIX, SOCK_STREAM, 0); connect(c, (struct sockaddr *)&sa, sizeof(sa)); close(c);
            CHECK(aipc_call(sp, "ping", NULL, 0, 3000, data, sizeof(data), &res) == AIPC_OK, "socket: client that connects and closes does not hurt the server");
        }

        /* an unprivileged caller really is refused (needs root to switch uid) */
        if (geteuid() == 0) {
            pid_t c = fork();
            if (c == 0) {
                char d[256]; AipcResult r;
                if (setgid(65534) != 0 || setuid(65534) != 0) _exit(90);
                if (aipc_call(sp, "admin", NULL, 0, 2000, d, sizeof(d), &r) != AIPC_E_DENIED) _exit(91);
                if (aipc_call(sp, "whoami", NULL, 0, 2000, d, sizeof(d), &r) != AIPC_OK || !strstr(d, "uid=65534")) _exit(92);
                _exit(0);
            }
            waitpid(c, &status, 0);
            CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "socket: uid 65534 denied `admin`, allowed `whoami` (kernel-reported uid)");
        } else {
            printf("SKIPPED: unprivileged-caller test needs root\n");
        }

        /* discovery */
        {
            int n;
            close(open(P("notasocket.sock"), O_CREAT | O_WRONLY, 0600));
            n = aipc_discover(dir, names, 8);
            CHECK(n == 1 && strcmp(names[0], "test") == 0, "discover: lists live-looking sockets, ignores regular files");
            CHECK(aipc_discover(P("nodir"), names, 8) == -1, "discover: unreadable directory -> -1");
            CHECK(aipc_socket_path(err, sizeof(err), "/run/x", "net-d") == 0 && strcmp(err, "/run/x/net-d.sock") == 0 &&
                  aipc_socket_path(err, sizeof(err), "/run/x", "../etc") == -1 && aipc_socket_path(err, sizeof(err), "/run/x", "A") == -1,
                  "discover: service names are validated, no path traversal");
        }

        stop(srv);
        close(lfd);                      /* the parent held the listener too */
        /* stale socket file: replaced; live socket: refused; regular file: untouched */
        {
            char e2[200]; int l2, l3;
            l2 = aipc_listen(sp, 0600, e2, sizeof(e2));
            CHECK(l2 >= 0, "listen: replaces a stale socket nobody answers on");
            l3 = aipc_listen(sp, 0600, e2, sizeof(e2));
            CHECK(l3 < 0 && strstr(e2, "already served"), "listen: refuses a socket that is live");
            close(l2);
            CHECK(aipc_listen(P("notasocket.sock"), 0600, e2, sizeof(e2)) < 0 && access(P("notasocket.sock"), F_OK) == 0, "listen: never replaces a non-socket file");
            { char longp[400]; memset(longp, 'p', 399); longp[399] = 0; CHECK(aipc_listen(longp, 0600, e2, sizeof(e2)) < 0, "listen: over-long path refused"); }
        }
    }

    /* ---- client against misbehaving servers */
    {
        pid_t pid; char data[256];
        long long t0;

        CHECK(aipc_call(P("nothing.sock"), "ping", NULL, 0, 1000, data, sizeof(data), &res) == AIPC_E_UNAVAILABLE &&
              strstr(res.message, "not running"), "client: missing socket -> unavailable");
        fake_server(P("hang.sock"), NULL, 1, &pid);
        t0 = ms();
        CHECK(aipc_call(P("hang.sock"), "ping", NULL, 0, 300, data, sizeof(data), &res) == AIPC_E_TIMEOUT && ms() - t0 < 1500, "client: silent server -> timeout within the deadline");
        stop(pid);
        fake_server(P("trunc.sock"), "aipc1 ok\nd partial\n", 0, &pid);
        CHECK(aipc_call(P("trunc.sock"), "ping", NULL, 0, 1000, data, sizeof(data), &res) == AIPC_E_PROTOCOL && data[0] == '\0', "client: reply without end marker -> protocol error, no data");
        stop(pid);
        fake_server(P("junk.sock"), "hello world\n.\n", 0, &pid);
        CHECK(aipc_call(P("junk.sock"), "ping", NULL, 0, 1000, data, sizeof(data), &res) == AIPC_E_PROTOCOL, "client: non-aipc reply -> protocol error");
        stop(pid);
        fake_server(P("after.sock"), "aipc1 ok\nd x\n.\nd extra\n", 0, &pid);
        CHECK(aipc_call(P("after.sock"), "ping", NULL, 0, 1000, data, sizeof(data), &res) == AIPC_E_PROTOCOL, "client: data after the end marker -> protocol error");
        stop(pid);
        fake_server(P("badcode.sock"), "aipc1 err timeout nope\n.\n", 0, &pid);
        CHECK(aipc_call(P("badcode.sock"), "ping", NULL, 0, 1000, data, sizeof(data), &res) == AIPC_E_PROTOCOL, "client: a server cannot send a client-side transport code");
        stop(pid);
        fake_server(P("empty.sock"), NULL, 0, &pid);
        CHECK(aipc_call(P("empty.sock"), "ping", NULL, 0, 1000, data, sizeof(data), &res) == AIPC_E_PROTOCOL, "client: connection closed without a reply -> protocol error");
        stop(pid);
        fake_server(P("rawline.sock"), "aipc1 ok\nraw line without prefix\n.\n", 0, &pid);
        CHECK(aipc_call(P("rawline.sock"), "ping", NULL, 0, 1000, data, sizeof(data), &res) == AIPC_E_PROTOCOL, "client: unprefixed data line -> protocol error");
        stop(pid);
    }

    /* ---- aperm */
    CHECK(aperm_valid_username("alice") && aperm_valid_username("_svc-1") && !aperm_valid_username("") && !aperm_valid_username("Root") &&
          !aperm_valid_username("a b") && !aperm_valid_username("1abc") && !aperm_valid_username("a:b") && !aperm_valid_username("a\nb") &&
          !aperm_valid_username("abcdefghijklmnopqrstuvwxyz0123456789"), "aperm: usernames");
    CHECK(aperm_valid_abs_path("/", 10) && aperm_valid_abs_path("/a/b-c/d.e", 64) && !aperm_valid_abs_path("a/b", 64) && !aperm_valid_abs_path("/a/../b", 64) &&
          !aperm_valid_abs_path("/a/./b", 64) && !aperm_valid_abs_path("/a//b", 64) && !aperm_valid_abs_path("/a/", 64) && !aperm_valid_abs_path("/a b", 64) &&
          !aperm_valid_abs_path("/a\nb", 64) && !aperm_valid_abs_path("/aaaaaaaaaa", 5) && !aperm_valid_abs_path("", 64) && !aperm_valid_abs_path("/..", 64) &&
          aperm_valid_abs_path("/a/..b", 64) && aperm_valid_abs_path("/.hidden", 64), "aperm: absolute paths");
    CHECK(aperm_valid_devname("sda1") && aperm_valid_devname("nvme0n1p2") && aperm_valid_devname("dm-0") && !aperm_valid_devname("../sda") &&
          !aperm_valid_devname("sda/1") && !aperm_valid_devname("") && !aperm_valid_devname("/dev/sda") && !aperm_valid_devname("SDA"), "aperm: device names");
    CHECK(aperm_valid_fstype("ext4") && aperm_valid_fstype("vfat") && !aperm_valid_fstype("ext4;rm") && !aperm_valid_fstype("") && !aperm_valid_fstype("a-b"), "aperm: filesystem types");
    CHECK(aperm_valid_ifname("eth0") && aperm_valid_ifname("wlp3s0") && aperm_valid_ifname("br-lan.10") && !aperm_valid_ifname("a/b") && !aperm_valid_ifname("a:b") &&
          !aperm_valid_ifname("") && !aperm_valid_ifname("0123456789abcdef") && !aperm_valid_ifname("a b") && !aperm_valid_ifname(".."), "aperm: interface names");
    {
        char f[300], d[300], s[300];
        snprintf(f, sizeof(f), "%s", P("cfg")); snprintf(d, sizeof(d), "%s", P("sub")); snprintf(s, sizeof(s), "%s", P("link"));
        close(open(f, O_CREAT | O_WRONLY, 0644)); chmod(f, 0644);
        CHECK(aperm_check_file(f, geteuid(), 022, err, sizeof(err)) == 0, "check_file: 0644 file owned by root/the allowed owner accepted");
        chmod(f, 0664);
        CHECK(aperm_check_file(f, geteuid(), 022, err, sizeof(err)) < 0 && strstr(err, "forbidden"), "check_file: group-writable refused");
        chmod(f, 0646);
        CHECK(aperm_check_file(f, (uid_t)-1, 022, err, sizeof(err)) < 0, "check_file: world-writable refused");
        chmod(f, 0644);
        symlink(f, s);
        CHECK(aperm_check_file(s, (uid_t)-1, 022, err, sizeof(err)) < 0 && strstr(err, "symbolic"), "check_file: symlink refused");
        CHECK(aperm_check_file(dir, (uid_t)-1, 022, err, sizeof(err)) < 0 && strstr(err, "not a regular"), "check_file: directory refused");
        CHECK(aperm_check_file(P("absent"), (uid_t)-1, 022, err, sizeof(err)) < 0, "check_file: missing refused");
        if (geteuid() == 0) {
            chown(f, 1234, 1234);
            CHECK(aperm_check_file(f, (uid_t)-1, 022, err, sizeof(err)) < 0 && strstr(err, "owned by uid 1234"), "check_file: foreign owner refused");
            CHECK(aperm_check_file(f, 1234, 022, err, sizeof(err)) == 0, "check_file: explicitly allowed owner accepted");
        } else printf("SKIPPED: owner checks need root\n");

        CHECK(aperm_ensure_dir(d, 0750, geteuid(), getegid(), err, sizeof(err)) == 0, "ensure_dir: creates a directory");
        { struct stat st; CHECK(stat(d, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 07777) == 0750, "ensure_dir: exact mode, independent of umask"); }
        chmod(d, 0777);
        CHECK(aperm_ensure_dir(d, 0700, geteuid(), getegid(), err, sizeof(err)) == 0, "ensure_dir: tightens an existing directory");
        { struct stat st; CHECK(stat(d, &st) == 0 && (st.st_mode & 07777) == 0700, "ensure_dir: mode corrected"); }
        CHECK(aperm_ensure_dir(s, 0700, geteuid(), getegid(), err, sizeof(err)) < 0, "ensure_dir: symlink in the way refused");
        CHECK(aperm_ensure_dir(f, 0700, geteuid(), getegid(), err, sizeof(err)) < 0, "ensure_dir: regular file in the way refused");
        CHECK(aperm_ensure_dir("relative", 0700, 0, 0, err, sizeof(err)) < 0 && aperm_ensure_dir("/", 0700, 0, 0, err, sizeof(err)) < 0, "ensure_dir: relative path and \"/\" refused");
        CHECK(aperm_ensure_dir(P("no/such/parent"), 0700, 0, 0, err, sizeof(err)) < 0, "ensure_dir: does not create parents");
    }

    /* ---- aperm file helpers */
    {
        char f[300], sz[300]; size_t n = 0; char *s;
        snprintf(f, sizeof(f), "%s", P("atomic.txt")); snprintf(sz, sizeof(sz), "%s", P("big.txt"));
        CHECK(aperm_write_file_atomic(f, "hello\n", 6, 0640, (uid_t)-1, (gid_t)-1, err, sizeof(err)) == 0, "write_atomic: creates a file");
        { struct stat st; CHECK(stat(f, &st) == 0 && (st.st_mode & 07777) == 0640 && st.st_size == 6, "write_atomic: exact mode and size"); }
        CHECK(aperm_write_file_atomic(f, "second", 6, 0600, (uid_t)-1, (gid_t)-1, err, sizeof(err)) == 0, "write_atomic: replaces atomically");
        s = aperm_read_file(f, 100, &n, err, sizeof(err));
        CHECK(s && n == 6 && strcmp(s, "second") == 0, "read_file: returns the new content, NUL-terminated"); free(s);
        { DIR *dd = opendir(dir); struct dirent *de; int tmp = 0; while ((de = readdir(dd))) if (strstr(de->d_name, ".aether-tmp.")) tmp++; closedir(dd);
          CHECK(tmp == 0, "write_atomic: no temporary files left behind"); }
        CHECK(aperm_read_file(f, 3, &n, err, sizeof(err)) == NULL && strstr(err, "larger"), "read_file: size limit enforced");
        CHECK(aperm_read_file(P("absent"), 100, &n, err, sizeof(err)) == NULL, "read_file: missing file -> NULL");
        CHECK(aperm_read_file(dir, 100, &n, err, sizeof(err)) == NULL, "read_file: directory refused");
        { char l[300]; snprintf(l, sizeof(l), "%s", P("lnk")); symlink(f, l);
          CHECK(aperm_read_file(l, 100, &n, err, sizeof(err)) == NULL, "read_file: symlink refused");
          CHECK(aperm_write_file_atomic(P("nodir/x"), "a", 1, 0600, (uid_t)-1, (gid_t)-1, err, sizeof(err)) < 0, "write_atomic: missing directory -> error");
          CHECK(aperm_write_file_atomic("noslash", "a", 1, 0600, (uid_t)-1, (gid_t)-1, err, sizeof(err)) < 0, "write_atomic: bare name refused"); }
        (void)sz;
    }

    free(rq);
    if (failures) { printf("\n%d FAILURE(S)\n", failures); return 1; }
    printf("\nALL PASSED (0 failures)\n");
    return 0;
}
