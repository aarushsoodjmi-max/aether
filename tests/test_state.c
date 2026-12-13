/* Unit tests, Phase 1 (P1.8): persistent state: directories, first-boot defaults that never overwrite, previous-shutdown detection from
 * the clean-shutdown marker, log rotation (alog_rotate). A temporary root tree; no root privileges. Built with ASan+UBSan and -Werror;
 * run from the repository root (make unit). */
#define _GNU_SOURCE
#include "../src/state/state.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(c, n) do { checks++; if (c) printf("PASS: %s\n", n); else { printf("FAIL: %s\n", n); failures++; } } while (0)

static char root[] = "/tmp/aether-state-XXXXXX";
static char *P(const char *rel) { static char b[8][512]; static int i; i = (i + 1) % 8; snprintf(b[i], 512, "%s%s", root, rel); return b[i]; }
static void sh(const char *fmt, const char *a)
{
    char c[900], d[600];

    snprintf(d, sizeof(d), fmt, a);
    snprintf(c, sizeof(c), "%s", d);
    if (system(c) != 0) { fprintf(stderr, "failed: %s\n", c); exit(2); }
}
static void wfile(const char *rel, const char *s, mode_t mode)
{
    int fd = open(P(rel), O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0 || write(fd, s, strlen(s)) != (ssize_t)strlen(s)) { perror(rel); exit(2); }
    fchmod(fd, mode);
    close(fd);
}
static char *slurp(const char *rel)
{
    static char buf[8192];
    FILE *f = fopen(P(rel), "r");
    size_t n;
    if (!f) return NULL;
    n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = '\0';
    fclose(f);
    return buf;
}
static int mode_of(const char *rel) { struct stat st; return stat(P(rel), &st) == 0 ? (int)(st.st_mode & 07777) : -1; }
static int exists(const char *rel) { return access(P(rel), F_OK) == 0; }

static void test_dirs(void)
{
    State s;
    char err[200];
    mode_t old = umask(077);

    state_init(&s, root);
    CHECK(state_ensure_dirs(&s, err, sizeof(err)) == 0, "dirs: created on an empty root");
    umask(old);
    CHECK(exists("/etc/aether") && exists("/var/lib/aether/state") && exists("/var/log/aether") && exists("/home") && exists("/root") && exists("/var/tmp"), "dirs: every persistent directory exists");
    CHECK(mode_of("/var/tmp") == 01777 && mode_of("/root") == 0700 && mode_of("/var/log/aether") == 0755 && mode_of("/etc/aether") == 0755, "dirs: modes are the documented ones even under umask 077");
    CHECK(state_ensure_dirs(&s, err, sizeof(err)) == 0, "dirs: running again is harmless");
}

static void test_populate(void)
{
    State s;
    int skipped = -1, n;
    char err[200];

    state_init(&s, root);
    CHECK(state_populate(&s, &skipped, err, sizeof(err)) == 0 && skipped == 0, "populate: no defaults directory means nothing to do");
    {
        char c[900];

        snprintf(c, sizeof(c), "mkdir -p '%s/usr/share/aether/defaults/etc/aether' '%s/usr/share/aether/defaults/etc/deep/er'", root, root);
        if (system(c) != 0) exit(2);
    }
    wfile("/usr/share/aether/defaults/etc/aether/a.conf", "A=default\n", 0644);
    wfile("/usr/share/aether/defaults/etc/aether/secret.conf", "S=1\n", 0600);
    wfile("/usr/share/aether/defaults/etc/deep/er/b.conf", "B=1\n", 0644);
    if (symlink("/etc/passwd", P("/usr/share/aether/defaults/etc/aether/link.conf")) != 0) exit(2);
    wfile("/etc/aether/a.conf", "A=local edit\n", 0644);

    n = state_populate(&s, &skipped, err, sizeof(err));
    CHECK(n == 2 && skipped == 1, "populate: copies the files that are missing (2), keeps the one that exists (1)");
    CHECK(strcmp(slurp("/etc/aether/a.conf"), "A=local edit\n") == 0, "populate: an existing file is NEVER overwritten");
    CHECK(strcmp(slurp("/etc/aether/secret.conf"), "S=1\n") == 0 && mode_of("/etc/aether/secret.conf") == 0600, "populate: a new file keeps its mode");
    CHECK(strcmp(slurp("/etc/deep/er/b.conf"), "B=1\n") == 0, "populate: missing parent directories are created");
    CHECK(!exists("/etc/aether/link.conf"), "populate: symbolic links are skipped, never followed");
    n = state_populate(&s, &skipped, err, sizeof(err));
    CHECK(n == 0 && skipped == 3, "populate: a second run copies nothing");
    wfile("/etc/aether/secret.conf", "S=changed by admin\n", 0600);
    state_populate(&s, &skipped, err, sizeof(err));
    CHECK(strcmp(slurp("/etc/aether/secret.conf"), "S=changed by admin\n") == 0, "populate: later runs keep local changes");
}

static void test_boot_check(void)
{
    State s;
    char err[200];

    state_init(&s, root);
    CHECK(state_boot_check(&s, err, sizeof(err)) == STATE_PREV_FIRST, "boot check: the first boot is recognised");
    CHECK(exists("/var/lib/aether/state/first-boot-done") && strcmp(slurp("/var/lib/aether/state/last-boot"), "previous-shutdown=first-boot\n") == 0, "boot check: the first-boot marker and last-boot record are written");
    CHECK(state_boot_check(&s, err, sizeof(err)) == STATE_PREV_UNCLEAN, "boot check: no clean-shutdown marker after a boot means the shutdown was unclean");
    CHECK(strcmp(slurp("/var/lib/aether/state/last-boot"), "previous-shutdown=unclean\n") == 0, "boot check: and it is recorded");
    wfile("/var/lib/aether/state/clean-shutdown", "clean\n", 0600);
    CHECK(state_boot_check(&s, err, sizeof(err)) == STATE_PREV_CLEAN, "boot check: the marker written by init at poweroff means clean");
    CHECK(!exists("/var/lib/aether/state/clean-shutdown"), "boot check: the marker is consumed (a crash after this boot leaves none)");
    CHECK(state_boot_check(&s, err, sizeof(err)) == STATE_PREV_UNCLEAN, "boot check: so the next boot without a new marker is unclean");
    CHECK(strcmp(state_prev_name(STATE_PREV_CLEAN), "clean") == 0 && strcmp(state_prev_name(STATE_PREV_UNCLEAN), "unclean") == 0 && strcmp(state_prev_name(STATE_PREV_FIRST), "first-boot") == 0, "boot check: names");
}

static void test_rotate(void)
{
    State s;
    char big[2048];

    state_init(&s, root);
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    wfile("/var/log/aether/big.log", big, 0644);
    wfile("/var/log/aether/small.log", "tiny\n", 0644);
    wfile("/var/log/aether/notes.txt", big, 0644);
    wfile("/var/log/aether/old.log.1", big, 0644);
    CHECK(state_rotate_logs(&s, 1024, 3) == 1, "rotate: exactly the one oversized .log file is rotated");
    CHECK(exists("/var/log/aether/big.log.1") && slurp("/var/log/aether/big.log") && slurp("/var/log/aether/big.log")[0] == '\0', "rotate: big.log moved to big.log.1 and a fresh empty file is left");
    CHECK(strcmp(slurp("/var/log/aether/small.log"), "tiny\n") == 0 && !exists("/var/log/aether/small.log.1"), "rotate: a small log is untouched");
    CHECK(!exists("/var/log/aether/notes.txt.1") && !exists("/var/log/aether/old.log.1.1"), "rotate: files that are not *.log are untouched");
    wfile("/var/log/aether/big.log", big, 0644);
    CHECK(state_rotate_logs(&s, 1024, 3) == 1 && exists("/var/log/aether/big.log.2"), "rotate: generations shift (.1 -> .2)");
    wfile("/var/log/aether/big.log", big, 0644);
    state_rotate_logs(&s, 1024, 3);
    wfile("/var/log/aether/big.log", big, 0644);
    state_rotate_logs(&s, 1024, 3);
    CHECK(!exists("/var/log/aether/big.log.4"), "rotate: no more than 'keep' generations ever accumulate");
    {
        State none;

        state_init(&none, "/nonexistent-root-for-test");
        CHECK(state_rotate_logs(&none, 1024, 3) == 0, "rotate: a missing log directory is not an error");
    }
}

static void test_cli(void)
{
    char *argv[4];

    argv[0] = (char *)"x";
    CHECK(aether_state_command(root, "other", 0, argv) == -1, "cli: another command is not state's (-1)");
    CHECK(aether_state_command(root, "state", 0, argv) == 2, "cli: no subcommand is a usage error (2)");
    argv[0] = (char *)"bogus";
    CHECK(aether_state_command(root, "state", 1, argv) == 2, "cli: an unknown subcommand is a usage error (2)");
    argv[0] = (char *)"init";
    CHECK(aether_state_command(root, "state", 1, argv) == 0, "cli: `state init` runs the whole sequence");
    argv[0] = (char *)"rotate-logs"; argv[1] = (char *)"--max-kb"; argv[2] = (char *)"0";
    CHECK(aether_state_command(root, "state", 3, argv) == 2, "cli: --max-kb 0 is refused");
    argv[0] = (char *)"status";
    CHECK(aether_state_command(root, "state", 1, argv) == 0, "cli: status");
}

int main(void)
{
    if (!mkdtemp(root)) { perror("mkdtemp"); return 2; }
    test_dirs();
    test_populate();
    test_boot_check();
    test_rotate();
    test_cli();
    sh("rm -rf -- '%s'", root);
    printf("\nSTATE: %d checks, %d failure(s)\n", checks, failures);
    if (failures) { printf("%d FAILURE(S)\n", failures); return 1; }
    puts("ALL PASSED (0 failures)");
    return 0;
}
