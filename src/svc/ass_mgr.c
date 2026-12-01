/*
 * ASS manager: service state machine, process supervision, dependency-ordered
 * start/stop, restart policy, orderly shutdown.
 *
 * Model: operations (start/stop/restart/shutdown) only record the *wanted*
 * state (want_up) of services; ass_mgr_tick() then converges actual state to
 * it, dependencies first when starting and dependents first when stopping.
 * Every state change goes through set_state() and the transition table, so a
 * logic error cannot silently put a service into an impossible state.
 *
 * Process model: every service runs in its own session/process group
 * (setsid), so the whole group can be signalled and, when the main process
 * dies, leftovers are killed (no stray children, no duplicate instances).
 * stdout+stderr go through a pipe to the manager (ass_log.c). A pid file
 * "pid starttime" in run_dir lets a restarted manager find and kill orphans
 * of its predecessor safely (the start time protects against pid reuse), and
 * an flock()ed lock file keeps two managers from running on one run_dir.
 */
#define _GNU_SOURCE
#include "ass.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PIPE_READ_MAX   (64 * 1024)     /* per service per tick: a flood cannot starve the loop */
#define SPAWN_WAIT_MS   1000            /* max wait for the child's exec result */
#define ORPHAN_WAIT_MS  1000

/* ---------------------------------------------------- pure state functions */

const char *ass_state_name(AssState s)
{
    switch (s) {
    case ASS_INACTIVE: return "inactive";
    case ASS_STARTING: return "starting";
    case ASS_RUNNING:  return "running";
    case ASS_STOPPING: return "stopping";
    case ASS_FAILED:   return "failed";
    case ASS_EXITED:   return "exited";
    }
    return "unknown";
}

int ass_state_transition_allowed(AssState from, AssState to)
{
    switch (from) {
    case ASS_INACTIVE:
        return to == ASS_STARTING;
    case ASS_STARTING:       /* STARTING->STARTING: restart re-scheduled */
        return to == ASS_STARTING || to == ASS_RUNNING || to == ASS_STOPPING ||
               to == ASS_INACTIVE || to == ASS_FAILED || to == ASS_EXITED;
    case ASS_RUNNING:
        return to == ASS_STOPPING || to == ASS_STARTING || to == ASS_INACTIVE ||
               to == ASS_FAILED;
    case ASS_STOPPING:
        return to == ASS_INACTIVE || to == ASS_FAILED;
    case ASS_FAILED:
    case ASS_EXITED:
        return to == ASS_INACTIVE;
    }
    return 0;
}

AssRestartDecision ass_restart_decide(AssRestart policy, int exit_ok, int *count,
                                      int max, long long uptime_ms,
                                      long long stable_ms)
{
    if (uptime_ms >= stable_ms)
        *count = 0;
    if (policy == ASS_RESTART_NEVER)
        return ASS_RESTART_DECISION_NO;
    if (policy == ASS_RESTART_ON_FAILURE && exit_ok)
        return ASS_RESTART_DECISION_NO;
    if (*count >= max)
        return ASS_RESTART_DECISION_LIMIT;
    (*count)++;
    return ASS_RESTART_DECISION_YES;
}

long ass_restart_delay_ms(long base_ms, int count)
{
    long d = base_ms;

    for (int i = 1; i < count && d < ASS_RESTART_DELAY_CAP_MS; i++)
        d *= 2;
    return d > ASS_RESTART_DELAY_CAP_MS ? ASS_RESTART_DELAY_CAP_MS : d;
}

/* ----------------------------------------------------------- manager state */

typedef struct {
    AssState  state;
    int       valid;
    char      invalid_msg[160];
    int       dep_idx[ASS_DEPS_MAX];
    int       enabled;               /* effective */
    int       override;              /* -1 none, else 0/1 */
    pid_t     pid;
    int       out_fd;
    unsigned long long starttime;
    int       want_up;
    int       restart_after_stop;
    int       restarts;
    int       timed_out;
    int       kill_sent;
    long long since_ms, started_ms, restart_at_ms, deadline_ms;
    int       last_code, last_sig;
    char      reason[200];
    AssOut    out;
} Svc;

struct AssManager {
    AssConfig cfg;
    char      defs_dir[PATH_MAX], state_dir[PATH_MAX], run_dir[PATH_MAX],
              log_dir[PATH_MAX];
    AssLog   *log;
    AssDef   *defs;
    Svc      *svc;
    int       n;
    AssGraph  graph;
    int       lock_fd;
    int       shutting_down, forced;
    long long shutdown_deadline_ms;
    char      issues[4096];
};

#define EVT(m, i, ...) ass_log_event((m)->log, \
        (i) >= 0 ? (m)->defs[(i)].name : NULL, __VA_ARGS__)

static int quiescent(const Svc *s)
{
    return s->pid <= 0 && (s->state == ASS_INACTIVE || s->state == ASS_FAILED ||
                           s->state == ASS_EXITED);
}

static int set_state(AssManager *m, int i, AssState to, const char *fmt, ...)
{
    Svc *s = &m->svc[i];
    char why[200];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(why, sizeof(why), fmt, ap);
    va_end(ap);
    if (!ass_state_transition_allowed(s->state, to)) {
        EVT(m, i, "internal error: refused invalid transition %s -> %s (%s)",
            ass_state_name(s->state), ass_state_name(to), why);
        return -1;
    }
    EVT(m, i, "%s -> %s: %s", ass_state_name(s->state), ass_state_name(to), why);
    s->state = to;
    s->since_ms = ass_now_ms();
    return 0;
}

static void set_reason(Svc *s, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(s->reason, sizeof(s->reason), fmt, ap);
    va_end(ap);
}

static void pidfile_path(const AssManager *m, const char *name, char *buf,
                         size_t sz)
{
    snprintf(buf, sz, "%s/%s.pid", m->run_dir, name);
}

static void kill_group(pid_t pid, int sig)
{
    if (pid > 1)
        kill(-pid, sig);
}

/* ------------------------------------------------------------ orphans */

/* A pid file left by a dead manager: if it still names the very same process
 * (pid AND start time), its group is killed so no service runs twice. */
static void recover_orphans(AssManager *m)
{
    DIR *d = opendir(m->run_dir);
    struct dirent *de;

    if (!d)
        return;
    while ((de = readdir(d)) != NULL) {
        size_t len = strlen(de->d_name);
        char path[PATH_MAX + 300], buf[96], name[ASS_NAME_MAX + 1];
        long pid = 0;
        unsigned long long st = 0;
        FILE *f;

        if (de->d_name[0] == '.' || len < 5 ||
            strcmp(de->d_name + len - 4, ".pid") != 0 || len - 4 > ASS_NAME_MAX)
            continue;
        memcpy(name, de->d_name, len - 4);
        name[len - 4] = '\0';
        snprintf(path, sizeof(path), "%s/%s", m->run_dir, de->d_name);
        f = fopen(path, "re");
        if (!f)
            continue;
        if (!fgets(buf, sizeof(buf), f) ||
            sscanf(buf, "%ld %llu", &pid, &st) < 1)
            pid = 0;
        fclose(f);
        unlink(path);
        if (pid <= 1 || pid == (long)getpid())
            continue;
        if (st == 0 || ass_proc_starttime((pid_t)pid) != st) {
            if (kill((pid_t)pid, 0) == 0 && st == 0)
                ass_log_event(m->log, name, "stale pid file names live pid %ld "
                              "but cannot be verified; left alone", pid);
            continue;                       /* gone, or the pid was reused */
        }
        ass_log_event(m->log, name, "orphan from a previous manager (pid %ld); "
                      "terminating it", pid);
        if (getpgid((pid_t)pid) == (pid_t)pid)
            kill((pid_t)-pid, SIGTERM);
        else
            kill((pid_t)pid, SIGTERM);
        for (int waited = 0; waited < ORPHAN_WAIT_MS; waited += 10) {
            struct timespec ts = { 0, 10 * 1000000L };

            if (ass_proc_starttime((pid_t)pid) != st)
                break;
            nanosleep(&ts, NULL);
        }
        if (ass_proc_starttime((pid_t)pid) == st) {
            ass_log_event(m->log, name, "orphan ignored SIGTERM; sending SIGKILL");
            if (getpgid((pid_t)pid) == (pid_t)pid)
                kill((pid_t)-pid, SIGKILL);
            else
                kill((pid_t)pid, SIGKILL);
        }
    }
    closedir(d);
}

/* ------------------------------------------------------- construction */

static void collect_issue(void *ctx, const char *file, const char *msg)
{
    AssManager *m = ctx;
    size_t used = strlen(m->issues);

    snprintf(m->issues + used, sizeof(m->issues) - used, "%s: %s\n", file, msg);
    ass_log_event(m->log, NULL, "rejected definition %s: %s", file, msg);
}

static void load_enable_state(AssManager *m, int i)
{
    char path[PATH_MAX + 300], buf[32];
    FILE *f;

    m->svc[i].override = -1;
    m->svc[i].enabled = m->defs[i].enabled;
    snprintf(path, sizeof(path), "%s/%s.state", m->state_dir, m->defs[i].name);
    f = fopen(path, "re");
    if (!f)
        return;
    if (fgets(buf, sizeof(buf), f)) {
        buf[strcspn(buf, "\n")] = '\0';
        if (strcmp(buf, "enabled") == 0)
            m->svc[i].override = 1;
        else if (strcmp(buf, "disabled") == 0)
            m->svc[i].override = 0;
        else
            EVT(m, i, "ignoring unreadable enable state in %s", path);
    }
    fclose(f);
    if (m->svc[i].override >= 0)
        m->svc[i].enabled = m->svc[i].override;
}

AssManager *ass_mgr_new(const AssConfig *cfg, char *err, size_t errsz)
{
    AssManager *m;
    char lockpath[PATH_MAX + 32];
    int rejected = 0, count;

    if (!cfg || !cfg->defs_dir || !cfg->state_dir || !cfg->run_dir ||
        !cfg->log_dir) {
        ass_seterr(err, errsz, "incomplete configuration");
        return NULL;
    }
    m = calloc(1, sizeof(*m));
    if (!m) {
        ass_seterr(err, errsz, "out of memory");
        return NULL;
    }
    m->cfg = *cfg;
    m->lock_fd = -1;
    snprintf(m->defs_dir, sizeof(m->defs_dir), "%s", cfg->defs_dir);
    snprintf(m->state_dir, sizeof(m->state_dir), "%s", cfg->state_dir);
    snprintf(m->run_dir, sizeof(m->run_dir), "%s", cfg->run_dir);
    snprintf(m->log_dir, sizeof(m->log_dir), "%s", cfg->log_dir);
    if (m->cfg.shutdown_ms <= 0)
        m->cfg.shutdown_ms = ASS_SHUTDOWN_DEFAULT_MS;

    if (ass_mkdir_p(m->run_dir, 0755) != 0 ||
        ass_mkdir_p(m->state_dir, 0755) != 0) {
        ass_seterr(err, errsz, "cannot create run/state directory: %s",
                   strerror(errno));
        goto fail;
    }
    snprintf(lockpath, sizeof(lockpath), "%s/ass.lock", m->run_dir);
    m->lock_fd = open(lockpath, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (m->lock_fd < 0 || flock(m->lock_fd, LOCK_EX | LOCK_NB) != 0) {
        ass_seterr(err, errsz, errno == EWOULDBLOCK
                   ? "another ASS manager already runs on %s"
                   : "cannot lock %s", lockpath);
        goto fail;
    }
    m->log = ass_log_open(m->log_dir, cfg->log_mirror_fd, cfg->log_max_bytes);
    m->defs = calloc(ASS_MAX_SERVICES, sizeof(*m->defs));
    if (!m->log || !m->defs) {
        ass_seterr(err, errsz, "out of memory");
        goto fail;
    }

    count = ass_load_dir(m->defs_dir, m->defs, ASS_MAX_SERVICES, collect_issue,
                         m, &rejected);
    if (count < 0) {
        ass_log_event(m->log, NULL, "cannot read definition directory %s: %s",
                      m->defs_dir, strerror(errno));
        count = 0;
    }
    m->n = count;
    m->svc = calloc((size_t)(count ? count : 1), sizeof(*m->svc));
    if (!m->svc) {
        ass_seterr(err, errsz, "out of memory");
        goto fail;
    }

    {
        int bad = ass_graph_build(m->defs, m->n, &m->graph);

        for (int i = 0; i < m->n; i++) {
            Svc *s = &m->svc[i];

            ass_out_init(&s->out);
            s->out_fd = -1;
            s->last_code = -1;
            s->state = ASS_INACTIVE;
            s->since_ms = ass_now_ms();
            s->valid = m->graph.status[i] == ASS_NODE_OK;
            load_enable_state(m, i);
            for (int d = 0; d < ASS_DEPS_MAX; d++)
                s->dep_idx[d] = -1;
            if (!s->valid) {
                snprintf(s->invalid_msg, sizeof(s->invalid_msg), "%s",
                         m->graph.message[i]);
                set_reason(s, "%s", s->invalid_msg);
                EVT(m, i, "unusable: %s", s->invalid_msg);
            } else {
                for (int d = 0; d < m->defs[i].ndeps; d++)
                    s->dep_idx[d] = ass_find(m->defs, m->n, m->defs[i].deps[d]);
            }
        }
        ass_log_event(m->log, NULL, "manager initialised: %d service(s), "
                      "%d unusable, %d definition file(s) rejected",
                      m->n, bad, rejected);
    }
    recover_orphans(m);
    return m;

fail:
    ass_mgr_free(m);
    return NULL;
}

void ass_mgr_free(AssManager *m)
{
    if (!m)
        return;
    if (m->svc) {
        for (int i = 0; i < m->n; i++) {
            if (m->svc[i].out_fd >= 0)
                close(m->svc[i].out_fd);
            ass_out_close(&m->svc[i].out);
        }
    }
    free(m->svc);
    free(m->defs);
    ass_log_close(m->log);
    if (m->lock_fd >= 0)
        close(m->lock_fd);
    free(m);
}

int ass_mgr_count(const AssManager *m) { return m->n; }

int ass_mgr_find(const AssManager *m, const char *name)
{
    return ass_find(m->defs, m->n, name);
}

/* ------------------------------------------------------------ spawning */

enum { ST_STDIO = 1, ST_CHDIR, ST_GROUPS, ST_SETGID, ST_SETUID, ST_EXEC };
static const char *const stage_names[] = { "", "set up stdio for", "enter the "
    "working directory of", "drop groups for", "set group for", "set user for",
    "execute" };

struct spawn_err { int stage; int err; };

/* 0 on success. On failure *permanent says whether retrying is pointless. */
static int spawn(AssManager *m, int i, char *err, size_t errsz, int *permanent)
{
    Svc *s = &m->svc[i];
    const AssDef *d = &m->defs[i];
    int outp[2] = { -1, -1 }, stp[2] = { -1, -1 };
    char *argv[ASS_ARG_COUNT + 2];
    char *envp[ASS_ENV_COUNT + 3];
    char svcenv[ASS_NAME_MAX + 32];
    static char pathenv[] = "PATH=/usr/sbin:/usr/bin:/sbin:/bin";
    uid_t uid;
    gid_t gid;
    int ne = 0, have_path = 0;
    pid_t pid;
    struct spawn_err se = { 0, 0 };

    *permanent = 1;
    if (ass_def_check_exec(d, err, errsz) != 0)
        return -1;
    if (ass_resolve_ids(d->user, d->group, &uid, &gid, err, errsz) != 0)
        return -1;
    if ((uid != (uid_t)-1 || gid != (gid_t)-1) && geteuid() != 0 &&
        !(uid == geteuid() || uid == (uid_t)-1)) {
        ass_seterr(err, errsz, "cannot switch to user '%s': manager is not root",
                   d->user);
        return -1;
    }

    argv[0] = (char *)d->exec;
    for (int a = 0; a < d->argc; a++)
        argv[a + 1] = (char *)d->args[a];
    argv[d->argc + 1] = NULL;
    for (int e = 0; e < d->envc; e++) {
        envp[ne++] = (char *)d->env[e];
        if (strncmp(d->env[e], "PATH=", 5) == 0)
            have_path = 1;
    }
    if (!have_path)
        envp[ne++] = pathenv;
    snprintf(svcenv, sizeof(svcenv), "AETHER_SERVICE=%s", d->name);
    envp[ne++] = svcenv;
    envp[ne] = NULL;

    /* Only OUR end is non-blocking: the service must see an ordinary blocking
     * stdout, or a chatty service would die with EAGAIN when the pipe fills. */
    if (pipe2(outp, O_CLOEXEC) != 0 || pipe2(stp, O_CLOEXEC) != 0 ||
        fcntl(outp[0], F_SETFL, O_NONBLOCK) != 0) {
        ass_seterr(err, errsz, "pipe: %s", strerror(errno));
        *permanent = 0;
        goto fail;
    }
    if (ass_out_open(m->log, &s->out, d->name) != 0)
        EVT(m, i, "cannot open output log; output kept in memory only");

    pid = fork();
    if (pid < 0) {
        ass_seterr(err, errsz, "fork: %s", strerror(errno));
        *permanent = 0;
        goto fail;
    }
    if (pid == 0) {
        /* Child: async-signal-safe calls only. */
        sigset_t none;
        int nullfd;

        setsid();
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        for (int sig = 1; sig < 32; sig++)
            if (sig != SIGKILL && sig != SIGSTOP)
                signal(sig, SIG_DFL);
        nullfd = open("/dev/null", O_RDWR);
        if (nullfd < 0 || dup2(nullfd, 0) < 0 || dup2(outp[1], 1) < 0 ||
            dup2(outp[1], 2) < 0) {
            se.stage = ST_STDIO; se.err = errno;
            goto child_fail;
        }
        if (nullfd > 2)
            close(nullfd);
        umask(022);
        if (chdir(d->workdir) != 0) {
            se.stage = ST_CHDIR; se.err = errno;
            goto child_fail;
        }
        if (uid != (uid_t)-1 || gid != (gid_t)-1) {
            if (geteuid() == 0 && setgroups(0, NULL) != 0) {
                se.stage = ST_GROUPS; se.err = errno;
                goto child_fail;
            }
            if (gid != (gid_t)-1 && setgid(gid) != 0) {
                se.stage = ST_SETGID; se.err = errno;
                goto child_fail;
            }
            if (uid != (uid_t)-1 && setuid(uid) != 0) {
                se.stage = ST_SETUID; se.err = errno;
                goto child_fail;
            }
        }
        execve(d->exec, argv, envp);
        se.stage = ST_EXEC; se.err = errno;
child_fail:
        if (write(stp[1], &se, sizeof(se)) < 0) { /* nothing more to do */ }
        _exit(127);
    }

    close(outp[1]);
    outp[1] = -1;
    close(stp[1]);
    stp[1] = -1;
    {
        struct pollfd pf = { stp[0], POLLIN, 0 };
        int pr;

        do {
            pr = poll(&pf, 1, SPAWN_WAIT_MS);
        } while (pr < 0 && errno == EINTR);
        if (pr > 0) {
            ssize_t r = read(stp[0], &se, sizeof(se));

            if (r == (ssize_t)sizeof(se)) {
                int st;

                while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
                ass_seterr(err, errsz, "cannot %s %s: %s",
                           stage_names[se.stage < ST_EXEC + 1 ? se.stage : 0],
                           se.stage == ST_EXEC ? d->exec : d->name,
                           strerror(se.err));
                goto fail;
            }
        } else if (pr == 0) {
            EVT(m, i, "child did not report exec status within %d ms; "
                "assuming it started", SPAWN_WAIT_MS);
        }
    }
    close(stp[0]);

    s->pid = pid;
    s->out_fd = outp[0];
    s->starttime = ass_proc_starttime(pid);
    s->started_ms = ass_now_ms();
    s->timed_out = 0;
    s->kill_sent = 0;
    {
        char path[PATH_MAX + 300], rec[64];
        int n = snprintf(rec, sizeof(rec), "%d %llu\n", (int)pid, s->starttime);

        pidfile_path(m, d->name, path, sizeof(path));
        if (ass_write_file_atomic(path, rec, (size_t)n, 0644) != 0)
            EVT(m, i, "cannot write pid file %s: %s", path, strerror(errno));
    }
    return 0;

fail:
    if (outp[0] >= 0) close(outp[0]);
    if (outp[1] >= 0) close(outp[1]);
    if (stp[0] >= 0) close(stp[0]);
    if (stp[1] >= 0) close(stp[1]);
    return -1;
}

/* ------------------------------------------------ exits and restart policy */

static void drain_output(AssManager *m, int i, int final)
{
    Svc *s = &m->svc[i];
    char buf[4096];
    size_t total = 0;

    while (s->out_fd >= 0 && total < PIPE_READ_MAX) {
        ssize_t n = read(s->out_fd, buf, sizeof(buf));

        if (n > 0) {
            ass_out_feed(m->log, &s->out, buf, (size_t)n);
            total += (size_t)n;
        } else if (n == 0) {                    /* every writer is gone */
            close(s->out_fd);
            s->out_fd = -1;
        } else if (errno == EINTR) {
            continue;
        } else {
            break;                              /* EAGAIN */
        }
    }
    if (final) {
        if (s->out_fd >= 0) {
            close(s->out_fd);
            s->out_fd = -1;
        }
        ass_out_flush(m->log, &s->out);
    }
}

static void log_last_output(AssManager *m, int i, int n)
{
    char buf[ASS_RING_LINES * ASS_RING_LEN];
    char *line, *save = NULL;

    ass_out_recent(&m->svc[i].out, n, buf, sizeof(buf));
    for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
        EVT(m, i, "last output: %s", line);
}

/* A run ended without the operator asking for it (or a transient start
 * failure): apply the restart policy. */
static void after_run(AssManager *m, int i, int exit_ok, long long uptime,
                      const char *what)
{
    Svc *s = &m->svc[i];
    const AssDef *d = &m->defs[i];
    AssRestartDecision dec = ass_restart_decide(d->restart, exit_ok, &s->restarts,
                                                d->max_restarts, uptime,
                                                d->stable_ms);

    if (dec == ASS_RESTART_DECISION_YES) {
        long delay = ass_restart_delay_ms(d->restart_delay_ms, s->restarts);

        s->restart_at_ms = ass_now_ms() + delay;
        set_reason(s, "%s; restart %d/%d in %ld ms", what, s->restarts,
                   d->max_restarts, delay);
        set_state(m, i, ASS_STARTING, "%s", s->reason);
    } else if (dec == ASS_RESTART_DECISION_LIMIT) {
        s->want_up = 0;
        set_reason(s, "%s; restart limit reached (%d)", what, d->max_restarts);
        set_state(m, i, ASS_FAILED, "%s", s->reason);
    } else if (exit_ok) {
        s->want_up = 0;
        set_reason(s, "%s", what);
        set_state(m, i, ASS_INACTIVE, "%s", what);
    } else {
        s->want_up = 0;
        set_reason(s, "%s", what);
        set_state(m, i, ASS_FAILED, "%s", what);
    }
}

static void handle_exit(AssManager *m, int i, int known, int status)
{
    Svc *s = &m->svc[i];
    const AssDef *d = &m->defs[i];
    char what[160], path[PATH_MAX + 300];
    long long uptime = ass_now_ms() - s->started_ms;
    pid_t old = s->pid;
    int exit_ok = 0;
    AssState was = s->state;

    drain_output(m, i, 1);
    if (old > 1 && kill(-old, 0) == 0) {        /* children left in the group */
        kill_group(old, SIGKILL);
        EVT(m, i, "killed leftover processes of the service's process group");
    }
    s->pid = 0;
    pidfile_path(m, d->name, path, sizeof(path));
    unlink(path);

    s->last_code = -1;
    s->last_sig = 0;
    if (!known) {
        snprintf(what, sizeof(what), "process vanished (exit status unknown)");
    } else if (WIFEXITED(status)) {
        s->last_code = WEXITSTATUS(status);
        exit_ok = s->last_code == 0;
        snprintf(what, sizeof(what), "exited with status %d", s->last_code);
    } else if (WIFSIGNALED(status)) {
        s->last_sig = WTERMSIG(status);
        snprintf(what, sizeof(what), "killed by signal %d (%s)", s->last_sig,
                 ass_signal_name(s->last_sig));
    } else {
        snprintf(what, sizeof(what), "ended abnormally");
    }

    if (was == ASS_FAILED) {                    /* an earlier stop gave up on it */
        EVT(m, i, "stuck process (pid %d) finally ended: %s", (int)old, what);
        return;
    }
    if (was == ASS_STOPPING || !s->want_up) {
        set_state(m, i, ASS_INACTIVE, "stopped (%s)", what);
        return;
    }
    if (s->timed_out) {
        exit_ok = 0;
        snprintf(what, sizeof(what), "start timed out after %ld ms (%s)",
                 d->start_timeout_ms, "killed");
    }
    EVT(m, i, "unexpected termination of pid %d after %lld ms: %s", (int)old,
        uptime, what);
    if (!exit_ok)
        log_last_output(m, i, 3);
    if (d->type == ASS_TYPE_ONESHOT && exit_ok) {
        s->restarts = 0;
        set_reason(s, "completed successfully");
        set_state(m, i, ASS_EXITED, "completed (%s)", what);
        return;
    }
    after_run(m, i, exit_ok, uptime, what);
}

static void reap(AssManager *m)
{
    int status;
    pid_t r;

    if (m->cfg.reap_all) {                      /* daemon: also adopt strays */
        while ((r = waitpid(-1, &status, WNOHANG)) > 0) {
            for (int i = 0; i < m->n; i++) {
                if (m->svc[i].pid == r) {
                    handle_exit(m, i, 1, status);
                    break;
                }
            }
        }
        return;
    }
    for (int i = 0; i < m->n; i++) {
        pid_t pid = m->svc[i].pid;

        if (pid <= 0)
            continue;
        r = waitpid(pid, &status, WNOHANG);
        if (r == pid)
            handle_exit(m, i, 1, status);
        else if (r < 0 && errno == ECHILD)
            handle_exit(m, i, 0, 0);
    }
}

/* ------------------------------------------------------------- scheduling */

static void begin_stop(AssManager *m, int i)
{
    Svc *s = &m->svc[i];

    if (set_state(m, i, ASS_STOPPING, "stopping pid %d", (int)s->pid) != 0)
        return;
    s->kill_sent = 0;
    s->reason[0] = '\0';
    s->deadline_ms = ass_now_ms() + m->defs[i].stop_timeout_ms;
    kill_group(s->pid, SIGTERM);
}

static int dependents_quiescent(const AssManager *m, int i)
{
    for (int j = 0; j < m->n; j++) {
        for (int d = 0; d < m->defs[j].ndeps; d++) {
            if (strcmp(m->defs[j].deps[d], m->defs[i].name) == 0 &&
                !quiescent(&m->svc[j]))
                return 0;
        }
    }
    return 1;
}

static void down_step(AssManager *m, int i)
{
    Svc *s = &m->svc[i];

    switch (s->state) {
    case ASS_STARTING:
        if (s->pid <= 0) {
            s->restart_at_ms = 0;
            s->reason[0] = '\0';
            set_state(m, i, ASS_INACTIVE, "start cancelled");
        } else if (dependents_quiescent(m, i)) {
            begin_stop(m, i);
        } else {
            set_reason(s, "stop pending: waiting for dependent services to stop");
        }
        break;
    case ASS_RUNNING:
        if (dependents_quiescent(m, i))
            begin_stop(m, i);
        else
            set_reason(s, "stop pending: waiting for dependent services to stop");
        break;
    case ASS_EXITED:
        if (dependents_quiescent(m, i))
            set_state(m, i, ASS_INACTIVE, "stopped");
        break;
    default:
        break;
    }
}

static void try_spawn(AssManager *m, int i)
{
    Svc *s = &m->svc[i];
    char err[200];
    int permanent = 0;

    if (spawn(m, i, err, sizeof(err), &permanent) == 0) {
        s->reason[0] = '\0';
        EVT(m, i, "process started (pid %d)", (int)s->pid);
        return;
    }
    EVT(m, i, "cannot start: %s", err);
    if (permanent) {
        s->want_up = 0;
        set_reason(s, "%s", err);
        set_state(m, i, ASS_FAILED, "%s", err);
    } else {
        after_run(m, i, 0, 0, err);
    }
}

static void up_step(AssManager *m, int i)
{
    Svc *s = &m->svc[i];
    int waiting = 0;

    if (s->state == ASS_INACTIVE) {
        s->restart_at_ms = 0;
        if (set_state(m, i, ASS_STARTING, "start requested") != 0)
            return;
    }
    if (s->state != ASS_STARTING || s->pid > 0)
        return;
    if (s->restart_at_ms > ass_now_ms())
        return;
    for (int d = 0; d < m->defs[i].ndeps; d++) {
        const Svc *ds = &m->svc[s->dep_idx[d]];
        const char *dn = m->defs[i].deps[d];

        if (ds->state == ASS_RUNNING || ds->state == ASS_EXITED)
            continue;
        if (ds->state == ASS_FAILED ||
            (ds->state == ASS_INACTIVE && !ds->want_up)) {
            s->want_up = 0;
            set_reason(s, "required service '%s' %s", dn,
                       ds->state == ASS_FAILED ? "failed" : "is not running");
            set_state(m, i, ASS_FAILED, "%s", s->reason);
            return;
        }
        set_reason(s, "waiting for required service '%s' (%s)", dn,
                   ass_state_name(ds->state));
        waiting = 1;
    }
    if (!waiting)
        try_spawn(m, i);
}

static void mark_up_one(AssManager *m, int j, int explicit_target)
{
    Svc *s = &m->svc[j];

    if (s->state == ASS_FAILED || (s->state == ASS_EXITED && explicit_target)) {
        s->restarts = 0;
        s->reason[0] = '\0';
        set_state(m, j, ASS_INACTIVE, "reset for a new start");
    }
    s->want_up = 1;
    s->restart_after_stop = 0;
}

/* The service and everything it requires become wanted. Refuses (changing
 * nothing) if anything in the closure cannot be started. */
static int mark_up(AssManager *m, int idx, char *err, size_t errsz)
{
    char mark[ASS_MAX_SERVICES] = { 0 };

    ass_graph_deps_closure(m->defs, m->n, idx, mark);
    for (int j = 0; j < m->n; j++) {
        if (!mark[j])
            continue;
        if (!m->svc[j].valid) {
            ass_seterr(err, errsz, "cannot start %s: %s", m->defs[idx].name,
                       m->svc[j].invalid_msg);
            return -1;
        }
        if (m->svc[j].state == ASS_FAILED && m->svc[j].pid > 0) {
            ass_seterr(err, errsz, "service '%s' still has a live process "
                       "(pid %d) that could not be killed", m->defs[j].name,
                       (int)m->svc[j].pid);
            return -1;
        }
    }
    for (int j = 0; j < m->n; j++)
        if (mark[j])
            mark_up_one(m, j, j == idx);
    return 0;
}

/* Services flagged by restart come back once they are down. Dependencies
 * first (topological order): a dependent that stopped earlier than its
 * dependency must wait until the dependency itself has been brought back, or
 * its mark_up() would re-want the dependency and cancel its pending stop. */
static void apply_restart_flags(AssManager *m)
{
    for (int k = 0; k < m->graph.order_count; k++) {
        int j = m->graph.order[k];
        Svc *s = &m->svc[j];
        int blocked = 0;

        if (!s->restart_after_stop || s->pid > 0 || s->state != ASS_INACTIVE ||
            m->shutting_down)
            continue;
        for (int d = 0; d < m->defs[j].ndeps; d++)
            if (m->svc[s->dep_idx[d]].restart_after_stop)
                blocked = 1;
        if (blocked)
            continue;
        s->restart_after_stop = 0;
        mark_up(m, j, NULL, 0);
    }
}

static void reconcile(AssManager *m)
{
    for (int k = m->graph.order_count - 1; k >= 0; k--) {
        int i = m->graph.order[k];

        if (!m->svc[i].want_up)
            down_step(m, i);
    }
    apply_restart_flags(m);
    for (int k = 0; k < m->graph.order_count; k++) {
        int i = m->graph.order[k];

        if (m->svc[i].want_up)
            up_step(m, i);
    }
}

static void timers(AssManager *m)
{
    long long now = ass_now_ms();

    for (int i = 0; i < m->n; i++) {
        Svc *s = &m->svc[i];
        const AssDef *d = &m->defs[i];

        if (s->state == ASS_STARTING && s->pid > 0) {
            if (d->type == ASS_TYPE_SIMPLE) {
                if (now - s->started_ms >= d->start_grace_ms) {
                    s->reason[0] = '\0';
                    set_state(m, i, ASS_RUNNING, "running (pid %d)", (int)s->pid);
                }
            } else if (!s->timed_out && now - s->started_ms >= d->start_timeout_ms) {
                s->timed_out = 1;
                EVT(m, i, "did not finish within %ld ms; killing it",
                    d->start_timeout_ms);
                kill_group(s->pid, SIGKILL);
            }
        } else if (s->state == ASS_STOPPING && s->pid > 0 && now >= s->deadline_ms) {
            if (!s->kill_sent) {
                EVT(m, i, "did not stop within %ld ms; sending SIGKILL",
                    d->stop_timeout_ms);
                kill_group(s->pid, SIGKILL);
                s->kill_sent = 1;
                s->deadline_ms = now + ASS_KILL_WAIT_MS;
            } else {
                s->want_up = 0;
                set_reason(s, "pid %d did not terminate after SIGKILL",
                           (int)s->pid);
                set_state(m, i, ASS_FAILED, "%s", s->reason);
            }
        }
    }
}

void ass_mgr_tick(AssManager *m)
{
    reap(m);
    for (int i = 0; i < m->n; i++)
        if (m->svc[i].out_fd >= 0)
            drain_output(m, i, 0);
    timers(m);
    reconcile(m);
    if (m->shutting_down && !m->forced &&
        ass_now_ms() >= m->shutdown_deadline_ms)
        ass_mgr_shutdown_force(m);
}

long ass_mgr_next_timeout_ms(const AssManager *m)
{
    long long now = ass_now_ms(), best = -1;

#define CONSIDER(t) do { long long w_ = (t) - now; if (w_ < 0) w_ = 0; \
                         if (best < 0 || w_ < best) best = w_; } while (0)
    for (int i = 0; i < m->n; i++) {
        const Svc *s = &m->svc[i];
        const AssDef *d = &m->defs[i];

        if (s->state == ASS_STARTING && s->pid <= 0 && s->restart_at_ms > 0)
            CONSIDER(s->restart_at_ms);
        else if (s->state == ASS_STARTING && s->pid > 0)
            CONSIDER(s->started_ms + (d->type == ASS_TYPE_SIMPLE
                                      ? d->start_grace_ms : d->start_timeout_ms));
        else if (s->state == ASS_STOPPING && s->pid > 0)
            CONSIDER(s->deadline_ms);
    }
    if (m->shutting_down && !m->forced)
        CONSIDER(m->shutdown_deadline_ms);
#undef CONSIDER
    return (long)best;
}

int ass_mgr_pipe_fds(const AssManager *m, int *fds, int max)
{
    int n = 0;

    for (int i = 0; i < m->n && n < max; i++)
        if (m->svc[i].out_fd >= 0)
            fds[n++] = m->svc[i].out_fd;
    return n;
}

/* --------------------------------------------------------------- operations */

static int lookup(AssManager *m, const char *name, char *err, size_t errsz)
{
    int i = name ? ass_find(m->defs, m->n, name) : -1;

    if (i < 0)
        ass_seterr(err, errsz, "unknown service '%s'", name ? name : "");
    return i;
}

int ass_mgr_start(AssManager *m, const char *name, char *err, size_t errsz)
{
    int i = lookup(m, name, err, errsz);
    Svc *s;

    if (i < 0)
        return -1;
    s = &m->svc[i];
    if (m->shutting_down) {
        ass_seterr(err, errsz, "manager is shutting down");
        return -1;
    }
    if (!s->valid) {
        ass_seterr(err, errsz, "cannot start %s: %s", name, s->invalid_msg);
        return -1;
    }
    if (s->want_up && (s->state == ASS_STARTING || s->state == ASS_RUNNING)) {
        ass_seterr(err, errsz, "%s is already %s", name, ass_state_name(s->state));
        return -1;
    }
    if (s->state == ASS_EXITED) {
        ass_seterr(err, errsz, "%s already completed (restart runs it again)",
                   name);
        return -1;
    }
    if (mark_up(m, i, err, errsz) != 0)
        return -1;
    EVT(m, i, "start requested");
    ass_mgr_tick(m);
    return 0;
}

static void mark_down_set(AssManager *m, const char *mark)
{
    for (int j = 0; j < m->n; j++) {
        if (mark[j]) {
            m->svc[j].want_up = 0;
            m->svc[j].restart_after_stop = 0;
        }
    }
}

int ass_mgr_stop(AssManager *m, const char *name, char *err, size_t errsz)
{
    int i = lookup(m, name, err, errsz);
    char mark[ASS_MAX_SERVICES] = { 0 };
    Svc *s;

    if (i < 0)
        return -1;
    s = &m->svc[i];
    if (s->state == ASS_STOPPING) {
        s->want_up = 0;                    /* cancels a queued start */
        return 0;
    }
    if (!s->want_up && s->state != ASS_RUNNING && s->state != ASS_EXITED &&
        !(s->state == ASS_STARTING)) {
        ass_seterr(err, errsz, "%s is not running (%s)", name,
                   ass_state_name(s->state));
        return -1;
    }
    ass_graph_dependents_closure(m->defs, m->n, i, mark);
    mark_down_set(m, mark);
    EVT(m, i, "stop requested");
    ass_mgr_tick(m);
    return 0;
}

int ass_mgr_restart(AssManager *m, const char *name, char *err, size_t errsz)
{
    int i = lookup(m, name, err, errsz);
    char mark[ASS_MAX_SERVICES] = { 0 }, was[ASS_MAX_SERVICES] = { 0 };
    Svc *s;

    if (i < 0)
        return -1;
    s = &m->svc[i];
    if (m->shutting_down) {
        ass_seterr(err, errsz, "manager is shutting down");
        return -1;
    }
    if (!s->valid) {
        ass_seterr(err, errsz, "cannot restart %s: %s", name, s->invalid_msg);
        return -1;
    }
    if (s->state == ASS_FAILED && s->pid > 0) {
        ass_seterr(err, errsz, "%s still has a live process (pid %d)", name,
                   (int)s->pid);
        return -1;
    }
    ass_graph_dependents_closure(m->defs, m->n, i, mark);
    for (int j = 0; j < m->n; j++)
        if (mark[j])
            was[j] = m->svc[j].want_up || m->svc[j].state == ASS_STARTING ||
                     m->svc[j].state == ASS_RUNNING ||
                     m->svc[j].state == ASS_STOPPING;
    was[i] = 1;
    if (s->state == ASS_FAILED) {
        s->restarts = 0;
        s->reason[0] = '\0';
        set_state(m, i, ASS_INACTIVE, "reset for restart");
    }
    mark_down_set(m, mark);
    for (int j = 0; j < m->n; j++)
        if (mark[j] && was[j])
            m->svc[j].restart_after_stop = 1;
    EVT(m, i, "restart requested");
    ass_mgr_tick(m);
    return 0;
}

static int set_enabled(AssManager *m, const char *name, int on, char *err,
                       size_t errsz)
{
    int i = lookup(m, name, err, errsz);
    char path[PATH_MAX + 300];
    const char *txt = on ? "enabled\n" : "disabled\n";

    if (i < 0)
        return -1;
    snprintf(path, sizeof(path), "%s/%s.state", m->state_dir, name);
    if (on == m->defs[i].enabled) {          /* back to the default: drop override */
        if (unlink(path) != 0 && errno != ENOENT) {
            ass_seterr(err, errsz, "cannot update %s: %s", path, strerror(errno));
            return -1;
        }
        m->svc[i].override = -1;
    } else {
        if (ass_write_file_atomic(path, txt, strlen(txt), 0644) != 0) {
            ass_seterr(err, errsz, "cannot record state in %s: %s", path,
                       strerror(errno));
            return -1;                       /* in-memory state unchanged */
        }
        m->svc[i].override = on;
    }
    m->svc[i].enabled = on;
    EVT(m, i, "%s for boot", on ? "enabled" : "disabled");
    return 0;
}

int ass_mgr_enable(AssManager *m, const char *name, char *err, size_t errsz)
{
    return set_enabled(m, name, 1, err, errsz);
}

int ass_mgr_disable(AssManager *m, const char *name, char *err, size_t errsz)
{
    return set_enabled(m, name, 0, err, errsz);
}

int ass_mgr_start_enabled(AssManager *m)
{
    int started = 0;

    for (int i = 0; i < m->n; i++) {
        Svc *s = &m->svc[i];
        char err[200];

        if (!s->enabled || s->want_up)
            continue;
        if (m->cfg.target != ASS_TARGET_ANY &&
            m->cfg.target < m->defs[i].wanted_by) {
            EVT(m, i, "not scheduled: wanted by %s, boot target is %s",
                ass_target_name(m->defs[i].wanted_by),
                ass_target_name(m->cfg.target));
            continue;
        }
        if (!s->valid) {
            EVT(m, i, "enabled but not started: %s", s->invalid_msg);
            continue;
        }
        if (mark_up(m, i, err, sizeof(err)) == 0)
            started++;
        else
            EVT(m, i, "%s", err);
    }
    ass_mgr_tick(m);
    return started;
}

int ass_mgr_target(const AssManager *m)
{
    return m->cfg.target;
}

void ass_mgr_health(const AssManager *m, AssHealth *h)
{
    size_t used = 0;

    memset(h, 0, sizeof(*h));
    h->target = m->cfg.target;
    h->total = m->n;
    for (int i = 0; i < m->n; i++) {
        const Svc *s = &m->svc[i];
        int in_target = m->cfg.target == ASS_TARGET_ANY ||
                        m->cfg.target >= m->defs[i].wanted_by;
        int bad = 0;

        if (!s->valid) {
            h->unusable++;
            bad = s->enabled && in_target;
        } else {
            switch (s->state) {
            case ASS_RUNNING:  h->running++; break;
            case ASS_EXITED:   h->exited++; break;
            case ASS_INACTIVE: h->inactive++; break;
            case ASS_STOPPING: h->stopping++; break;
            case ASS_FAILED:   h->failed++; bad = s->enabled && in_target; break;
            case ASS_STARTING:
                if (s->pid <= 0)
                    h->pending++;
                else
                    h->running++;
                break;
            }
        }
        if (bad) {
            int n = snprintf(h->failed_names + used, sizeof(h->failed_names) - used,
                             "%s%s", used ? "," : "", m->defs[i].name);

            if (n > 0 && (size_t)n < sizeof(h->failed_names) - used)
                used += (size_t)n;
            h->state = ASS_HEALTH_DEGRADED;
        }
    }
}

/* ---------------------------------------------------------------- queries */

int ass_mgr_status(const AssManager *m, int idx, AssStatus *out)
{
    const Svc *s;
    const AssDef *d;
    long long now = ass_now_ms();

    if (idx < 0 || idx >= m->n)
        return -1;
    s = &m->svc[idx];
    d = &m->defs[idx];
    memset(out, 0, sizeof(*out));
    snprintf(out->name, sizeof(out->name), "%s", d->name);
    snprintf(out->description, sizeof(out->description), "%s", d->description);
    out->state = s->state;
    out->pid = s->pid > 0 ? s->pid : 0;
    out->valid = s->valid;
    out->enabled = s->enabled;
    out->enabled_overridden = s->override >= 0;
    out->restarts = s->restarts;
    out->max_restarts = d->max_restarts;
    out->state_age_ms = now - s->since_ms;
    out->uptime_ms = s->pid > 0 ? now - s->started_ms : 0;
    out->last_exit_code = s->last_code;
    out->last_signal = s->last_sig;
    out->ndeps = d->ndeps;
    for (int k = 0; k < d->ndeps; k++)
        snprintf(out->deps[k], sizeof(out->deps[k]), "%s", d->deps[k]);
    snprintf(out->reason, sizeof(out->reason), "%s", s->reason);
    out->wanted_by = d->wanted_by;
    return 0;
}

size_t ass_mgr_recent_output(const AssManager *m, int idx, int n, char *buf,
                             size_t sz)
{
    if (idx < 0 || idx >= m->n) {
        if (sz)
            buf[0] = '\0';
        return 0;
    }
    return ass_out_recent(&m->svc[idx].out, n, buf, sz);
}

size_t ass_mgr_recent_events(const AssManager *m, int n, char *buf, size_t sz)
{
    return ass_log_recent_events(m->log, n, buf, sz);
}

size_t ass_mgr_load_issues(const AssManager *m, char *buf, size_t sz)
{
    return (size_t)snprintf(buf, sz, "%s", m->issues);
}

/* --------------------------------------------------------------- shutdown */

void ass_mgr_shutdown_begin(AssManager *m)
{
    if (m->shutting_down)
        return;
    m->shutting_down = 1;
    m->shutdown_deadline_ms = ass_now_ms() + m->cfg.shutdown_ms;
    ass_log_event(m->log, NULL, "shutdown: stopping services in reverse "
                  "dependency order (budget %ld ms)", m->cfg.shutdown_ms);
    for (int i = 0; i < m->n; i++) {
        m->svc[i].want_up = 0;
        m->svc[i].restart_after_stop = 0;
    }
    ass_mgr_tick(m);
}

int ass_mgr_shutdown_done(const AssManager *m)
{
    for (int i = 0; i < m->n; i++)
        if (m->svc[i].pid > 0 || m->svc[i].state == ASS_STARTING ||
            m->svc[i].state == ASS_RUNNING || m->svc[i].state == ASS_STOPPING)
            return 0;
    return 1;
}

void ass_mgr_shutdown_force(AssManager *m)
{
    long long now = ass_now_ms();

    m->forced = 1;
    for (int i = 0; i < m->n; i++) {
        Svc *s = &m->svc[i];

        if (s->pid <= 0)
            continue;
        EVT(m, i, "forced shutdown: SIGKILL to pid %d", (int)s->pid);
        s->want_up = 0;
        if (s->state != ASS_STOPPING && s->state != ASS_FAILED)
            set_state(m, i, ASS_STOPPING, "forced");
        s->kill_sent = 1;
        s->deadline_ms = now + ASS_KILL_WAIT_MS;
        kill_group(s->pid, SIGKILL);
    }
}

int ass_mgr_shutdown_run(AssManager *m)
{
    long long hard;

    ass_mgr_shutdown_begin(m);
    hard = m->shutdown_deadline_ms + ASS_KILL_WAIT_MS + 500;
    while (!ass_mgr_shutdown_done(m)) {
        struct timespec ts = { 0, 5 * 1000000L };

        if (ass_now_ms() >= hard)
            break;
        nanosleep(&ts, NULL);
        ass_mgr_tick(m);
    }
    ass_log_event(m->log, NULL, "shutdown %s",
                  ass_mgr_shutdown_done(m) ? "complete"
                                           : "incomplete: a process could not be killed");
    return ass_mgr_shutdown_done(m) ? 0 : -1;
}
