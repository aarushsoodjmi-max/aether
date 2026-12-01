/*
 * Aether System Services (ASS) v0.1 - public interface.
 *
 * ASS is Aether's native service manager. It is a separate subsystem from
 * Aether Init (early boot): init starts `aether-svcd` like any other service
 * and ASS owns the lifecycle of everything declared in its own service
 * directory. Nothing in here depends on PID 1, on init.c or on the desktop.
 *
 * Layout (all in src/svc/):
 *   ass_def.c    service definition parsing + validation + directory loading
 *   ass_graph.c  dependency resolution, cycle detection, closures
 *   ass_log.c    per-service output capture, lifecycle event log, rotation
 *   ass_mgr.c    the manager: state machine, processes, restart policy
 *   ass_ctl.c    text control protocol (transport-independent + UNIX socket)
 *   ass_util.c   small helpers
 *   aether-svcd.c  daemon,  assctl.c  command line client
 *
 * Specification: docs/aether-system-services.md.
 */
#ifndef AETHER_ASS_H
#define AETHER_ASS_H

#include <limits.h>
#include <stddef.h>
#include <sys/types.h>

/* ------------------------------------------------------------------ limits */
#define ASS_NAME_MAX        63
#define ASS_DESC_MAX        120
#define ASS_PATH_MAX        255
#define ASS_ARG_COUNT       16
#define ASS_ARG_LEN         255
#define ASS_ENV_COUNT       16
#define ASS_ENV_LEN         255          /* "KEY=VALUE" */
#define ASS_DEPS_MAX        8
#define ASS_ID_MAX          32           /* USER / GROUP */
#define ASS_MAX_SERVICES    128
#define ASS_FILE_MAX        16384        /* largest accepted definition file */

/* ------------------------------------------------- service definition (A) */

typedef enum { ASS_TYPE_SIMPLE = 0, ASS_TYPE_ONESHOT } AssType;
typedef enum { ASS_RESTART_NEVER = 0, ASS_RESTART_ON_FAILURE, ASS_RESTART_ALWAYS } AssRestart;

typedef struct {
    char name[ASS_NAME_MAX + 1];
    char description[ASS_DESC_MAX + 1];
    char exec[ASS_PATH_MAX + 1];
    int  argc;
    char args[ASS_ARG_COUNT][ASS_ARG_LEN + 1];
    int  envc;
    char env[ASS_ENV_COUNT][ASS_ENV_LEN + 1];
    char workdir[ASS_PATH_MAX + 1];
    char user[ASS_ID_MAX + 1];           /* "" = the manager's own user */
    char group[ASS_ID_MAX + 1];
    AssType    type;
    int        enabled;                  /* default start-at-boot state */
    int        ndeps;
    char       deps[ASS_DEPS_MAX][ASS_NAME_MAX + 1];
    AssRestart restart;
    int        max_restarts;             /* restarts allowed per budget */
    long       restart_delay_ms;         /* base delay; doubles per restart */
    long       stable_ms;                /* uptime after which the budget resets */
    long       stop_timeout_ms;          /* SIGTERM -> SIGKILL */
    long       start_grace_ms;           /* simple: Starting -> Running after this */
    long       start_timeout_ms;         /* oneshot: maximum run time */
    int        wanted_by;                /* AssTarget: first boot target that starts it */
} AssDef;

/* ------------------------------------------------------------ boot targets
 * Init selects the boot target (docs/boot-lifecycle.md) and tells ASS through
 * /run/aether/boot-target. A target is a level: a service is scheduled at boot
 * when it is enabled and its WANTED_BY level <= the boot target level.
 * ASS_TARGET_ANY (0) means "no target given": everything enabled starts. */
typedef enum {
    ASS_TARGET_ANY = 0,
    ASS_TARGET_RESCUE,        /* nothing is scheduled at boot */
    ASS_TARGET_MULTI_USER,    /* WANTED_BY=multi-user (the default) */
    ASS_TARGET_GRAPHICAL      /* WANTED_BY=graphical + multi-user */
} AssTarget;

/* "rescue" | "multi-user" | "graphical" -> AssTarget, or -1. */
int         ass_target_parse(const char *name);
const char *ass_target_name(int target);

/* Parse and validate one definition from text. `origin` is used in messages.
 * 0 on success; -1 on failure with "origin:line: message" in err. *out is
 * fully written on success and zeroed on failure. */
int ass_def_parse(const char *text, size_t len, const char *origin,
                  AssDef *out, char *err, size_t errsz);

/* Cross-field validation (also run by ass_def_parse). */
int ass_def_validate(const AssDef *def, char *err, size_t errsz);

/* Read `path` (regular file, <= ASS_FILE_MAX, not group/other writable, owned
 * by root or the caller) and parse it. The file name must be NAME.service. */
int ass_def_load_file(const char *path, AssDef *out, char *err, size_t errsz);

/* Does def->exec exist, is it a regular file and executable? (A run-time
 * property, deliberately not part of ass_def_validate.) */
int ass_def_check_exec(const AssDef *def, char *err, size_t errsz);

typedef void (*AssIssueFn)(void *ctx, const char *file, const char *message);

/* Load every NAME.service in dir into defs[] (capacity max), sorted by name.
 * Invalid files are reported through `report` and skipped. Returns the number
 * of definitions loaded, or -1 if the directory cannot be read. *rejected
 * (optional) receives the number of skipped files. */
int ass_load_dir(const char *dir, AssDef *defs, int max, AssIssueFn report,
                 void *ctx, int *rejected);

int ass_valid_name(const char *name);

/* ------------------------------------------------ dependency management (C) */

typedef enum {
    ASS_NODE_OK = 0,
    ASS_NODE_MISSING_DEP,     /* requires a service that is not defined */
    ASS_NODE_CYCLE,           /* part of a dependency cycle */
    ASS_NODE_BAD_DEP          /* requires a service that is itself unusable */
} AssNodeStatus;

typedef struct {
    int           count;
    int           order_count;                    /* usable nodes */
    int           order[ASS_MAX_SERVICES];        /* dependencies first */
    AssNodeStatus status[ASS_MAX_SERVICES];
    char          message[ASS_MAX_SERVICES][160];
} AssGraph;

/* Resolve dependencies. Unusable services (missing dependency, cycle member,
 * or depending on one) are flagged individually; all the others are still
 * ordered. Returns the number of unusable services (0 = fully valid).
 * Deterministic: independent services keep their input (name) order. */
int ass_graph_build(const AssDef *defs, int n, AssGraph *g);

int ass_find(const AssDef *defs, int n, const char *name);

/* Mark idx and everything it transitively requires / everything that
 * transitively requires it. mark[] (n entries) is only ever set, never
 * cleared. Missing dependencies are ignored. */
void ass_graph_deps_closure(const AssDef *defs, int n, int idx, char *mark);
void ass_graph_dependents_closure(const AssDef *defs, int n, int idx, char *mark);

/* --------------------------------------------------------- state machine (B) */

typedef enum {
    ASS_INACTIVE = 0,   /* not running, not wanted */
    ASS_STARTING,       /* wanted: waiting for dependencies / restart delay,
                           or process spawned but not yet confirmed running */
    ASS_RUNNING,        /* long-running process up (simple) */
    ASS_STOPPING,       /* SIGTERM sent, waiting for exit */
    ASS_FAILED,         /* failed; see the reason. Needs an explicit start. */
    ASS_EXITED          /* oneshot ran to completion successfully */
} AssState;

const char *ass_state_name(AssState s);
/* The complete transition table; every state change in the manager goes
 * through it, anything else is refused and logged. */
int ass_state_transition_allowed(AssState from, AssState to);

/* ------------------------------------------------------- restart policy (D) */

typedef enum { ASS_RESTART_DECISION_NO = 0, ASS_RESTART_DECISION_YES,
               ASS_RESTART_DECISION_LIMIT } AssRestartDecision;

/* Decide what happens after a process that was not asked to stop has exited.
 * The budget *count is reset first when the run lasted at least stable_ms.
 * YES increments *count. LIMIT = the policy wanted a restart but the budget
 * is used up. Pure function. */
AssRestartDecision ass_restart_decide(AssRestart policy, int exit_ok, int *count,
                                      int max, long long uptime_ms,
                                      long long stable_ms);
/* Delay before restart number `count` (1-based): base, 2*base, 4*base, ...
 * capped at ASS_RESTART_DELAY_CAP_MS. */
#define ASS_RESTART_DELAY_CAP_MS 30000
long ass_restart_delay_ms(long base_ms, int count);

/* ------------------------------------------------------ logging (E), ass_log.c */

#define ASS_RING_LINES   32
#define ASS_RING_LEN     256
#define ASS_EVENT_LINES  64
#define ASS_EVENT_LEN    256
#define ASS_PARTIAL_MAX  4096

typedef struct AssLog AssLog;

/* dir is created (0750). Event lines are also written to mirror_fd when >= 0
 * (the daemon passes stderr so init's log sees them). max_bytes: a log file
 * larger than this is rotated to NAME.log.1 (one generation). */
AssLog *ass_log_open(const char *dir, int mirror_fd, size_t max_bytes);
void    ass_log_close(AssLog *log);
void    ass_log_event(AssLog *log, const char *svc, const char *fmt, ...)
            __attribute__((format(printf, 3, 4)));
/* Last n events, oldest first, one per line. Returns bytes written. */
size_t  ass_log_recent_events(const AssLog *log, int n, char *buf, size_t sz);

typedef struct {
    int    fd;                                /* log file or -1 */
    char   path[PATH_MAX + 80];
    size_t size;
    char   partial[ASS_PARTIAL_MAX];
    size_t plen;
    char   ring[ASS_RING_LINES][ASS_RING_LEN];
    int    ring_next, ring_n;
} AssOut;

void   ass_out_init(AssOut *o);
int    ass_out_open(AssLog *log, AssOut *o, const char *name);
void   ass_out_feed(AssLog *log, AssOut *o, const char *data, size_t n);
void   ass_out_flush(AssLog *log, AssOut *o);        /* emit a partial last line */
void   ass_out_close(AssOut *o);
size_t ass_out_recent(const AssOut *o, int n, char *buf, size_t sz);

/* ------------------------------------------------------------- manager (B-F) */

typedef struct {
    const char *defs_dir;       /* NAME.service definitions (read-only config) */
    const char *state_dir;      /* enable/disable overrides (persistent) */
    const char *run_dir;        /* pid files, lock, control socket (volatile) */
    const char *log_dir;        /* service output + manager event log */
    int         log_mirror_fd;  /* -1: none */
    int         reap_all;       /* daemon: also reap re-parented strays */
    long        shutdown_ms;    /* total budget for an orderly shutdown */
    size_t      log_max_bytes;  /* 0 = default 256 KiB */
    int         target;         /* AssTarget; 0 = ASS_TARGET_ANY (start every enabled service) */
} AssConfig;

#define ASS_SHUTDOWN_DEFAULT_MS 4000
#define AETHER_RUN_TARGET_FILE  "/run/aether/boot-target"   /* written by init */
#define ASS_KILL_WAIT_MS        2000   /* after SIGKILL before giving up */

typedef struct AssManager AssManager;

/* Create the manager: take the instance lock, create directories, load and
 * validate definitions and the dependency graph, read enable overrides, reap
 * orphans of a previous manager. Nothing is started. NULL + err on failure. */
AssManager *ass_mgr_new(const AssConfig *cfg, char *err, size_t errsz);
void        ass_mgr_free(AssManager *m);   /* does not stop services; see shutdown */

int ass_mgr_count(const AssManager *m);
int ass_mgr_find(const AssManager *m, const char *name);

/* Operations. 0 = accepted, -1 = refused (err says why; no state changed).
 * start/stop/restart are asynchronous: they declare the wanted state, and
 * ass_mgr_tick() performs it. */
int ass_mgr_start(AssManager *m, const char *name, char *err, size_t errsz);
int ass_mgr_stop(AssManager *m, const char *name, char *err, size_t errsz);
int ass_mgr_restart(AssManager *m, const char *name, char *err, size_t errsz);
int ass_mgr_enable(AssManager *m, const char *name, char *err, size_t errsz);
int ass_mgr_disable(AssManager *m, const char *name, char *err, size_t errsz);
/* Boot: schedule every enabled, valid service. Returns how many. */
int ass_mgr_start_enabled(AssManager *m);

/* Drive the manager: reap exits, drain output, run timers, reconcile wanted
 * and actual state. Cheap and idempotent; call after every wake-up. */
void ass_mgr_tick(AssManager *m);
/* ms until the next timer (-1: none pending). */
long ass_mgr_next_timeout_ms(const AssManager *m);
/* Output pipes to poll for POLLIN. Returns the number written (<= max). */
int  ass_mgr_pipe_fds(const AssManager *m, int *fds, int max);

typedef struct {
    char     name[ASS_NAME_MAX + 1];
    char     description[ASS_DESC_MAX + 1];
    AssState state;
    pid_t    pid;                 /* 0 when no process */
    int      valid;               /* 0: dependency problem, cannot start */
    int      enabled;
    int      enabled_overridden;
    int      restarts, max_restarts;
    long long state_age_ms;       /* time in the current state */
    long long uptime_ms;          /* process uptime, 0 when none */
    int      last_exit_code;      /* -1 unknown/none */
    int      last_signal;         /* 0 none */
    int      ndeps;
    char     deps[ASS_DEPS_MAX][ASS_NAME_MAX + 1];
    char     reason[200];         /* diagnostic: why failed / what it waits for */
    int      wanted_by;           /* AssTarget */
} AssStatus;

/* Overall health of the services that matter for the boot target. */
typedef enum { ASS_HEALTH_OK = 0, ASS_HEALTH_DEGRADED } AssHealthState;
typedef struct {
    AssHealthState state;
    int target;                   /* AssTarget the manager was started with */
    int total, running, exited, inactive, pending, stopping, failed, unusable;
    char failed_names[512];       /* comma-separated: failed + unusable services */
} AssHealth;
/* ok = no enabled service is failed or unusable. A disabled or off-target
 * service that failed is not counted: nobody asked for it. */
void ass_mgr_health(const AssManager *m, AssHealth *out);
int  ass_mgr_target(const AssManager *m);

int    ass_mgr_status(const AssManager *m, int idx, AssStatus *out);
size_t ass_mgr_recent_output(const AssManager *m, int idx, int n, char *buf, size_t sz);
size_t ass_mgr_recent_events(const AssManager *m, int n, char *buf, size_t sz);
/* Definition loading problems recorded at startup (file: message lines). */
size_t ass_mgr_load_issues(const AssManager *m, char *buf, size_t sz);

/* Shutdown (F). begin: nothing new starts, everything is asked to stop in
 * reverse dependency order. done: nothing left running. force: SIGKILL every
 * remaining process group. run: begin + tick until done or the budget
 * (cfg.shutdown_ms) expires, then force; returns 0 if every service stopped,
 * -1 if some process could not be killed. A second ass_mgr_shutdown_force()
 * call is how an interrupted (second-signal) shutdown is escalated. */
void ass_mgr_shutdown_begin(AssManager *m);
int  ass_mgr_shutdown_done(const AssManager *m);
void ass_mgr_shutdown_force(AssManager *m);
int  ass_mgr_shutdown_run(AssManager *m);

/* ------------------------------------------------- control protocol, ass_ctl.c */

#define ASS_REPLY_MAX 16384

/* Execute one request line ("start NAME", "list", ...) and write the reply
 * text. Returns 0 if the reply is a success, -1 if it starts with "error:". */
int  ass_ctl_execute(AssManager *m, const char *request, char *reply, size_t sz);
/* Create the 0600 UNIX socket. Returns the listening fd or -1 (err filled). */
int  ass_ctl_listen(const char *path, char *err, size_t errsz);
/* Accept and serve one client on a ready listening socket. Never blocks for
 * long: a stalled client times out. Peers other than the manager's user and
 * root are refused (SO_PEERCRED). */
void ass_ctl_serve(AssManager *m, int listen_fd);

/* --------------------------------------------------------------- util, ass_util.c */

long long ass_now_ms(void);                       /* CLOCK_MONOTONIC */
int  ass_mkdir_p(const char *path, mode_t mode);
/* Write data to path atomically (temp file + rename + fsync). */
int  ass_write_file_atomic(const char *path, const char *data, size_t len, mode_t mode);
/* Field 22 of /proc/PID/stat, 0 if unavailable. Together with the pid it
 * identifies a process across pid reuse. */
unsigned long long ass_proc_starttime(pid_t pid);
/* Resolve USER/GROUP (numeric or from /etc/passwd, /etc/group). */
int  ass_resolve_ids(const char *user, const char *group, uid_t *uid, gid_t *gid,
                     char *err, size_t errsz);
const char *ass_signal_name(int sig);
/* snprintf into err if non-NULL. */
void ass_seterr(char *err, size_t errsz, const char *fmt, ...)
         __attribute__((format(printf, 3, 4)));

#endif
