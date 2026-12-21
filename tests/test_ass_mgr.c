/*
 * ASS manager tests with REAL processes (/bin/sh scripts). Everything lives in
 * a private temp directory; nothing outside it is touched. Services are
 * ordinary child processes of the test.
 */
#define _GNU_SOURCE
#include "../src/svc/ass.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
static char base[] = "/tmp/ass-mgr-XXXXXX";
static char T[256];                       /* per-test root: base/t */

#define CHECK(cond, name) do { \
    if (cond) printf("PASS: %s\n", name); \
    else { printf("FAIL: %s\n", name); failures++; } } while (0)

static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static void fresh(void)
{
    char cmd[512];

    snprintf(T, sizeof(T), "%s/t", base);
    snprintf(cmd, sizeof(cmd), "rm -rf %s && mkdir -p %s/defs", T, T);
    if (system(cmd) != 0) { perror("fresh"); exit(2); }
}

/* printf-style path inside T into a rotating buffer. */
static const char *P(const char *fmt, ...)
{
    static char bufs[8][512];
    static int n;
    char rel[256];
    va_list ap;
    char *b = bufs[n++ & 7];

    va_start(ap, fmt);
    vsnprintf(rel, sizeof(rel), fmt, ap);
    va_end(ap);
    snprintf(b, 512, "%s/%s", T, rel);
    return b;
}

static void put_file(const char *path, const char *text, mode_t mode)
{
    FILE *f = fopen(path, "w");

    if (!f) { perror(path); exit(2); }
    fputs(text, f);
    fclose(f);
    chmod(path, mode);
}

/* Define a /bin/sh service. script is passed as `sh -c script`; extra holds
 * more definition lines. */
static void sh(const char *name, const char *script, const char *extra)
{
    char text[4096];
    static const struct { const char *key, *dflt; } defaults[] = {
        { "START_GRACE_MS", "30" }, { "RESTART_DELAY_MS", "20" },
        { "STOP_TIMEOUT_MS", "2000" },
    };
    int n;

    extra = extra ? extra : "";
    n = snprintf(text, sizeof(text), "NAME=%s\nEXEC=/bin/sh\nARG=-c\nARG=%s\n",
                 name, script);
    for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
        char probe[40];

        snprintf(probe, sizeof(probe), "%s=", defaults[i].key);
        if (!strstr(extra, probe))             /* a test's own value wins */
            n += snprintf(text + n, sizeof(text) - (size_t)n, "%s=%s\n",
                          defaults[i].key, defaults[i].dflt);
    }
    snprintf(text + n, sizeof(text) - (size_t)n, "%s", extra);
    put_file(P("defs/%s.service", name), text, 0644);
}

static AssManager *mk_opts(long shutdown_ms, size_t logmax)
{
    AssConfig c;
    char err[256];
    AssManager *m;

    memset(&c, 0, sizeof(c));
    c.defs_dir = P("defs");
    c.state_dir = P("state");
    c.run_dir = P("run");
    c.log_dir = P("log");
    c.log_mirror_fd = -1;
    c.shutdown_ms = shutdown_ms;
    c.log_max_bytes = logmax;
    m = ass_mgr_new(&c, err, sizeof(err));
    if (!m) { fprintf(stderr, "ass_mgr_new: %s\n", err); exit(2); }
    return m;
}

static AssManager *mk(void) { return mk_opts(3000, 0); }

static AssStatus st(AssManager *m, const char *n)
{
    AssStatus s;

    memset(&s, 0, sizeof(s));
    ass_mgr_status(m, ass_mgr_find(m, n), &s);
    return s;
}
static AssState S(AssManager *m, const char *n) { return st(m, n).state; }
static pid_t PIDOF(AssManager *m, const char *n) { return st(m, n).pid; }

static void pump(AssManager *m, int ms)
{
    for (int t = 0; t < ms; t += 3) {
        ass_mgr_tick(m);
        sleep_ms(3);
    }
}

static int wait_state(AssManager *m, const char *n, AssState want, int ms)
{
    for (int t = 0; t < ms; t += 3) {
        ass_mgr_tick(m);
        if (S(m, n) == want)
            return 1;
        sleep_ms(3);
    }
    return S(m, n) == want;
}

static char *slurp(const char *path)
{
    static char buf[8][65536];
    static int n;
    char *b = buf[n++ & 7];
    FILE *f = fopen(path, "r");
    size_t r = 0;

    b[0] = '\0';
    if (f) {
        r = fread(b, 1, 65535, f);
        b[r] = '\0';
        fclose(f);
    }
    return b;
}

static int count_lines(const char *path)
{
    const char *p = slurp(path);
    int n = 0;

    for (; *p; p++)
        if (*p == '\n')
            n++;
    return n;
}

static int is_zombie_or_gone(pid_t pid)
{
    char path[64], line[512];
    FILE *f;
    char *p;

    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    f = fopen(path, "r");
    if (!f)
        return 1;
    p = fgets(line, sizeof(line), f) ? strrchr(line, ')') : NULL;
    fclose(f);
    return p && p[2] == 'Z';
}

static int wait_dead(pid_t pid, int ms)
{
    for (int t = 0; t < ms; t += 5) {
        if (is_zombie_or_gone(pid))
            return 1;
        sleep_ms(5);
    }
    return is_zombie_or_gone(pid);
}

static pid_t read_pid_file(const char *path, int ms)
{
    for (int t = 0; t < ms; t += 5) {
        long v = atol(slurp(path));

        if (v > 1)
            return (pid_t)v;
        sleep_ms(5);
    }
    return 0;
}

static void done(AssManager *m)         /* stop everything, release the lock */
{
    ass_mgr_shutdown_run(m);
    ass_mgr_free(m);
}

static int op(int (*fn)(AssManager *, const char *, char *, size_t),
              AssManager *m, const char *n, char *err)
{
    err[0] = '\0';
    return fn(m, n, err, 256);
}

/* ======================================================================== */

static void test_start_stop_basic(void)
{
    AssManager *m;
    char e[256];
    pid_t pid;

    fresh();
    sh("web", "echo out-line; echo err-line >&2; exec sleep 300", "");
    m = mk();
    CHECK(ass_mgr_count(m) == 1 && S(m, "web") == ASS_INACTIVE, "loaded, initially inactive");
    CHECK(op(ass_mgr_start, m, "web", e) == 0 && S(m, "web") == ASS_STARTING &&
          PIDOF(m, "web") > 0, "start: Starting with a pid");
    CHECK(wait_state(m, "web", ASS_RUNNING, 2000), "Starting -> Running after the grace period");
    pid = PIDOF(m, "web");
    CHECK(kill(pid, 0) == 0 && getpgid(pid) == pid, "process alive, leader of its own process group");
    {
        long v = atol(slurp(P("run/web.pid")));
        CHECK(v == (long)pid, "pid file records the managed pid");
    }
    pump(m, 60);
    CHECK(strstr(slurp(P("log/web.log")), "| out-line") &&
          strstr(slurp(P("log/web.log")), "| err-line"), "stdout and stderr captured to the service log");
    CHECK(strstr(slurp(P("log/ass.log")), "[web] inactive -> starting") &&
          strstr(slurp(P("log/ass.log")), "[web] starting -> running"),
          "lifecycle events recorded in the manager log");
    CHECK(op(ass_mgr_stop, m, "web", e) == 0, "stop accepted");
    CHECK(wait_state(m, "web", ASS_INACTIVE, 2000), "Stopping -> Inactive");
    CHECK(wait_dead(pid, 1000) && PIDOF(m, "web") == 0, "process terminated and reaped");
    CHECK(access(P("run/web.pid"), F_OK) != 0, "pid file removed after stop");
    CHECK(strstr(slurp(P("log/ass.log")), "stopping -> inactive"), "stop recorded in event log");
    done(m);
}

static void test_invalid_operations(void)
{
    AssManager *m;
    char e[256];

    fresh();
    sh("a", "exec sleep 300", "");
    sh("slow", "trap 'sleep 0.4; exit 0' TERM; sleep 300 & wait", "");
    m = mk();
    CHECK(op(ass_mgr_start, m, "nope", e) != 0 && strstr(e, "unknown service"), "start unknown service refused");
    CHECK(op(ass_mgr_stop, m, "nope", e) != 0 && op(ass_mgr_restart, m, "nope", e) != 0 &&
          op(ass_mgr_enable, m, "nope", e) != 0, "stop/restart/enable unknown refused");
    CHECK(op(ass_mgr_stop, m, "a", e) != 0 && strstr(e, "not running"), "stop of an inactive service refused");
    op(ass_mgr_start, m, "a", e);
    CHECK(op(ass_mgr_start, m, "a", e) != 0 && strstr(e, "already"), "start of a starting service refused");
    wait_state(m, "a", ASS_RUNNING, 2000);
    CHECK(op(ass_mgr_start, m, "a", e) != 0 && strstr(e, "already running"), "start of a running service refused");
    CHECK(S(m, "a") == ASS_RUNNING && PIDOF(m, "a") > 0, "refused operations changed nothing");

    /* stop while stopping is idempotent; start while stopping is queued */
    op(ass_mgr_start, m, "slow", e);
    wait_state(m, "slow", ASS_RUNNING, 2000);
    {
        pid_t old = PIDOF(m, "slow");

        op(ass_mgr_stop, m, "slow", e);
        CHECK(S(m, "slow") == ASS_STOPPING, "Stopping while the TERM handler runs");
        CHECK(op(ass_mgr_stop, m, "slow", e) == 0, "stop while stopping is idempotent");
        CHECK(op(ass_mgr_start, m, "slow", e) == 0, "start while stopping is accepted (queued)");
        CHECK(wait_state(m, "slow", ASS_RUNNING, 3000) && PIDOF(m, "slow") != old,
              "queued start runs after the stop completed (new process)");
    }
    ass_mgr_shutdown_begin(m);
    CHECK(op(ass_mgr_start, m, "a", e) != 0 && strstr(e, "shutting down"), "no start during shutdown");
    done(m);
}

static void test_stubborn_stop(void)
{
    AssManager *m;
    char e[256];
    pid_t pid;
    long long t0;

    fresh();
    sh("stubborn", "trap '' TERM; sleep 300 & wait", "STOP_TIMEOUT_MS=250\n");
    m = mk();
    op(ass_mgr_start, m, "stubborn", e);
    wait_state(m, "stubborn", ASS_RUNNING, 2000);
    pump(m, 100);                                   /* let the shell install its trap */
    pid = PIDOF(m, "stubborn");
    t0 = ass_now_ms();
    op(ass_mgr_stop, m, "stubborn", e);
    CHECK(wait_state(m, "stubborn", ASS_INACTIVE, 3000), "TERM-ignoring service is killed after STOP_TIMEOUT_MS");
    CHECK(ass_now_ms() - t0 >= 240 && ass_now_ms() - t0 < 2000, "SIGKILL escalation is timed by the configured timeout");
    CHECK(wait_dead(pid, 1000), "stubborn process is gone");
    CHECK(strstr(slurp(P("log/ass.log")), "sending SIGKILL"), "escalation recorded");
    done(m);
}

static void test_restart_op(void)
{
    AssManager *m;
    char e[256];
    pid_t old;

    fresh();
    sh("svc", "exec sleep 300", "");
    m = mk();
    op(ass_mgr_start, m, "svc", e);
    wait_state(m, "svc", ASS_RUNNING, 2000);
    old = PIDOF(m, "svc");
    CHECK(op(ass_mgr_restart, m, "svc", e) == 0, "restart accepted");
    pump(m, 50);
    CHECK(wait_state(m, "svc", ASS_RUNNING, 3000) && PIDOF(m, "svc") != old && PIDOF(m, "svc") > 0,
          "restart: stopped, then running as a new process");
    CHECK(wait_dead(old, 1000), "old process gone after restart");
    ass_mgr_stop(m, "svc", e, sizeof(e));
    wait_state(m, "svc", ASS_INACTIVE, 2000);
    CHECK(op(ass_mgr_restart, m, "svc", e) == 0 && wait_state(m, "svc", ASS_RUNNING, 2000),
          "restart of an inactive service starts it");
    done(m);
}

static void test_dependency_order(void)
{
    AssManager *m;
    char e[256], script[512];
    int violations = 0;

    fresh();
    snprintf(script, sizeof(script), "echo a >> %s; exec sleep 300", P("order"));
    sh("a", script, "START_GRACE_MS=250\n");
    snprintf(script, sizeof(script), "echo b >> %s; exec sleep 300", P("order"));
    sh("b", script, "REQUIRES=a\nSTART_GRACE_MS=100\n");
    snprintf(script, sizeof(script), "echo c >> %s; exec sleep 300", P("order"));
    sh("c", script, "REQUIRES=b\n");
    m = mk();
    CHECK(op(ass_mgr_start, m, "c", e) == 0, "start c pulls in its dependencies");
    CHECK(PIDOF(m, "a") > 0 && PIDOF(m, "b") == 0 && PIDOF(m, "c") == 0 &&
          S(m, "b") == ASS_STARTING, "only the root dependency is spawned first; dependents wait (Starting, no pid)");
    CHECK(strstr(st(m, "b").reason, "waiting for required service 'a'") != NULL, "waiting reason is visible");
    for (int t = 0; t < 3000 && S(m, "c") != ASS_RUNNING; t += 3) {
        ass_mgr_tick(m);
        if (PIDOF(m, "b") > 0 && S(m, "a") != ASS_RUNNING) violations++;
        if (PIDOF(m, "c") > 0 && S(m, "b") != ASS_RUNNING) violations++;
        sleep_ms(3);
    }
    CHECK(S(m, "c") == ASS_RUNNING && violations == 0, "a dependent is never spawned before its dependency is Running");
    CHECK(strcmp(slurp(P("order")), "a\nb\nc\n") == 0, "actual start order was a, b, c");
    done(m);
}

static void test_stop_closure_and_restart_closure(void)
{
    AssManager *m;
    char e[256];
    pid_t pa, pb;

    fresh();
    sh("a", "exec sleep 300", "");
    sh("b", "exec sleep 300", "REQUIRES=a\n");
    m = mk();
    op(ass_mgr_start, m, "b", e);
    wait_state(m, "b", ASS_RUNNING, 3000);
    pa = PIDOF(m, "a"); pb = PIDOF(m, "b");
    CHECK(op(ass_mgr_stop, m, "a", e) == 0, "stop a");
    CHECK(wait_state(m, "a", ASS_INACTIVE, 3000) && S(m, "b") == ASS_INACTIVE,
          "stopping a also stops its dependent b");
    CHECK(wait_dead(pa, 1000) && wait_dead(pb, 1000), "both processes gone");

    op(ass_mgr_start, m, "b", e);
    wait_state(m, "b", ASS_RUNNING, 3000);
    pa = PIDOF(m, "a"); pb = PIDOF(m, "b");
    op(ass_mgr_stop, m, "b", e);
    wait_state(m, "b", ASS_INACTIVE, 3000);
    CHECK(S(m, "a") == ASS_RUNNING && PIDOF(m, "a") == pa, "stopping b leaves its dependency a running");

    op(ass_mgr_start, m, "b", e);
    wait_state(m, "b", ASS_RUNNING, 3000);
    pa = PIDOF(m, "a"); pb = PIDOF(m, "b");
    CHECK(op(ass_mgr_restart, m, "a", e) == 0, "restart a (dependency of a running service)");
    pump(m, 100);
    CHECK(wait_state(m, "a", ASS_RUNNING, 4000) && wait_state(m, "b", ASS_RUNNING, 4000) &&
          PIDOF(m, "a") != pa && PIDOF(m, "b") != pb && PIDOF(m, "a") > 0 && PIDOF(m, "b") > 0,
          "restart of a dependency restarts it and its dependents (new processes)");
    done(m);
}

static void test_cycles_and_missing(void)
{
    AssManager *m;
    char e[256], issues[512];

    fresh();
    sh("x", "exec sleep 300", "REQUIRES=y\n");
    sh("y", "exec sleep 300", "REQUIRES=x\n");
    sh("z", "exec sleep 300", "");
    sh("w", "exec sleep 300", "REQUIRES=ghost\n");
    sh("after", "exec sleep 300", "REQUIRES=x\n");
    put_file(P("defs/bad.service"), "NAME=bad\nEXEC=nope\n", 0644);
    m = mk();
    CHECK(ass_mgr_count(m) == 5, "manager loads despite a cycle, a missing dependency and a broken file");
    CHECK(op(ass_mgr_start, m, "x", e) != 0 && strstr(e, "dependency cycle: x -> y -> x"), "cycle: start refused with the cycle path");
    CHECK(op(ass_mgr_start, m, "after", e) != 0 && strstr(e, "cycle"), "service behind a cycle refused");
    CHECK(op(ass_mgr_start, m, "w", e) != 0 && strstr(e, "undefined service 'ghost'"), "missing dependency: start refused");
    CHECK(S(m, "x") == ASS_INACTIVE && PIDOF(m, "x") == 0 && PIDOF(m, "y") == 0, "no process spawned for unusable services");
    CHECK(op(ass_mgr_start, m, "z", e) == 0 && wait_state(m, "z", ASS_RUNNING, 2000),
          "healthy service still starts alongside a broken graph");
    ass_mgr_load_issues(m, issues, sizeof(issues));
    CHECK(strstr(issues, "bad.service"), "rejected file reported");
    CHECK(ass_mgr_start_enabled(m) == 0, "boot-time start_enabled schedules nothing unusable");
    pump(m, 50);
    CHECK(S(m, "x") != ASS_RUNNING && S(m, "w") != ASS_RUNNING, "boot-time start skips unusable services");
    done(m);
}

static void test_missing_executable_and_dep_failed(void)
{
    AssManager *m;
    char e[256];

    fresh();
    put_file(P("defs/ghost.service"), "NAME=ghost\nEXEC=/nonexistent/bin/ghost\n", 0644);
    sh("dependent", "exec sleep 300", "REQUIRES=ghost\n");
    sh("other", "exec sleep 300", "");
    m = mk();
    CHECK(op(ass_mgr_start, m, "ghost", e) == 0, "request accepted (the executable is checked at start)");
    pump(m, 30);
    CHECK(S(m, "ghost") == ASS_FAILED && strstr(st(m, "ghost").reason, "No such file") &&
          strstr(st(m, "ghost").reason, "/nonexistent/bin/ghost"), "missing executable -> Failed with a precise reason");
    CHECK(PIDOF(m, "ghost") == 0 && st(m, "ghost").restarts == 0, "no process and no restart loop for a missing executable");
    pump(m, 150);
    CHECK(S(m, "ghost") == ASS_FAILED, "stays Failed");
    CHECK(op(ass_mgr_start, m, "dependent", e) == 0, "start dependent of a failed service");
    pump(m, 50);
    CHECK(S(m, "dependent") == ASS_FAILED && PIDOF(m, "dependent") == 0 &&
          strstr(st(m, "dependent").reason, "required service 'ghost' failed"),
          "service whose required dependency failed is not started");
    CHECK(op(ass_mgr_start, m, "other", e) == 0 && wait_state(m, "other", ASS_RUNNING, 2000),
          "unrelated service unaffected");
    /* a non-executable file */
    put_file(P("defs/noexec.service"), "NAME=noexec\nEXEC=/etc/passwd\n", 0644);
    done(m);
    m = mk();
    op(ass_mgr_start, m, "noexec", e);
    pump(m, 30);
    CHECK(S(m, "noexec") == ASS_FAILED, "non-executable file -> Failed");
    done(m);
}

static void test_unexpected_termination(void)
{
    AssManager *m;
    char e[256];
    pid_t p1;

    fresh();
    sh("svc", "exec sleep 300", "STABLE_MS=60000\n");
    m = mk();
    op(ass_mgr_start, m, "svc", e);
    wait_state(m, "svc", ASS_RUNNING, 2000);
    p1 = PIDOF(m, "svc");
    kill(p1, SIGKILL);
    for (int t = 0; t < 1000 && PIDOF(m, "svc") == p1; t += 3) {
        ass_mgr_tick(m);
        sleep_ms(3);
    }
    CHECK(PIDOF(m, "svc") != p1, "SIGKILL of the service is detected");
    CHECK(st(m, "svc").last_signal == SIGKILL && st(m, "svc").restarts == 1,
          "termination recorded: signal 9, restart 1");
    CHECK(strstr(slurp(P("log/ass.log")), "unexpected termination") &&
          strstr(slurp(P("log/ass.log")), "killed by signal 9 (SIGKILL)"), "diagnostic names the signal");
    CHECK(wait_state(m, "svc", ASS_RUNNING, 3000) && PIDOF(m, "svc") > 0 && PIDOF(m, "svc") != p1,
          "service restarted as a new process and is Running again");
    done(m);
}

static void test_restart_limits(void)
{
    AssManager *m;
    char e[256], script[512];

    fresh();
    snprintf(script, sizeof(script), "echo run >> %s; echo failing-now >&2; exit 3", P("count"));
    sh("loop", script, "MAX_RESTARTS=3\nRESTART_DELAY_MS=10\n");
    m = mk();
    op(ass_mgr_start, m, "loop", e);
    CHECK(wait_state(m, "loop", ASS_FAILED, 4000), "crash loop ends in Failed");
    CHECK(count_lines(P("count")) == 4, "exactly 1 start + MAX_RESTARTS(3) restarts, no more");
    pump(m, 400);
    CHECK(count_lines(P("count")) == 4 && S(m, "loop") == ASS_FAILED, "no further restarts (no uncontrolled loop)");
    CHECK(strstr(st(m, "loop").reason, "restart limit reached (3)") &&
          strstr(st(m, "loop").reason, "status 3"), "failure diagnostic: limit and exit status");
    CHECK(strstr(slurp(P("log/ass.log")), "last output: failing-now"), "last output lines logged with the failure");
    CHECK(strstr(slurp(P("log/loop.log")), "failing-now") != NULL, "service output kept");
    {
        AssStatus s = st(m, "loop");
        CHECK(s.last_exit_code == 3 && s.restarts == 3, "status: last exit code and restart counter");
    }
    done(m);

    /* policy never / on-failure(clean) / always */
    fresh();
    snprintf(script, sizeof(script), "echo run >> %s; exit 1", P("c-never"));
    sh("never", script, "RESTART=never\n");
    snprintf(script, sizeof(script), "echo run >> %s; exit 0", P("c-onfail"));
    sh("onfail", script, "RESTART=on-failure\n");
    snprintf(script, sizeof(script), "echo run >> %s; exit 0", P("c-always"));
    sh("always", script, "RESTART=always\nMAX_RESTARTS=2\n");
    m = mk();
    op(ass_mgr_start, m, "never", e);
    op(ass_mgr_start, m, "onfail", e);
    op(ass_mgr_start, m, "always", e);
    pump(m, 600);
    CHECK(S(m, "never") == ASS_FAILED && count_lines(P("c-never")) == 1, "RESTART=never: failure not restarted");
    CHECK(S(m, "onfail") == ASS_INACTIVE && count_lines(P("c-onfail")) == 1,
          "RESTART=on-failure: clean exit -> Inactive, not restarted");
    CHECK(S(m, "always") == ASS_FAILED && count_lines(P("c-always")) == 3,
          "RESTART=always restarts clean exits too, still bounded by MAX_RESTARTS");
    done(m);
}

static void test_duplicates_and_orphans(void)
{
    AssManager *m, *m2;
    char e[256], err[256];
    AssConfig c;
    int pp[2];
    pid_t orphan = 0, g, victim;

    fresh();
    {
        char script[256];
        snprintf(script, sizeof(script), "echo started >> %s; exec sleep 300", P("inst"));
        sh("one", script, "");
    }
    m = mk();
    op(ass_mgr_start, m, "one", e);
    op(ass_mgr_start, m, "one", e);
    op(ass_mgr_start, m, "one", e);
    wait_state(m, "one", ASS_RUNNING, 2000);
    pump(m, 100);
    CHECK(count_lines(P("inst")) == 1, "repeated start commands create exactly one instance");

    memset(&c, 0, sizeof(c));
    c.defs_dir = P("defs"); c.state_dir = P("state"); c.run_dir = P("run");
    c.log_dir = P("log"); c.log_mirror_fd = -1;
    m2 = ass_mgr_new(&c, err, sizeof(err));
    CHECK(m2 == NULL && strstr(err, "already runs"), "second manager on the same run directory refused (instance lock)");
    {
        long pid = atol(slurp(P("run/one.pid")));
        CHECK(pid == (long)PIDOF(m, "one"), "first manager unaffected");
    }
    done(m);

    /* orphan of a crashed manager: pid file + live process -> terminated at startup */
    if (pipe(pp) != 0) exit(2);
    {
        pid_t c1 = fork();

        if (c1 == 0) {
            g = fork();
            if (g == 0) {
                pid_t me = getpid();

                setsid();
                if (write(pp[1], &me, sizeof(me)) < 0) _exit(1);
                execl("/bin/sleep", "sleep", "300", (char *)NULL);
                _exit(127);
            }
            _exit(0);
        }
        waitpid(c1, NULL, 0);
        if (read(pp[0], &orphan, sizeof(orphan)) != (ssize_t)sizeof(orphan)) exit(2);
    }
    sleep_ms(50);
    mkdir(P("run"), 0755);
    {
        char rec[64];

        snprintf(rec, sizeof(rec), "%d %llu\n", (int)orphan, ass_proc_starttime(orphan));
        put_file(P("run/one.pid"), rec, 0644);
    }
    CHECK(kill(orphan, 0) == 0 && !is_zombie_or_gone(orphan), "orphan is alive before the new manager starts");
    m = mk();
    CHECK(wait_dead(orphan, 3000), "orphan of the previous manager is terminated at startup");
    CHECK(access(P("run/one.pid"), F_OK) != 0, "stale pid file removed");
    CHECK(strstr(slurp(P("log/ass.log")), "orphan from a previous manager"), "orphan cleanup logged");
    op(ass_mgr_start, m, "one", e);
    CHECK(wait_state(m, "one", ASS_RUNNING, 2000), "service starts cleanly after orphan cleanup");
    done(m);

    /* pid reuse protection: right pid, wrong start time -> must NOT be killed */
    victim = fork();
    if (victim == 0) { execl("/bin/sleep", "sleep", "300", (char *)NULL); _exit(127); }
    sleep_ms(30);
    {
        char rec[64];

        snprintf(rec, sizeof(rec), "%d %llu\n", (int)victim, ass_proc_starttime(victim) + 12345);
        put_file(P("run/one.pid"), rec, 0644);
    }
    m = mk();
    CHECK(!is_zombie_or_gone(victim), "process with a mismatching start time (reused pid) is left alone");
    CHECK(access(P("run/one.pid"), F_OK) != 0, "stale pid file still removed");
    kill(victim, SIGKILL);
    waitpid(victim, NULL, 0);
    done(m);
}

static void test_failure_recovery(void)
{
    AssManager *m;
    char e[256], script[512];

    fresh();
    snprintf(script, sizeof(script), "[ -f %s ] && exec sleep 300; echo needs-flag >&2; exit 1", P("flag"));
    sh("fixme", script, "MAX_RESTARTS=1\n");
    sh("buddy", "exec sleep 300", "");
    sh("needsfix", "exec sleep 300", "REQUIRES=fixme\n");
    m = mk();
    op(ass_mgr_start, m, "buddy", e);
    /* buddy must be up first: fixme can exhaust its restarts inside buddy's start grace period */
    CHECK(wait_state(m, "buddy", ASS_RUNNING, 2000), "unrelated service is running before the failure");
    op(ass_mgr_start, m, "fixme", e);
    CHECK(wait_state(m, "fixme", ASS_FAILED, 3000), "service fails and exhausts its restarts");
    CHECK(S(m, "buddy") == ASS_RUNNING, "failure of one service does not disturb another");
    op(ass_mgr_start, m, "needsfix", e);
    pump(m, 50);
    CHECK(S(m, "needsfix") == ASS_FAILED && PIDOF(m, "needsfix") == 0, "dependent of the failed service is blocked");
    put_file(P("flag"), "x", 0644);                       /* "fix the problem" */
    CHECK(op(ass_mgr_start, m, "needsfix", e) == 0, "explicit start retries the failed chain");
    CHECK(wait_state(m, "needsfix", ASS_RUNNING, 3000) && S(m, "fixme") == ASS_RUNNING,
          "recovered: failed dependency restarted, restart budget reset");
    CHECK(st(m, "fixme").restarts == 0, "restart counter reset by the explicit start");
    CHECK(S(m, "buddy") == ASS_RUNNING, "manager state consistent after recovery");
    done(m);
}

static void test_shutdown(void)
{
    AssManager *m;
    char e[256], script[512];
    long long t0;
    pid_t pa, pc;

    fresh();
    for (int i = 0; i < 3; i++) {
        const char n[3][2] = { "a", "b", "c" };
        char extra[64] = "";

        snprintf(script, sizeof(script), "trap 'echo stop-%s >> %s; exit 0' TERM; "
                 "echo up-%s >> %s; sleep 300 & wait", n[i], P("order"), n[i], P("order"));
        if (i == 1) snprintf(extra, sizeof(extra), "REQUIRES=a\n");
        if (i == 2) snprintf(extra, sizeof(extra), "REQUIRES=b\n");
        sh(n[i], script, extra);
    }
    m = mk();
    op(ass_mgr_start, m, "c", e);
    wait_state(m, "c", ASS_RUNNING, 3000);
    pump(m, 150);
    pa = PIDOF(m, "a"); pc = PIDOF(m, "c");
    CHECK(ass_mgr_shutdown_run(m) == 0, "orderly shutdown completes");
    CHECK(strcmp(slurp(P("order")), "up-a\nup-b\nup-c\nstop-c\nstop-b\nstop-a\n") == 0,
          "services stopped in reverse dependency order (dependents first)");
    CHECK(S(m, "a") == ASS_INACTIVE && S(m, "b") == ASS_INACTIVE && S(m, "c") == ASS_INACTIVE &&
          wait_dead(pa, 500) && wait_dead(pc, 500), "all services inactive, no processes left");
    CHECK(ass_mgr_shutdown_done(m), "shutdown_done reports completion");
    ass_mgr_free(m);

    /* budget: a TERM-ignoring service with a long stop timeout is force-killed */
    fresh();
    sh("stuck", "trap '' TERM; sleep 300 & wait", "STOP_TIMEOUT_MS=60000\n");
    sh("fine", "exec sleep 300", "");
    m = mk_opts(400, 0);
    op(ass_mgr_start, m, "stuck", e);
    op(ass_mgr_start, m, "fine", e);
    wait_state(m, "stuck", ASS_RUNNING, 2000);
    pump(m, 100);
    pa = PIDOF(m, "stuck");
    t0 = ass_now_ms();
    CHECK(ass_mgr_shutdown_run(m) == 0, "shutdown within budget completes even with a stubborn service");
    CHECK(ass_now_ms() - t0 < 2500 && ass_now_ms() - t0 >= 350, "forced after the shutdown budget, not before and not much later");
    CHECK(wait_dead(pa, 1000), "stubborn service killed");
    CHECK(strstr(slurp(P("log/ass.log")), "forced shutdown"), "forced shutdown recorded");
    ass_mgr_free(m);

    /* interrupted shutdown: a second request escalates immediately */
    fresh();
    sh("stuck", "trap '' TERM; sleep 300 & wait", "STOP_TIMEOUT_MS=60000\n");
    m = mk_opts(60000, 0);
    op(ass_mgr_start, m, "stuck", e);
    wait_state(m, "stuck", ASS_RUNNING, 2000);
    pump(m, 100);
    pa = PIDOF(m, "stuck");
    ass_mgr_shutdown_begin(m);
    pump(m, 100);
    CHECK(!ass_mgr_shutdown_done(m), "shutdown is waiting for the stubborn service");
    t0 = ass_now_ms();
    ass_mgr_shutdown_force(m);
    for (int t = 0; t < 2000 && !ass_mgr_shutdown_done(m); t += 3) { ass_mgr_tick(m); sleep_ms(3); }
    CHECK(ass_mgr_shutdown_done(m) && ass_now_ms() - t0 < 1500 && wait_dead(pa, 500),
          "interrupted shutdown: force kills at once and the manager state stays consistent");
    ass_mgr_free(m);

    /* shutdown cancels services still waiting for a dependency */
    fresh();
    sh("slowdep", "exec sleep 300", "START_GRACE_MS=2000\n");
    sh("waiter", "exec sleep 300", "REQUIRES=slowdep\n");
    m = mk();
    op(ass_mgr_start, m, "waiter", e);
    CHECK(S(m, "waiter") == ASS_STARTING && PIDOF(m, "waiter") == 0, "waiter is pending");
    CHECK(ass_mgr_shutdown_run(m) == 0 && S(m, "waiter") == ASS_INACTIVE &&
          S(m, "slowdep") == ASS_INACTIVE, "shutdown cancels pending starts and stops the rest");
    ass_mgr_free(m);
}

static void test_child_cleanup(void)
{
    AssManager *m;
    char e[256], script[512];
    pid_t c1, c2;

    fresh();
    snprintf(script, sizeof(script), "sleep 300 & echo $! > %s; sleep 300 & echo $! > %s; wait",
             P("kid1"), P("kid2"));
    sh("parent", script, "");
    m = mk();
    op(ass_mgr_start, m, "parent", e);
    wait_state(m, "parent", ASS_RUNNING, 2000);
    c1 = read_pid_file(P("kid1"), 2000); c2 = read_pid_file(P("kid2"), 2000);
    CHECK(c1 > 1 && c2 > 1 && !is_zombie_or_gone(c1) && getpgid(c1) == PIDOF(m, "parent"),
          "grandchildren run in the service's process group");
    op(ass_mgr_stop, m, "parent", e);
    wait_state(m, "parent", ASS_INACTIVE, 3000);
    CHECK(wait_dead(c1, 1500) && wait_dead(c2, 1500), "stop terminates the whole process group");
    done(m);

    fresh();
    snprintf(script, sizeof(script), "sleep 300 & echo $! > %s; exit 1", P("leftover"));
    sh("crasher", script, "RESTART=never\n");
    m = mk();
    op(ass_mgr_start, m, "crasher", e);
    wait_state(m, "crasher", ASS_FAILED, 3000);
    c1 = read_pid_file(P("leftover"), 1000);
    CHECK(c1 > 1 && wait_dead(c1, 1500), "leftover child of a crashed service is cleaned up");
    CHECK(strstr(slurp(P("log/ass.log")), "killed leftover processes"), "cleanup logged");
    done(m);
}

static void test_logging(void)
{
    AssManager *m;
    char e[256], recent[4096];
    struct stat sb;

    fresh();
    sh("talk", "echo hello; echo oops >&2; printf '\\033[31mred\\n'; printf 'partial-no-newline'; exec sleep 300", "");
    m = mk();
    op(ass_mgr_start, m, "talk", e);
    wait_state(m, "talk", ASS_RUNNING, 2000);
    pump(m, 100);
    {
        const char *log = slurp(P("log/talk.log"));

        CHECK(strstr(log, "Z | hello") && strstr(log, "Z | oops"), "every line timestamped (UTC) in the service log");
        CHECK(!strchr(log, 0x1b) && strstr(log, "?[31mred"), "terminal escapes are neutralised in logs");
    }
    ass_mgr_recent_output(m, ass_mgr_find(m, "talk"), 5, recent, sizeof(recent));
    CHECK(strstr(recent, "hello") && strstr(recent, "oops"), "recent output kept in memory for diagnostics");
    op(ass_mgr_stop, m, "talk", e);
    wait_state(m, "talk", ASS_INACTIVE, 2000);
    CHECK(strstr(slurp(P("log/talk.log")), "partial-no-newline"), "unterminated last line flushed at exit");
    CHECK(stat(P("log"), &sb) == 0 && (sb.st_mode & 0777) == 0750, "log directory is 0750");
    CHECK(access(P("defs/talk.log"), F_OK) != 0, "logs live apart from service configuration");
    done(m);

    /* rotation */
    fresh();
    sh("chatty", "i=0; while [ $i -lt 400 ]; do echo line-$i-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxx; i=$((i+1)); done",
       "RESTART=never\n");
    m = mk_opts(3000, 4096);
    op(ass_mgr_start, m, "chatty", e);
    wait_state(m, "chatty", ASS_INACTIVE, 4000);
    pump(m, 50);
    CHECK(stat(P("log/chatty.log.1"), &sb) == 0, "log rotated when it exceeds the size limit");
    CHECK(stat(P("log/chatty.log"), &sb) == 0 && sb.st_size < 4096 + 256, "active log stays near the limit");
    done(m);

    /* flood: bounded work per tick, bounded disk */
    fresh();
    sh("flood", "yes aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa | head -c 3000000", "TYPE=oneshot\n");
    m = mk_opts(3000, 65536);
    op(ass_mgr_start, m, "flood", e);
    CHECK(wait_state(m, "flood", ASS_EXITED, 15000), "output flood: manager stays responsive and the service completes");
    CHECK(stat(P("log/flood.log"), &sb) == 0 && sb.st_size < 65536 + 8192, "output flood: disk use bounded by rotation");
    done(m);
}

static void test_enable_disable(void)
{
    AssManager *m;
    char e[256];

    fresh();
    sh("on", "exec sleep 300", "");                      /* default enabled */
    sh("off", "exec sleep 300", "ENABLED=no\n");
    m = mk();
    CHECK(st(m, "on").enabled && !st(m, "off").enabled, "defaults from definitions");
    CHECK(ass_mgr_start_enabled(m) == 1, "boot starts only enabled services");
    wait_state(m, "on", ASS_RUNNING, 2000);
    CHECK(S(m, "off") == ASS_INACTIVE, "disabled service not started at boot");
    CHECK(op(ass_mgr_disable, m, "on", e) == 0 && !st(m, "on").enabled && st(m, "on").enabled_overridden &&
          S(m, "on") == ASS_RUNNING, "disable changes boot state, not the running service");
    CHECK(strstr(slurp(P("state/on.state")), "disabled") != NULL, "override persisted in the state directory");
    CHECK(op(ass_mgr_enable, m, "off", e) == 0 && st(m, "off").enabled, "enable");
    done(m);
    m = mk();
    CHECK(!st(m, "on").enabled && st(m, "off").enabled, "enable state survives a manager restart");
    CHECK(ass_mgr_start_enabled(m) == 1 && wait_state(m, "off", ASS_RUNNING, 2000) && S(m, "on") == ASS_INACTIVE,
          "next boot honours the persisted state");
    CHECK(op(ass_mgr_enable, m, "on", e) == 0 && access(P("state/on.state"), F_OK) != 0 && !st(m, "on").enabled_overridden,
          "returning to the default removes the override");
    CHECK(op(ass_mgr_start, m, "on", e) == 0, "a disabled service can still be started manually");
    /* failing persistence leaves state unchanged */
    mkdir(P("state/on.state"), 0755);        /* a directory where the file should go */
    CHECK(op(ass_mgr_disable, m, "on", e) != 0 && strstr(e, "cannot") && st(m, "on").enabled == 1,
          "failed persistence: error reported, in-memory state unchanged");
    done(m);
    rmdir(P("state/on.state"));
    put_file(P("state/on.state"), "garbage\n", 0644);
    m = mk();
    CHECK(st(m, "on").enabled, "unreadable override ignored (default used)");
    done(m);
}

static void test_environment(void)
{
    AssManager *m;
    char e[256], script[1024], text[1024];

    fresh();
    setenv("LEAKME", "secret", 1);
    snprintf(script, sizeof(script), "env | sort > %s; pwd >> %s; for a in \"$@\"; do echo \"arg:$a\" >> %s; done; exec sleep 300",
             P("env.out"), P("env.out"), P("env.out"));
    snprintf(text, sizeof(text), "NAME=envsvc\nEXEC=/bin/sh\nARG=-c\nARG=%s\nARG=zero\nARG=a  b\nARG=c\n"
             "ENV=FOO=bar baz\nENV=PATH=/usr/bin:/bin\nWORKDIR=/tmp\nSTART_GRACE_MS=30\n", script);
    put_file(P("defs/envsvc.service"), text, 0644);
    m = mk();
    op(ass_mgr_start, m, "envsvc", e);
    wait_state(m, "envsvc", ASS_RUNNING, 2000);
    pump(m, 100);
    {
        const char *out = slurp(P("env.out"));

        CHECK(strstr(out, "AETHER_SERVICE=envsvc") && strstr(out, "FOO=bar baz") &&
              strstr(out, "PATH=/usr/bin:/bin"), "configured environment (+ AETHER_SERVICE) delivered");
        CHECK(!strstr(out, "LEAKME"), "manager's environment is not inherited");
        CHECK(strstr(out, "\n/tmp\n") != NULL, "WORKDIR honoured");
        CHECK(strstr(out, "arg:a  b\n") && strstr(out, "arg:c\n"), "arguments passed verbatim (no word splitting)");
    }
    done(m);
    unsetenv("LEAKME");

    /* user switching needs root */
    if (geteuid() == 0) {
        FILE *pw = fopen("/etc/passwd", "r");
        char line[256];
        int have_nobody = 0;

        while (pw && fgets(line, sizeof(line), pw))
            if (strncmp(line, "nobody:", 7) == 0) have_nobody = 1;
        if (pw) fclose(pw);
        fresh();
        chmod(T, 0755);
        chmod(base, 0755);
        snprintf(script, sizeof(script), "id -u > %s; id -g >> %s; exec sleep 300", P("ids"), P("ids"));
        sh("dropped", script, have_nobody ? "USER=nobody\n" : "USER=65534\nGROUP=65534\n");
        sh("baduser", "exec sleep 300", "USER=no-such-user-xyz\n");
        m = mk();
        chmod(T, 0777);
        op(ass_mgr_start, m, "dropped", e);
        wait_state(m, "dropped", ASS_RUNNING, 2000);
        pump(m, 100);
        CHECK(strncmp(slurp(P("ids")), "65534\n", 6) == 0, "USER: service runs with the configured uid");
        op(ass_mgr_start, m, "baduser", e);
        pump(m, 30);
        CHECK(S(m, "baduser") == ASS_FAILED && strstr(st(m, "baduser").reason, "unknown user"),
              "unknown USER -> Failed with diagnostic");
        done(m);
    } else {
        printf("SKIP: USER= switching (not root)\n");
    }
}

static void test_oneshot(void)
{
    AssManager *m;
    char e[256], script[512];

    fresh();
    snprintf(script, sizeof(script), "echo ran >> %s", P("once"));
    sh("setup", script, "TYPE=oneshot\n");
    sh("needs-setup", "exec sleep 300", "REQUIRES=setup\n");
    sh("badone", "exit 2", "TYPE=oneshot\n");
    sh("slowone", "exec sleep 300", "TYPE=oneshot\nSTART_TIMEOUT_MS=200\n");
    m = mk();
    op(ass_mgr_start, m, "needs-setup", e);
    CHECK(wait_state(m, "needs-setup", ASS_RUNNING, 3000), "dependent of a oneshot starts after it completes");
    CHECK(S(m, "setup") == ASS_EXITED && count_lines(P("once")) == 1, "oneshot ran once and is Exited (satisfies dependents)");
    CHECK(op(ass_mgr_start, m, "setup", e) != 0 && strstr(e, "already completed"), "start of a completed oneshot refused");
    CHECK(op(ass_mgr_restart, m, "setup", e) == 0, "restart of a oneshot (with its dependent)");
    CHECK(wait_state(m, "needs-setup", ASS_RUNNING, 4000) && count_lines(P("once")) == 2,
          "oneshot re-run, dependent restarted after it");
    op(ass_mgr_start, m, "badone", e);
    pump(m, 100);
    CHECK(S(m, "badone") == ASS_FAILED && st(m, "badone").last_exit_code == 2, "failing oneshot -> Failed with exit code");
    op(ass_mgr_start, m, "slowone", e);
    CHECK(wait_state(m, "slowone", ASS_FAILED, 3000) && strstr(st(m, "slowone").reason, "timed out"),
          "oneshot exceeding START_TIMEOUT_MS is killed and Failed");
    done(m);
}

static void test_control_protocol(void)
{
    AssManager *m;
    char r[ASS_REPLY_MAX];

    fresh();
    sh("alpha", "echo hi-from-alpha; exec sleep 300", "DESCRIPTION=First one\n");
    sh("beta", "exec sleep 300", "REQUIRES=alpha\n");
    m = mk();
    CHECK(ass_ctl_execute(m, "list\n", r, sizeof(r)) == 0 && strstr(r, "alpha inactive") && strstr(r, "beta inactive"),
          "ctl: list");
    CHECK(ass_ctl_execute(m, "start beta\n", r, sizeof(r)) == 0 && strstr(r, "ok beta starting"), "ctl: start");
    wait_state(m, "beta", ASS_RUNNING, 3000);
    CHECK(ass_ctl_execute(m, "status alpha", r, sizeof(r)) == 0 && strstr(r, "alpha: running") &&
          strstr(r, "description: First one") && strstr(r, "hi-from-alpha"), "ctl: status with description and output");
    CHECK(ass_ctl_execute(m, "status beta", r, sizeof(r)) == 0 && strstr(r, "requires: alpha"), "ctl: status shows requirements");
    CHECK(ass_ctl_execute(m, "logs alpha 5", r, sizeof(r)) == 0 && strstr(r, "hi-from-alpha"), "ctl: logs");
    CHECK(ass_ctl_execute(m, "events 50", r, sizeof(r)) == 0 && strstr(r, "[beta] starting -> running"), "ctl: events");
    CHECK(ass_ctl_execute(m, "start beta", r, sizeof(r)) != 0 && strncmp(r, "error:", 6) == 0, "ctl: errors start with 'error:'");
    CHECK(ass_ctl_execute(m, "start nope", r, sizeof(r)) != 0 && strstr(r, "unknown service"), "ctl: unknown service");
    CHECK(ass_ctl_execute(m, "frobnicate x", r, sizeof(r)) != 0 && strstr(r, "bad request"), "ctl: unknown verb");
    CHECK(ass_ctl_execute(m, "start", r, sizeof(r)) != 0, "ctl: missing argument");
    CHECK(ass_ctl_execute(m, "start a b", r, sizeof(r)) != 0, "ctl: extra argument");
    CHECK(ass_ctl_execute(m, "", r, sizeof(r)) != 0, "ctl: empty request");
    {
        char big[600];
        memset(big, 'a', sizeof(big) - 1);
        big[sizeof(big) - 1] = '\0';
        CHECK(ass_ctl_execute(m, big, r, sizeof(r)) != 0 && strstr(r, "too long"), "ctl: over-long request");
    }
    CHECK(ass_ctl_execute(m, "stop alpha", r, sizeof(r)) == 0, "ctl: stop");
    CHECK(wait_state(m, "alpha", ASS_INACTIVE, 3000) && S(m, "beta") == ASS_INACTIVE, "ctl: stop took the dependent down too");
    CHECK(ass_ctl_execute(m, "disable alpha", r, sizeof(r)) == 0 && strstr(r, "ok alpha disabled"), "ctl: disable");
    CHECK(ass_ctl_execute(m, "enable alpha", r, sizeof(r)) == 0 && strstr(r, "ok alpha enabled"), "ctl: enable");
    done(m);
}

static AssManager *mk_target(int target)
{
    AssConfig c;
    char err[256];
    AssManager *m;

    memset(&c, 0, sizeof(c));
    c.defs_dir = P("defs");
    c.state_dir = P("state");
    c.run_dir = P("run");
    c.log_dir = P("log");
    c.log_mirror_fd = -1;
    c.shutdown_ms = 3000;
    c.target = target;
    m = ass_mgr_new(&c, err, sizeof(err));
    if (!m) { fprintf(stderr, "ass_mgr_new: %s\n", err); exit(2); }
    return m;
}

static void test_targets_and_health(void)
{
    AssManager *m;
    AssHealth h;
    char r[ASS_REPLY_MAX], e[256];

    fresh();
    sh("base", "exec sleep 300", "");                              /* multi-user */
    sh("gui", "exec sleep 300", "WANTED_BY=graphical\n");
    sh("off", "exec sleep 300", "ENABLED=no\n");
    m = mk_target(ASS_TARGET_MULTI_USER);
    CHECK(ass_mgr_start_enabled(m) == 1 && wait_state(m, "base", ASS_RUNNING, 2000) && S(m, "gui") == ASS_INACTIVE,
          "multi-user target starts multi-user services but not graphical ones");
    CHECK(st(m, "gui").wanted_by == ASS_TARGET_GRAPHICAL && ass_mgr_target(m) == ASS_TARGET_MULTI_USER, "status/target report wanted-by and boot target");
    CHECK(op(ass_mgr_start, m, "gui", e) == 0 && wait_state(m, "gui", ASS_RUNNING, 2000), "an off-target service can still be started manually");
    done(m);

    fresh();
    sh("base", "exec sleep 300", "");
    sh("gui", "exec sleep 300", "WANTED_BY=graphical\n");
    m = mk_target(ASS_TARGET_GRAPHICAL);
    CHECK(ass_mgr_start_enabled(m) == 2 && wait_state(m, "gui", ASS_RUNNING, 2000) && wait_state(m, "base", ASS_RUNNING, 2000), "graphical target starts both");
    done(m);

    fresh();
    sh("base", "exec sleep 300", "");
    m = mk_target(ASS_TARGET_RESCUE);
    CHECK(ass_mgr_start_enabled(m) == 0 && S(m, "base") == ASS_INACTIVE, "rescue target starts nothing");
    CHECK(ass_ctl_execute(m, "start base", r, sizeof(r)) == 0 && wait_state(m, "base", ASS_RUNNING, 2000), "rescue: services can be started by hand");
    done(m);

    fresh();
    sh("base", "exec sleep 300", "");
    m = mk_target(ASS_TARGET_ANY);
    CHECK(ass_mgr_start_enabled(m) == 1, "no target given: v0.1 behaviour, every enabled service starts");
    done(m);

    /* health */
    fresh();
    sh("good", "exec sleep 300", "");
    sh("bad", "exit 3", "RESTART=never\n");
    sh("badoff", "exit 3", "RESTART=never\nENABLED=no\n");
    sh("needy", "exec sleep 300", "REQUIRES=ghost\n");
    m = mk_target(ASS_TARGET_MULTI_USER);
    ass_mgr_start_enabled(m);
    wait_state(m, "bad", ASS_FAILED, 3000);
    op(ass_mgr_start, m, "badoff", e);
    wait_state(m, "badoff", ASS_FAILED, 3000);
    ass_mgr_health(m, &h);
    CHECK(h.state == ASS_HEALTH_DEGRADED && h.failed == 2 && h.unusable == 1 && h.total == 4, "health: counts failed and unusable services");
    CHECK(strstr(h.failed_names, "bad") && strstr(h.failed_names, "needy") && !strstr(h.failed_names, "badoff"),
          "health: lists enabled failures only (a disabled service nobody asked for is not attention-worthy)");
    CHECK(ass_ctl_execute(m, "health", r, sizeof(r)) == 0 && strstr(r, "health: degraded") && strstr(r, "target: multi-user") && strstr(r, "attention:"), "ctl: health verb");
    done(m);
    fresh();
    sh("good", "exec sleep 300", "");
    m = mk_target(ASS_TARGET_MULTI_USER);
    ass_mgr_start_enabled(m);
    wait_state(m, "good", ASS_RUNNING, 2000);
    ass_mgr_health(m, &h);
    CHECK(h.state == ASS_HEALTH_OK && h.running == 1 && h.failed_names[0] == '\0', "health: ok when everything wanted is up");
    CHECK(ass_ctl_execute(m, "health", r, sizeof(r)) == 0 && strstr(r, "health: ok"), "ctl: health ok");
    CHECK(ass_ctl_execute(m, "health extra", r, sizeof(r)) != 0, "ctl: health takes no argument");
    done(m);
}

int main(void)
{
    char cmd[300];

    alarm(240);                               /* never hang the test run */
    if (!mkdtemp(base)) { perror("mkdtemp"); return 2; }
    chmod(base, 0755);

    test_start_stop_basic();
    test_invalid_operations();
    test_stubborn_stop();
    test_restart_op();
    test_dependency_order();
    test_stop_closure_and_restart_closure();
    test_cycles_and_missing();
    test_missing_executable_and_dep_failed();
    test_unexpected_termination();
    test_restart_limits();
    test_duplicates_and_orphans();
    test_failure_recovery();
    test_shutdown();
    test_child_cleanup();
    test_logging();
    test_enable_disable();
    test_environment();
    test_oneshot();
    test_control_protocol();
    test_targets_and_health();

    snprintf(cmd, sizeof(cmd), "rm -rf %s", base);
    if (system(cmd) != 0) perror("cleanup");
    printf("%s (%d failure%s)\n", failures ? "FAILED" : "ALL PASSED", failures,
           failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
