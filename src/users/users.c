/* users - user, group and session management. See users.h and docs/users-sessions.md. */
#define _GNU_SOURCE
#include "users.h"
#include "../ipc/aperm.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define FILE_MAX (1024 * 1024)
#define LINE_MAX_LEN 2000

struct Users {
    char   root[256];
    time_t last_prune;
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
    if (h[0] == '!' || h[0] == '*')
        snprintf(out, sz, "locked");
    else if (h[0] == ':' || h[0] == '\0')
        snprintf(out, sz, "empty-password");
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
    char id[16], user[33], type[12];
    unsigned uid;
    long leader;
    unsigned long long lstart;
    long long started;
} Sess;

static int proc_start(const Users *u, long pid, unsigned long long *st)
{
    char p[320], *txt, *cp;
    unsigned long long v = 0;
    int ok;

    snprintf(p, sizeof(p), "%s/proc/%ld/stat", u->root, pid);
    txt = aperm_read_file(p, 4096, NULL, NULL, 0);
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
    }
    free(copy);
    return have == 7 ? 0 : -1;
}

static int sess_cmp(const void *a, const void *b)
{
    long x = strtol(((const Sess *)a)->id + 1, NULL, 10), y = strtol(((const Sess *)b)->id + 1, NULL, 10);

    return x < y ? -1 : x > y;
}

/* Load live sessions sorted by id; records whose leader is gone are removed (best effort) and hidden. */
static int sess_load(const Users *u, Sess *out, int max)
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

            if (s.leader > 0 && (proc_start(u, s.leader, &st) < 0 || st != s.lstart))
                unlink(path);                    /* leader exited: the session is over */
            else
                out[n++] = s;
        }
        free(txt);
    }
    closedir(d);
    qsort(out, (size_t)n, sizeof(Sess), sess_cmp);
    return n;
}

static int sessions_for_uid(const Users *u, unsigned uid)
{
    Sess s[USERS_MAX_SESSIONS];
    int n = sess_load(u, s, USERS_MAX_SESSIONS), c = 0;

    for (int i = 0; i < n; i++)
        if (s[i].uid == uid)
            c++;
    return c;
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
    rl(r, "account is LOCKED: Aether v0.3 provides no password authentication");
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

static int h_sessions(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Sess s[USERS_MAX_SESSIONS];
    int n = sess_load(ctx, s, USERS_MAX_SESSIONS);

    (void)who; (void)argc; (void)argv;
    if (n == 0) {
        rl(r, "(no active sessions)");
        return 0;
    }
    rl(r, "%-7s %-14s %-6s %-10s %-8s %s", "ID", "USER", "UID", "TYPE", "LEADER", "STARTED");
    for (int i = 0; i < n; i++) {
        char t[40], ld[24];

        fmt_utc(s[i].started, t, sizeof(t));
        if (s[i].leader > 0)
            snprintf(ld, sizeof(ld), "%ld", s[i].leader);
        else
            snprintf(ld, sizeof(ld), "-");
        rl(r, "%-7s %-14s %-6u %-10s %-8s %s", s[i].id, s[i].user, s[i].uid, s[i].type, ld, t);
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
            rl(r, "started: %s", t);
            return 0;
        }
    return aipc_fail(r, AIPC_E_NOT_FOUND, "no such session: %s", argv[0]);
}

static int h_session_open(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    Users *u = ctx;
    Sess s[USERS_MAX_SESSIONS];
    Db db;
    UserEnt ue;
    char err[300], dir[300], run[300], path[400], rec[400];
    long pid = 0;
    unsigned long long lstart = 0;
    int n, next = 1, lk, rc = 0;

    (void)who;
    if (!aperm_valid_username(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid user name");
    if (strcmp(argv[1], "graphical") != 0 && strcmp(argv[1], "console") != 0 && strcmp(argv[1], "service") != 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "type must be graphical, console or service");
    if (argc == 3) {
        char *end;

        if (strncmp(argv[2], "pid=", 4) != 0)
            return aipc_fail(r, AIPC_E_INVALID_ARG, "expected pid=N");
        errno = 0;
        pid = strtol(argv[2] + 4, &end, 10);
        if (errno || *end || !argv[2][4] || pid < 1 || pid > 4194304)
            return aipc_fail(r, AIPC_E_INVALID_ARG, "pid must be 1..4194304");
        if (proc_start(u, pid, &lstart) < 0)
            return aipc_fail(r, AIPC_E_NOT_FOUND, "no such process: %ld", pid);
    }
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
    }
    P(run, sizeof(run), u, "/run/aether");
    sess_dir(u, dir, sizeof(dir));
    if (aperm_ensure_dir(run, APERM_MODE_RUNDIR, geteuid(), getegid(), err, sizeof(err)) < 0 ||
        aperm_ensure_dir(dir, APERM_MODE_RUNDIR, geteuid(), getegid(), err, sizeof(err)) < 0) {
        rc = aipc_fail(r, AIPC_E_FAILED, "%s", err);
        goto out;
    }
    snprintf(path, sizeof(path), "%s/s%d.session", dir, next);
    snprintf(rec, sizeof(rec), "USER=%s\nUID=%u\nTYPE=%s\nLEADER=%ld\nLEADER_START=%llu\nSTARTED=%lld\n",
             ue.name, ue.uid, argv[1], pid, lstart, (long long)time(NULL));
    if (aperm_write_file_atomic(path, rec, strlen(rec), 0644, (uid_t)-1, (gid_t)-1, err, sizeof(err)) < 0) {
        rc = aipc_fail(r, AIPC_E_FAILED, "%s", err);
        goto out;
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

    (void)who; (void)argc;
    if (!valid_sid(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid session id");
    sess_dir(u, dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s/%s.session", dir, argv[0]);
    if (unlink(path) < 0)
        return errno == ENOENT ? aipc_fail(r, AIPC_E_NOT_FOUND, "no such session: %s", argv[0])
                               : aipc_fail(r, AIPC_E_FAILED, "cannot close %s: %s", argv[0], strerror(errno));
    rl(r, "closed session %s", argv[0]);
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
            if (strcmp(st, "locked") == 0) locked++; else other++;
        }
    rl(r, "accounts: %d (%d regular, %d system); groups: %d", reg + sys, reg, sys, db.gr.n);
    rl(r, "locked accounts: %d; others (no shadow entry or externally managed): %d", locked, other);
    rl(r, "sessions: %d active", sess_load(u, s, USERS_MAX_SESSIONS));
    rl(r, "password authentication: not provided by Aether (accounts created by Aether are locked)");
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

void users_tick(Users *u)
{
    Sess s[USERS_MAX_SESSIONS];
    time_t now = time(NULL);

    if (now - u->last_prune < 5)
        return;
    u->last_prune = now;
    (void)sess_load(u, s, USERS_MAX_SESSIONS);       /* loading removes records of exited leaders */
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
    { "session-open",  AIPC_ACL_ROOT, 2, 3, h_session_open,  "session-open USER TYPE [pid=N]: prints the new id" },
    { "session-close", AIPC_ACL_ROOT, 1, 1, h_session_close, "session-close ID" },
};

static const AipcService kService = { "sessiond", kMethods, sizeof(kMethods) / sizeof(kMethods[0]), 0 };

const AipcService *users_service(void) { return &kService; }
