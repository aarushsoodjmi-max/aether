/* Unit tests: users, groups and sessions (src/users). Runs against a fake root; needs root for the chown-dependent checks. */
#define _GNU_SOURCE
#include "../src/users/users.h"
#include "../src/ipc/aperm.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(c, n) do { if (c) printf("PASS: %s\n", n); else { printf("FAIL: %s\n", n); failures++; } } while (0)

static char root[] = "/tmp/aether-users-XXXXXX";
static char out[AIPC_REPLY_MAX];
static const AipcCaller ROOT = { 0, 0, 1 }, USER = { 1000, 1000, 2 };

static char *P(const char *rel) { static char b[8][400]; static int i; i = (i + 1) % 8; snprintf(b[i], 400, "%s%s", root, rel); return b[i]; }
static void put(const char *rel, const char *txt, mode_t mode)
{
    int fd = open(P(rel), O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0 || write(fd, txt, strlen(txt)) < 0) { perror(rel); exit(2); }
    close(fd); chmod(P(rel), mode);
}
static char *slurp(const char *rel) { return aperm_read_file(P(rel), 100000, NULL, NULL, 0); }
static AipcCode call(Users *u, const AipcCaller *who, const char *req)
{
    char *eo;
    AipcCode c = aipc_handle_request(users_service(), u, who, req, out, sizeof(out));
    /* decode the escaped error message so tests can match plain text */
    if (strncmp(out, "aipc1 err ", 10) == 0 && (eo = strchr(out + 10, ' ')) != NULL) {
        char *w = eo + 1;
        for (char *rd = w; ; rd++) {
            if (rd[0] == '%' && rd[1] && rd[2]) { char h[3] = { rd[1], rd[2], 0 }; *w++ = (char)strtol(h, NULL, 16); rd += 2; }
            else { *w++ = *rd; if (!*rd) break; }
        }
    }
    return c;
}
static int has(const char *s) { return strstr(out, s) != NULL; }
static void reset_db(void)
{
    put("/etc/passwd", "root:x:0:0:Root:/root:/bin/sh\nnobody:x:65534:65534:Nobody:/nonexistent:/bin/false\n", 0644);
    put("/etc/group", "root:x:0:\nnogroup:x:65534:\n", 0644);
    unlink(P("/etc/shadow"));
}
static void fake_proc(int pid, unsigned long long start)
{
    char dir[300], file[300], txt[300];
    snprintf(dir, sizeof(dir), "/proc/%d", pid);
    mkdir(P(dir), 0755);
    snprintf(file, sizeof(file), "/proc/%d/stat", pid);
    snprintf(txt, sizeof(txt), "%d (fake (proc)) S 1 1 1 0 -1 4194560 0 0 0 0 0 0 0 0 20 0 1 0 %llu 0 0\n", pid, start);
    put(file, txt, 0644);
}

int main(void)
{
    Users *u;
    char *s;
    int is_root = geteuid() == 0;

    if (!mkdtemp(root)) return 2;
    chmod(root, 0755);
    mkdir(P("/etc"), 0755); mkdir(P("/run"), 0755); mkdir(P("/run/aether"), 0755); mkdir(P("/proc"), 0755); mkdir(P("/home"), 0755);
    reset_db();
    u = users_new(root);

    /* ---- parsers */
    {
        UserEnt ue; GroupEnt ge;
        CHECK(users_parse_passwd_line("alice:x:1000:1000:Alice A:/home/alice:/bin/sh", &ue) == 0 && ue.uid == 1000 && strcmp(ue.home, "/home/alice") == 0 && strcmp(ue.gecos, "Alice A") == 0, "passwd: well-formed line");
        CHECK(users_parse_passwd_line("alice:x:1000:1000:::", &ue) == 0 && ue.shell[0] == '\0', "passwd: empty home and shell accepted");
        CHECK(users_parse_passwd_line("alice:x:abc:1000:A:/h:/s", &ue) < 0 && users_parse_passwd_line("alice:x:1000", &ue) < 0 &&
              users_parse_passwd_line("a:x:1:1:g:/h:/s:extra", &ue) < 0 && users_parse_passwd_line("#c:x:1:1:g:/h:/s", &ue) < 0 && users_parse_passwd_line(":x:1:1:g:/h:/s", &ue) < 0 &&
              users_parse_passwd_line("a:x:99999999999:1:g:/h:/s", &ue) < 0, "passwd: malformed lines rejected");
        CHECK(users_parse_group_line("staff:x:1001:alice,bob", &ge) == 0 && ge.gid == 1001 && strcmp(ge.members, "alice,bob") == 0 && users_parse_group_line("staff:x:1001", &ge) < 0 && users_parse_group_line("staff:x:-1:", &ge) < 0, "group: parse and reject");
    }

    /* ---- reads on the default image */
    CHECK(call(u, &USER, "aipc1 users") == AIPC_OK && has("root") && has("nobody") && has("system") && has("no-shadow-entry"), "users: lists accounts for an unprivileged caller");
    CHECK(call(u, &USER, "aipc1 user root") == AIPC_OK && has("system account") && has("uid:      0"), "user: details");
    CHECK(call(u, &USER, "aipc1 user ghost") == AIPC_E_NOT_FOUND && call(u, &USER, "aipc1 user ../x") == AIPC_E_INVALID_ARG, "user: unknown -> not-found; bad name -> invalid-arg");
    CHECK(call(u, &USER, "aipc1 groups") == AIPC_OK && has("nogroup") && call(u, &USER, "aipc1 group root") == AIPC_OK && has("primary group of: root"), "groups: list and details");
    CHECK(call(u, &USER, "aipc1 status") == AIPC_OK && has("password authentication: Argon2id (libsodium)"), "status: states which authentication mechanism is in use");

    /* ---- authorisation */
    CHECK(call(u, &USER, "aipc1 user-create bob") == AIPC_E_DENIED && call(u, &USER, "aipc1 user-delete bob confirm=yes") == AIPC_E_DENIED &&
          call(u, &USER, "aipc1 group-create g") == AIPC_E_DENIED && call(u, &USER, "aipc1 group-add a b") == AIPC_E_DENIED &&
          call(u, &USER, "aipc1 session-open root console") == AIPC_E_DENIED && call(u, &USER, "aipc1 session-close s1") == AIPC_E_DENIED, "acl: every mutation is root-only");
    s = slurp("/etc/passwd"); CHECK(s && !strstr(s, "bob"), "acl: denied call changed nothing"); free(s);

    /* ---- validation (no root needed: refusals happen before any write) */
    CHECK(call(u, &ROOT, "aipc1 user-create Bad") == AIPC_E_INVALID_ARG && call(u, &ROOT, "aipc1 user-create a%3Ab") == AIPC_E_INVALID_ARG &&
          call(u, &ROOT, "aipc1 user-create ..") == AIPC_E_INVALID_ARG && call(u, &ROOT, "aipc1 user-create 1abc") == AIPC_E_INVALID_ARG, "create: invalid names rejected");
    CHECK(call(u, &ROOT, "aipc1 user-create bob uid=5") == AIPC_E_INVALID_ARG && call(u, &ROOT, "aipc1 user-create bob uid=60000") == AIPC_E_INVALID_ARG &&
          call(u, &ROOT, "aipc1 user-create bob uid=x") == AIPC_E_INVALID_ARG, "create: uid outside 1000..59999 rejected (no system uids)");
    CHECK(call(u, &ROOT, "aipc1 user-create bob shell=relative") == AIPC_E_INVALID_ARG && call(u, &ROOT, "aipc1 user-create bob shell=/bin/a%3Ab") == AIPC_E_INVALID_ARG &&
          call(u, &ROOT, "aipc1 user-create bob comment=a%3Ab") == AIPC_E_INVALID_ARG && call(u, &ROOT, "aipc1 user-create bob frob=1") == AIPC_E_INVALID_ARG, "create: bad shell/comment/option rejected");
    CHECK(call(u, &ROOT, "aipc1 user-create root") == AIPC_E_FAILED && has("already exists") && call(u, &ROOT, "aipc1 user-create nogroup") == AIPC_E_FAILED, "create: existing user or group name refused");
    CHECK(call(u, &ROOT, "aipc1 user-delete nobody remove-home") == AIPC_E_INVALID_ARG && has("confirmation"), "delete: refused without confirm=yes");
    CHECK(call(u, &ROOT, "aipc1 user-delete nobody confirm=yes") == AIPC_E_DENIED && call(u, &ROOT, "aipc1 user-delete root confirm=yes") == AIPC_E_DENIED, "delete: system accounts (incl. root) can never be deleted");
    CHECK(call(u, &ROOT, "aipc1 user-delete ghost confirm=yes") == AIPC_E_NOT_FOUND && call(u, &ROOT, "aipc1 user-delete nobody confirm=yes bogus") == AIPC_E_INVALID_ARG, "delete: unknown user / unknown option");
    CHECK(call(u, &ROOT, "aipc1 group-delete nogroup confirm=yes") == AIPC_E_DENIED && call(u, &ROOT, "aipc1 group-delete root confirm=yes") == AIPC_E_DENIED, "group-delete: system groups refused");

    if (is_root) {
        struct stat st;
        /* ---- create */
        CHECK(call(u, &ROOT, "aipc1 user-create alice comment=Alice%20A") == AIPC_OK && has("created user alice: uid=1000 gid=1000 home=/home/alice") && has("LOCKED"), "create: first user gets uid/gid 1000");
        s = slurp("/etc/passwd"); CHECK(s && strstr(s, "alice:x:1000:1000:Alice A:/home/alice:/bin/sh\n"), "create: passwd entry"); free(s);
        s = slurp("/etc/group"); CHECK(s && strstr(s, "alice:x:1000:\n"), "create: private group"); free(s);
        s = slurp("/etc/shadow"); CHECK(s && strstr(s, "alice:!:") && !strstr(s, "alice:x:") && !strstr(s, "alice::"), "create: shadow entry is locked ('!'), no password stored"); free(s);
        CHECK(stat(P("/etc/shadow"), &st) == 0 && (st.st_mode & 07777) == 0600, "create: /etc/shadow is 0600");
        CHECK(stat(P("/etc/passwd"), &st) == 0 && (st.st_mode & 07777) == 0644 && stat(P("/etc/group"), &st) == 0 && (st.st_mode & 07777) == 0644, "create: passwd/group stay 0644");
        CHECK(stat(P("/home/alice"), &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 07777) == 0700 && st.st_uid == 1000 && st.st_gid == 1000, "create: home is 0700 and owned by the new user");
        CHECK(call(u, &ROOT, "aipc1 user-create bob shell=/bin/false uid=1005") == AIPC_OK && has("uid=1005") && call(u, &ROOT, "aipc1 user-create carol") == AIPC_OK && has("uid=1001"), "create: explicit uid honoured; next free uid skips used ones");
        CHECK(call(u, &ROOT, "aipc1 user-create dave uid=1005") == AIPC_E_FAILED && has("already in use"), "create: uid collision refused");
        CHECK(call(u, &USER, "aipc1 user alice") == AIPC_OK && has("account:  locked") && has("groups:   alice") && has("home dir: exists, mode 0700"), "user: shows the locked account and home");
        mkdir(P("/home/erin"), 0755);
        CHECK(call(u, &ROOT, "aipc1 user-create erin") == AIPC_E_FAILED && has("refusing to adopt"), "create: refuses to adopt an existing home directory");
        rmdir(P("/home/erin"));
        s = slurp("/etc/passwd"); CHECK(s && !strstr(s, "erin"), "create: refused create wrote nothing"); free(s);

        /* ---- groups */
        CHECK(call(u, &ROOT, "aipc1 group-create staff") == AIPC_OK && has("gid 1002") && call(u, &ROOT, "aipc1 group-create staff") == AIPC_E_FAILED, "group-create: allocates a gid, refuses duplicates");
        CHECK(call(u, &ROOT, "aipc1 group-create low gid=5") == AIPC_E_INVALID_ARG && call(u, &ROOT, "aipc1 group-create dup gid=1002") == AIPC_E_FAILED, "group-create: system gid and gid collision refused");
        CHECK(call(u, &ROOT, "aipc1 group-add alice staff") == AIPC_OK && call(u, &ROOT, "aipc1 group-add bob staff") == AIPC_OK && has("alice,bob"), "group-add: members appended");
        CHECK(call(u, &ROOT, "aipc1 group-add alice staff") == AIPC_E_FAILED && call(u, &ROOT, "aipc1 group-add ghost staff") == AIPC_E_NOT_FOUND && call(u, &ROOT, "aipc1 group-add alice nope") == AIPC_E_NOT_FOUND, "group-add: duplicate / unknown user / unknown group refused");
        CHECK(call(u, &USER, "aipc1 user alice") == AIPC_OK && has("groups:   alice,staff"), "user: supplementary group shown");
        CHECK(call(u, &ROOT, "aipc1 group-remove alice staff") == AIPC_OK && has("members: bob") && call(u, &ROOT, "aipc1 group-remove alice staff") == AIPC_E_FAILED, "group-remove: removes once");
        CHECK(call(u, &ROOT, "aipc1 group-delete alice confirm=yes") == AIPC_E_BUSY && has("primary group"), "group-delete: a user's primary group is protected");
        CHECK(call(u, &ROOT, "aipc1 group-delete staff") == AIPC_E_INVALID_ARG && call(u, &ROOT, "aipc1 group-delete staff confirm=yes") == AIPC_OK, "group-delete: needs confirmation, then works");

        /* ---- sessions */
        fake_proc(4242, 5555);
        CHECK(call(u, &USER, "aipc1 sessions") == AIPC_OK && has("no active sessions") && call(u, &USER, "aipc1 session") == AIPC_OK && has("0 active"), "sessions: none at first");
        CHECK(call(u, &ROOT, "aipc1 session-open alice graphical pid=4242") == AIPC_OK && strstr(out, "d s1\n"), "session-open: first id is s1");
        CHECK(call(u, &ROOT, "aipc1 session-open bob console") == AIPC_OK && strstr(out, "d s2\n"), "session-open: leaderless session allowed");
        CHECK(call(u, &USER, "aipc1 sessions") == AIPC_OK && has("alice") && has("graphical") && has("4242") && has("bob") && has("console"), "sessions: list shows both");
        CHECK(call(u, &USER, "aipc1 session") == AIPC_OK && has("2 active (graphical 1, console 1, service 0)"), "session: summary counts by type");
        CHECK(call(u, &USER, "aipc1 session s1") == AIPC_OK && has("user:    alice (uid 1000)") && has("pid 4242"), "session: details");
        CHECK(call(u, &USER, "aipc1 session s9") == AIPC_E_NOT_FOUND && call(u, &USER, "aipc1 session x1") == AIPC_E_INVALID_ARG && call(u, &USER, "aipc1 session ../s1") == AIPC_E_INVALID_ARG, "session: unknown / malformed id");
        CHECK(call(u, &ROOT, "aipc1 session-open ghost console") == AIPC_E_NOT_FOUND && call(u, &ROOT, "aipc1 session-open alice weird") == AIPC_E_INVALID_ARG &&
              call(u, &ROOT, "aipc1 session-open alice console pid=999999") == AIPC_E_NOT_FOUND && call(u, &ROOT, "aipc1 session-open alice console pid=x") == AIPC_E_INVALID_ARG &&
              call(u, &ROOT, "aipc1 session-open alice console foo") == AIPC_E_INVALID_ARG, "session-open: unknown user / type / process / bad pid refused");
        CHECK(call(u, &ROOT, "aipc1 user-delete alice confirm=yes") == AIPC_E_BUSY && has("active session"), "delete: a user with a live session cannot be deleted");
        /* leader restarts under the same pid number: start time differs -> session is stale */
        fake_proc(4242, 9999);
        CHECK(call(u, &USER, "aipc1 session s1") == AIPC_E_NOT_FOUND && call(u, &USER, "aipc1 session") == AIPC_OK && has("1 active"), "sessions: pid reuse (different start time) ends the session");
        CHECK(access(P("/run/aether/sessions/s1.session"), F_OK) != 0, "sessions: stale record removed");
        fake_proc(4300, 77);
        CHECK(call(u, &ROOT, "aipc1 session-open carol service pid=4300") == AIPC_OK && strstr(out, "d s3\n"), "session-open: ids keep increasing");
        unlink(P("/proc/4300/stat"));
        CHECK(call(u, &USER, "aipc1 session s3") == AIPC_E_NOT_FOUND, "sessions: leader exit ends the session");
        CHECK(call(u, &ROOT, "aipc1 session-close s2") == AIPC_OK && call(u, &ROOT, "aipc1 session-close s2") == AIPC_E_NOT_FOUND && call(u, &ROOT, "aipc1 session-close ../etc") == AIPC_E_INVALID_ARG, "session-close: closes once, unknown/malformed refused");
        {
            int ok = 1;
            for (int i = 0; i < 64; i++) { char rq[80]; snprintf(rq, sizeof(rq), "aipc1 session-open carol console"); if (call(u, &ROOT, rq) != AIPC_OK) { ok = 0; break; } }
            CHECK(ok && call(u, &ROOT, "aipc1 session-open carol console") == AIPC_E_BUSY, "session-open: limited to 64 sessions");
            for (int i = 1; i < 200; i++) { char f[80]; snprintf(f, sizeof(f), "/run/aether/sessions/s%d.session", i); unlink(P(f)); }
        }
        CHECK(call(u, &ROOT, "aipc1 user-delete alice confirm=yes") == AIPC_OK && has("deleted user alice") && has("kept"), "delete: succeeds once no session remains; home kept by default");

        /* ---- delete details */
        s = slurp("/etc/passwd"); CHECK(s && !strstr(s, "alice:") && strstr(s, "bob:"), "delete: only the target removed from passwd"); free(s);
        s = slurp("/etc/shadow"); CHECK(s && !strstr(s, "alice:") && strstr(s, "bob:!"), "delete: shadow entry removed"); free(s);
        s = slurp("/etc/group"); CHECK(s && !strstr(s, "alice:") && strstr(s, "bob:x:1005:"), "delete: private group removed, others untouched"); free(s);
        CHECK(access(P("/home/alice"), F_OK) == 0, "delete: home directory still there");
        /* remove-home: contents go, symlink targets outside do not */
        mkdir(P("/outside"), 0755); put("/outside/precious", "keep me", 0644);
        mkdir(P("/home/bob/sub"), 0755); put("/home/bob/sub/file", "x", 0600);
        if (symlink(P("/outside"), P("/home/bob/link")) != 0) perror("symlink");
        (void)!chown(P("/home/bob/sub"), 1005, 1005);
        CHECK(call(u, &ROOT, "aipc1 user-delete bob confirm=yes remove-home") == AIPC_OK && has("removed home directory") && access(P("/home/bob"), F_OK) != 0, "delete: remove-home deletes the whole home");
        CHECK(access(P("/outside/precious"), F_OK) == 0, "delete: remove-home never follows a symlink out of the home");
        call(u, &ROOT, "aipc1 user-create frank"); mkdir(P("/elsewhere"), 0755);
        put("/etc/passwd", "root:x:0:0:Root:/root:/bin/sh\nfrank:x:1003:1003::/elsewhere:/bin/sh\n", 0644);
        CHECK(call(u, &ROOT, "aipc1 user-delete frank confirm=yes remove-home") == AIPC_OK && has("only /home/frank") && access(P("/elsewhere"), F_OK) == 0, "delete: remove-home refuses a home outside /home/NAME");
        reset_db();

        /* ---- concurrency: the lock keeps the database consistent */
        {
            pid_t kids[8]; int bad = 0;
            for (int i = 0; i < 8; i++) {
                kids[i] = fork();
                if (kids[i] == 0) {
                    Users *cu = users_new(root); char rq[64];
                    snprintf(rq, sizeof(rq), "aipc1 user-create par%d", i);
                    _exit(call(cu, &ROOT, rq) == AIPC_OK ? 0 : 1);
                }
            }
            for (int i = 0; i < 8; i++) { int st2; waitpid(kids[i], &st2, 0); if (!WIFEXITED(st2) || WEXITSTATUS(st2)) bad++; }
            s = slurp("/etc/passwd");
            int lines = 0, uniq = 1;
            for (int uid = 1000; uid < 1008; uid++) { char k[32]; snprintf(k, sizeof(k), ":x:%d:%d:", uid, uid); if (!strstr(s, k)) uniq = 0; }
            for (char *p = s; (p = strchr(p, '\n')); p++) lines++;
            CHECK(bad == 0 && uniq && lines == 10, "concurrency: 8 parallel creates all succeed with distinct uids 1000..1007");
            free(s);
        }
        /* ---- failure atomicity: an unreadable database changes nothing */
        reset_db();
        unlink(P("/etc/group")); mkdir(P("/etc/group"), 0755);
        CHECK(call(u, &ROOT, "aipc1 user-create zed") == AIPC_E_FAILED, "create: unusable database -> failed");
        s = slurp("/etc/passwd"); CHECK(s && !strstr(s, "zed") && access(P("/home/zed"), F_OK) != 0, "create: nothing written, no home left behind"); free(s);
        rmdir(P("/etc/group")); reset_db();
    } else {
        printf("SKIPPED: create/delete/group/session lifecycle checks need root (chown of homes)\n");
    }

    /* ---- sessions without root-only machinery: records are plain files */
    reset_db();
    put("/etc/shadow", "root:$6$hash:1:0:99999:7:::\nnobody:*:1:0:99999:7:::\n", 0600);
    CHECK(call(u, &USER, "aipc1 users") == AIPC_OK && has("password-set(external)") && has("locked"), "users: externally set passwords are reported, never read or changed by Aether");

    /* ---- hostile data in the database */
    put("/etc/passwd", "root:x:0:0:Root:/root:/bin/sh\ngarbage line\n\n#comment:x:5:5:::\nok:x:1:1:::\n", 0644);
    CHECK(call(u, &USER, "aipc1 users") == AIPC_OK && has("root") && has(" ok ") && !has("garbage") && !has("comment"), "users: malformed and comment lines are skipped");
    put("/etc/passwd", "", 0644);
    CHECK(call(u, &USER, "aipc1 users") == AIPC_OK, "users: empty passwd handled");
    unlink(P("/etc/passwd"));
    CHECK(call(u, &USER, "aipc1 users") == AIPC_E_FAILED, "users: missing passwd -> failed, not a crash");
    CHECK(users_new("/tmp/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa") == NULL, "users_new: over-long root refused");

    users_tick(u);
    users_free(u);
    if (failures) { printf("\n%d FAILURE(S)\n", failures); return 1; }
    printf("\nALL PASSED (0 failures)\n");
    return 0;
}
