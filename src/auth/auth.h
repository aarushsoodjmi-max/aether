/*
 * auth - the one authentication framework of Aether OS (docs/authentication.md).
 *
 * Every program that asks "is this person who they claim to be?" calls this library: login, the screen lock,
 * su, sudo (aether-priv), the graphical greeter, `aether user passwd` (through sessiond). There is no second
 * implementation. What differs between applications is only the *service name*, which selects a module stack
 * from /etc/aether/auth.d/SERVICE (or, if that file is absent, a built-in stack that equals the shipped one;
 * an unknown service with no file is refused, never permitted).
 *
 * Why an Aether-defined framework and not PAM: Aether images are static, single-binary-per-tool builds with no
 * dynamic loader policy, no glibc NSS and no dlopen; PAM is built on all three. The stack syntax and the
 * module hooks below deliberately follow PAM's model (type, control flag, module, arguments), so a PAM bridge
 * module could be added later without touching any caller. See docs/authentication.md.
 *
 * Password hashing is NOT implemented here: it is libsodium's Argon2id (crypto_pwhash_str*), the vetted
 * upstream library that aether-pm already pins. The hash string in /etc/shadow is libsodium's "$argon2id$..." form.
 *
 * Stack file syntax (one rule per line, '#' comments):
 *     TYPE     CONTROL    MODULE  [ARG | KEY=VALUE]...
 *     auth     requisite  faillock deny=5 unlock_time=600 even_deny_root
 *     auth     required   unix
 *     account  required   expiry
 *     password required   unix minlen=8
 * TYPE: auth | account | password.  CONTROL: required (run on, fail at the end) | requisite (fail at once) |
 * sufficient (success ends a stack that has not failed yet) | optional (result ignored).
 * Modules shipped: unix (shadow + Argon2id), faillock (lockout after repeated failures), expiry (account and
 * password aging), deny (always fails). An unknown module, a bad rule or an empty stack fails closed.
 */
#ifndef AETHER_AUTH_H
#define AETHER_AUTH_H

#include <stddef.h>
#include <time.h>

#define AUTH_PW_MAX      256        /* longest password accepted anywhere (bytes) */
#define AUTH_HASH_MAX    128        /* crypto_pwhash_STRBYTES */
#define AUTH_MSG_MAX     96
#define AUTH_STACK_MAX   16

typedef enum {
    AUTH_OK = 0,
    AUTH_E_DENIED,          /* wrong password, unknown user, locked password, empty password: indistinguishable to the caller */
    AUTH_E_LOCKED,          /* too many failures: the account is temporarily locked (faillock) */
    AUTH_E_ACCT_EXPIRED,    /* account expired, or password expired past its inactivity period */
    AUTH_E_PW_EXPIRED,      /* credentials are right, but the password must be changed before use (outcome.must_change) */
    AUTH_E_CONFIG,          /* the stack or a module is invalid: fail closed */
    AUTH_E_SYSTEM,          /* I/O or crypto failure */
    AUTH_E_POLICY           /* chauthtok: new password refused (too short ...) */
} AuthResult;

const char *auth_result_name(AuthResult r);

typedef struct {
    const char *root;       /* path prefix for /etc, /var ("" or NULL = the real system) */
    const char *service;    /* login, su, sudo, screenlock, greeter, passwd ... [a-z0-9_-]{1,32} */
    const char *user;       /* the account whose credentials are checked */
    const char *ruser;      /* who is asking (for the log); NULL = same as user */
    const char *origin;     /* tty / socket / "-" (for the log only) */
    time_t      now;        /* 0 = the real clock (tests set it) */
} AuthRequest;

typedef struct {
    AuthResult code;
    char       reason[AUTH_MSG_MAX];   /* precise cause, for the log only: never show it to an unauthenticated caller */
    char       msg[AUTH_MSG_MAX];      /* safe text for the user */
    int        must_change;            /* password expired: change it (code is then AUTH_E_PW_EXPIRED) */
    int        warn_days;              /* >= 0: password expires in that many days; -1 none */
} AuthOutcome;

/* ---- the framework -------------------------------------------------------------------------------------- */

/* Run the `auth` stack, then the `account` stack, for rq->service. Never prints, never prompts. Every outcome is
 * logged to <root>/var/log/aether/auth.log (user names are sanitised; the password never is logged). */
AuthResult auth_authenticate(const AuthRequest *rq, const char *password, AuthOutcome *out);

/* Change a password. `old` != NULL: first authenticate the user with `old` under rq->service (the caller is the
 * user changing their own password); `old` == NULL: an administrator reset: the CALLER must have verified that
 * the requester is root (sessiond does). Then the `password` stack runs (policy, hash, shadow update). */
AuthResult auth_chauthtok(const AuthRequest *rq, const char *old, const char *newpw, AuthOutcome *out);

/* Security audit trail shared by every privileged component (sessiond, aether-priv, the seat): one line per event to
 * <root>/var/log/aether/audit.log, mode 0640. Control characters are replaced; never log secrets. */
void auth_audit(const char *root, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* ---- module interface (a module is a table of hooks; all optional) --------------------------------------- */

typedef enum { AUTH_MOD_OK = 0, AUTH_MOD_FAIL, AUTH_MOD_IGNORE } AuthModRc;

typedef struct AuthSess AuthSess;
typedef struct AuthArgs AuthArgs;

typedef struct {
    const char *name;
    AuthModRc (*authenticate)(AuthSess *s, const AuthArgs *a);
    AuthModRc (*account)(AuthSess *s, const AuthArgs *a);
    AuthModRc (*password)(AuthSess *s, const AuthArgs *a);
    /* After the whole auth stack: success is the verdict of that stack. Lets faillock count failures. */
    void      (*finish)(AuthSess *s, const AuthArgs *a, int success);
} AuthModule;

/* Hooks use these to read the request and report a cause. */
const AuthRequest *auth_sess_request(const AuthSess *s);
const char        *auth_sess_password(const AuthSess *s);        /* the secret under test (NULL in account hooks) */
const char        *auth_sess_newpw(const AuthSess *s);           /* chauthtok */
time_t             auth_sess_now(const AuthSess *s);
void               auth_sess_fail(AuthSess *s, AuthResult code, const char *reason, const char *usermsg);
void               auth_sess_set_warn(AuthSess *s, int days);
void               auth_sess_set_must_change(AuthSess *s);
int                auth_args_int(const AuthArgs *a, const char *key, int dflt);
int                auth_args_flag(const AuthArgs *a, const char *flag);

/* Extra modules (tests, future bridges). At most 8; the name must be unique. 0 or -1. */
int auth_register_module(const AuthModule *m);

/* ---- shadow database (fields as in shadow(5); -1 = empty) ------------------------------------------------ */

typedef struct {
    char name[33];
    char hash[AUTH_HASH_MAX + 2];     /* includes a leading '!' when administratively locked */
    long lastchg, min, max, warn, inactive, expire;   /* days since the epoch; max/min/warn/inactive are day counts */
} ShadowEnt;

int  shadow_get(const char *root, const char *user, ShadowEnt *out);          /* 0 found, 1 no entry, -1 error */
/* Replace the entry (add it when missing), under the same lock and atomic rename as the user database. 0 or -1. */
int  shadow_put(const char *root, const ShadowEnt *e, char *err, size_t errsz);
/* "!" prefix handling: 0 or -1 (no such user/entry). Locking a never-set (`!`) password is a no-op that succeeds. */
int  auth_lock_account(const char *root, const char *user, int lock, char *err, size_t errsz);
/* Aging: any of max/min/warn/inactive/expire may be given; the -2 value leaves a field unchanged, -1 clears it. */
int  auth_set_aging(const char *root, const char *user, long min, long max, long warn, long inactive, long expire,
                    char *err, size_t errsz);

/* Hash helpers over libsodium (exposed for unit tests and the user database). */
int  auth_hash_password(const char *pw, char out[AUTH_HASH_MAX]);             /* 0 or -1 */
int  auth_verify_hash(const char *hash, const char *pw);                     /* 1 match, 0 no */
int  auth_hash_supported(const char *hash);                                  /* "$argon2id$..." */

/* faillock state, root-only files under <root>/var/lib/aether/faillock/USER */
typedef struct { int failures; long long last; int locked; long long unlock_at; } AuthFailState;
int  auth_faillock_status(const char *root, const char *user, time_t now, int deny, int unlock_time, AuthFailState *out);
int  auth_faillock_reset(const char *root, const char *user);

/* Account summary for `aether user show` and the audit report. */
typedef struct {
    int has_entry, locked_admin, no_password, password_set;
    long lastchg, max, warn, inactive, expire;
    int failures, fail_locked;
} AuthAcct;
int  auth_account_info(const char *root, const char *user, time_t now, AuthAcct *out);

#endif
