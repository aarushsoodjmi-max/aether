/* Unit tests: elevation policy (src/priv/policy.c): grammar, last-match-wins, default deny, fail-closed parsing and the
 * policy-file permission rules. The setuid binary itself is exercised by tests/test_isolation.sh. */
#define _GNU_SOURCE
#include "../src/priv/policy.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
#define CHECK(c, n) do { if (c) printf("PASS: %s\n", n); else { printf("FAIL: %s\n", n); failures++; } } while (0)

static int in_wheel(void *ctx, const char *g) { (void)ctx; return strcmp(g, "wheel") == 0; }
static int in_none(void *ctx, const char *g) { (void)ctx; (void)g; return 0; }

static int decide(const char *text, const char *user, int wheel, const char *target, const char *cmd, const char *const *a, int na, int *nopass)
{
    Policy p; char err[200];
    if (policy_parse(text, &p, err, sizeof(err)) != 0) return -1;
    PolicyWho w = { user, wheel ? in_wheel : in_none, NULL };
    int r = policy_decide(&p, &w, target, cmd, a, na, nopass, NULL);
    policy_free(&p);
    return r;
}

int main(void)
{
    int np = 0;
    const char *none[] = { NULL };
    const char *a1[] = { "-la" }, *a2[] = { "update" };
    Policy p; char err[200];

    CHECK(decide("", "alice", 0, "root", "/bin/ls", none, 0, NULL) == 0, "empty policy denies");
    CHECK(decide("permit alice\n", "alice", 0, "root", "/bin/ls", none, 0, NULL) == 1, "user rule permits any command as root");
    CHECK(decide("permit alice\n", "bob", 0, "root", "/bin/ls", none, 0, NULL) == 0, "another user is not covered");
    CHECK(decide("permit alice\n", "alice", 0, "bob", "/bin/ls", none, 0, NULL) == 0, "target defaults to root only");
    CHECK(decide("permit alice as bob\n", "alice", 0, "bob", "/bin/ls", none, 0, NULL) == 1, "'as' selects another target");
    CHECK(decide("permit :wheel\n", "carol", 1, "root", "/bin/ls", none, 0, NULL) == 1, "group rule permits a member");
    CHECK(decide("permit :wheel\n", "carol", 0, "root", "/bin/ls", none, 0, NULL) == 0, "group rule ignores a non-member");
    CHECK(decide("permit :wheel\ndeny alice\n", "alice", 1, "root", "/bin/ls", none, 0, NULL) == 0, "last match wins (deny after permit)");
    CHECK(decide("deny alice\npermit alice\n", "alice", 0, "root", "/bin/ls", none, 0, NULL) == 1, "last match wins (permit after deny)");
    CHECK(decide("permit nopass alice\n", "alice", 0, "root", "/bin/ls", none, 0, &np) == 1 && np == 1, "nopass reported");
    CHECK(decide("permit nopass alice\npermit alice\n", "alice", 0, "root", "/bin/ls", none, 0, &np) == 1 && np == 0, "later rule without nopass overrides");
    CHECK(decide("permit nopass alice\ndeny alice\n", "alice", 0, "root", "/bin/ls", none, 0, &np) == 0 && np == 0, "deny never reports nopass");
    CHECK(decide("permit alice cmd /bin/ls\n", "alice", 0, "root", "/bin/ls", a1, 1, NULL) == 1, "cmd without args allows any arguments");
    CHECK(decide("permit alice cmd /bin/ls\n", "alice", 0, "root", "/bin/cat", none, 0, NULL) == 0, "cmd restricts the program");
    CHECK(decide("permit alice cmd /bin/ls\n", "alice", 0, "root", "/bin/ls/../cat", none, 0, NULL) == 0, "a non-canonical path does not match");
    CHECK(decide("permit alice cmd /bin/aether-pm args update\n", "alice", 0, "root", "/bin/aether-pm", a2, 1, NULL) == 1, "exact args match");
    CHECK(decide("permit alice cmd /bin/aether-pm args update\n", "alice", 0, "root", "/bin/aether-pm", a1, 1, NULL) == 0, "different args do not match");
    CHECK(decide("permit alice cmd /bin/aether-pm args update\n", "alice", 0, "root", "/bin/aether-pm", none, 0, NULL) == 0, "missing args do not match");
    CHECK(decide("permit alice cmd /bin/ls args\n", "alice", 0, "root", "/bin/ls", none, 0, NULL) == 1, "'args' with nothing = no arguments");
    CHECK(decide("permit alice cmd /bin/ls args\n", "alice", 0, "root", "/bin/ls", a1, 1, NULL) == 0, "'args' with nothing rejects arguments");
    CHECK(decide("# comment\n\n  permit   alice   # trailing\n", "alice", 0, "root", "/x", none, 0, NULL) == 1, "comments and blanks are ignored");

    /* fail closed */
    CHECK(policy_parse("allow alice\n", &p, err, sizeof(err)) == -1 && strstr(err, "line 1"), "unknown verb is an error");
    CHECK(policy_parse("permit\n", &p, err, sizeof(err)) == -1, "missing user is an error");
    CHECK(policy_parse("permit alice cmd ls\n", &p, err, sizeof(err)) == -1, "relative cmd is an error");
    CHECK(policy_parse("permit alice cmd /bin/../bin/ls\n", &p, err, sizeof(err)) == -1, "cmd with .. is an error");
    CHECK(policy_parse("permit alice args x\n", &p, err, sizeof(err)) == -1, "args without cmd is an error");
    CHECK(policy_parse("deny nopass alice\n", &p, err, sizeof(err)) == -1, "nopass on deny is an error");
    CHECK(policy_parse("permit al!ce\n", &p, err, sizeof(err)) == -1, "bad user name is an error");
    CHECK(policy_parse("permit alice bogus\n", &p, err, sizeof(err)) == -1, "unknown keyword is an error");
    CHECK(policy_parse("permit alice\n\npermit bob frob\n", &p, err, sizeof(err)) == -1 && strstr(err, "line 3"), "error reports the right line across blank lines");
    CHECK(decide("permit alice\npermit bob frob\n", "alice", 0, "root", "/bin/ls", none, 0, NULL) == -1, "one bad line refuses the whole file");

    /* file permission rules */
    char root[] = "/tmp/aether-priv-XXXXXX";
    char path[300];
    if (!mkdtemp(root)) { perror("mkdtemp"); return 2; }
    snprintf(path, sizeof(path), "%s/etc", root); mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/etc/aether", root); mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/etc/aether/priv.conf", root);
    CHECK(policy_load(root, &p, err, sizeof(err)) == -1, "missing policy file is refused");
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { if (write(fd, "permit alice\n", 13) < 0) perror("write"); close(fd); }
    if (geteuid() == 0) {
        CHECK(policy_load(root, &p, err, sizeof(err)) == 0 && p.n == 1, "root-owned 0644 policy loads");
        policy_free(&p);
        chmod(path, 0664);
        CHECK(policy_load(root, &p, err, sizeof(err)) == -1, "group-writable policy is refused");
        chmod(path, 0646);
        CHECK(policy_load(root, &p, err, sizeof(err)) == -1, "world-writable policy is refused");
        chmod(path, 0644);
        if (chown(path, 1000, 1000) == 0)
            CHECK(policy_load(root, &p, err, sizeof(err)) == -1, "policy owned by a non-root user is refused");
    } else {
        CHECK(policy_load(root, &p, err, sizeof(err)) == -1, "policy owned by a non-root user is refused (unprivileged run)");
    }
    unlink(path);
    snprintf(path, sizeof(path), "%s/etc/aether", root); rmdir(path);
    snprintf(path, sizeof(path), "%s/etc", root); rmdir(path);
    rmdir(root);

    if (failures) { printf("%d FAILED\n", failures); return 1; }
    printf("ALL PASSED\n");
    return 0;
}
