/* users - user, group and session management. See users.h and docs/users-sessions.md. */
#define _GNU_SOURCE
#include "users.h"
#include "../ipc/aperm.h"
#include "../auth/auth.h"

#include <sodium.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#define FILE_MAX (1024 * 1024)
#define LINE_MAX_LEN 2000

#define KILL_PENDING_MAX 16
struct Users {
    char   root[256];
    time_t last_prune;
    UsersHooks hooks;
    long spare_pid;                               /* a pid the leftover-process sweep must not signal (the caller of session-terminate) */
    struct { unsigned uid; long pid; unsigned long long lstart; time_t deadline; } kill_pending[KILL_PENDING_MAX];
    int    nkill;
};

typedef struct { char **v; int n; } Lines;

/* ------------------------------------------------------------------ helpers */

/* root + rel into buf; an over-long result becomes "" (every later open/stat then fails safely). */
static void P(char *buf, size_t sz, const Users *u, const char *rel)
{
    size_t a = strlen(u->root), b = strlen(rel);

    if (a + b + 1 > sz) {
        buf[0] = '\0';
        return;
    }
    memcpy(buf, u->root, a);
    memcpy(buf + a, rel, b + 1);
}

static int rl_ok(const AipcReply *r) { return !r->overflow; }

static int field_ok(const char *s, size_t max)
{
    size_t n = s ? strlen(s) : 0;

    if (n > max)
        return 0;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] < 0x20 || s[i] == 0x7f || s[i] == ':')
            return 0;
    return 1;
}

static int parse_uint(const char *s, unsigned *out)
{
    char *end;
    unsigned long v;

    if (!s || !*s || strlen(s) > 10 || *s < '0' || *s > '9')
        return -1;
    errno = 0;
    v = strtoul(s, &end, 10);
    if (errno || *end || v > 4294967294UL)
        return -1;
    *out = (unsigned)v;
    return 0;
}

static void lines_free(Lines *L)
{
    for (int i = 0; i < L->n; i++)
        free(L->v[i]);
    free(L->v);
    L->v = NULL;
    L->n = 0;
}

static int lines_add(Lines *L, const char *line)
{
    char **nv = realloc(L->v, sizeof(char *) * (size_t)(L->n + 1));

    if (!nv)
        return -1;
    L->v = nv;
    L->v[L->n] = strdup(line);
    if (!L->v[L->n])
        return -1;
    L->n++;
    return 0;
}

static void lines_del(Lines *L, int idx)
{
    free(L->v[idx]);
    memmove(&L->v[idx], &L->v[idx + 1], sizeof(char *) * (size_t)(L->n - idx - 1));
    L->n--;
}

/* Load a text file as lines. A missing file is an empty list when optional. */
static int lines_load(const char *path, Lines *L, int optional, char *err, size_t errsz)
{
    char *txt, *save = NULL, *ln;
    size_t len;

    memset(L, 0, sizeof(*L));
    txt = aperm_read_file(path, FILE_MAX, &len, err, errsz);
    if (!txt) {
        if (optional && access(path, F_OK) != 0)
            return 0;
        return -1;
    }
    if (strlen(txt) != len) {
        snprintf(err, errsz, "%s contains a NUL byte", path);
        free(txt);
        return -1;
    }
    for (ln = strtok_r(txt, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        if (strlen(ln) > LINE_MAX_LEN) {
            snprintf(err, errsz, "%s: line too long", path);
            free(txt);
            lines_free(L);
            return -1;
        }
        if (lines_add(L, ln) < 0) {
            snprintf(err, errsz, "out of memory");
            free(txt);
            lines_free(L);
            return -1;
        }
    }
    free(txt);
    return 0;
}

static int lines_save(const char *path, const Lines *L, mode_t mode, char *err, size_t errsz)
{
    size_t total = 1;
    char *buf, *w;
    int rc;

    for (int i = 0; i < L->n; i++)
        total += strlen(L->v[i]) + 1;
    buf = malloc(total);
    if (!buf) {
        snprintf(err, errsz, "out of memory");
        return -1;
    }
    w = buf;
    for (int i = 0; i < L->n; i++)
        w += sprintf(w, "%s\n", L->v[i]);
    rc = aperm_write_file_atomic(path, buf, (size_t)(w - buf), mode, (uid_t)-1, (gid_t)-1, err, errsz);
    free(buf);
    return rc;
}

/* Index of the line whose first field equals name; comment and blank lines never match. */
static int lines_find(const Lines *L, const char *name)
{
    size_t nl = strlen(name);

    for (int i = 0; i < L->n; i++)
        if (L->v[i][0] != '#' && strncmp(L->v[i], name, nl) == 0 && L->v[i][nl] == ':')
            return i;
    return -1;
}

/* --------------------------------------------------------------- the parsers */

static int split(const char *line, char *buf, size_t bsz, char **f, int want)
{
    int n = 0;
    char *p;

    if (strlen(line) >= bsz)
        return -1;
    strcpy(buf, line);
    p = buf;
    f[n++] = p;
    while (n < want + 1 && (p = strchr(p, ':')) != NULL) {
        *p++ = '\0';
        f[n++] = p;
    }
    return n;
}

int users_parse_passwd_line(const char *line, UserEnt *out)
{
    char buf[2100], *f[9];
    unsigned uid, gid;

    if (!line || line[0] == '#' || split(line, buf, sizeof(buf), f, 7) != 7 || strchr(f[6], ':'))
        return -1;
    if (!*f[0] || strlen(f[0]) > 32 || parse_uint(f[2], &uid) < 0 || parse_uint(f[3], &gid) < 0 ||
        strlen(f[4]) > 80 || strlen(f[5]) > 255 || strlen(f[6]) > 255)
        return -1;
    memset(out, 0, sizeof(*out));
    snprintf(out->name, sizeof(out->name), "%s", f[0]);
    out->uid = uid;
    out->gid = gid;
    snprintf(out->gecos, sizeof(out->gecos), "%s", f[4]);
    snprintf(out->home, sizeof(out->home), "%s", f[5]);
    snprintf(out->shell, sizeof(out->shell), "%s", f[6]);
    return 0;
}

int users_parse_group_line(const char *line, GroupEnt *out)
{
    char buf[2100], *f[6];
    unsigned gid;

    if (!line || line[0] == '#' || split(line, buf, sizeof(buf), f, 4) != 4 || strchr(f[3], ':'))
        return -1;
    if (!*f[0] || strlen(f[0]) > 32 || parse_uint(f[2], &gid) < 0 || strlen(f[3]) > 1023)
        return -1;
    memset(out, 0, sizeof(*out));
    snprintf(out->name, sizeof(out->name), "%s", f[0]);
    out->gid = gid;
    snprintf(out->members, sizeof(out->members), "%s", f[3]);
    return 0;
}

static int member_has(const char *members, const char *user)
{
    size_t ul = strlen(user);

    for (const char *p = members; *p;) {
        size_t n = strcspn(p, ",");

        if (n == ul && strncmp(p, user, ul) == 0)
            return 1;
        p += n + (p[n] == ',' ? 1 : 0);
    }
    return 0;
}

/* members minus user (comma list). */
static void member_remove(char *members, const char *user)
{
    char out[1100] = "";
    size_t ul = strlen(user);

    for (const char *p = members; *p;) {
        size_t n = strcspn(p, ",");

        if (!(n == ul && strncmp(p, user, ul) == 0) && n > 0) {
            if (out[0])
                strcat(out, ",");
            strncat(out, p, n);
        }
        p += n + (p[n] == ',' ? 1 : 0);
    }
    strcpy(members, out);
}

/* ----------------------------------------------------------------- db access */

typedef struct { Lines pw, gr, sh; } Db;

static void db_free(Db *d) { lines_free(&d->pw); lines_free(&d->gr); lines_free(&d->sh); }

static int db_load(const Users *u, Db *d, char *err, size_t errsz)
{
    char p[300];

    memset(d, 0, sizeof(*d));
    P(p, sizeof(p), u, "/etc/passwd");
    if (lines_load(p, &d->pw, 0, err, errsz) < 0)
        return -1;
    P(p, sizeof(p), u, "/etc/group");
    if (lines_load(p, &d->gr, 1, err, errsz) < 0) { db_free(d); return -1; }
    P(p, sizeof(p), u, "/etc/shadow");
    if (lines_load(p, &d->sh, 1, err, errsz) < 0) { db_free(d); return -1; }
    return 0;
}

static int lock_db(const Users *u, char *err, size_t errsz)
{
    char p[300];
    int fd;

    P(p, sizeof(p), u, "/etc/.aether-users.lock");
    fd = open(p, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0 || flock(fd, LOCK_EX) < 0) {
        snprintf(err, errsz, "cannot lock the user database: %s", strerror(errno));
        if (fd >= 0)
            close(fd);
        return -1;
    }
    return fd;
}

static int user_by_name(const Db *d, const char *name, UserEnt *out)
{
    int i = lines_find(&d->pw, name);

    return i >= 0 && users_parse_passwd_line(d->pw.v[i], out) == 0 ? 0 : -1;
}

static int shadow_state(const Db *d, const char *name, char *out, size_t sz)
{
    int i = lines_find(&d->sh, name);
    const char *h;

    if (i < 0) {
        snprintf(out, sz, "no-shadow-entry");
        return 0;
    }
    h = d->sh.v[i] + strlen(name) + 1;
    if ((h[0] == '!' && (h[1] == ':' || h[1] == '\0')) || h[0] == '*')
        snprintf(out, sz, "locked");
    else if (h[0] == '!')
        snprintf(out, sz, "locked-by-admin");
    else if (h[0] == ':' || h[0] == '\0')
        snprintf(out, sz, "empty-password");
    else if (strncmp(h, "$argon2id$", 10) == 0)
        snprintf(out, sz, "password-set");
    else
        snprintf(out, sz, "password-set(external)");
    return 0;
}

static int id_in_use(const Db *d, unsigned id)
{
    UserEnt ue;
    GroupEnt ge;

    for (int i = 0; i < d->pw.n; i++)
        if (users_parse_passwd_line(d->pw.v[i], &ue) == 0 && (ue.uid == id || ue.gid == id))
            return 1;
    for (int i = 0; i < d->gr.n; i++)
        if (users_parse_group_line(d->gr.v[i], &ge) == 0 && ge.gid == id)
            return 1;
    return 0;
}

/* ------------------------------------------------------------------ sessions */

typedef struct {
    char id[16], user[33], type[12], tty[16], seat[12], service[16];
    unsigned uid, gid;
    long leader;
    unsigned long long lstart;
    long long started;
    int locked, authed, active, vt;
} Sess;

/* /proc files report st_size 0, so aperm_read_file (which trusts st_size) returns nothing for them: read to EOF instead.
 * (Found by tests/integration-isolation.sh on a real kernel; the unit tests use plain files and could not see it.) */
static char *proc_read(const char *path)
{
    char *buf = malloc(8193);
    size_t got = 0;
    int fd;

    if (!buf)
        return NULL;
    fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) { free(buf); return NULL; }
    for (;;) {
        ssize_t n = read(fd, buf + got, 8192 - got);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        got += (size_t)n;
        if (got >= 8192)
            break;
    }
    close(fd);
    buf[got] = '\0';
    return buf;
}

static int proc_start(const Users *u, long pid, unsigned long long *st)
{
    char p[320], *txt, *cp;
    unsigned long long v = 0;
    int ok;

    snprintf(p, sizeof(p), "%s/proc/%ld/stat", u->root, pid);
    txt = proc_read(p);
    if (!txt)
        return -1;
    cp = strrchr(txt, ')');
    ok = cp && sscanf(cp + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %*u %*u %*d %*d %*d %*d %*d %*d %llu", &v) == 1;
    free(txt);
    if (!ok)
        return -1;
    *st = v;
    return 0;
}

static void sess_dir(const Users *u, char *buf, size_t sz) { P(buf, sz, u, "/run/aether/sessions"); }

static int valid_sid(const char *s)
{
    size_t n = s ? strlen(s) : 0;

    if (n < 2 || n > 8 || s[0] != 's')
        return 0;
    for (size_t i = 1; i < n; i++)
        if (s[i] < '0' || s[i] > '9')
            return 0;
    return 1;
}

static int sess_parse(const char *id, const char *txt, Sess *s)
{
    char *copy = strdup(txt), *save = NULL, *ln;
    int have = 0;

    if (!copy)
        return -1;
    memset(s, 0, sizeof(*s));
    snprintf(s->id, sizeof(s->id), "%s", id);
    for (ln = strtok_r(copy, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        char *eq = strchr(ln, '=');

        if (!eq)
            continue;
        *eq++ = '\0';
        if (strcmp(ln, "USER") == 0 && aperm_valid_username(eq)) { snprintf(s->user, sizeof(s->user), "%s", eq); have |= 1; }
        else if (strcmp(ln, "UID") == 0) { unsigned v; if (parse_uint(eq, &v) == 0) { s->uid = v; have |= 2; } }
        else if (strcmp(ln, "TYPE") == 0 && strlen(eq) < sizeof(s->type)) { snprintf(s->type, sizeof(s->type), "%s", eq); have |= 4; }
        else if (strcmp(ln, "LEADER") == 0) { s->leader = strtol(eq, NULL, 10); }
        else if (strcmp(ln, "LEADER_START") == 0) { s->lstart = strtoull(eq, NULL, 10); }
        else if (strcmp(ln, "STARTED") == 0) { s->started = strtoll(eq, NULL, 10); }
        else if (strcmp(ln, "GID") == 0) { unsigned v; if (parse_uint(eq, &v) == 0) s->gid = v; }
        else if (strcmp(ln, "LOCKED") == 0) { s->locked = eq[0] == '1'; }
        else if (strcmp(ln, "AUTH") == 0) { s->authed = eq[0] == '1'; }
        else if (strcmp(ln, "ACTIVE") == 0) { s->active = eq[0] == '1'; }
        else if (strcmp(ln, "VT") == 0) { s->vt = atoi(eq); if (s->vt < 0 || s->vt > 63) s->vt = 0; }
        else if (strcmp(ln, "TTY") == 0 && strlen(eq) < sizeof(s->tty)) { snprintf(s->tty, sizeof(s->tty), "%s", eq); }
        else if (strcmp(ln, "SEAT") == 0 && strlen(eq) < sizeof(s->seat)) { snprintf(s->seat, sizeof(s->seat), "%s", eq); }
        else if (strcmp(ln, "SERVICE") == 0 && strlen(eq) < sizeof(s->service)) { snprintf(s->service, sizeof(s->service), "%s", eq); }
    }
    free(copy);
    return have == 7 ? 0 : -1;
}

static int sess_cmp(const void *a, const void *b)
{
    long x = strtol(((const Sess *)a)->id + 1, NULL, 10), y = strtol(((const Sess *)b)->id + 1, NULL, 10);

    return x < y ? -1 : x > y;
}

static void sess_cleanup(Users *u, const Sess *s);

/* Load sessions sorted by id. With prune, records whose leader is gone are removed and cleaned up (runtime directory,
 * seat devices, leftover processes) and hidden; without it they are skipped only (used inside cleanup itself). */
static int sess_scan(Users *u, Sess *out, int max, int prune)
{
    char dir[300], path[600];
    DIR *d;
    struct dirent *de;
    int n = 0;

    sess_dir(u, dir, sizeof(dir));
    d = opendir(dir);
    if (!d)
        return 0;
    while ((de = readdir(d)) != NULL && n < max) {
        size_t l = strlen(de->d_name);
        char id[16], *txt;
        Sess s;

        if (l < 10 || strcmp(de->d_name + l - 8, ".session") != 0 || l - 8 >= sizeof(id))
            continue;
        memcpy(id, de->d_name, l - 8);
        id[l - 8] = '\0';
        if (!valid_sid(id))
            continue;
        snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
        txt = aperm_read_file(path, 4096, NULL, NULL, 0);
        if (!txt)
            continue;
        if (sess_parse(id, txt, &s) == 0) {
            unsigned long long st;

            if (s.leader > 0 && (proc_start(u, s.leader, &st) < 0 || st != s.lstart)) {
                if (prune) {
                    unlink(path);                /* leader exited: the session is over */
                    sess_cleanup(u, &s);
                }
            } else {
                out[n++] = s;
            }
        }
        free(txt);
    }
    closedir(d);
    qsort(out, (size_t)n, sizeof(Sess), sess_cmp);
    return n;
}

static int sess_load(Users *u, Sess *out, int max) { return sess_scan(u, out, max, 1); }

static int sessions_for_uid(Users *u, unsigned uid)
{
    Sess s[USERS_MAX_SESSIONS];
    int n = sess_scan(u, s, USERS_MAX_SESSIONS, 0), c = 0;

    for (int i = 0; i < n; i++)
        if (s[i].uid == uid)
            c++;
    return c;
}

static void sess_info(const Sess *s, UsersSessInfo *o)
{
    memset(o, 0, sizeof(*o));
    snprintf(o->id, sizeof(o->id), "%s", s->id);
    snprintf(o->user, sizeof(o->user), "%s", s->user);
    snprintf(o->type, sizeof(o->type), "%s", s->type);
    snprintf(o->tty, sizeof(o->tty), "%s", s->tty);
    snprintf(o->seat, sizeof(o->seat), "%s", s->seat);
    o->uid = s->uid;
    o->gid = s->gid;
    o->leader = s->leader;
    o->vt = s->vt;
    o->locked = s->locked;
    o->active = s->active;
}

static int sess_write(Users *u, const Sess *s)
{
    char dir[300], path[400], rec[900], err[200];

    sess_dir(u, dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s/%s.session", dir, s->id);
    snprintf(rec, sizeof(rec),
             "USER=%s\nUID=%u\nGID=%u\nTYPE=%s\nLEADER=%ld\nLEADER_START=%llu\nSTARTED=%lld\nLOCKED=%d\nAUTH=%d\nACTIVE=%d\nVT=%d\nTTY=%s\nSEAT=%s\nSERVICE=%s\n",
             s->user, s->uid, s->gid, s->type, s->leader, s->lstart, s->started, s->locked, s->authed, s->active, s->vt,
             s->tty[0] ? s->tty : "-", s->seat[0] ? s->seat : "-", s->service[0] ? s->service : "-");
    return aperm_write_file_atomic(path, rec, strlen(rec), 0644, (uid_t)-1, (gid_t)-1, err, sizeof(err));
}

static int sess_find(Users *u, const char *id, Sess *out)
{
    Sess s[USERS_MAX_SESSIONS];
    int n = sess_load(u, s, USERS_MAX_SESSIONS);

    for (int i = 0; i < n; i++)
        if (strcmp(s[i].id, id) == 0) {
            *out = s[i];
            return 0;
        }
    return -1;
}

/* ---- per-user runtime directory (P2.8): <root>/run/user/UID, mode 0700, owned by the user ---- */

static int rm_tree(int parent, const char *name, dev_t dev, int depth);

static int has_runtime(const char *type) { return strcmp(type, "service") != 0; }

static void runtime_path(const Users *u, unsigned uid, char *buf, size_t sz)
{
    char rel[64];

    snprintf(rel, sizeof(rel), "/run/user/%u", uid);
    P(buf, sz, u, rel);
}

static int runtime_create(Users *u, unsigned uid, unsigned gid, char *err, size_t errsz)
{
    char base[300], p[330];

    P(base, sizeof(base), u, "/run/user");
    if (aperm_ensure_dir(base, 0755, geteuid() ? geteuid() : 0, geteuid() ? getegid() : 0, err, errsz) < 0)
        return -1;
    runtime_path(u, uid, p, sizeof(p));
    if (u->root[0] && geteuid() != 0)            /* unit tests on a fake root as a normal user: cannot chown to a stranger */
        return aperm_ensure_dir(p, 0700, geteuid(), getegid(), err, errsz);
    return aperm_ensure_dir(p, 0700, uid, gid, err, errsz);
}

static void runtime_remove(Users *u, unsigned uid)
{
    char base[300], name[32];
    int fd;
    struct stat sb;

    if (uid == 0)
        return;
    P(base, sizeof(base), u, "/run/user");
    snprintf(name, sizeof(name), "%u", uid);
    fd = open(base, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return;
    if (fstatat(fd, name, &sb, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(sb.st_mode))
        (void)rm_tree(fd, name, sb.st_dev, 0);
    close(fd);
}

/* ---- leftover processes of a user whose last session ended (KillUserProcesses): SIGTERM now, SIGKILL after 3 s ---- */

static void kill_uid_procs(Users *u, unsigned uid, int sig)
{
    DIR *d;
    struct dirent *de;
    char p[320];

    if (u->root[0] || uid == 0)
        return;                                   /* only on a real system; never uid 0 */
    d = opendir("/proc");
    if (!d)
        return;
    while ((de = readdir(d)) != NULL) {
        char *txt, *line;
        long pid = strtol(de->d_name, NULL, 10);
        unsigned ruid = 0;

        if (pid <= 1 || pid == (long)getpid() || pid == u->spare_pid)
            continue;
        snprintf(p, sizeof(p), "/proc/%ld/status", pid);
        txt = proc_read(p);
        if (!txt)
            continue;
        line = strstr(txt, "\nUid:");
        if (line && sscanf(line + 5, "%u", &ruid) == 1 && ruid == uid)
            kill((pid_t)pid, sig);
        free(txt);
    }
    closedir(d);
}

static void sess_cleanup(Users *u, const Sess *s)
{
    UsersSessInfo si;

    sess_info(s, &si);
    if (u->hooks.session_removed)
        u->hooks.session_removed(u->hooks.ud, &si);
    auth_audit(u->root, "SESSION end id=%s user=%s uid=%u type=%s", s->id, s->user, s->uid, s->type);
    if (!has_runtime(s->type) || s->uid == 0)
        return;
    if (sessions_for_uid(u, s->uid) > 0)
        return;                                   /* the user still has another session: keep the shared resources */
    kill_uid_procs(u, s->uid, SIGTERM);
    if (!u->root[0] && u->nkill < KILL_PENDING_MAX)
    {
        u->kill_pending[u->nkill].uid = s->uid;
        u->kill_pending[u->nkill].pid = 0;
        u->kill_pending[u->nkill].lstart = 0;
        u->kill_pending[u->nkill].deadline = time(NULL) + 3;
        u->nkill++;
    }
    runtime_remove(u, s->uid);
}

static void fmt_utc(long long t, char *o, size_t sz)
{
    struct tm tm;
    time_t tt = (time_t)t;

    if (gmtime_r(&tt, &tm) == NULL || strftime(o, sz, "%Y-%m-%d %H:%M:%S UTC", &tm) == 0)
        snprintf(o, sz, "?");
}

/* ------------------------------------------------------------------ handlers */

static void rl(AipcReply *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void rl(AipcReply *r, const char *fmt, ...)
{
    char line[900];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    aipc_reply_line(r, "%s", line);
}

static int dberr(AipcReply *r, const char *err) { return aipc_fail(r, AIPC_E_FAILED, "%s", err); }

static int h_users(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    Db db;
    char err[300], st[32];
    UserEnt ue;

    (void)who; (void)argc; (void)argv;
    if (db_load(u, &db, err, sizeof(err)) < 0)
        return dberr(r, err);
    rl(r, "%-16s %-6s %-6s %-8s %-24s %-22s %s", "NAME", "UID", "GID", "KIND", "HOME", "ACCOUNT", "SHELL");
    for (int i = 0; i < db.pw.n; i++) {
        if (users_parse_passwd_line(db.pw.v[i], &ue) < 0)
            continue;
        shadow_state(&db, ue.name, st, sizeof(st));
        rl(r, "%-16s %-6u %-6u %-8s %-24s %-22s %s", ue.name, ue.uid, ue.gid,
           ue.uid >= USERS_UID_MIN && ue.uid <= USERS_UID_MAX ? "user" : "system", ue.home, st, ue.shell);
    }
    db_free(&db);
    return 0;
}

static int h_user(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    Db db;
    char err[300], st[32], hp[400], groups[600] = "";
    UserEnt ue;
    struct stat sb;
    GroupEnt ge;

    (void)who; (void)argc;
    if (!aperm_valid_username(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid user name");
    if (db_load(u, &db, err, sizeof(err)) < 0)
        return dberr(r, err);
    if (user_by_name(&db, argv[0], &ue) < 0) {
        db_free(&db);
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no such user: %s", argv[0]);
    }
    shadow_state(&db, ue.name, st, sizeof(st));
    for (int i = 0; i < db.gr.n; i++)
        if (users_parse_group_line(db.gr.v[i], &ge) == 0 && (ge.gid == ue.gid || member_has(ge.members, ue.name))) {
            if (groups[0])
                strncat(groups, ",", sizeof(groups) - strlen(groups) - 1);
            strncat(groups, ge.name, sizeof(groups) - strlen(groups) - 1);
        }
    rl(r, "name:     %s", ue.name);
    rl(r, "uid:      %u", ue.uid);
    rl(r, "gid:      %u", ue.gid);
    rl(r, "kind:     %s", ue.uid >= USERS_UID_MIN && ue.uid <= USERS_UID_MAX ? "regular user" : "system account");
    rl(r, "comment:  %s", ue.gecos);
    rl(r, "home:     %s", ue.home);
    P(hp, sizeof(hp), u, ue.home);
    if (lstat(hp, &sb) == 0 && S_ISDIR(sb.st_mode))
        rl(r, "home dir: exists, mode %04o, owner uid %u", (unsigned)(sb.st_mode & 07777), (unsigned)sb.st_uid);
    else
        rl(r, "home dir: missing");
    rl(r, "shell:    %s", ue.shell);
    rl(r, "groups:   %s", groups[0] ? groups : "-");
    rl(r, "account:  %s", st);
    rl(r, "sessions: %d active", sessions_for_uid(u, ue.uid));
    db_free(&db);
    return 0;
}

static int h_groups(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Db db;
    char err[300];
    GroupEnt ge;

    (void)who; (void)argc; (void)argv;
    if (db_load(ctx, &db, err, sizeof(err)) < 0)
        return dberr(r, err);
    rl(r, "%-16s %-6s %s", "NAME", "GID", "MEMBERS");
    for (int i = 0; i < db.gr.n; i++)
        if (users_parse_group_line(db.gr.v[i], &ge) == 0)
            rl(r, "%-16s %-6u %s", ge.name, ge.gid, ge.members[0] ? ge.members : "-");
    db_free(&db);
    return 0;
}

static int h_group(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Db db;
    char err[300];
    GroupEnt ge;
    int i;

    (void)who; (void)argc;
    if (!aperm_valid_username(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid group name");
    if (db_load(ctx, &db, err, sizeof(err)) < 0)
        return dberr(r, err);
    i = lines_find(&db.gr, argv[0]);
    if (i < 0 || users_parse_group_line(db.gr.v[i], &ge) < 0) {
        db_free(&db);
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no such group: %s", argv[0]);
    }
    rl(r, "name:    %s", ge.name);
    rl(r, "gid:     %u", ge.gid);
    rl(r, "members: %s", ge.members[0] ? ge.members : "-");
    {
        UserEnt ue;
        char prim[600] = "";

        for (int k = 0; k < db.pw.n; k++)
            if (users_parse_passwd_line(db.pw.v[k], &ue) == 0 && ue.gid == ge.gid) {
                if (prim[0])
                    strncat(prim, ",", sizeof(prim) - strlen(prim) - 1);
                strncat(prim, ue.name, sizeof(prim) - strlen(prim) - 1);
            }
        rl(r, "primary group of: %s", prim[0] ? prim : "-");
    }
    db_free(&db);
    return 0;
}

static int has_confirm(int argc, char **argv, const char *key)
{
    for (int i = 0; i < argc; i++)
        if (strcmp(argv[i], key) == 0)
            return 1;
    return 0;
}

static int h_user_create(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    Db db;
    char err[300], line[900], hp[400], hd[300], shell[256] = "/bin/sh", comment[81] = "";
    unsigned uid = 0, gid = 0;
    int have_uid = 0, lk, rc = 0, written = 0;
    char p_pw[300], p_gr[300], p_sh[300];
    char *orig_gr = NULL, *orig_sh = NULL;
    size_t olen;

    (void)who;
    if (!aperm_valid_username(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid user name (lower-case letters, digits, '_' and '-', at most 32)");
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "uid=", 4) == 0) {
            if (parse_uint(argv[i] + 4, &uid) < 0 || uid < USERS_UID_MIN || uid > USERS_UID_MAX)
                return aipc_fail(r, AIPC_E_INVALID_ARG, "uid must be %u..%u", USERS_UID_MIN, USERS_UID_MAX);
            have_uid = 1;
        } else if (strncmp(argv[i], "shell=", 6) == 0) {
            if (!aperm_valid_abs_path(argv[i] + 6, 200) || strchr(argv[i] + 6, ':'))
                return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid shell path");
            snprintf(shell, sizeof(shell), "%s", argv[i] + 6);
        } else if (strncmp(argv[i], "comment=", 8) == 0) {
            if (!field_ok(argv[i] + 8, 64))
                return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid comment (no ':' or control characters, at most 64)");
            snprintf(comment, sizeof(comment), "%s", argv[i] + 8);
        } else {
            return aipc_fail(r, AIPC_E_INVALID_ARG, "unknown option: %s", argv[i]);
        }
    }
    lk = lock_db(u, err, sizeof(err));
    if (lk < 0)
        return dberr(r, err);
    if (db_load(u, &db, err, sizeof(err)) < 0) {
        close(lk);
        return dberr(r, err);
    }
    if (lines_find(&db.pw, argv[0]) >= 0 || lines_find(&db.gr, argv[0]) >= 0) {
        rc = aipc_fail(r, AIPC_E_FAILED, "a user or group named %s already exists", argv[0]);
        goto out;
    }
    if (have_uid) {
        if (id_in_use(&db, uid)) {
            rc = aipc_fail(r, AIPC_E_FAILED, "uid/gid %u is already in use", uid);
            goto out;
        }
    } else {
        for (uid = USERS_UID_MIN; uid <= USERS_UID_MAX && id_in_use(&db, uid); uid++)
            ;
        if (uid > USERS_UID_MAX) {
            rc = aipc_fail(r, AIPC_E_FAILED, "no free uid left");
            goto out;
        }
    }
    gid = uid;

    snprintf(hd, sizeof(hd), "/home/%s", argv[0]);
    P(hp, sizeof(hp), u, hd);
    {
        char homes[300];

        P(homes, sizeof(homes), u, "/home");
        if (aperm_ensure_dir(homes, 0755, geteuid(), getegid(), err, sizeof(err)) < 0) {
            rc = aipc_fail(r, AIPC_E_FAILED, "%s", err);
            goto out;
        }
    }
    if (access(hp, F_OK) == 0 || errno != ENOENT) {
        rc = aipc_fail(r, AIPC_E_FAILED, "%s already exists; refusing to adopt an existing directory", hd);
        goto out;
    }
    if (aperm_ensure_dir(hp, 0700, uid, gid, err, sizeof(err)) < 0) {
        rmdir(hp);
        rc = aipc_fail(r, AIPC_E_FAILED, "cannot create the home directory: %s", err);
        goto out;
    }

    P(p_pw, sizeof(p_pw), u, "/etc/passwd");
    P(p_gr, sizeof(p_gr), u, "/etc/group");
    P(p_sh, sizeof(p_sh), u, "/etc/shadow");
    orig_gr = aperm_read_file(p_gr, FILE_MAX, &olen, NULL, 0);
    orig_sh = aperm_read_file(p_sh, FILE_MAX, &olen, NULL, 0);

    snprintf(line, sizeof(line), "%s:x:%u:", argv[0], gid);
    lines_add(&db.gr, line);
    snprintf(line, sizeof(line), "%s:!:%ld:0:99999:7:::", argv[0], (long)(time(NULL) / 86400));
    lines_add(&db.sh, line);
    snprintf(line, sizeof(line), "%s:x:%u:%u:%s:%s:%s", argv[0], uid, gid, comment, hd, shell);
    lines_add(&db.pw, line);

    if (lines_save(p_gr, &db.gr, 0644, err, sizeof(err)) < 0) goto fail;
    written = 1;
    if (lines_save(p_sh, &db.sh, 0600, err, sizeof(err)) < 0) goto fail;
    written = 2;
    if (lines_save(p_pw, &db.pw, 0644, err, sizeof(err)) < 0) goto fail;

    rl(r, "created user %s: uid=%u gid=%u home=%s shell=%s", argv[0], uid, gid, hd, shell);
    rl(r, "account is LOCKED until a password is set: aether user passwd %s", argv[0]);
    goto out;
fail:
    {
        char e2[200];

        /* roll back: restore what was already replaced, drop the empty home */
        if (written >= 1) {
            if (orig_gr) aperm_write_file_atomic(p_gr, orig_gr, strlen(orig_gr), 0644, (uid_t)-1, (gid_t)-1, e2, sizeof(e2));
            else unlink(p_gr);
        }
        if (written >= 2) {
            if (orig_sh) aperm_write_file_atomic(p_sh, orig_sh, strlen(orig_sh), 0600, (uid_t)-1, (gid_t)-1, e2, sizeof(e2));
            else unlink(p_sh);
        }
        rmdir(hp);
    }
    rc = aipc_fail(r, AIPC_E_FAILED, "could not write the user database (rolled back): %s", err);
out:
    free(orig_gr);
    free(orig_sh);
    db_free(&db);
    close(lk);
    return rc;
}

/* Remove a directory tree without following symlinks and without leaving the filesystem. */
static int rm_tree(int parent, const char *name, dev_t dev, int depth)
{
    int fd, rc = 0;
    DIR *d;
    struct dirent *de;

    if (depth > 64)
        return -1;
    fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return -1;
    d = fdopendir(fd);
    if (!d) {
        close(fd);
        return -1;
    }
    while ((de = readdir(d)) != NULL) {
        struct stat sb;

        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        if (fstatat(dirfd(d), de->d_name, &sb, AT_SYMLINK_NOFOLLOW) < 0) {
            rc = -1;
            continue;
        }
        if (S_ISDIR(sb.st_mode)) {
            if (sb.st_dev != dev || rm_tree(dirfd(d), de->d_name, dev, depth + 1) < 0)
                rc = -1;
        } else if (unlinkat(dirfd(d), de->d_name, 0) < 0) {
            rc = -1;
        }
    }
    closedir(d);
    if (rc == 0 && unlinkat(parent, name, AT_REMOVEDIR) < 0)
        rc = -1;
    return rc;
}

static int h_user_delete(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    Db db;
    char err[300], p[300], hp[400], homes[300], expect[300];
    UserEnt ue;
    GroupEnt ge;
    int lk, rc = 0, idx, keep_group = 0;
    int remove_home = has_confirm(argc, argv, "remove-home");

    (void)who;
    if (!aperm_valid_username(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid user name");
    if (!has_confirm(argc, argv, "confirm=yes"))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "deleting a user needs explicit confirmation (confirm=yes)");
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "confirm=yes") != 0 && strcmp(argv[i], "remove-home") != 0)
            return aipc_fail(r, AIPC_E_INVALID_ARG, "unknown option: %s", argv[i]);
    lk = lock_db(u, err, sizeof(err));
    if (lk < 0)
        return dberr(r, err);
    if (db_load(u, &db, err, sizeof(err)) < 0) {
        close(lk);
        return dberr(r, err);
    }
    if (user_by_name(&db, argv[0], &ue) < 0) {
        rc = aipc_fail(r, AIPC_E_NOT_FOUND, "no such user: %s", argv[0]);
        goto out;
    }
    if (ue.uid < USERS_UID_MIN || ue.uid > USERS_UID_MAX) {
        rc = aipc_fail(r, AIPC_E_DENIED, "%s is a system account (uid %u); Aether only deletes regular users", ue.name, ue.uid);
        goto out;
    }
    if (sessions_for_uid(u, ue.uid) > 0) {
        rc = aipc_fail(r, AIPC_E_BUSY, "%s has an active session; close it first", ue.name);
        goto out;
    }
    idx = lines_find(&db.pw, ue.name);
    lines_del(&db.pw, idx);
    idx = lines_find(&db.sh, ue.name);
    if (idx >= 0)
        lines_del(&db.sh, idx);
    /* drop the user from supplementary groups; delete the private group if nobody else uses it */
    for (int i = db.gr.n - 1; i >= 0; i--) {
        if (users_parse_group_line(db.gr.v[i], &ge) < 0)
            continue;
        if (member_has(ge.members, ue.name)) {
            char line[1100];

            member_remove(ge.members, ue.name);
            snprintf(line, sizeof(line), "%s:x:%u:%s", ge.name, ge.gid, ge.members);
            free(db.gr.v[i]);
            db.gr.v[i] = strdup(line);
            if (!db.gr.v[i]) {
                rc = aipc_fail(r, AIPC_E_FAILED, "out of memory");
                goto out;
            }
        }
        if (ge.gid == ue.gid && strcmp(ge.name, ue.name) == 0) {
            UserEnt other;

            for (int k = 0; k < db.pw.n; k++)
                if (users_parse_passwd_line(db.pw.v[k], &other) == 0 && other.gid == ue.gid)
                    keep_group = 1;
            if (!keep_group && ge.members[0] == '\0')
                lines_del(&db.gr, i);
        }
    }
    P(p, sizeof(p), u, "/etc/shadow");
    if (lines_save(p, &db.sh, 0600, err, sizeof(err)) < 0) { rc = dberr(r, err); goto out; }
    P(p, sizeof(p), u, "/etc/group");
    if (lines_save(p, &db.gr, 0644, err, sizeof(err)) < 0) { rc = dberr(r, err); goto out; }
    P(p, sizeof(p), u, "/etc/passwd");
    if (lines_save(p, &db.pw, 0644, err, sizeof(err)) < 0) { rc = dberr(r, err); goto out; }
    rl(r, "deleted user %s (uid %u)", ue.name, ue.uid);

    snprintf(expect, sizeof(expect), "/home/%s", ue.name);
    if (!remove_home) {
        rl(r, "home directory %s kept (use remove-home to delete it)", ue.home);
    } else if (strcmp(ue.home, expect) != 0) {
        rl(r, "home directory %s kept: only /home/%s may be removed", ue.home, ue.name);
    } else {
        struct stat sb;
        int pfd;

        P(homes, sizeof(homes), u, "/home");
        snprintf(hp, sizeof(hp), "%s/%s", homes, ue.name);
        if (lstat(hp, &sb) < 0 || !S_ISDIR(sb.st_mode)) {
            rl(r, "home directory %s kept: not a plain directory", ue.home);
        } else if (sb.st_uid != ue.uid) {
            rl(r, "home directory %s kept: not owned by uid %u", ue.home, ue.uid);
        } else if ((pfd = open(homes, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
            rl(r, "home directory %s kept: cannot open /home", ue.home);
        } else {
            if (rm_tree(pfd, ue.name, sb.st_dev, 0) == 0)
                rl(r, "removed home directory %s", ue.home);
            else
                rl(r, "home directory %s could not be removed completely", ue.home);
            close(pfd);
        }
    }
out:
    db_free(&db);
    close(lk);
    return rc;
}

static int h_group_create(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    Db db;
    char err[300], line[200], p[300];
    unsigned gid = 0;
    int have = 0, lk, rc = 0;

    (void)who;
    if (!aperm_valid_username(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid group name");
    if (argc == 2) {
        if (strncmp(argv[1], "gid=", 4) != 0 || parse_uint(argv[1] + 4, &gid) < 0 || gid < USERS_UID_MIN || gid > USERS_UID_MAX)
            return aipc_fail(r, AIPC_E_INVALID_ARG, "expected gid=N with N in %u..%u", USERS_UID_MIN, USERS_UID_MAX);
        have = 1;
    }
    lk = lock_db(u, err, sizeof(err));
    if (lk < 0)
        return dberr(r, err);
    if (db_load(u, &db, err, sizeof(err)) < 0) {
        close(lk);
        return dberr(r, err);
    }
    if (lines_find(&db.gr, argv[0]) >= 0 || lines_find(&db.pw, argv[0]) >= 0) {
        rc = aipc_fail(r, AIPC_E_FAILED, "a user or group named %s already exists", argv[0]);
    } else if (have && id_in_use(&db, gid)) {
        rc = aipc_fail(r, AIPC_E_FAILED, "gid %u is already in use", gid);
    } else {
        if (!have)
            for (gid = USERS_UID_MIN; gid <= USERS_UID_MAX && id_in_use(&db, gid); gid++)
                ;
        if (gid > USERS_UID_MAX) {
            rc = aipc_fail(r, AIPC_E_FAILED, "no free gid left");
        } else {
            snprintf(line, sizeof(line), "%s:x:%u:", argv[0], gid);
            lines_add(&db.gr, line);
            P(p, sizeof(p), u, "/etc/group");
            if (lines_save(p, &db.gr, 0644, err, sizeof(err)) < 0)
                rc = dberr(r, err);
            else
                rl(r, "created group %s (gid %u)", argv[0], gid);
        }
    }
    db_free(&db);
    close(lk);
    return rc;
}

static int h_group_delete(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    Db db;
    char err[300], p[300];
    GroupEnt ge;
    UserEnt ue;
    int lk, rc = 0, i;

    (void)who;
    if (!aperm_valid_username(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid group name");
    if (!has_confirm(argc, argv, "confirm=yes") || argc != 2)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "deleting a group needs explicit confirmation (confirm=yes)");
    lk = lock_db(u, err, sizeof(err));
    if (lk < 0)
        return dberr(r, err);
    if (db_load(u, &db, err, sizeof(err)) < 0) {
        close(lk);
        return dberr(r, err);
    }
    i = lines_find(&db.gr, argv[0]);
    if (i < 0 || users_parse_group_line(db.gr.v[i], &ge) < 0) {
        rc = aipc_fail(r, AIPC_E_NOT_FOUND, "no such group: %s", argv[0]);
    } else if (ge.gid < USERS_UID_MIN || ge.gid > USERS_UID_MAX) {
        rc = aipc_fail(r, AIPC_E_DENIED, "%s is a system group (gid %u); Aether only deletes regular groups", ge.name, ge.gid);
    } else {
        for (int k = 0; k < db.pw.n && !rc; k++)
            if (users_parse_passwd_line(db.pw.v[k], &ue) == 0 && ue.gid == ge.gid)
                rc = aipc_fail(r, AIPC_E_BUSY, "%s is the primary group of user %s", ge.name, ue.name);
        if (!rc) {
            lines_del(&db.gr, i);
            P(p, sizeof(p), u, "/etc/group");
            if (lines_save(p, &db.gr, 0644, err, sizeof(err)) < 0)
                rc = dberr(r, err);
            else
                rl(r, "deleted group %s (gid %u)", ge.name, ge.gid);
        }
    }
    db_free(&db);
    close(lk);
    return rc;
}

static int group_member_edit(Users *u, AipcReply *r, const char *user, const char *group, int add)
{
    Db db;
    char err[300], p[300], line[1200];
    GroupEnt ge;
    UserEnt ue;
    int lk, rc = 0, i;

    if (!aperm_valid_username(user) || !aperm_valid_username(group))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid user or group name");
    lk = lock_db(u, err, sizeof(err));
    if (lk < 0)
        return dberr(r, err);
    if (db_load(u, &db, err, sizeof(err)) < 0) {
        close(lk);
        return dberr(r, err);
    }
    i = lines_find(&db.gr, group);
    if (user_by_name(&db, user, &ue) < 0) {
        rc = aipc_fail(r, AIPC_E_NOT_FOUND, "no such user: %s", user);
    } else if (i < 0 || users_parse_group_line(db.gr.v[i], &ge) < 0) {
        rc = aipc_fail(r, AIPC_E_NOT_FOUND, "no such group: %s", group);
    } else if (add && member_has(ge.members, user)) {
        rc = aipc_fail(r, AIPC_E_FAILED, "%s is already a member of %s", user, group);
    } else if (!add && !member_has(ge.members, user)) {
        rc = aipc_fail(r, AIPC_E_FAILED, "%s is not a member of %s", user, group);
    } else if (add && strlen(ge.members) + strlen(user) + 2 > 1000) {
        rc = aipc_fail(r, AIPC_E_FAILED, "member list of %s is full", group);
    } else {
        if (add) {
            if (ge.members[0])
                strcat(ge.members, ",");
            strcat(ge.members, user);
        } else {
            member_remove(ge.members, user);
        }
        snprintf(line, sizeof(line), "%s:x:%u:%s", ge.name, ge.gid, ge.members);
        free(db.gr.v[i]);
        db.gr.v[i] = strdup(line);
        P(p, sizeof(p), u, "/etc/group");
        if (!db.gr.v[i])
            rc = aipc_fail(r, AIPC_E_FAILED, "out of memory");
        else if (lines_save(p, &db.gr, 0644, err, sizeof(err)) < 0)
            rc = dberr(r, err);
        else
            rl(r, "%s %s %s", add ? "added" : "removed", user, add ? "to group " : "from group ");
        if (!rc)
            rl(r, "group %s members: %s", group, ge.members[0] ? ge.members : "-");
    }
    db_free(&db);
    close(lk);
    return rc;
}

static int h_group_add(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    (void)who; (void)argc;
    return group_member_edit(ctx, r, argv[0], argv[1], 1);
}

static int h_group_remove(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    (void)who; (void)argc;
    return group_member_edit(ctx, r, argv[0], argv[1], 0);
}

/* ------------------------------------------------------ session handlers */

/* ---- session options shared by session-open: pid=N vt=N tty=NAME service=NAME seat=seat0 authenticated=yes ---- */

typedef struct { long pid; int vt; char tty[16], service[16], seat[12]; int authed; } OpenOpts;

static int valid_token(const char *s, size_t max)
{
    size_t n = strlen(s);

    if (n == 0 || n > max)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '-' || s[i] == '_'))
            return 0;
    return 1;
}

static int parse_open_opts(int argc, char **argv, OpenOpts *o, AipcReply *r)
{
    memset(o, 0, sizeof(*o));
    for (int i = 2; i < argc; i++) {
        char *a = argv[i], *end;

        if (strncmp(a, "pid=", 4) == 0) {
            errno = 0;
            o->pid = strtol(a + 4, &end, 10);
            if (errno || *end || !a[4] || o->pid < 1 || o->pid > 4194304)
                return aipc_fail(r, AIPC_E_INVALID_ARG, "pid must be 1..4194304");
        } else if (strncmp(a, "vt=", 3) == 0) {
            long v = strtol(a + 3, &end, 10);

            if (*end || !a[3] || v < 1 || v > 63)
                return aipc_fail(r, AIPC_E_INVALID_ARG, "vt must be 1..63");
            o->vt = (int)v;
        } else if (strncmp(a, "tty=", 4) == 0) {
            if (!valid_token(a + 4, 15))
                return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid tty name");
            snprintf(o->tty, sizeof(o->tty), "%s", a + 4);
        } else if (strncmp(a, "service=", 8) == 0) {
            if (!valid_token(a + 8, 15))
                return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid service name");
            snprintf(o->service, sizeof(o->service), "%s", a + 8);
        } else if (strncmp(a, "seat=", 5) == 0) {
            if (strcmp(a + 5, "seat0") != 0)
                return aipc_fail(r, AIPC_E_INVALID_ARG, "only seat0 exists");
            snprintf(o->seat, sizeof(o->seat), "%s", a + 5);
        } else if (strcmp(a, "authenticated=yes") == 0) {
            o->authed = 1;
        } else {
            return aipc_fail(r, AIPC_E_INVALID_ARG, "expected pid=N, vt=N, tty=NAME, service=NAME, seat=seat0 or authenticated=yes");
        }
    }
    return 0;
}

static int caller_owns(const AipcCaller *who, const Sess *s) { return who->uid == 0 || (unsigned)who->uid == s->uid; }

static int h_sessions(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Sess s[USERS_MAX_SESSIONS];
    int n = sess_load(ctx, s, USERS_MAX_SESSIONS);

    (void)who; (void)argc; (void)argv;
    if (n == 0) {
        rl(r, "(no active sessions)");
        return 0;
    }
    rl(r, "%-7s %-14s %-6s %-10s %-8s %-8s %-4s %s", "ID", "USER", "UID", "TYPE", "LEADER", "STATE", "VT", "STARTED");
    for (int i = 0; i < n; i++) {
        char t[40], ld[24], vt[16];

        fmt_utc(s[i].started, t, sizeof(t));
        if (s[i].leader > 0)
            snprintf(ld, sizeof(ld), "%ld", s[i].leader);
        else
            snprintf(ld, sizeof(ld), "-");
        if (s[i].vt > 0)
            snprintf(vt, sizeof(vt), "%d", s[i].vt);
        else
            snprintf(vt, sizeof(vt), "-");
        rl(r, "%-7s %-14s %-6u %-10s %-8s %-8s %-4s %s", s[i].id, s[i].user, s[i].uid, s[i].type, ld,
           s[i].locked ? "locked" : s[i].active ? "active" : "online", vt, t);
    }
    return 0;
}

static int h_session(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Sess s[USERS_MAX_SESSIONS];
    int n = sess_load(ctx, s, USERS_MAX_SESSIONS);

    (void)who;
    if (argc == 0) {
        int g = 0, c = 0, sv = 0;

        for (int i = 0; i < n; i++) {
            g += strcmp(s[i].type, "graphical") == 0;
            c += strcmp(s[i].type, "console") == 0;
            sv += strcmp(s[i].type, "service") == 0;
        }
        rl(r, "sessions: %d active (graphical %d, console %d, service %d)", n, g, c, sv);
        return 0;
    }
    if (!valid_sid(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid session id");
    for (int i = 0; i < n; i++)
        if (strcmp(s[i].id, argv[0]) == 0) {
            char t[40];

            fmt_utc(s[i].started, t, sizeof(t));
            rl(r, "id:      %s", s[i].id);
            rl(r, "user:    %s (uid %u)", s[i].user, s[i].uid);
            rl(r, "type:    %s", s[i].type);
            if (s[i].leader > 0)
                rl(r, "leader:  pid %ld (session ends when it exits)", s[i].leader);
            else
                rl(r, "leader:  none (ends only when closed)");
            rl(r, "state:   %s%s", s[i].active ? "active" : "online", s[i].locked ? ", locked" : "");
            rl(r, "authenticated: %s", s[i].authed ? "yes (through the authentication framework)" : "no (bookkeeping record only)");
            rl(r, "seat:    %s  vt: %d  tty: %s  service: %s", s[i].seat[0] && strcmp(s[i].seat, "-") ? s[i].seat : "-", s[i].vt,
               s[i].tty[0] && strcmp(s[i].tty, "-") ? s[i].tty : "-", s[i].service[0] && strcmp(s[i].service, "-") ? s[i].service : "-");
            rl(r, "started: %s", t);
            return 0;
        }
    return aipc_fail(r, AIPC_E_NOT_FOUND, "no such session: %s", argv[0]);
}

static int h_session_open(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    Sess s[USERS_MAX_SESSIONS], ns;
    Db db;
    UserEnt ue;
    OpenOpts o;
    char err[300], dir[300], run[300];
    unsigned long long lstart = 0;
    int n, next = 1, lk, rc = 0;

    (void)who;
    if (!aperm_valid_username(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid user name");
    if (strcmp(argv[1], "graphical") != 0 && strcmp(argv[1], "console") != 0 && strcmp(argv[1], "service") != 0 &&
        strcmp(argv[1], "greeter") != 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "type must be graphical, console, service or greeter");
    if (parse_open_opts(argc, argv, &o, r) != 0)
        return AIPC_E_INVALID_ARG;
    if (o.pid && proc_start(u, o.pid, &lstart) < 0)
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no such process: %ld", o.pid);
    if (o.vt && strcmp(argv[1], "service") == 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "a service session has no vt");
    lk = lock_db(u, err, sizeof(err));
    if (lk < 0)
        return dberr(r, err);
    if (db_load(u, &db, err, sizeof(err)) < 0) {
        close(lk);
        return dberr(r, err);
    }
    if (user_by_name(&db, argv[0], &ue) < 0) {
        rc = aipc_fail(r, AIPC_E_NOT_FOUND, "no such user: %s", argv[0]);
        goto out;
    }
    n = sess_load(u, s, USERS_MAX_SESSIONS);
    if (n >= USERS_MAX_SESSIONS) {
        rc = aipc_fail(r, AIPC_E_BUSY, "too many sessions (%d)", USERS_MAX_SESSIONS);
        goto out;
    }
    for (int i = 0; i < n; i++) {
        int v = atoi(s[i].id + 1);

        if (v >= next)
            next = v + 1;
        if (o.vt && s[i].vt == o.vt && strcmp(s[i].type, "service") != 0) {
            rc = aipc_fail(r, AIPC_E_BUSY, "vt%d already belongs to session %s", o.vt, s[i].id);
            goto out;
        }
    }
    P(run, sizeof(run), u, "/run/aether");
    sess_dir(u, dir, sizeof(dir));
    if (aperm_ensure_dir(run, APERM_MODE_RUNDIR, geteuid(), getegid(), err, sizeof(err)) < 0 ||
        aperm_ensure_dir(dir, APERM_MODE_RUNDIR, geteuid(), getegid(), err, sizeof(err)) < 0) {
        rc = aipc_fail(r, AIPC_E_FAILED, "%s", err);
        goto out;
    }
    if (has_runtime(argv[1]) && ue.uid != 0 && runtime_create(u, ue.uid, ue.gid, err, sizeof(err)) < 0) {
        rc = aipc_fail(r, AIPC_E_FAILED, "cannot create the runtime directory: %s", err);
        goto out;
    }
    memset(&ns, 0, sizeof(ns));
    snprintf(ns.id, sizeof(ns.id), "s%d", next);
    snprintf(ns.user, sizeof(ns.user), "%s", ue.name);
    snprintf(ns.type, sizeof(ns.type), "%s", argv[1]);
    snprintf(ns.tty, sizeof(ns.tty), "%s", o.tty);
    snprintf(ns.service, sizeof(ns.service), "%s", o.service);
    snprintf(ns.seat, sizeof(ns.seat), "%s", o.seat[0] ? o.seat : (o.vt ? "seat0" : ""));
    ns.uid = ue.uid;
    ns.gid = ue.gid;
    ns.leader = o.pid;
    ns.lstart = lstart;
    ns.started = (long long)time(NULL);
    ns.authed = o.authed;
    ns.vt = o.vt;
    if (sess_write(u, &ns) < 0) {
        rc = aipc_fail(r, AIPC_E_FAILED, "cannot write the session record");
        goto out;
    }
    auth_audit(u->root, "SESSION begin id=%s user=%s uid=%u type=%s authenticated=%s vt=%d by_uid=%u", ns.id, ns.user, ns.uid, ns.type,
               ns.authed ? "yes" : "no", ns.vt, (unsigned)who->uid);
    if (u->hooks.session_added) {
        UsersSessInfo si;

        sess_info(&ns, &si);
        u->hooks.session_added(u->hooks.ud, &si);
    }
    rl(r, "s%d", next);
out:
    db_free(&db);
    close(lk);
    return rc;
}

static int h_session_close(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    char dir[300], path[400];
    Sess s;
    int have;

    (void)who; (void)argc;
    if (!valid_sid(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid session id");
    have = sess_find(u, argv[0], &s) == 0;
    sess_dir(u, dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s/%s.session", dir, argv[0]);
    if (unlink(path) < 0)
        return errno == ENOENT ? aipc_fail(r, AIPC_E_NOT_FOUND, "no such session: %s", argv[0])
                               : aipc_fail(r, AIPC_E_FAILED, "cannot close %s: %s", argv[0], strerror(errno));
    if (have)
        sess_cleanup(u, &s);
    rl(r, "closed session %s", argv[0]);
    return 0;
}

/* ---- session lock / unlock / verify / terminate / activate (P2.3, P2.10) ---- */

static int auth_fail_to_aipc(AipcReply *r, const AuthOutcome *o)
{
    switch (o->code) {
    case AUTH_E_LOCKED:       return aipc_fail(r, AIPC_E_DENIED, "%s", o->msg);
    case AUTH_E_ACCT_EXPIRED: return aipc_fail(r, AIPC_E_DENIED, "%s", o->msg);
    case AUTH_E_POLICY:       return aipc_fail(r, AIPC_E_INVALID_ARG, "%s", o->msg);
    case AUTH_E_SYSTEM:
    case AUTH_E_CONFIG:       return aipc_fail(r, AIPC_E_FAILED, "%s", o->msg);
    default:                  return aipc_fail(r, AIPC_E_DENIED, "%s", o->msg[0] ? o->msg : "Authentication failure.");
    }
}

/* "key=value" lookup in argv[from..]; the returned pointer points into argv (may hold a secret: never log it). */
static const char *kv(int argc, char **argv, int from, const char *key)
{
    size_t kl = strlen(key);

    for (int i = from; i < argc; i++)
        if (strncmp(argv[i], key, kl) == 0 && argv[i][kl] == '=')
            return argv[i] + kl + 1;
    return NULL;
}

static void wipe_args(int argc, char **argv, int from)
{
    for (int i = from; i < argc; i++)
        if (strncmp(argv[i], "password=", 9) == 0 || strncmp(argv[i], "old=", 4) == 0)
            sodium_memzero(argv[i], strlen(argv[i]));
}

static int h_session_lock(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    Sess s;

    (void)argc;
    if (!valid_sid(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid session id");
    if (sess_find(u, argv[0], &s) < 0)
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no such session: %s", argv[0]);
    if (!caller_owns(who, &s))
        return aipc_fail(r, AIPC_E_DENIED, "not your session");
    if (strcmp(s.type, "service") == 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "a service session cannot be locked");
    s.locked = 1;
    if (sess_write(u, &s) < 0)
        return aipc_fail(r, AIPC_E_FAILED, "cannot update the session record");
    auth_audit(u->root, "SESSION lock id=%s user=%s by_uid=%u", s.id, s.user, (unsigned)who->uid);
    if (u->hooks.session_changed) {
        UsersSessInfo si;

        sess_info(&s, &si);
        u->hooks.session_changed(u->hooks.ud, &si);
    }
    rl(r, "locked session %s", s.id);
    return 0;
}

static int h_session_unlock(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    Sess s;
    const char *pw = kv(argc, argv, 1, "password");
    int force = kv(argc, argv, 1, "force") && strcmp(kv(argc, argv, 1, "force"), "yes") == 0;

    if (!valid_sid(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid session id");
    if (sess_find(u, argv[0], &s) < 0)
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no such session: %s", argv[0]);
    if (!caller_owns(who, &s))
        return aipc_fail(r, AIPC_E_DENIED, "not your session");
    if (force) {
        if (who->uid != 0)
            return aipc_fail(r, AIPC_E_DENIED, "only root may unlock without a password");
        auth_audit(u->root, "SESSION unlock id=%s user=%s method=root-force by_uid=0", s.id, s.user);
    } else {
        AuthRequest rq = { u->root, "screenlock", s.user, NULL, "sessiond", 0 };
        char who_s[16];
        AuthOutcome ao;
        AuthResult ar;

        if (!pw)
            return aipc_fail(r, AIPC_E_INVALID_ARG, "password=... required (or force=yes as root)");
        snprintf(who_s, sizeof(who_s), "uid%u", (unsigned)who->uid);
        rq.ruser = who_s;
        ar = auth_authenticate(&rq, pw, &ao);
        wipe_args(argc, argv, 1);
        if (ar != AUTH_OK && ar != AUTH_E_PW_EXPIRED) {
            auth_audit(u->root, "SESSION unlock-refused id=%s user=%s result=%s by_uid=%u", s.id, s.user, auth_result_name(ar), (unsigned)who->uid);
            return auth_fail_to_aipc(r, &ao);
        }
        auth_audit(u->root, "SESSION unlock id=%s user=%s method=password by_uid=%u", s.id, s.user, (unsigned)who->uid);
    }
    s.locked = 0;
    if (sess_write(u, &s) < 0)
        return aipc_fail(r, AIPC_E_FAILED, "cannot update the session record");
    if (u->hooks.session_changed) {
        UsersSessInfo si;

        sess_info(&s, &si);
        u->hooks.session_changed(u->hooks.ud, &si);
    }
    rl(r, "unlocked session %s", s.id);
    return 0;
}

static int h_session_verify(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    Sess s;
    const char *pw = kv(argc, argv, 1, "password");
    AuthRequest rq;
    AuthOutcome ao;
    AuthResult ar;
    char who_s[16];

    if (!valid_sid(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid session id");
    if (!pw)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "password=... required");
    if (sess_find(u, argv[0], &s) < 0)
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no such session: %s", argv[0]);
    if (!caller_owns(who, &s))
        return aipc_fail(r, AIPC_E_DENIED, "not your session");
    snprintf(who_s, sizeof(who_s), "uid%u", (unsigned)who->uid);
    rq = (AuthRequest){ u->root, "sessiond", s.user, who_s, "sessiond", 0 };
    ar = auth_authenticate(&rq, pw, &ao);
    wipe_args(argc, argv, 1);
    if (ar != AUTH_OK && ar != AUTH_E_PW_EXPIRED)
        return auth_fail_to_aipc(r, &ao);
    rl(r, "verified %s", s.user);
    return 0;
}

static void signal_leader(Users *u, const Sess *s, int sig)
{
    unsigned long long st;

    if (u->root[0] || s->leader < 2)
        return;                                   /* fake roots never signal real processes */
    if (proc_start(u, s->leader, &st) < 0 || st != s->lstart)
        return;                                   /* pid reuse: not our process */
    kill((pid_t)-s->leader, sig);                 /* its process group, when it leads one (harmless otherwise) */
    kill((pid_t)s->leader, sig);
}

static int h_session_terminate(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    Sess s;
    char dir[300], path[400];

    (void)argc;
    if (!valid_sid(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid session id");
    if (sess_find(u, argv[0], &s) < 0)
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no such session: %s", argv[0]);
    if (!caller_owns(who, &s))
        return aipc_fail(r, AIPC_E_DENIED, "not your session");
    auth_audit(u->root, "SESSION terminate id=%s user=%s by_uid=%u", s.id, s.user, (unsigned)who->uid);
    signal_leader(u, &s, SIGTERM);
    u->spare_pid = (long)who->pid;                    /* the process asking is not swept: it must live to read the reply */
    if (s.leader > 1 && !u->root[0] && u->nkill < KILL_PENDING_MAX) {
        u->kill_pending[u->nkill].uid = 0;
        u->kill_pending[u->nkill].pid = s.leader;
        u->kill_pending[u->nkill].lstart = s.lstart;
        u->kill_pending[u->nkill].deadline = time(NULL) + 3;
        u->nkill++;
    }
    sess_dir(u, dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s/%s.session", dir, s.id);
    unlink(path);
    sess_cleanup(u, &s);
    u->spare_pid = 0;
    rl(r, "terminated session %s", s.id);
    return 0;
}

static int h_session_activate(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    Sess s;
    char err[160] = "";

    (void)who; (void)argc;
    if (!valid_sid(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid session id");
    if (sess_find(u, argv[0], &s) < 0)
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no such session: %s", argv[0]);
    if (!u->hooks.session_activate)
        return aipc_fail(r, AIPC_E_FAILED, "no seat is attached to this daemon");
    if (u->hooks.session_activate(u->hooks.ud, s.id, err, sizeof(err)) < 0)
        return aipc_fail(r, AIPC_E_FAILED, "%s", err[0] ? err : "activation failed");
    rl(r, "activated session %s", s.id);
    return 0;
}

/* ---- password management (P2.2): the framework hashes and writes; this decides WHO may ask ---- */

static int h_user_passwd(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    Db db;
    UserEnt ue;
    char err[300], who_s[16];
    const char *newpw = kv(argc, argv, 1, "password"), *old = kv(argc, argv, 1, "old");
    AuthRequest rq;
    AuthOutcome ao;
    AuthResult ar;
    int admin;

    if (!aperm_valid_username(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid user name");
    if (!newpw)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "password=NEW required");
    if (db_load(u, &db, err, sizeof(err)) < 0)
        return dberr(r, err);
    if (user_by_name(&db, argv[0], &ue) < 0) {
        db_free(&db);
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no such user: %s", argv[0]);
    }
    db_free(&db);
    admin = who->uid == 0;
    if (!admin && (unsigned)who->uid != ue.uid) {
        auth_audit(u->root, "PASSWD refused user=%s by_uid=%u reason=not-owner-not-root", ue.name, (unsigned)who->uid);
        wipe_args(argc, argv, 1);
        return aipc_fail(r, AIPC_E_DENIED, "you may only change your own password");
    }
    if (!admin && !old) {
        wipe_args(argc, argv, 1);
        return aipc_fail(r, AIPC_E_INVALID_ARG, "old=CURRENT required to change your own password");
    }
    snprintf(who_s, sizeof(who_s), "uid%u", (unsigned)who->uid);
    rq = (AuthRequest){ u->root, "passwd", ue.name, who_s, "sessiond", 0 };
    ar = auth_chauthtok(&rq, admin ? NULL : old, newpw, &ao);
    wipe_args(argc, argv, 1);
    if (ar != AUTH_OK) {
        auth_audit(u->root, "PASSWD failed user=%s by_uid=%u result=%s", ue.name, (unsigned)who->uid, auth_result_name(ar));
        return auth_fail_to_aipc(r, &ao);
    }
    auth_audit(u->root, "PASSWD %s user=%s by_uid=%u", admin ? "reset" : "change", ue.name, (unsigned)who->uid);
    rl(r, "password updated for %s", ue.name);
    return 0;
}

static int user_exists(Users *u, const char *name, AipcReply *r)
{
    Db db;
    UserEnt ue;
    char err[300];
    int rc;

    if (!aperm_valid_username(name))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid user name");
    if (db_load(u, &db, err, sizeof(err)) < 0)
        return dberr(r, err);
    rc = user_by_name(&db, name, &ue) < 0 ? aipc_fail(r, AIPC_E_NOT_FOUND, "no such user: %s", name) : 0;
    db_free(&db);
    return rc;
}

static int h_user_lock_unlock(Users *u, const AipcCaller *who, char **argv, AipcReply *r, int lock)
{
    char err[200];
    int rc = user_exists(u, argv[0], r);

    if (rc)
        return rc;
    if (auth_lock_account(u->root, argv[0], lock, err, sizeof(err)) < 0)
        return aipc_fail(r, AIPC_E_FAILED, "%s", err);
    auth_audit(u->root, "ACCOUNT %s user=%s by_uid=%u", lock ? "lock" : "unlock", argv[0], (unsigned)who->uid);
    rl(r, "%s %s", lock ? "locked" : "unlocked", argv[0]);
    return 0;
}

static int h_user_lock(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r) { (void)argc; return h_user_lock_unlock(ctx, who, argv, r, 1); }
static int h_user_unlock(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r) { (void)argc; return h_user_lock_unlock(ctx, who, argv, r, 0); }

static int h_user_aging(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    long v[5] = { -2, -2, -2, -2, -2 };           /* min max warn inactive expire */
    static const char *const key[5] = { "min", "max", "warn", "inactive", "expire" };
    char err[200];
    int rc = user_exists(u, argv[0], r), any = 0;

    if (rc)
        return rc;
    for (int i = 1; i < argc; i++) {
        int k, matched = 0;

        for (k = 0; k < 5; k++) {
            size_t kl = strlen(key[k]);

            if (strncmp(argv[i], key[k], kl) == 0 && argv[i][kl] == '=') {
                const char *val = argv[i] + kl + 1;
                char *end;

                matched = 1;
                if (strcmp(val, "never") == 0) {
                    v[k] = -1;
                } else {
                    v[k] = strtol(val, &end, 10);
                    if (*end || !*val || v[k] < 0 || v[k] > 99999)
                        return aipc_fail(r, AIPC_E_INVALID_ARG, "%s must be 0..99999 or never", key[k]);
                }
                any = 1;
            }
        }
        if (!matched)
            return aipc_fail(r, AIPC_E_INVALID_ARG, "expected min=, max=, warn=, inactive= or expire= (days; 'never' clears)");
    }
    if (!any)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "nothing to change");
    if (auth_set_aging(u->root, argv[0], v[0], v[1], v[2], v[3], v[4], err, sizeof(err)) < 0)
        return aipc_fail(r, AIPC_E_FAILED, "%s", err);
    auth_audit(u->root, "ACCOUNT aging user=%s by_uid=%u", argv[0], (unsigned)who->uid);
    rl(r, "aging updated for %s", argv[0]);
    return 0;
}

static int h_user_force_change(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    ShadowEnt e;
    char err[200];
    int rc = user_exists(u, argv[0], r);

    (void)argc;
    if (rc)
        return rc;
    if (shadow_get(u->root, argv[0], &e) != 0)
        return aipc_fail(r, AIPC_E_FAILED, "no shadow entry for %s", argv[0]);
    e.lastchg = 0;                                /* shadow(5): the password must be changed at next login */
    if (shadow_put(u->root, &e, err, sizeof(err)) < 0)
        return aipc_fail(r, AIPC_E_FAILED, "%s", err);
    auth_audit(u->root, "ACCOUNT expire-password user=%s by_uid=%u", argv[0], (unsigned)who->uid);
    rl(r, "%s must change the password at next login", argv[0]);
    return 0;
}

static int h_user_failreset(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    int rc = user_exists(u, argv[0], r);

    (void)argc;
    if (rc)
        return rc;
    if (auth_faillock_reset(u->root, argv[0]) < 0)
        return aipc_fail(r, AIPC_E_FAILED, "cannot reset the failure counter");
    auth_audit(u->root, "ACCOUNT failures-reset user=%s by_uid=%u", argv[0], (unsigned)who->uid);
    rl(r, "failure counter cleared for %s", argv[0]);
    return 0;
}

static int h_status(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    Db db;
    char err[300];
    UserEnt ue;
    int reg = 0, sys = 0, locked = 0, other = 0;
    char st[32];
    Sess s[USERS_MAX_SESSIONS];

    (void)who; (void)argc; (void)argv;
    if (db_load(u, &db, err, sizeof(err)) < 0)
        return dberr(r, err);
    for (int i = 0; i < db.pw.n; i++)
        if (users_parse_passwd_line(db.pw.v[i], &ue) == 0) {
            if (ue.uid >= USERS_UID_MIN && ue.uid <= USERS_UID_MAX) reg++; else sys++;
            shadow_state(&db, ue.name, st, sizeof(st));
            if (strncmp(st, "locked", 6) == 0) locked++; else other++;
        }
    rl(r, "accounts: %d (%d regular, %d system); groups: %d", reg + sys, reg, sys, db.gr.n);
    rl(r, "locked accounts: %d; others (no shadow entry or externally managed): %d", locked, other);
    rl(r, "sessions: %d active", sess_load(u, s, USERS_MAX_SESSIONS));
    rl(r, "password authentication: Argon2id (libsodium) through the Aether authentication framework (docs/authentication.md)");
    db_free(&db);
    return rl_ok(r) ? 0 : AIPC_E_TOO_LARGE;
}

/* --------------------------------------------------------------- lifecycle */

Users *users_new(const char *root)
{
    Users *u = calloc(1, sizeof(*u));

    if (!u)
        return NULL;
    if (root && strlen(root) >= sizeof(u->root)) {
        free(u);
        return NULL;
    }
    snprintf(u->root, sizeof(u->root), "%s", root ? root : "");
    return u;
}

void users_free(Users *u) { free(u); }

void users_set_hooks(Users *u, const UsersHooks *h) { u->hooks = *h; }

void users_tick(Users *u)
{
    Sess s[USERS_MAX_SESSIONS];
    time_t now = time(NULL);

    for (int i = 0; i < u->nkill;) {                 /* SIGKILL for what ignored SIGTERM */
        if (now >= u->kill_pending[i].deadline) {
            /* The user may have signed in again during the grace period: then these are the new session's processes. */
            if (u->kill_pending[i].uid && sessions_for_uid(u, u->kill_pending[i].uid) == 0)
                kill_uid_procs(u, u->kill_pending[i].uid, SIGKILL);
            if (u->kill_pending[i].pid > 1) {
                unsigned long long st;

                if (proc_start(u, u->kill_pending[i].pid, &st) == 0 && st == u->kill_pending[i].lstart) {
                    kill((pid_t)-u->kill_pending[i].pid, SIGKILL);
                    kill((pid_t)u->kill_pending[i].pid, SIGKILL);
                }
            }
            u->kill_pending[i] = u->kill_pending[--u->nkill];
        } else {
            i++;
        }
    }
    if (now - u->last_prune < 5)
        return;
    u->last_prune = now;
    (void)sess_load(u, s, USERS_MAX_SESSIONS);       /* loading removes records of exited leaders (and cleans up after them) */
}

int users_session_list(Users *u, UsersSessInfo *out, int max)
{
    Sess s[USERS_MAX_SESSIONS];
    int n = sess_load(u, s, USERS_MAX_SESSIONS);

    if (n > max)
        n = max;
    for (int i = 0; i < n; i++)
        sess_info(&s[i], &out[i]);
    return n;
}

static long ppid_of(const Users *u, long pid)
{
    char p[320], *txt, *cp;
    long pp = -1;

    snprintf(p, sizeof(p), "%s/proc/%ld/stat", u->root, pid);
    txt = proc_read(p);
    if (!txt)
        return -1;
    cp = strrchr(txt, ')');
    if (cp && sscanf(cp + 1, " %*c %ld", &pp) != 1)
        pp = -1;
    free(txt);
    return pp;
}

int users_session_of_pid(Users *u, long pid, UsersSessInfo *out)
{
    Sess s[USERS_MAX_SESSIONS];
    int n = sess_load(u, s, USERS_MAX_SESSIONS);

    for (int hop = 0; hop < 64 && pid > 1; hop++) {
        for (int i = 0; i < n; i++)
            if (s[i].leader == pid) {
                sess_info(&s[i], out);
                return 0;
            }
        pid = ppid_of(u, pid);
    }
    return -1;
}

int users_mark_active(Users *u, const char *id)
{
    Sess s[USERS_MAX_SESSIONS];
    int n = sess_load(u, s, USERS_MAX_SESSIONS), rc = 0;

    for (int i = 0; i < n; i++) {
        int want = id && strcmp(s[i].id, id) == 0;

        if (s[i].active != want) {
            s[i].active = want;
            if (sess_write(u, &s[i]) < 0)
                rc = -1;
        }
    }
    return rc;
}

static const AipcMethod kMethods[] = {
    { "status",        AIPC_ACL_ANY,  0, 0, h_status,        "accounts, groups and sessions summary" },
    { "users",         AIPC_ACL_ANY,  0, 0, h_users,         "list accounts" },
    { "user",          AIPC_ACL_ANY,  1, 1, h_user,          "user NAME: details" },
    { "groups",        AIPC_ACL_ANY,  0, 0, h_groups,        "list groups" },
    { "group",         AIPC_ACL_ANY,  1, 1, h_group,         "group NAME: details" },
    { "sessions",      AIPC_ACL_ANY,  0, 0, h_sessions,      "list active sessions" },
    { "session",       AIPC_ACL_ANY,  0, 1, h_session,       "session [ID]: summary or details" },
    { "user-create",   AIPC_ACL_ROOT, 1, 4, h_user_create,   "user-create NAME [uid=N] [shell=PATH] [comment=TEXT]: locked account + private group + home" },
    { "user-delete",   AIPC_ACL_ROOT, 2, 3, h_user_delete,   "user-delete NAME confirm=yes [remove-home]" },
    { "group-create",  AIPC_ACL_ROOT, 1, 2, h_group_create,  "group-create NAME [gid=N]" },
    { "group-delete",  AIPC_ACL_ROOT, 2, 2, h_group_delete,  "group-delete NAME confirm=yes" },
    { "group-add",     AIPC_ACL_ROOT, 2, 2, h_group_add,     "group-add USER GROUP" },
    { "group-remove",  AIPC_ACL_ROOT, 2, 2, h_group_remove,  "group-remove USER GROUP" },
    { "session-open",  AIPC_ACL_ROOT, 2, 8, h_session_open,  "session-open USER TYPE [pid=N] [vt=N] [tty=T] [service=S] [authenticated=yes]: prints the new id" },
    { "session-close", AIPC_ACL_ROOT, 1, 1, h_session_close, "session-close ID" },
    { "session-lock",      AIPC_ACL_ANY,  1, 1, h_session_lock,      "session-lock ID: lock your session (the lock screen then asks for the password)" },
    { "session-unlock",    AIPC_ACL_ANY,  2, 3, h_session_unlock,    "session-unlock ID password=PW | force=yes (root): authenticates through the framework" },
    { "session-verify",    AIPC_ACL_ANY,  2, 2, h_session_verify,    "session-verify ID password=PW: re-authenticate the owner of a session" },
    { "session-terminate", AIPC_ACL_ANY,  1, 1, h_session_terminate, "session-terminate ID: owner or root; ends the leader and cleans the session's resources" },
    { "session-activate",  AIPC_ACL_ROOT, 1, 1, h_session_activate,  "session-activate ID: make it the active session of its seat" },
    { "user-passwd",       AIPC_ACL_ANY,  2, 3, h_user_passwd,       "user-passwd NAME password=NEW [old=CURRENT]: root resets; a user changes only their own with old=" },
    { "user-lock",         AIPC_ACL_ROOT, 1, 1, h_user_lock,         "user-lock NAME: disable password login (keeps the hash)" },
    { "user-unlock",       AIPC_ACL_ROOT, 1, 1, h_user_unlock,       "user-unlock NAME" },
    { "user-aging",        AIPC_ACL_ROOT, 2, 6, h_user_aging,        "user-aging NAME [min=D] [max=D] [warn=D] [inactive=D] [expire=DAY] ('never' clears)" },
    { "user-expire",       AIPC_ACL_ROOT, 1, 1, h_user_force_change, "user-expire NAME: force a password change at the next login" },
    { "user-failreset",    AIPC_ACL_ROOT, 1, 1, h_user_failreset,    "user-failreset NAME: clear the failed-login counter" },
};

static const AipcService kService = { "sessiond", kMethods, sizeof(kMethods) / sizeof(kMethods[0]), 0 };

const AipcService *users_service(void) { return &kService; }
