/* auth - the Aether authentication framework. See auth.h and docs/authentication.md. */
#define _GNU_SOURCE
#include "auth.h"
#include "../ipc/aperm.h"
#include "../core/alog.h"

#include <sodium.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define SHADOW_MAX (1024 * 1024)
#define RULES_MAX  AUTH_STACK_MAX
#define ARGS_MAX   8

const char *auth_result_name(AuthResult r)
{
    static const char *const n[] = { "ok", "denied", "locked", "account-expired", "password-expired", "config", "system", "policy" };

    return (unsigned)r < sizeof(n) / sizeof(n[0]) ? n[r] : "?";
}

/* ---------------------------------------------------------------- small helpers */

static const char *rootp(const char *root) { return root ? root : ""; }

static int path_join(char *buf, size_t sz, const char *root, const char *rel)
{
    int n = snprintf(buf, sz, "%s%s", rootp(root), rel);

    return n > 0 && (size_t)n < sz ? 0 : -1;
}

static time_t now_of(const AuthRequest *rq) { return rq && rq->now ? rq->now : time(NULL); }
static long today_of(time_t now) { return (long)(now / 86400); }

static void san(const char *in, char *out, size_t sz)   /* log-safe token: allow-list, bounded */
{
    size_t i = 0;

    if (!in || !*in)
        in = "-";
    for (; in[i] && i + 1 < sz && i < 40; i++)
        out[i] = (isalnum((unsigned char)in[i]) || in[i] == '.' || in[i] == '_' || in[i] == '-') ? in[i] : '?';
    out[i] = '\0';
}

static void auth_log(const char *root, AetherLogLevel lv, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void auth_log(const char *root, AetherLogLevel lv, const char *fmt, ...)
{
    char p[300], msg[300];
    Alog l;
    va_list ap;

    if (path_join(p, sizeof(p), root, "/var/log/aether/auth.log") < 0)
        return;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    alog_init(&l, "auth", AETHER_LOG_DEBUG);
    l.mirror_fd = -1;
    if (alog_open_file(&l, p) == 0) {
        alog(&l, lv, "%s", msg);
        alog_close(&l);
    }
}

void auth_audit(const char *root, const char *fmt, ...)
{
    char p[300], msg[400];
    Alog l;
    va_list ap;

    if (path_join(p, sizeof(p), root, "/var/log/aether/audit.log") < 0)
        return;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    alog_init(&l, "audit", AETHER_LOG_DEBUG);
    l.mirror_fd = -1;
    if (alog_open_file(&l, p) == 0) {
        alog(&l, AETHER_LOG_INFO, "%s", msg);
        alog_close(&l);
    }
}

/* ---------------------------------------------------------------- hashing (libsodium) */

static int sodium_ready(void)
{
    static int st;   /* 0 unknown, 1 ready, -1 failed */

    if (st == 0)
        st = sodium_init() < 0 ? -1 : 1;
    return st > 0;
}

int auth_hash_supported(const char *hash)
{
    return hash && strncmp(hash, "$argon2id$", 10) == 0 && strlen(hash) < AUTH_HASH_MAX;
}

int auth_hash_password(const char *pw, char out[AUTH_HASH_MAX])
{
    if (!pw || !sodium_ready() || strlen(pw) > AUTH_PW_MAX)
        return -1;
    if (crypto_pwhash_str(out, pw, strlen(pw), crypto_pwhash_OPSLIMIT_INTERACTIVE, crypto_pwhash_MEMLIMIT_INTERACTIVE) != 0)
        return -1;
    return 0;
}

int auth_verify_hash(const char *hash, const char *pw)
{
    if (!pw || !auth_hash_supported(hash) || !sodium_ready() || strlen(pw) > AUTH_PW_MAX)
        return 0;
    return crypto_pwhash_str_verify(hash, pw, strlen(pw)) == 0;
}

/* Verify against a throw-away hash so that "no such user" costs the same as "wrong password". */
static void dummy_verify(const char *pw)
{
    static char dummy[AUTH_HASH_MAX];
    static int have;

    if (!have) {
        if (auth_hash_password("aether-timing-equaliser", dummy) < 0)
            return;
        have = 1;
    }
    (void)auth_verify_hash(dummy, pw ? pw : "");
}

/* ---------------------------------------------------------------- shadow database */

static int split_fields(char *line, char **f, int max)
{
    int n = 0;

    f[n++] = line;
    for (char *c = line; *c && n < max; c++)
        if (*c == ':') {
            *c = '\0';
            f[n++] = c + 1;
        }
    return n;
}

static long num_or(const char *s, long dflt)
{
    char *end;
    long v;

    if (!s || !*s)
        return dflt;
    v = strtol(s, &end, 10);
    return *end ? dflt : v;
}

static int shadow_parse(const char *line, ShadowEnt *e)
{
    char buf[1024], *f[10];
    int n;

    if (strlen(line) >= sizeof(buf))
        return -1;
    strcpy(buf, line);
    n = split_fields(buf, f, 10);
    if (n < 2 || strlen(f[0]) > 32 || strlen(f[1]) > AUTH_HASH_MAX)
        return -1;
    memset(e, 0, sizeof(*e));
    strcpy(e->name, f[0]);
    strcpy(e->hash, f[1]);
    e->lastchg = n > 2 ? num_or(f[2], -1) : -1;
    e->min = n > 3 ? num_or(f[3], -1) : -1;
    e->max = n > 4 ? num_or(f[4], -1) : -1;
    e->warn = n > 5 ? num_or(f[5], -1) : -1;
    e->inactive = n > 6 ? num_or(f[6], -1) : -1;
    e->expire = n > 7 ? num_or(f[7], -1) : -1;
    return 0;
}

static void shadow_format(const ShadowEnt *e, char *out, size_t sz)
{
    char v[6][24];
    const long f[6] = { e->lastchg, e->min, e->max, e->warn, e->inactive, e->expire };

    for (int i = 0; i < 6; i++) {
        if (f[i] < 0)
            v[i][0] = '\0';
        else
            snprintf(v[i], sizeof(v[i]), "%ld", f[i]);
    }
    snprintf(out, sz, "%s:%s:%s:%s:%s:%s:%s:%s:", e->name, e->hash, v[0], v[1], v[2], v[3], v[4], v[5]);
}

static char *shadow_read(const char *root, char *err, size_t errsz)
{
    char p[300], *t;

    if (path_join(p, sizeof(p), root, "/etc/shadow") < 0) {
        snprintf(err, errsz, "path too long");
        return NULL;
    }
    t = aperm_read_file(p, SHADOW_MAX, NULL, err, errsz);
    return t;
}

int shadow_get(const char *root, const char *user, ShadowEnt *out)
{
    char err[128], sp[300], *txt, *save = NULL, *ln;
    size_t ul = user ? strlen(user) : 0;
    int rc = 1;

    if (path_join(sp, sizeof(sp), root, "/etc/shadow") < 0)
        return -1;
    if (access(sp, F_OK) != 0)
        return errno == ENOENT ? 1 : -1;                      /* no shadow file at all: no entry */
    txt = shadow_read(root, err, sizeof(err));
    if (!txt)
        return -1;
    if (ul == 0 || ul > 32) {
        free(txt);
        return 1;
    }
    for (ln = strtok_r(txt, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save))
        if (strncmp(ln, user, ul) == 0 && ln[ul] == ':') {
            rc = shadow_parse(ln, out) == 0 ? 0 : -1;
            break;
        }
    free(txt);
    return rc;
}

static int lock_users_db(const char *root, char *err, size_t errsz)
{
    char p[300];
    int fd;

    if (path_join(p, sizeof(p), root, "/etc/.aether-users.lock") < 0) {
        snprintf(err, errsz, "path too long");
        return -1;
    }
    fd = open(p, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0 || flock(fd, LOCK_EX) < 0) {
        snprintf(err, errsz, "cannot lock the user database: %s", strerror(errno));
        if (fd >= 0)
            close(fd);
        return -1;
    }
    return fd;
}

/* Rewrite /etc/shadow with `e` (replace or append), or with the entry for e->name removed when e->hash is empty and
 * remove != 0. Serialised with users.c through /etc/.aether-users.lock. */
static int shadow_rewrite(const char *root, const ShadowEnt *e, char *err, size_t errsz)
{
    char p[300], *old, *out, *save = NULL, *ln, line[1100];
    size_t cap, used = 0, nl = strlen(e->name);
    int lk, found = 0, rc = -1;
    char rerr[128];

    if (path_join(p, sizeof(p), root, "/etc/shadow") < 0) {
        snprintf(err, errsz, "path too long");
        return -1;
    }
    lk = lock_users_db(root, err, errsz);
    if (lk < 0)
        return -1;
    old = aperm_read_file(p, SHADOW_MAX, NULL, rerr, sizeof(rerr));
    if (!old) {
        if (access(p, F_OK) == 0) {
            snprintf(err, errsz, "cannot read shadow: %s", rerr);
            goto done;
        }
        old = strdup("");
        if (!old) { snprintf(err, errsz, "out of memory"); goto done; }
    }
    cap = strlen(old) + sizeof(line) + 2;
    out = malloc(cap);
    if (!out) { free(old); snprintf(err, errsz, "out of memory"); goto done; }
    shadow_format(e, line, sizeof(line));
    for (ln = strtok_r(old, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        const char *w = ln;

        if (strncmp(ln, e->name, nl) == 0 && ln[nl] == ':') {
            w = line;
            found = 1;
        }
        used += (size_t)snprintf(out + used, cap - used, "%s\n", w);
    }
    if (!found)
        used += (size_t)snprintf(out + used, cap - used, "%s\n", line);
    rc = aperm_write_file_atomic(p, out, used, 0600, (uid_t)-1, (gid_t)-1, err, errsz);
    free(out);
    free(old);
done:
    close(lk);
    return rc;
}

int shadow_put(const char *root, const ShadowEnt *e, char *err, size_t errsz)
{
    if (!e || !aperm_valid_username(e->name) || strchr(e->hash, ':') || strchr(e->hash, '\n')) {
        snprintf(err, errsz, "invalid shadow entry");
        return -1;
    }
    return shadow_rewrite(root, e, err, errsz);
}

int auth_lock_account(const char *root, const char *user, int lock, char *err, size_t errsz)
{
    ShadowEnt e;
    int g = shadow_get(root, user, &e);

    if (g != 0) { snprintf(err, errsz, g == 1 ? "no shadow entry for %s" : "cannot read shadow", user ? user : "?"); return -1; }
    if (lock) {
        if (e.hash[0] == '!' || e.hash[0] == '*')
            return 0;                                         /* already locked / never had a password */
        if (e.hash[0] == '\0') {
            strcpy(e.hash, "!");
        } else {
            memmove(e.hash + 1, e.hash, strlen(e.hash) + 1);
            e.hash[0] = '!';
        }
    } else {
        if (e.hash[0] != '!')
            return 0;
        memmove(e.hash, e.hash + 1, strlen(e.hash));
        if (e.hash[0] == '\0') {                              /* unlocking "!" would make an empty password: refuse */
            snprintf(err, errsz, "%s has no password set; set one instead of unlocking", user);
            return -1;
        }
    }
    return shadow_put(root, &e, err, errsz);
}

int auth_set_aging(const char *root, const char *user, long min, long max, long warn, long inactive, long expire,
                   char *err, size_t errsz)
{
    ShadowEnt e;
    int g = shadow_get(root, user, &e);
    const long in[5] = { min, max, warn, inactive, expire };
    long *dst[5] = { &e.min, &e.max, &e.warn, &e.inactive, &e.expire };

    if (g != 0) { snprintf(err, errsz, g == 1 ? "no shadow entry for %s" : "cannot read shadow", user ? user : "?"); return -1; }
    for (int i = 0; i < 5; i++) {
        if (in[i] == -2)
            continue;
        if (in[i] < -1 || in[i] > 99999) { snprintf(err, errsz, "aging value out of range"); return -1; }
        *dst[i] = in[i];
    }
    return shadow_put(root, &e, err, errsz);
}

static int uid_of(const char *root, const char *user, long *uid)
{
    char p[300], *t, *save = NULL, *ln;
    size_t ul = strlen(user);
    int rc = -1;

    if (path_join(p, sizeof(p), root, "/etc/passwd") < 0)
        return -1;
    t = aperm_read_file(p, SHADOW_MAX, NULL, NULL, 0);
    if (!t)
        return -1;
    for (ln = strtok_r(t, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save))
        if (strncmp(ln, user, ul) == 0 && ln[ul] == ':') {
            char *f[8];
            int n = split_fields(ln, f, 8);

            if (n >= 3) { *uid = num_or(f[2], -1); rc = *uid >= 0 ? 0 : -1; }
            break;
        }
    free(t);
    return rc;
}

/* ---------------------------------------------------------------- faillock state */

static int fail_path(char *p, size_t sz, const char *root, const char *user)
{
    if (!aperm_valid_username(user))
        return -1;
    return path_join(p, sz, root, "/var/lib/aether/faillock/") < 0 || strlen(p) + strlen(user) + 1 > sz ? -1
           : (strcat(p, user), 0);
}

static int fail_dir_ensure(const char *root)
{
    char d[300], err[128];

    if (path_join(d, sizeof(d), root, "/var/lib/aether") < 0)
        return -1;
    (void)mkdir(d, 0755);
    if (path_join(d, sizeof(d), root, "/var/lib/aether/faillock") < 0)
        return -1;
    return aperm_ensure_dir(d, 0700, geteuid(), getegid(), err, sizeof(err));
}

static void fail_read(const char *root, const char *user, int *count, long long *last)
{
    char p[360], *t;

    *count = 0;
    *last = 0;
    if (fail_path(p, sizeof(p), root, user) < 0)
        return;
    t = aperm_read_file(p, 256, NULL, NULL, 0);
    if (!t)
        return;
    if (sscanf(t, "%d %lld", count, last) != 2 || *count < 0 || *count > 1000000) {
        *count = 0;
        *last = 0;
    }
    free(t);
}

int auth_faillock_status(const char *root, const char *user, time_t now, int deny, int unlock_time, AuthFailState *out)
{
    int cnt;
    long long last;

    memset(out, 0, sizeof(*out));
    if (!aperm_valid_username(user))
        return -1;
    fail_read(root, user, &cnt, &last);
    if (cnt > 0 && unlock_time > 0 && (long long)now - last > unlock_time)
        cnt = 0;                                              /* old failures age out */
    out->failures = cnt;
    out->last = last;
    if (deny > 0 && cnt >= deny) {
        out->locked = 1;
        out->unlock_at = unlock_time > 0 ? last + unlock_time : 0;
    }
    return 0;
}

static void fail_record(const char *root, const char *user, time_t now, int unlock_time)
{
    char p[360], buf[64], err[128];
    int cnt;
    long long last;

    if (fail_path(p, sizeof(p), root, user) < 0 || fail_dir_ensure(root) < 0)
        return;
    fail_read(root, user, &cnt, &last);
    if (cnt > 0 && unlock_time > 0 && (long long)now - last > unlock_time)
        cnt = 0;
    snprintf(buf, sizeof(buf), "%d %lld\n", cnt + 1, (long long)now);
    (void)aperm_write_file_atomic(p, buf, strlen(buf), 0600, (uid_t)-1, (gid_t)-1, err, sizeof(err));
}

int auth_faillock_reset(const char *root, const char *user)
{
    char p[360];

    if (fail_path(p, sizeof(p), root, user) < 0)
        return -1;
    return unlink(p) == 0 || errno == ENOENT ? 0 : -1;
}

/* ---------------------------------------------------------------- the stack engine */

struct AuthArgs { int n; char v[ARGS_MAX][48]; };

struct AuthSess {
    const AuthRequest *rq;
    const char        *pw, *newpw;
    time_t             now;
    AuthOutcome       *out;
    int                have_sp;
    ShadowEnt          sp;
};

const AuthRequest *auth_sess_request(const AuthSess *s) { return s->rq; }
const char *auth_sess_password(const AuthSess *s) { return s->pw; }
const char *auth_sess_newpw(const AuthSess *s) { return s->newpw; }
time_t auth_sess_now(const AuthSess *s) { return s->now; }
void auth_sess_set_warn(AuthSess *s, int d) { s->out->warn_days = d; }
void auth_sess_set_must_change(AuthSess *s) { s->out->must_change = 1; }

void auth_sess_fail(AuthSess *s, AuthResult code, const char *reason, const char *usermsg)
{
    if (s->out->code != AUTH_OK)
        return;                                               /* the first cause wins */
    s->out->code = code;
    snprintf(s->out->reason, sizeof(s->out->reason), "%.*s",
             (int)sizeof(s->out->reason) - 1, reason ? reason : "");
    snprintf(s->out->msg, sizeof(s->out->msg), "%s", usermsg ? usermsg : "Authentication failure.");
}

int auth_args_int(const AuthArgs *a, const char *key, int dflt)
{
    size_t kl = strlen(key);

    for (int i = 0; i < a->n; i++)
        if (strncmp(a->v[i], key, kl) == 0 && a->v[i][kl] == '=') {
            char *end;
            long v = strtol(a->v[i] + kl + 1, &end, 10);

            return *end || v < 0 || v > 1000000 ? dflt : (int)v;
        }
    return dflt;
}

int auth_args_flag(const AuthArgs *a, const char *flag)
{
    for (int i = 0; i < a->n; i++)
        if (strcmp(a->v[i], flag) == 0)
            return 1;
    return 0;
}

/* ---- module: unix ---- */

static AuthModRc unix_auth(AuthSess *s, const AuthArgs *a)
{
    const char *user = s->rq->user, *pw = s->pw;
    int g;

    (void)a;
    if (!pw || !*pw || strlen(pw) > AUTH_PW_MAX || !aperm_valid_username(user)) {
        dummy_verify(pw);
        auth_sess_fail(s, AUTH_E_DENIED, pw && *pw ? "bad-request" : "empty-password", NULL);
        return AUTH_MOD_FAIL;
    }
    g = shadow_get(s->rq->root, user, &s->sp);
    if (g < 0) {
        auth_sess_fail(s, AUTH_E_SYSTEM, "shadow-unreadable", "Authentication service unavailable.");
        return AUTH_MOD_FAIL;
    }
    if (g == 1) {
        dummy_verify(pw);
        auth_sess_fail(s, AUTH_E_DENIED, "unknown-user", NULL);
        return AUTH_MOD_FAIL;
    }
    s->have_sp = 1;
    if (s->sp.hash[0] == '!' || s->sp.hash[0] == '*' || s->sp.hash[0] == '\0') {
        dummy_verify(pw);
        auth_sess_fail(s, AUTH_E_DENIED, s->sp.hash[0] == '\0' ? "no-password" : "password-locked", NULL);
        return AUTH_MOD_FAIL;
    }
    if (!auth_hash_supported(s->sp.hash)) {
        dummy_verify(pw);
        auth_sess_fail(s, AUTH_E_DENIED, "unsupported-hash", NULL);
        return AUTH_MOD_FAIL;
    }
    if (!auth_verify_hash(s->sp.hash, pw)) {
        auth_sess_fail(s, AUTH_E_DENIED, "bad-password", NULL);
        return AUTH_MOD_FAIL;
    }
    return AUTH_MOD_OK;
}

static AuthModRc unix_password(AuthSess *s, const AuthArgs *a)
{
    const char *user = s->rq->user, *pw = s->newpw;
    int minlen = auth_args_int(a, "minlen", 8);
    size_t n = pw ? strlen(pw) : 0;
    ShadowEnt e;
    char err[128];
    int g;
    long today = today_of(s->now);

    if (!aperm_valid_username(user)) { auth_sess_fail(s, AUTH_E_POLICY, "bad-user", "Invalid user name."); return AUTH_MOD_FAIL; }
    if (n < (size_t)minlen) { auth_sess_fail(s, AUTH_E_POLICY, "too-short", "Password too short."); return AUTH_MOD_FAIL; }
    if (n > AUTH_PW_MAX) { auth_sess_fail(s, AUTH_E_POLICY, "too-long", "Password too long."); return AUTH_MOD_FAIL; }
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)pw[i] < 0x20 || pw[i] == 0x7f) {
            auth_sess_fail(s, AUTH_E_POLICY, "control-char", "Password may not contain control characters.");
            return AUTH_MOD_FAIL;
        }
    if (strcmp(pw, user) == 0) { auth_sess_fail(s, AUTH_E_POLICY, "same-as-user", "Password may not equal the user name."); return AUTH_MOD_FAIL; }
    g = shadow_get(s->rq->root, user, &e);
    if (g < 0) { auth_sess_fail(s, AUTH_E_SYSTEM, "shadow-unreadable", "Cannot read the password database."); return AUTH_MOD_FAIL; }
    if (g == 1) {
        long uid;

        if (uid_of(s->rq->root, user, &uid) < 0) { auth_sess_fail(s, AUTH_E_DENIED, "unknown-user", "No such user."); return AUTH_MOD_FAIL; }
        memset(&e, 0, sizeof(e));
        snprintf(e.name, sizeof(e.name), "%s", user);
        e.min = e.max = e.warn = e.inactive = e.expire = -1;
    }
    if (auth_hash_password(pw, e.hash) < 0) { auth_sess_fail(s, AUTH_E_SYSTEM, "hash-failed", "Password hashing failed."); return AUTH_MOD_FAIL; }
    e.lastchg = today > 0 ? today : 1;
    if (shadow_put(s->rq->root, &e, err, sizeof(err)) < 0) {
        auth_sess_fail(s, AUTH_E_SYSTEM, err, "Cannot write the password database.");
        return AUTH_MOD_FAIL;
    }
    sodium_memzero(e.hash, sizeof(e.hash));
    return AUTH_MOD_OK;
}

/* ---- module: expiry (account hook) ---- */

static AuthModRc expiry_account(AuthSess *s, const AuthArgs *a)
{
    long today = today_of(s->now), due;

    (void)a;
    if (!s->have_sp) {
        int g = shadow_get(s->rq->root, s->rq->user, &s->sp);

        if (g != 0) {
            auth_sess_fail(s, AUTH_E_DENIED, "no-shadow-entry", NULL);
            return AUTH_MOD_FAIL;
        }
        s->have_sp = 1;
    }
    if (s->sp.expire >= 0 && today >= s->sp.expire) {
        auth_sess_fail(s, AUTH_E_ACCT_EXPIRED, "account-expired", "Account expired.");
        return AUTH_MOD_FAIL;
    }
    if (s->sp.lastchg == 0) {                                 /* shadow(5): 0 = must change at next login */
        auth_sess_set_must_change(s);
        auth_sess_fail(s, AUTH_E_PW_EXPIRED, "must-change", "Password must be changed.");
        return AUTH_MOD_FAIL;
    }
    if (s->sp.lastchg > 0 && s->sp.max >= 0 && s->sp.max < 99999) {
        due = s->sp.lastchg + s->sp.max;
        if (today > due) {
            if (s->sp.inactive >= 0 && today > due + s->sp.inactive) {
                auth_sess_fail(s, AUTH_E_ACCT_EXPIRED, "password-inactive", "Account expired.");
                return AUTH_MOD_FAIL;
            }
            auth_sess_set_must_change(s);
            auth_sess_fail(s, AUTH_E_PW_EXPIRED, "password-expired", "Password expired.");
            return AUTH_MOD_FAIL;
        }
        if (s->sp.warn >= 0 && due - today <= s->sp.warn)
            auth_sess_set_warn(s, (int)(due - today));
    }
    return AUTH_MOD_OK;
}

/* ---- module: faillock ---- */

static AuthModRc faillock_auth(AuthSess *s, const AuthArgs *a)
{
    int deny = auth_args_int(a, "deny", 5), ut = auth_args_int(a, "unlock_time", 600);
    long uid;
    AuthFailState st;

    if (!aperm_valid_username(s->rq->user))
        return AUTH_MOD_IGNORE;
    if (!auth_args_flag(a, "even_deny_root") && uid_of(s->rq->root, s->rq->user, &uid) == 0 && uid == 0)
        return AUTH_MOD_IGNORE;
    if (auth_faillock_status(s->rq->root, s->rq->user, s->now, deny, ut, &st) == 0 && st.locked) {
        auth_sess_fail(s, AUTH_E_LOCKED, "faillock", "Account temporarily locked.");
        return AUTH_MOD_FAIL;
    }
    return AUTH_MOD_OK;
}

static void faillock_finish(AuthSess *s, const AuthArgs *a, int success)
{
    int ut = auth_args_int(a, "unlock_time", 600);
    long uid;

    if (!aperm_valid_username(s->rq->user))
        return;
    if (uid_of(s->rq->root, s->rq->user, &uid) < 0)
        return;                                               /* never create state for names that are not accounts */
    if (!auth_args_flag(a, "even_deny_root") && uid == 0)
        return;
    if (success)
        (void)auth_faillock_reset(s->rq->root, s->rq->user);
    else if (s->out->code != AUTH_E_LOCKED)                   /* a refused attempt while locked does not extend the lock */
        fail_record(s->rq->root, s->rq->user, s->now, ut);
}

static AuthModRc deny_any(AuthSess *s, const AuthArgs *a)
{
    (void)a;
    auth_sess_fail(s, AUTH_E_DENIED, "deny-module", NULL);
    return AUTH_MOD_FAIL;
}

static const AuthModule kBuiltin[] = {
    { "unix",     unix_auth,     NULL,           unix_password, NULL },
    { "faillock", faillock_auth, NULL,           NULL,          faillock_finish },
    { "expiry",   NULL,          expiry_account, NULL,          NULL },
    { "deny",     deny_any,      deny_any,       deny_any,      NULL },
};
static AuthModule kExtra[8];
static int kNExtra;

int auth_register_module(const AuthModule *m)
{
    if (!m || !m->name || !*m->name || kNExtra >= 8)
        return -1;
    for (size_t i = 0; i < sizeof(kBuiltin) / sizeof(kBuiltin[0]); i++)
        if (strcmp(kBuiltin[i].name, m->name) == 0)
            return -1;
    for (int i = 0; i < kNExtra; i++)
        if (strcmp(kExtra[i].name, m->name) == 0)
            return -1;
    kExtra[kNExtra++] = *m;
    return 0;
}

static const AuthModule *module_find(const char *name)
{
    for (size_t i = 0; i < sizeof(kBuiltin) / sizeof(kBuiltin[0]); i++)
        if (strcmp(kBuiltin[i].name, name) == 0)
            return &kBuiltin[i];
    for (int i = 0; i < kNExtra; i++)
        if (strcmp(kExtra[i].name, name) == 0)
            return &kExtra[i];
    return NULL;
}

typedef enum { T_AUTH, T_ACCOUNT, T_PASSWORD } RType;
typedef enum { C_REQUIRED, C_REQUISITE, C_SUFFICIENT, C_OPTIONAL } RControl;
typedef struct { RType type; RControl ctl; const AuthModule *mod; AuthArgs args; } Rule;
typedef struct { Rule r[RULES_MAX]; int n; } Stack;

/* Built-in stacks: identical to the files shipped in config/auth.d, used when /etc/aether/auth.d/SERVICE is absent. */
static const char kDefaultStack[] =
    "auth     requisite faillock deny=5 unlock_time=600 even_deny_root\n"
    "auth     required  unix\n"
    "account  required  expiry\n"
    "password required  unix minlen=8\n";
static const char *const kKnownServices[] = { "login", "su", "sudo", "screenlock", "greeter", "passwd", "sessiond", NULL };

static int valid_service(const char *s)
{
    size_t n = s ? strlen(s) : 0;

    if (n == 0 || n > 32)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!(islower((unsigned char)s[i]) || isdigit((unsigned char)s[i]) || s[i] == '-' || s[i] == '_'))
            return 0;
    return 1;
}

static int parse_stack(const char *text, Stack *st)
{
    char *copy = strdup(text), *save = NULL, *ln;
    int rc = 0;

    if (!copy)
        return -1;
    st->n = 0;
    for (ln = strtok_r(copy, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        char *tok[4 + ARGS_MAX], *sv2 = NULL, *t;
        int nt = 0;
        Rule *r;

        for (t = strtok_r(ln, " \t", &sv2); t && nt < 4 + ARGS_MAX; t = strtok_r(NULL, " \t", &sv2))
            tok[nt++] = t;
        if (nt == 0 || tok[0][0] == '#')
            continue;
        if (nt < 3 || st->n >= RULES_MAX) { rc = -1; break; }
        r = &st->r[st->n];
        memset(r, 0, sizeof(*r));
        if (strcmp(tok[0], "auth") == 0) r->type = T_AUTH;
        else if (strcmp(tok[0], "account") == 0) r->type = T_ACCOUNT;
        else if (strcmp(tok[0], "password") == 0) r->type = T_PASSWORD;
        else { rc = -1; break; }
        if (strcmp(tok[1], "required") == 0) r->ctl = C_REQUIRED;
        else if (strcmp(tok[1], "requisite") == 0) r->ctl = C_REQUISITE;
        else if (strcmp(tok[1], "sufficient") == 0) r->ctl = C_SUFFICIENT;
        else if (strcmp(tok[1], "optional") == 0) r->ctl = C_OPTIONAL;
        else { rc = -1; break; }
        r->mod = module_find(tok[2]);
        if (!r->mod) { rc = -1; break; }                      /* unknown module: fail closed */
        for (int i = 3; i < nt; i++) {
            if (strlen(tok[i]) >= sizeof(r->args.v[0])) { rc = -1; break; }
            strcpy(r->args.v[r->args.n++], tok[i]);
        }
        if (rc < 0)
            break;
        st->n++;
    }
    free(copy);
    return rc;
}

static int load_stack(const AuthRequest *rq, Stack *st, char *why, size_t whysz)
{
    char p[360], rel[128], *txt;
    int known = 0;

    if (!valid_service(rq->service)) { snprintf(why, whysz, "invalid service name"); return -1; }
    for (int i = 0; kKnownServices[i]; i++)
        if (strcmp(kKnownServices[i], rq->service) == 0)
            known = 1;
    snprintf(rel, sizeof(rel), "/etc/aether/auth.d/%s", rq->service);
    if (path_join(p, sizeof(p), rq->root, rel) < 0) { snprintf(why, whysz, "path too long"); return -1; }
    if (access(p, F_OK) == 0) {
        char err[128];
        uid_t trust = rootp(rq->root)[0] ? geteuid() : 0;     /* a test root is owned by the test user */

        if (aperm_check_file(p, trust, 022, err, sizeof(err)) < 0) { snprintf(why, whysz, "stack file refused: %s", err); return -1; }
        txt = aperm_read_file(p, 4096, NULL, err, sizeof(err));
        if (!txt) { snprintf(why, whysz, "stack file unreadable: %s", err); return -1; }
        if (parse_stack(txt, st) < 0) { free(txt); snprintf(why, whysz, "stack file invalid"); return -1; }
        free(txt);
        return 0;
    }
    if (!known) { snprintf(why, whysz, "no stack for service '%s'", rq->service); return -1; }
    return parse_stack(kDefaultStack, st);
}

/* Evaluate the rules of one type. Returns 1 if the stack succeeded. */
static int run_stack(const Stack *st, RType type, AuthSess *s)
{
    int failed = 0, decided = 0, oks = 0, stop = 0, rules = 0;

    for (int i = 0; i < st->n; i++)
        rules += st->r[i].type == type;
    if (rules == 0 && type == T_ACCOUNT)
        return 1;                                             /* no account rules: no extra restrictions (auth is still mandatory) */

    for (int i = 0; i < st->n && !stop; i++) {
        const Rule *r = &st->r[i];
        AuthModRc rc;
        AuthModRc (*hook)(AuthSess *, const AuthArgs *);

        if (r->type != type)
            continue;
        hook = type == T_AUTH ? r->mod->authenticate : type == T_ACCOUNT ? r->mod->account : r->mod->password;
        if (!hook)
            continue;
        {
            AuthOutcome saved = *s->out;

            rc = hook(s, &r->args);
            if (rc != AUTH_MOD_OK && (r->ctl == C_OPTIONAL || r->ctl == C_SUFFICIENT || rc == AUTH_MOD_IGNORE))
                *s->out = saved;                              /* a failure that does not decide the stack leaves no trace */
        }
        if (rc == AUTH_MOD_IGNORE)
            continue;
        if (r->ctl == C_OPTIONAL)
            continue;
        if (rc == AUTH_MOD_OK) {
            oks++;
            if (r->ctl == C_SUFFICIENT && !failed) { decided = 1; stop = 1; }
        } else if (r->ctl == C_REQUIRED || r->ctl == C_REQUISITE) {
            failed = 1;
            if (r->ctl == C_REQUISITE)
                stop = 1;
        }
    }
    (void)decided;
    return !failed && oks > 0;                                /* an empty or all-ignored stack never succeeds */
}

static void run_finish(const Stack *st, RType type, AuthSess *s, int success)
{
    for (int i = 0; i < st->n; i++)
        if (st->r[i].type == type && st->r[i].mod->finish)
            st->r[i].mod->finish(s, &st->r[i].args, success);
}

static void outcome_init(AuthOutcome *o)
{
    memset(o, 0, sizeof(*o));
    o->warn_days = -1;
}

static void log_outcome(const AuthRequest *rq, const char *what, const AuthOutcome *o)
{
    char u[48], ru[48], org[48], svc[48];

    san(rq->user, u, sizeof(u));
    san(rq->ruser ? rq->ruser : rq->user, ru, sizeof(ru));
    san(rq->origin, org, sizeof(org));
    san(rq->service, svc, sizeof(svc));
    if (o->code == AUTH_OK)
        auth_log(rq->root, AETHER_LOG_INFO, "%s ok service=%s user=%s by=%s origin=%s", what, svc, u, ru, org);
    else
        auth_log(rq->root, AETHER_LOG_WARN, "%s FAILED service=%s user=%s by=%s origin=%s result=%s reason=%s",
                 what, svc, u, ru, org, auth_result_name(o->code), o->reason[0] ? o->reason : "-");
}

static AuthResult fail_config(const AuthRequest *rq, AuthOutcome *out, const char *why)
{
    out->code = AUTH_E_CONFIG;
    snprintf(out->reason, sizeof(out->reason), "%.*s",
             (int)sizeof(out->reason) - 1, why);
    snprintf(out->msg, sizeof(out->msg), "Authentication is misconfigured.");
    log_outcome(rq, "auth", out);
    return out->code;
}

AuthResult auth_authenticate(const AuthRequest *rq, const char *password, AuthOutcome *out)
{
    Stack st;
    AuthSess s;
    char why[200];
    int ok;

    outcome_init(out);
    if (!rq || !rq->user) {
        out->code = AUTH_E_DENIED;
        snprintf(out->msg, sizeof(out->msg), "Authentication failure.");
        return out->code;
    }
    if (load_stack(rq, &st, why, sizeof(why)) < 0)
        return fail_config(rq, out, why);
    memset(&s, 0, sizeof(s));
    s.rq = rq;
    s.pw = password;
    s.now = now_of(rq);
    s.out = out;
    ok = run_stack(&st, T_AUTH, &s);
    if (!ok && out->code == AUTH_OK)
        auth_sess_fail(&s, AUTH_E_DENIED, "stack-failed", NULL);
    run_finish(&st, T_AUTH, &s, ok);
    if (ok) {
        ok = run_stack(&st, T_ACCOUNT, &s);
        if (!ok && out->code == AUTH_OK)
            auth_sess_fail(&s, AUTH_E_DENIED, "account-stack-failed", NULL);
    }
    if (!ok && out->code == AUTH_OK)
        out->code = AUTH_E_DENIED;
    log_outcome(rq, "auth", out);
    return out->code;
}

AuthResult auth_chauthtok(const AuthRequest *rq, const char *old, const char *newpw, AuthOutcome *out)
{
    Stack st;
    AuthSess s;
    char why[200];

    outcome_init(out);
    if (!rq || !rq->user || !newpw) {
        out->code = AUTH_E_POLICY;
        snprintf(out->msg, sizeof(out->msg), "Invalid request.");
        return out->code;
    }
    if (old) {
        AuthResult r = auth_authenticate(rq, old, out);

        if (r != AUTH_OK && r != AUTH_E_PW_EXPIRED)           /* an expired password may still be used to change itself */
            return r;
        outcome_init(out);
    }
    if (load_stack(rq, &st, why, sizeof(why)) < 0)
        return fail_config(rq, out, why);
    memset(&s, 0, sizeof(s));
    s.rq = rq;
    s.newpw = newpw;
    s.now = now_of(rq);
    s.out = out;
    if (!run_stack(&st, T_PASSWORD, &s) && out->code == AUTH_OK)
        auth_sess_fail(&s, AUTH_E_POLICY, "password-stack-failed", "Password change refused.");
    log_outcome(rq, old ? "chauthtok(self)" : "chauthtok(reset)", out);
    return out->code;
}

int auth_account_info(const char *root, const char *user, time_t now, AuthAcct *out)
{
    ShadowEnt e;
    AuthFailState st;
    int g;

    memset(out, 0, sizeof(*out));
    out->lastchg = out->max = out->warn = out->inactive = out->expire = -1;
    g = shadow_get(root, user, &e);
    if (g < 0)
        return -1;
    if (g == 0) {
        out->has_entry = 1;
        out->locked_admin = e.hash[0] == '!' && e.hash[1] != '\0';
        out->no_password = e.hash[0] == '\0' || e.hash[0] == '*' || (e.hash[0] == '!' && e.hash[1] == '\0');
        out->password_set = !out->no_password;
        out->lastchg = e.lastchg;
        out->max = e.max;
        out->warn = e.warn;
        out->inactive = e.inactive;
        out->expire = e.expire;
    }
    if (auth_faillock_status(root, user, now ? now : time(NULL), 5, 600, &st) == 0) {
        out->failures = st.failures;
        out->fail_locked = st.locked;
    }
    return 0;
}
