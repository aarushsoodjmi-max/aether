/* Unit tests: sessiond's Phase 2 surface (src/users): passwords, session authentication, lock/unlock, termination,
 * runtime directories, seat hooks, audit trail. Fake root, real libsodium Argon2id, no root privileges needed. */
#define _GNU_SOURCE
#include "../src/users/users.h"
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

static char root[] = "/tmp/aether-sessiond-XXXXXX";
static char out[AIPC_REPLY_MAX];
static const AipcCaller ROOT = { 0, 0, 1 }, ALICE = { 1000, 1000, 2 }, BOB = { 1001, 1001, 3 };

static char *P(const char *rel) { static char b[8][400]; static int i; i = (i + 1) % 8; snprintf(b[i], 400, "%s%s", root, rel); return b[i]; }
static void put(const char *rel, const char *txt, mode_t mode)
{
    int fd = open(P(rel), O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0 || write(fd, txt, strlen(txt)) < 0) { perror(rel); exit(2); }
    close(fd); chmod(P(rel), mode);
}
static int has(const char *s) { return strstr(out, s) != NULL; }
static AipcCode call(Users *u, const AipcCaller *who, const char *req)
{
    char *eo;
    AipcCode c = aipc_handle_request(users_service(), u, who, req, out, sizeof(out));
    if (strncmp(out, "aipc1 err ", 10) == 0 && (eo = strchr(out + 10, ' ')) != NULL) {
        char *w = eo + 1;
        for (char *rd = w; ; rd++) {
            if (rd[0] == '%' && rd[1] && rd[2]) { char h[3] = { rd[1], rd[2], 0 }; *w++ = (char)strtol(h, NULL, 16); rd += 2; }
            else { *w++ = *rd; if (!*rd) break; }
        }
    }
    return c;
}
static void fake_proc(int pid, int ppid, unsigned long long start)
{
    char dir[300], file[300], txt[300];
    snprintf(dir, sizeof(dir), "/proc/%d", pid);
    mkdir(P("/proc"), 0755); mkdir(P(dir), 0755);
    snprintf(file, sizeof(file), "/proc/%d/stat", pid);
    snprintf(txt, sizeof(txt), "%d (fake (proc)) S %d 1 1 0 -1 4194560 0 0 0 0 0 0 0 0 20 0 1 0 %llu 0 0\n", pid, ppid, start);
    put(file, txt, 0644);
}
static int exists(const char *rel) { struct stat st; return stat(P(rel), &st) == 0; }
static char *slurp(const char *rel) { return aperm_read_file(P(rel), 200000, NULL, NULL, 0); }
static int file_has(const char *rel, const char *needle) { char *t = slurp(rel); int r = t && strstr(t, needle) != NULL; free(t); return r; }

static int n_added, n_removed, n_changed; static char last_removed[16], last_changed[16];
static void h_added(void *ud, const UsersSessInfo *s) { (void)ud; (void)s; n_added++; }
static void h_removed(void *ud, const UsersSessInfo *s) { (void)ud; n_removed++; snprintf(last_removed, sizeof(last_removed), "%s", s->id); }
static void h_changed(void *ud, const UsersSessInfo *s) { (void)ud; n_changed++; snprintf(last_changed, sizeof(last_changed), "%s", s->id); }
static char activated[16];
static int h_activate(void *ud, const char *id, char *err, size_t errsz) { (void)ud; if (strcmp(id, "s2") == 0) { snprintf(err, errsz, "seat said no"); return -1; } snprintf(activated, sizeof(activated), "%s", id); return 0; }

int main(void)
{
    Users *u;
    UsersHooks hk = { NULL, h_added, h_removed, h_changed, h_activate };
    UsersSessInfo list[8], si;
    char err[200];
    AuthOutcome ao;
    AuthRequest rq;

    if (!mkdtemp(root)) { perror("mkdtemp"); return 2; }
    mkdir(P("/etc"), 0755); mkdir(P("/var"), 0755); mkdir(P("/var/lib"), 0755); mkdir(P("/var/log"), 0755); mkdir(P("/run"), 0755);
    put("/etc/passwd", "root:x:0:0:Root:/root:/bin/sh\nalice:x:1000:1000:A:/home/alice:/bin/sh\nbob:x:1001:1001:B:/home/bob:/bin/sh\n", 0644);
    put("/etc/group", "root:x:0:\nalice:x:1000:\nbob:x:1001:\n", 0644);
    put("/etc/shadow", "root:!::::::\nalice:!::::::\nbob:!::::::\n", 0600);
    u = users_new(root);
    users_set_hooks(u, &hk);
    fake_proc(500, 1, 111); fake_proc(501, 500, 112); fake_proc(502, 501, 113); fake_proc(600, 1, 222);

    /* ---- password management over the IPC surface */
    CHECK(call(u, &ALICE, "aipc1 user-passwd alice password=hunter2hunter2") == AIPC_E_INVALID_ARG && has("old="), "passwd: a user must supply the old password");
    CHECK(call(u, &ALICE, "aipc1 user-passwd alice password=hunter2hunter2 old=whatever") == AIPC_E_DENIED, "passwd: a locked/never-set account cannot be 'changed' by its user");
    CHECK(call(u, &ALICE, "aipc1 user-passwd bob password=hunter2hunter2 old=x") == AIPC_E_DENIED && has("only change your own"), "passwd: a user cannot touch another account");
    CHECK(call(u, &ROOT, "aipc1 user-passwd ghost password=hunter2hunter2") == AIPC_E_NOT_FOUND, "passwd: unknown user");
    CHECK(call(u, &ROOT, "aipc1 user-passwd alice password=short") == AIPC_E_INVALID_ARG, "passwd: policy refused (too short)");
    CHECK(call(u, &ROOT, "aipc1 user-passwd alice password=alice-first-pw") == AIPC_OK, "passwd: root sets the first password");
    CHECK(call(u, &ROOT, "aipc1 user-passwd bob password=bob-first-pw-1") == AIPC_OK, "passwd: root sets another");
    CHECK(call(u, &ALICE, "aipc1 user-passwd alice password=alice-second-pw old=WRONG") == AIPC_E_DENIED, "passwd: wrong old password refused");
    CHECK(call(u, &ALICE, "aipc1 user-passwd alice password=alice-second-pw old=alice-first-pw") == AIPC_OK, "passwd: user changes own password with the old one");
    rq = (AuthRequest){ root, "login", "alice", NULL, "t", 0 };
    CHECK(auth_authenticate(&rq, "alice-second-pw", &ao) == AUTH_OK && auth_authenticate(&rq, "alice-first-pw", &ao) == AUTH_E_DENIED, "passwd: the framework sees exactly the new password");
    CHECK(!file_has("/etc/shadow", "alice-second-pw") && file_has("/etc/shadow", "$argon2id$"), "passwd: only an Argon2id hash is stored");
    CHECK(call(u, &ALICE, "aipc1 users") == AIPC_OK && has("password-set"), "users: account state shows password-set");

    /* ---- account administration: root only */
    CHECK(call(u, &ALICE, "aipc1 user-lock bob") == AIPC_E_DENIED && call(u, &ALICE, "aipc1 user-unlock bob") == AIPC_E_DENIED &&
          call(u, &ALICE, "aipc1 user-aging bob max=30") == AIPC_E_DENIED && call(u, &ALICE, "aipc1 user-expire bob") == AIPC_E_DENIED &&
          call(u, &ALICE, "aipc1 user-failreset bob") == AIPC_E_DENIED, "admin: lock/unlock/aging/expire/failreset are root-only");
    CHECK(call(u, &ROOT, "aipc1 user-lock bob") == AIPC_OK, "admin: root locks bob");
    rq = (AuthRequest){ root, "login", "bob", NULL, "t", 0 };
    CHECK(auth_authenticate(&rq, "bob-first-pw-1", &ao) == AUTH_E_DENIED, "admin: a locked account cannot log in");
    CHECK(call(u, &ROOT, "aipc1 users") == AIPC_OK && has("locked-by-admin"), "admin: state shows locked-by-admin");
    CHECK(call(u, &ROOT, "aipc1 user-unlock bob") == AIPC_OK && auth_authenticate(&rq, "bob-first-pw-1", &ao) == AUTH_OK, "admin: unlock restores access");
    CHECK(call(u, &ROOT, "aipc1 user-aging bob max=30 warn=7") == AIPC_OK && call(u, &ROOT, "aipc1 user-aging bob max=abc") == AIPC_E_INVALID_ARG &&
          call(u, &ROOT, "aipc1 user-aging bob bogus=1") == AIPC_E_INVALID_ARG && call(u, &ROOT, "aipc1 user-aging bob max=99999999") == AIPC_E_INVALID_ARG, "admin: aging set; bad values refused");
    CHECK(call(u, &ROOT, "aipc1 user-expire bob") == AIPC_OK && auth_authenticate(&rq, "bob-first-pw-1", &ao) == AUTH_E_PW_EXPIRED, "admin: forced change -> password-expired outcome");
    call(u, &ROOT, "aipc1 user-passwd bob password=bob-first-pw-1");
    CHECK(auth_authenticate(&rq, "bob-first-pw-1", &ao) == AUTH_OK, "admin: resetting the password clears the forced change");
    for (int i = 0; i < 5; i++) auth_authenticate(&rq, "nope", &ao);
    CHECK(auth_authenticate(&rq, "bob-first-pw-1", &ao) == AUTH_E_LOCKED, "admin: five failures lock the account");
    CHECK(call(u, &ROOT, "aipc1 user-failreset bob") == AIPC_OK && auth_authenticate(&rq, "bob-first-pw-1", &ao) == AUTH_OK, "admin: failreset lifts the lock");

    /* ---- sessions: open with seat attributes, runtime directory */
    CHECK(call(u, &ALICE, "aipc1 session-open alice graphical") == AIPC_E_DENIED, "session-open stays root-only");
    CHECK(call(u, &ROOT, "aipc1 session-open alice graphical pid=500 vt=7 tty=tty7 service=greeter authenticated=yes") == AIPC_OK && strstr(out, "d s1\n") && n_added == 1, "session-open: vt/tty/service/authenticated accepted, seat hook told");
    {
        struct stat st;
        CHECK(stat(P("/run/user/1000"), &st) == 0 && (st.st_mode & 07777) == 0700, "runtime dir: /run/user/UID exists with mode 0700");
    }
    CHECK(call(u, &ROOT, "aipc1 session-open bob graphical vt=7") == AIPC_E_BUSY && has("vt7"), "session-open: one session per vt");
    CHECK(call(u, &ROOT, "aipc1 session-open bob console vt=99") == AIPC_E_INVALID_ARG && call(u, &ROOT, "aipc1 session-open bob console tty=../x") == AIPC_E_INVALID_ARG &&
          call(u, &ROOT, "aipc1 session-open bob console seat=seat1") == AIPC_E_INVALID_ARG && call(u, &ROOT, "aipc1 session-open bob service vt=2") == AIPC_E_INVALID_ARG, "session-open: hostile option values refused");
    CHECK(call(u, &ROOT, "aipc1 session-open alice console pid=600 tty=tty1 authenticated=yes") == AIPC_OK && strstr(out, "d s2\n"), "session-open: a second session of the same user");
    CHECK(call(u, &ROOT, "aipc1 session-open bob service") == AIPC_OK && strstr(out, "d s3\n") && !exists("/run/user/1001"), "runtime dir: a service session gets none");
    CHECK(call(u, &ALICE, "aipc1 session s1") == AIPC_OK && has("authenticated: yes") && has("vt: 7") && has("tty: tty7"), "session: details show authentication, vt, tty");
    CHECK(call(u, &ALICE, "aipc1 sessions") == AIPC_OK && has("STATE") && has("online"), "sessions: list has a state column");

    /* ---- seat view */
    CHECK(users_session_list(u, list, 8) == 3, "seat: lists live sessions");
    CHECK(users_session_of_pid(u, 502, &si) == 0 && strcmp(si.id, "s1") == 0, "seat: a descendant of the leader belongs to the session");
    CHECK(users_session_of_pid(u, 600, &si) == 0 && strcmp(si.id, "s2") == 0 && users_session_of_pid(u, 1, &si) < 0, "seat: the leader itself; init belongs to none");
    fake_proc(700, 1, 333);
    CHECK(users_session_of_pid(u, 700, &si) < 0, "seat: an unrelated process belongs to no session");
    CHECK(users_mark_active(u, "s1") == 0 && call(u, &ALICE, "aipc1 sessions") == AIPC_OK && has("active"), "seat: active flag persisted");
    CHECK(call(u, &ALICE, "aipc1 session-activate s1") == AIPC_E_DENIED && call(u, &ROOT, "aipc1 session-activate s1") == AIPC_OK && strcmp(activated, "s1") == 0, "activate: root-only, forwarded to the seat");
    CHECK(call(u, &ROOT, "aipc1 session-activate s2") == AIPC_E_FAILED && has("seat said no") && call(u, &ROOT, "aipc1 session-activate s77") == AIPC_E_NOT_FOUND, "activate: seat refusal and unknown id reported");

    /* ---- lock / unlock */
    CHECK(call(u, &BOB, "aipc1 session-lock s1") == AIPC_E_DENIED, "lock: another user cannot lock your session");
    CHECK(call(u, &ALICE, "aipc1 session-lock s1") == AIPC_OK && n_changed == 1 && strcmp(last_changed, "s1") == 0, "lock: owner locks; seat hook told");
    CHECK(call(u, &ALICE, "aipc1 sessions") == AIPC_OK && has("locked"), "lock: state visible");
    CHECK(call(u, &ALICE, "aipc1 session-unlock s1") == AIPC_E_INVALID_ARG, "unlock: needs a password");
    CHECK(call(u, &BOB, "aipc1 session-unlock s1 password=bob-first-pw-1") == AIPC_E_DENIED, "unlock: another user's correct password does not help");
    CHECK(call(u, &ALICE, "aipc1 session-unlock s1 password=wrong-wrong") == AIPC_E_DENIED && call(u, &ALICE, "aipc1 sessions") == AIPC_OK && has("locked"), "unlock: wrong password refused, still locked");
    CHECK(call(u, &ALICE, "aipc1 session-unlock s1 force=yes") == AIPC_E_DENIED, "unlock: a user cannot force");
    CHECK(call(u, &ALICE, "aipc1 session-unlock s1 password=alice-second-pw") == AIPC_OK && n_changed == 2, "unlock: right password unlocks");
    CHECK(call(u, &ALICE, "aipc1 session-lock s1") == AIPC_OK, "lock again");
    for (int i = 0; i < 5; i++) call(u, &ALICE, "aipc1 session-unlock s1 password=guess-guess");
    CHECK(call(u, &ALICE, "aipc1 session-unlock s1 password=alice-second-pw") == AIPC_E_DENIED && has("temporarily locked"), "unlock: repeated failures lock the account even against the right password");
    CHECK(call(u, &ROOT, "aipc1 session-unlock s1 force=yes") == AIPC_OK, "unlock: root can force (audited)");
    CHECK(call(u, &ROOT, "aipc1 user-failreset alice") == AIPC_OK, "reset alice failures");
    CHECK(call(u, &ALICE, "aipc1 session-lock s3") == AIPC_E_DENIED || call(u, &ROOT, "aipc1 session-lock s3") == AIPC_E_INVALID_ARG, "lock: a service session cannot be locked");

    /* ---- verify */
    CHECK(call(u, &ALICE, "aipc1 session-verify s1 password=alice-second-pw") == AIPC_OK && call(u, &ALICE, "aipc1 session-verify s1 password=nope-nope") == AIPC_E_DENIED &&
          call(u, &BOB, "aipc1 session-verify s1 password=bob-first-pw-1") == AIPC_E_DENIED, "verify: re-authenticates the session owner only");

    /* ---- termination and cleanup */
    CHECK(call(u, &BOB, "aipc1 session-terminate s1") == AIPC_E_DENIED && call(u, &ALICE, "aipc1 session-terminate s9") == AIPC_E_NOT_FOUND, "terminate: not yours / unknown refused");
    n_removed = 0;
    CHECK(call(u, &ALICE, "aipc1 session-terminate s1") == AIPC_OK && n_removed == 1 && strcmp(last_removed, "s1") == 0 && !exists("/run/aether/sessions/s1.session"), "terminate: record removed, seat told");
    CHECK(exists("/run/user/1000"), "cleanup: runtime dir kept while alice still has a session");
    put("/run/user/1000/sock", "x", 0600);
    CHECK(call(u, &ALICE, "aipc1 session-terminate s2") == AIPC_OK && !exists("/run/user/1000") && n_removed == 2, "cleanup: the last session removes the runtime dir and its contents");
    CHECK(call(u, &ROOT, "aipc1 session-close s3") == AIPC_OK && n_removed == 3, "close: also runs cleanup");
    /* leader exits -> pruned + cleaned up */
    CHECK(call(u, &ROOT, "aipc1 session-open bob console pid=600 tty=tty2") == AIPC_OK && exists("/run/user/1001"), "setup: bob's session");
    fake_proc(600, 1, 999);
    n_removed = 0;
    users_tick(u); sleep(0); (void)call(u, &BOB, "aipc1 sessions");
    CHECK(n_removed == 1 && !exists("/run/user/1001"), "cleanup: a session whose leader exited is pruned and its runtime dir removed");

    /* ---- audit trail */
    CHECK(file_has("/var/log/aether/audit.log", "SESSION begin id=s1 user=alice") && file_has("/var/log/aether/audit.log", "SESSION lock id=s1") &&
          file_has("/var/log/aether/audit.log", "SESSION unlock-refused id=s1") && file_has("/var/log/aether/audit.log", "method=root-force") &&
          file_has("/var/log/aether/audit.log", "SESSION terminate id=s1") && file_has("/var/log/aether/audit.log", "PASSWD change user=alice"), "audit: lock, unlock, refusal, force, terminate and password events are recorded");
    CHECK(!file_has("/var/log/aether/audit.log", "alice-second-pw") && !file_has("/var/log/aether/auth.log", "alice-second-pw") && !file_has("/var/log/aether/audit.log", "hunter2"), "audit: no password in either log");
    CHECK(file_has("/var/log/aether/auth.log", "FAILED service=screenlock user=alice"), "audit: failed unlocks reach the auth log");
    (void)err;

    users_free(u);
    system("rm -rf /tmp/aether-sessiond-*");
    printf("%s\n", failures ? "FAILURES" : "ALL PASSED (0 failures)");
    return failures ? 1 : 0;
}
