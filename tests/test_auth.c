/* Unit tests: the authentication framework (src/auth). Real libsodium Argon2id, a fake root, a controllable clock. */
#define _GNU_SOURCE
#include "../src/auth/auth.h"
#include "../src/ipc/aperm.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
#define CHECK(c, n) do { if (c) printf("PASS: %s\n", n); else { printf("FAIL: %s\n", n); failures++; } } while (0)

static char root[] = "/tmp/aether-auth-XXXXXX";
static char *P(const char *rel) { static char b[8][400]; static int i; i = (i + 1) % 8; snprintf(b[i], 400, "%s%s", root, rel); return b[i]; }
static void put(const char *rel, const char *txt, mode_t mode)
{
    int fd = open(P(rel), O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0 || write(fd, txt, strlen(txt)) < 0) { perror(rel); exit(2); }
    close(fd); chmod(P(rel), mode);
}
static char *slurp(const char *rel) { return aperm_read_file(P(rel), 200000, NULL, NULL, 0); }
static int has(const char *rel, const char *needle) { char *t = slurp(rel); int r = t && strstr(t, needle) != NULL; free(t); return r; }

#define T0 1800000000L          /* 2027-01-15: a fixed clock */
static AuthRequest rq(const char *svc, const char *user, time_t now)
{
    AuthRequest r = { root, svc, user, NULL, "tty-test", now };
    return r;
}
static AuthResult try(const char *svc, const char *user, const char *pw, time_t now, AuthOutcome *o)
{
    AuthRequest r = rq(svc, user, now);
    return auth_authenticate(&r, pw, o);
}
static AuthResult setpw(const char *user, const char *old, const char *pw, time_t now, AuthOutcome *o)
{
    AuthRequest r = rq("passwd", user, now);
    return auth_chauthtok(&r, old, pw, o);
}

static int mod_calls;
static AuthModRc mod_ok(AuthSess *s, const AuthArgs *a) { (void)s; (void)a; mod_calls++; return AUTH_MOD_OK; }
static AuthModRc mod_fail(AuthSess *s, const AuthArgs *a) { (void)a; mod_calls++; auth_sess_fail(s, AUTH_E_DENIED, "custom-fail", NULL); return AUTH_MOD_FAIL; }

int main(void)
{
    AuthOutcome o;
    char hash[AUTH_HASH_MAX], hash2[AUTH_HASH_MAX], err[200];
    ShadowEnt e;
    AuthAcct ac;
    AuthFailState fs;

    if (!mkdtemp(root)) { perror("mkdtemp"); return 2; }
    mkdir(P("/etc"), 0755); mkdir(P("/var"), 0755); mkdir(P("/var/lib"), 0755); mkdir(P("/var/log"), 0755);
    mkdir(P("/etc/aether"), 0755); mkdir(P("/etc/aether/auth.d"), 0755);
    put("/etc/passwd", "root:x:0:0:Root:/root:/bin/sh\nalice:x:1000:1000:A:/home/alice:/bin/sh\nbob:x:1001:1001:B:/home/bob:/bin/sh\n", 0644);
    put("/etc/shadow", "root:!::::::\nalice:!::::::\nbob:!::::::\n", 0600);

    /* ---- hashing: libsodium Argon2id, nothing home-made */
    CHECK(auth_hash_password("correct horse", hash) == 0 && strncmp(hash, "$argon2id$", 10) == 0, "hash: Argon2id string from libsodium");
    CHECK(auth_hash_password("correct horse", hash2) == 0 && strcmp(hash, hash2) != 0, "hash: salted (two hashes of one password differ)");
    CHECK(auth_verify_hash(hash, "correct horse") == 1, "verify: right password");
    CHECK(auth_verify_hash(hash, "correct horsf") == 0 && auth_verify_hash(hash, "") == 0 && auth_verify_hash(hash, NULL) == 0, "verify: wrong/empty/NULL rejected");
    CHECK(auth_verify_hash("$6$abc$def", "x") == 0 && auth_verify_hash("!", "x") == 0 && auth_verify_hash("", "") == 0, "verify: foreign, locked and empty hashes never verify");
    {
        char longpw[AUTH_PW_MAX + 10];
        memset(longpw, 'a', sizeof(longpw) - 1); longpw[sizeof(longpw) - 1] = 0;
        CHECK(auth_hash_password(longpw, hash2) < 0 && auth_verify_hash(hash, longpw) == 0, "hash: over-long password refused");
    }

    /* ---- password set + authenticate */
    CHECK(try("login", "alice", "anything", T0, &o) == AUTH_E_DENIED, "auth: a '!' (never set) account cannot log in");
    CHECK(setpw("alice", NULL, "wonderland1", T0, &o) == AUTH_OK, "chauthtok: administrator reset sets the first password");
    CHECK(shadow_get(root, "alice", &e) == 0 && strncmp(e.hash, "$argon2id$", 10) == 0 && e.lastchg == T0 / 86400, "shadow: hash and last-change day recorded");
    CHECK(!has("/etc/shadow", "wonderland1"), "shadow: the password never appears in the file");
    {
        struct stat st;
        CHECK(stat(P("/etc/shadow"), &st) == 0 && (st.st_mode & 0777) == 0600, "shadow: mode stays 0600");
    }
    CHECK(has("/etc/shadow", "bob:!::::::") && has("/etc/shadow", "root:!::::::"), "shadow: other entries untouched");
    CHECK(try("login", "alice", "wonderland1", T0, &o) == AUTH_OK, "auth: right password accepted");
    CHECK(try("login", "alice", "wonderland2", T0, &o) == AUTH_E_DENIED && strcmp(o.reason, "bad-password") == 0, "auth: wrong password rejected");
    CHECK(strstr(o.msg, "wonderland") == NULL && strcmp(o.msg, "Authentication failure.") == 0, "auth: user message is generic");
    CHECK(try("login", "alice", "", T0, &o) == AUTH_E_DENIED && try("login", "alice", NULL, T0, &o) == AUTH_E_DENIED, "auth: empty and NULL password rejected");
    CHECK(try("login", "nosuchuser", "x", T0, &o) == AUTH_E_DENIED && strcmp(o.msg, "Authentication failure.") == 0, "auth: unknown user rejected with the same message");
    CHECK(try("login", "../etc/passwd", "x", T0, &o) == AUTH_E_DENIED && try("login", "", "x", T0, &o) == AUTH_E_DENIED, "auth: hostile user names rejected");
    CHECK(try("login", "bob", "wonderland1", T0, &o) == AUTH_E_DENIED, "auth: password of another account does not work");
    CHECK(has("/var/log/aether/auth.log", "FAILED service=login user=alice") && has("/var/log/aether/auth.log", "reason=bad-password"), "log: failures are logged with the reason");
    CHECK(has("/var/log/aether/auth.log", "auth ok service=login user=alice"), "log: successes are logged");
    CHECK(!has("/var/log/aether/auth.log", "wonderland"), "log: no password ever reaches the log");
    CHECK(has("/var/log/aether/auth.log", "user=..?etc?passwd"), "log: hostile user names are sanitised");
    shadow_get(root, "alice", &e);
    snprintf(e.hash, sizeof(e.hash), "$6$salt$abcdef");
    shadow_put(root, &e, err, sizeof(err));
    CHECK(try("login", "alice", "wonderland1", T0, &o) == AUTH_E_DENIED && strcmp(o.reason, "unsupported-hash") == 0, "auth: a non-Argon2id hash is refused, not guessed");
    setpw("alice", NULL, "wonderland1", T0, &o);

    /* ---- password change by the user */
    auth_faillock_reset(root, "alice");
    CHECK(setpw("alice", "WRONG-old", "newpass-123", T0, &o) == AUTH_E_DENIED && try("login", "alice", "wonderland1", T0, &o) == AUTH_OK, "chauthtok: wrong old password changes nothing");
    CHECK(setpw("alice", "wonderland1", "short", T0, &o) == AUTH_E_POLICY && strcmp(o.reason, "too-short") == 0, "chauthtok: too short refused");
    CHECK(setpw("alice", "wonderland1", "alice", T0, &o) == AUTH_E_POLICY, "chauthtok: password equal to the user name refused");
    CHECK(setpw("alice", "wonderland1", "bad\npassword", T0, &o) == AUTH_E_POLICY, "chauthtok: control characters refused");
    CHECK(setpw("alice", "wonderland1", "newpass-123", T0 + 86400, &o) == AUTH_OK, "chauthtok: user changes own password");
    CHECK(try("login", "alice", "wonderland1", T0 + 86400, &o) == AUTH_E_DENIED && try("login", "alice", "newpass-123", T0 + 86400, &o) == AUTH_OK, "chauthtok: old password stops working, new one works");
    CHECK(setpw("nobody-here", NULL, "whatever-123", T0, &o) != AUTH_OK, "chauthtok: no entry is created for a non-account");
    CHECK(shadow_get(root, "nobody-here", &e) == 1, "shadow: still no entry for the non-account");

    /* ---- faillock */
    auth_faillock_reset(root, "bob");
    AuthRequest rb = rq("login", "bob", T0);
    CHECK(auth_chauthtok(&rb, NULL, "bobs-password", &o) == AUTH_OK, "setup: bob has a password");
    for (int i = 0; i < 4; i++)
        try("login", "bob", "wrong", T0 + i, &o);
    CHECK(try("login", "bob", "bobs-password", T0 + 5, &o) == AUTH_OK, "faillock: 4 failures then success still works");
    CHECK(auth_faillock_status(root, "bob", T0 + 5, 5, 600, &fs) == 0 && fs.failures == 0, "faillock: success resets the counter");
    for (int i = 0; i < 5; i++)
        try("login", "bob", "wrong", T0 + 10 + i, &o);
    CHECK(try("login", "bob", "bobs-password", T0 + 20, &o) == AUTH_E_LOCKED, "faillock: after 5 failures even the RIGHT password is refused");
    CHECK(strcmp(o.msg, "Account temporarily locked.") == 0, "faillock: user told the account is locked");
    CHECK(auth_account_info(root, "bob", T0 + 20, &ac) == 0 && ac.fail_locked == 1, "faillock: reported by account info");
    try("login", "bob", "wrong", T0 + 21, &o);
    CHECK(auth_faillock_status(root, "bob", T0 + 21, 5, 600, &fs) == 0 && fs.failures == 5, "faillock: attempts while locked do not extend the count");
    CHECK(try("login", "bob", "bobs-password", T0 + 14 + 601, &o) == AUTH_OK, "faillock: unlocks by itself after unlock_time");
    for (int i = 0; i < 5; i++)
        try("login", "bob", "wrong", T0 + 1000 + i, &o);
    CHECK(try("sudo", "bob", "bobs-password", T0 + 1010, &o) == AUTH_E_LOCKED, "faillock: the lockout applies to every service (shared state)");
    CHECK(auth_faillock_reset(root, "bob") == 0 && try("login", "bob", "bobs-password", T0 + 1011, &o) == AUTH_OK, "faillock: administrator reset");
    put("/etc/aether/auth.d/nroot", "auth requisite faillock deny=5\nauth required unix\n", 0644);
    for (int i = 0; i < 20; i++)
        try("nroot", "root", "wrong", T0 + 2000 + i, &o);
    CHECK(auth_faillock_status(root, "root", T0 + 2020, 5, 600, &fs) == 0 && fs.failures == 0, "faillock: root is not locked out unless the stack says even_deny_root");
    {
        struct stat st;
        char p[400];
        for (int i = 0; i < 6; i++)
            try("login", "ghost", "wrong", T0 + 3000 + i, &o);
        snprintf(p, sizeof(p), "%s/var/lib/aether/faillock/ghost", root);
        CHECK(stat(p, &st) != 0, "faillock: no state file is created for a name that is not an account");
    }

    /* ---- root with the shipped stack (even_deny_root) */
    setpw("root", NULL, "rootpass-123", T0, &o);
    for (int i = 0; i < 5; i++)
        try("login", "root", "wrong", T0 + 4000 + i, &o);
    CHECK(try("login", "root", "rootpass-123", T0 + 4010, &o) == AUTH_E_LOCKED, "faillock: shipped stacks lock root as well (temporarily)");
    CHECK(try("login", "root", "rootpass-123", T0 + 4000 + 4 + 601, &o) == AUTH_OK, "faillock: root's lock heals after unlock_time");

    /* ---- aging and expiry */
    CHECK(auth_set_aging(root, "alice", 0, 30, 7, 10, -1, err, sizeof(err)) == 0, "aging: set max 30 warn 7 inactive 10");
    CHECK(shadow_get(root, "alice", &e) == 0 && e.max == 30 && e.warn == 7 && e.inactive == 10 && e.expire == -1, "aging: stored in shadow fields");
    {
        time_t base = T0 + 86400;     /* alice changed her password on this day */
        CHECK(try("login", "alice", "newpass-123", base + 10 * 86400L, &o) == AUTH_OK && o.warn_days == -1, "expiry: inside the lifetime, no warning");
        CHECK(try("login", "alice", "newpass-123", base + 25 * 86400L, &o) == AUTH_OK && o.warn_days == 5, "expiry: warns 5 days before");
        CHECK(try("login", "alice", "newpass-123", base + 31 * 86400L, &o) == AUTH_E_PW_EXPIRED && o.must_change == 1, "expiry: expired password -> must change (credentials were right)");
        CHECK(try("login", "alice", "wrong-pass-x", base + 31 * 86400L, &o) == AUTH_E_DENIED, "expiry: wrong password is just denied, expiry not revealed");
        CHECK(try("login", "alice", "newpass-123", base + 41 * 86400L, &o) == AUTH_E_ACCT_EXPIRED, "expiry: past the inactivity period the account is closed");
        CHECK(setpw("alice", "newpass-123", "fresh-pass-99", base + 31 * 86400L, &o) == AUTH_OK, "expiry: an expired password may be used to set a new one");
        CHECK(try("login", "alice", "fresh-pass-99", base + 31 * 86400L, &o) == AUTH_OK, "expiry: the new password is valid");
        CHECK(auth_set_aging(root, "alice", -2, -1, -2, -2, (T0 / 86400) + 100, err, sizeof(err)) == 0, "aging: account expiry date");
        CHECK(try("login", "alice", "fresh-pass-99", T0 + 99 * 86400L, &o) == AUTH_OK, "expiry: before the account expiry date");
        CHECK(try("login", "alice", "fresh-pass-99", T0 + 100 * 86400L, &o) == AUTH_E_ACCT_EXPIRED, "expiry: on the account expiry date");
        CHECK(auth_set_aging(root, "alice", -2, -2, -2, -2, -1, err, sizeof(err)) == 0 && auth_set_aging(root, "alice", 0, 200000, -2, -2, -2, err, sizeof(err)) < 0, "aging: out-of-range refused");
        shadow_get(root, "alice", &e); e.lastchg = 0; shadow_put(root, &e, err, sizeof(err));
        CHECK(try("login", "alice", "fresh-pass-99", T0, &o) == AUTH_E_PW_EXPIRED, "expiry: lastchg 0 forces a change");
        setpw("alice", NULL, "again-pass-77", T0, &o);
        CHECK(try("login", "alice", "again-pass-77", T0, &o) == AUTH_OK, "expiry: reset clears the forced change");
    }

    /* ---- administrative lock */
    CHECK(auth_lock_account(root, "alice", 1, err, sizeof(err)) == 0 && try("login", "alice", "again-pass-77", T0, &o) == AUTH_E_DENIED, "lock: a locked account cannot authenticate");
    CHECK(strcmp(o.reason, "password-locked") == 0 && auth_account_info(root, "alice", T0, &ac) == 0 && ac.locked_admin, "lock: reported");
    CHECK(auth_lock_account(root, "alice", 1, err, sizeof(err)) == 0, "lock: locking twice is harmless");
    CHECK(auth_lock_account(root, "alice", 0, err, sizeof(err)) == 0 && try("login", "alice", "again-pass-77", T0, &o) == AUTH_OK, "lock: unlock restores the same password");
    CHECK(auth_lock_account(root, "carol", 1, err, sizeof(err)) < 0, "lock: unknown account refused");
    shadow_get(root, "bob", &e); snprintf(e.hash, sizeof(e.hash), "!"); shadow_put(root, &e, err, sizeof(err));
    CHECK(auth_lock_account(root, "bob", 0, err, sizeof(err)) < 0, "lock: unlocking a never-set password would make an empty password: refused");
    setpw("bob", NULL, "bobs-password", T0, &o);

    /* ---- the stack engine */
    put("/etc/aether/auth.d/deny", "auth required deny\naccount required expiry\n", 0644);
    CHECK(try("deny", "alice", "again-pass-77", T0, &o) == AUTH_E_DENIED, "stack: a deny module denies the right password");
    put("/etc/aether/auth.d/empty", "# nothing\n", 0644);
    CHECK(try("empty", "alice", "again-pass-77", T0, &o) == AUTH_E_DENIED, "stack: an empty stack fails closed");
    put("/etc/aether/auth.d/badmod", "auth required nosuchmodule\n", 0644);
    CHECK(try("badmod", "alice", "again-pass-77", T0, &o) == AUTH_E_CONFIG, "stack: an unknown module fails closed");
    put("/etc/aether/auth.d/badtype", "frobnicate required unix\n", 0644);
    CHECK(try("badtype", "alice", "again-pass-77", T0, &o) == AUTH_E_CONFIG, "stack: an unknown rule type fails closed");
    CHECK(try("nosuch-service", "alice", "again-pass-77", T0, &o) == AUTH_E_CONFIG, "stack: an unknown service without a file is refused");
    CHECK(try("Bad/Service", "alice", "again-pass-77", T0, &o) == AUTH_E_CONFIG, "stack: hostile service names refused");
    put("/etc/aether/auth.d/screenlock", "auth required deny\n", 0666);
    CHECK(try("screenlock", "alice", "again-pass-77", T0, &o) == AUTH_E_CONFIG, "stack: a world-writable stack file is refused");
    unlink(P("/etc/aether/auth.d/screenlock"));
    CHECK(try("screenlock", "alice", "again-pass-77", T0, &o) == AUTH_OK, "stack: absent file for a known service -> the built-in (secure) stack");
    CHECK(try("greeter", "alice", "bogus-guess", T0, &o) == AUTH_E_DENIED, "stack: every known service defaults to a password check");
    {
        AuthModule okm = { "testok", mod_ok, NULL, NULL, NULL }, failm = { "testfail", mod_fail, NULL, NULL, NULL };
        CHECK(auth_register_module(&okm) == 0 && auth_register_module(&failm) == 0 && auth_register_module(&okm) < 0, "modules: extra modules register once");
        AuthModule dup = { "unix", NULL, NULL, NULL, NULL };
        CHECK(auth_register_module(&dup) < 0, "modules: a built-in cannot be replaced");
        put("/etc/aether/auth.d/suff", "auth sufficient testok\nauth required deny\n", 0644);
        mod_calls = 0;
        CHECK(try("suff", "alice", "x", T0, &o) == AUTH_OK && mod_calls == 1, "stack: sufficient success ends the stack");
        put("/etc/aether/auth.d/opt", "auth optional testok\nauth required testfail\n", 0644);
        CHECK(try("opt", "alice", "x", T0, &o) == AUTH_E_DENIED && strcmp(o.reason, "custom-fail") == 0, "stack: optional never rescues a failing required module");
        put("/etc/aether/auth.d/req", "auth required testfail\nauth required testok\n", 0644);
        mod_calls = 0;
        try("req", "alice", "x", T0, &o);
        CHECK(mod_calls == 2, "stack: required failure keeps evaluating");
        put("/etc/aether/auth.d/reqt", "auth requisite testfail\nauth required testok\n", 0644);
        mod_calls = 0;
        try("reqt", "alice", "x", T0, &o);
        CHECK(mod_calls == 1, "stack: requisite failure stops at once");
        put("/etc/aether/auth.d/failsuff", "auth sufficient testfail\nauth required testok\n", 0644);
        CHECK(try("failsuff", "alice", "x", T0, &o) == AUTH_OK, "stack: a failing sufficient module is ignored");
        put("/etc/aether/auth.d/failfirst", "auth required testfail\nauth sufficient testok\n", 0644);
        CHECK(try("failfirst", "alice", "x", T0, &o) == AUTH_E_DENIED, "stack: sufficient success after a required failure does not rescue it");
    }

    /* ---- unreadable database */
    {
        char p[400];
        snprintf(p, sizeof(p), "%s/etc/shadow", root);
        unlink(p);
        CHECK(try("login", "alice", "again-pass-77", T0, &o) == AUTH_E_DENIED, "auth: missing shadow -> denied (no account has a password)");
        CHECK(auth_account_info(root, "alice", T0, &ac) == 0 && !ac.has_entry, "account info: no shadow entry reported");
    }

    printf("%s\n", failures ? "FAILURES" : "ALL PASSED (0 failures)");
    if (failures) printf("\n%d FAILURE(S)\n", failures);
    (void)system("rm -rf /tmp/aether-auth-*");
    return failures ? 1 : 0;
}
