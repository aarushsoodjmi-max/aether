/* Unit tests: package/service registration (src/svcreg) against a fake root with a fake package database. */
#define _GNU_SOURCE
#include "../src/svcreg/svcreg.h"
#include "../src/pkg/sha256.h"
#include "../src/ipc/aperm.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
#define CHECK(c, n) do { if (c) printf("PASS: %s\n", n); else { printf("FAIL: %s\n", n); failures++; } } while (0)

static char root[] = "/tmp/aether-svcreg-XXXXXX";
static char *P(const char *rel) { static char b[8][500]; static int i; i = (i + 1) % 8; snprintf(b[i], 500, "%s%s", root, rel); return b[i]; }
static void put(const char *rel, const char *txt, mode_t mode)
{
    int fd = open(P(rel), O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0 || write(fd, txt, strlen(txt)) < 0) { perror(rel); exit(2); }
    close(fd); chmod(P(rel), mode);
}
static void mk(const char *rel) { char cmd[600]; snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", P(rel)); if (system(cmd)) exit(2); }
static int exists(const char *rel) { return access(P(rel), F_OK) == 0; }
static char *slurp(const char *rel) { return aperm_read_file(P(rel), 100000, NULL, NULL, 0); }

static const char *kDef1 = "NAME=demo\nDESCRIPTION=Demo service\nTYPE=simple\nEXEC=/bin/demo\nRESTART=on-failure\n";
static const char *kDef2 = "NAME=demo\nDESCRIPTION=Demo service v2\nTYPE=simple\nEXEC=/bin/demo\nARG=--new\nRESTART=on-failure\n";

/* installs a package "demopkg" that ships demo.service with the given content */
static void install_pkg(const char *pkg, const char *ver, const char *name, const char *content, int ship_hash_of_other)
{
    char hex[65], meta[1200], rel[200], file[200];
    sha256_hex(content, strlen(content), hex);
    if (ship_hash_of_other) sha256_hex("something else", 14, hex);
    snprintf(meta, sizeof(meta), "format 1\nname %s\nversion %s\narch x86_64\nlibc glibc\nsummary test\ndir 0755 usr\nfile 0644 %zu %s usr/lib/aether/services/%s.service\n",
             pkg, ver, strlen(content), hex, name);
    snprintf(rel, sizeof(rel), "/var/lib/aether/pm/db/%s.meta", pkg);
    put(rel, meta, 0644);
    snprintf(file, sizeof(file), "/usr/lib/aether/services/%s.service", name);
    put(file, content, 0644);
}

int main(void)
{
    char msg[400], err[300];
    int is_root = geteuid() == 0;
    SvcAvail av[8];
    SvcFinding f[8];
    char *s;

    if (!mkdtemp(root)) return 2;
    chmod(root, 0755);
    mk("/usr/lib/aether/services"); mk("/var/lib/aether/pm/db"); mk("/etc/aether/ass/services"); mk("/var/lib/aether/ass");

    /* ---- nothing installed */
    CHECK(svcreg_available(root, av, 8, err, sizeof(err)) == 0, "available: empty");
    CHECK(svcreg_check(root, f, 8, err, sizeof(err)) == 0, "check: no registrations");
    CHECK(svcreg_available("/nonexistent-root", av, 8, err, sizeof(err)) == 0, "available: missing tree is empty, not an error");

    /* ---- refusals */
    CHECK(svcreg_register(root, "../etc/passwd", msg, sizeof(msg)) < 0 && strstr(msg, "invalid"), "register: path-traversal name refused");
    CHECK(svcreg_register(root, "Demo", msg, sizeof(msg)) < 0 && svcreg_register(root, "", msg, sizeof(msg)) < 0, "register: invalid names refused");
    CHECK(svcreg_register(root, "demo", msg, sizeof(msg)) < 0 && strstr(msg, "no packaged definition"), "register: nothing shipped -> refused");
    put("/usr/lib/aether/services/demo.service", kDef1, 0644);
    CHECK(svcreg_register(root, "demo", msg, sizeof(msg)) < 0 && strstr(msg, "no installed package owns"), "register: a stray file that no package owns is refused");
    CHECK(svcreg_available(root, av, 8, err, sizeof(err)) == 1 && strcmp(av[0].name, "demo") == 0 && av[0].package[0] == '\0' && !av[0].registered, "available: unowned file listed without package");
    install_pkg("demopkg", "1.0-1", "demo", kDef1, 1);
    CHECK(svcreg_register(root, "demo", msg, sizeof(msg)) < 0 && strstr(msg, "modified after installation"), "register: file that differs from the package manifest is refused");
    CHECK(!exists("/etc/aether/ass/services/demo.service") && !exists("/var/lib/aether/ass/demo.state"), "register: refusals leave nothing behind");
    install_pkg("demopkg", "1.0-1", "demo", "NAME=demo\nEXEC=relative/path\n", 0);
    CHECK(svcreg_register(root, "demo", msg, sizeof(msg)) < 0 && strstr(msg, "invalid service definition"), "register: syntactically invalid definition refused");
    install_pkg("demopkg", "1.0-1", "demo", "NAME=other\nEXEC=/bin/demo\n", 0);
    CHECK(svcreg_register(root, "demo", msg, sizeof(msg)) < 0, "register: NAME that does not match the file name refused");

    /* ---- successful registration */
    install_pkg("demopkg", "1.0-1", "demo", kDef1, 0);
    CHECK(svcreg_available(root, av, 8, err, sizeof(err)) == 1 && strcmp(av[0].package, "demopkg") == 0 && strcmp(av[0].version, "1.0-1") == 0, "available: owner package and version found from the PM database");
    CHECK(svcreg_register(root, "demo", msg, sizeof(msg)) == 0 && strstr(msg, "disabled") && strstr(msg, "not started"), "register: succeeds and says it is disabled and not started");
    s = slurp("/etc/aether/ass/services/demo.service"); CHECK(s && strcmp(s, kDef1) == 0, "register: definition copied byte-for-byte"); free(s);
    { struct stat st; CHECK(stat(P("/etc/aether/ass/services/demo.service"), &st) == 0 && (st.st_mode & 07777) == 0644, "register: installed definition is 0644 (ASS accepts it)"); }
    s = slurp("/var/lib/aether/ass/demo.state"); CHECK(s && strcmp(s, "disabled\n") == 0, "register: service marked DISABLED - installation never starts anything"); free(s);
    s = slurp("/var/lib/aether/ass/registry/demo.reg"); CHECK(s && strstr(s, "PACKAGE=demopkg\n") && strstr(s, "VERSION=1.0-1\n") && strstr(s, "SHA256="), "register: ownership record written"); free(s);
    CHECK(svcreg_available(root, av, 8, err, sizeof(err)) == 1 && av[0].registered, "available: shows it as registered");
    CHECK(svcreg_register(root, "demo", msg, sizeof(msg)) == 0 && strstr(msg, "already registered"), "register: idempotent");
    CHECK(svcreg_check(root, f, 8, err, sizeof(err)) == 1 && f[0].status == SVCREG_OK && strstr(f[0].text, "ok"), "check: healthy registration");

    /* ---- conflicts */
    put("/etc/aether/ass/services/mine.service", "NAME=mine\nEXEC=/bin/mine\n", 0644);
    put("/usr/lib/aether/services/mine.service", "NAME=mine\nEXEC=/bin/mine\n", 0644);
    install_pkg("minepkg", "2", "mine", "NAME=mine\nEXEC=/bin/mine\n", 0);
    CHECK(svcreg_register(root, "mine", msg, sizeof(msg)) < 0 && strstr(msg, "unmanaged definition"), "register: never replaces a definition it does not manage");
    s = slurp("/etc/aether/ass/services/mine.service"); CHECK(s && strstr(s, "EXEC=/bin/mine"), "register: the unmanaged definition is untouched"); free(s);
    CHECK(svcreg_unregister(root, "mine", msg, sizeof(msg)) < 0 && strstr(msg, "not a package-registered") && exists("/etc/aether/ass/services/mine.service"), "unregister: refuses to remove an unmanaged definition");

    /* ---- package upgrade: stale registered copy */
    install_pkg("demopkg", "2.0-1", "demo", kDef2, 0);
    CHECK(svcreg_check(root, f, 8, err, sizeof(err)) >= 1 && f[0].status == SVCREG_STALE_SOURCE && strstr(f[0].text, "newer definition"), "check: package upgrade that changes the definition is flagged");
    CHECK(svcreg_register(root, "demo", msg, sizeof(msg)) == 0 && strstr(msg, "registered demo"), "register: re-registering updates the copy");
    s = slurp("/etc/aether/ass/services/demo.service"); CHECK(s && strcmp(s, kDef2) == 0, "register: updated definition installed"); free(s);
    CHECK(svcreg_check(root, f, 8, err, sizeof(err)) == 1 && f[0].status == SVCREG_OK, "check: healthy again");
    install_pkg("otherpkg", "1", "demo", kDef2, 0);       /* a different package now claims the same path */
    unlink(P("/var/lib/aether/pm/db/demopkg.meta"));
    CHECK(svcreg_check(root, f, 8, err, sizeof(err)) >= 1 && f[0].status == SVCREG_ORPHAN, "check: path now owned by a different package -> orphan");
    unlink(P("/var/lib/aether/pm/db/otherpkg.meta"));

    /* ---- removal of the package: orphan */
    CHECK(svcreg_check(root, f, 8, err, sizeof(err)) >= 1 && f[0].status == SVCREG_ORPHAN && strstr(f[0].text, "no longer provides") && strcmp(f[0].package, "demopkg") == 0, "check: removed package -> orphan registration reported");
    {
        char names[4][64];
        CHECK(svcreg_sync(root, names, 4, err, sizeof(err)) == 1 && strcmp(names[0], "demo") == 0, "sync: orphan registration removed");
        CHECK(!exists("/etc/aether/ass/services/demo.service") && !exists("/var/lib/aether/ass/demo.state") && !exists("/var/lib/aether/ass/registry/demo.reg"),
              "sync: definition, enable-state and record all gone - no unmanaged leftover");
        CHECK(exists("/etc/aether/ass/services/mine.service"), "sync: unrelated definitions untouched");
        CHECK(svcreg_sync(root, names, 4, err, sizeof(err)) == 0, "sync: nothing left to do");
    }

    /* ---- modified and missing */
    install_pkg("demopkg", "1.0-1", "demo", kDef1, 0);
    CHECK(svcreg_register(root, "demo", msg, sizeof(msg)) == 0, "register: again after cleanup");
    put("/etc/aether/ass/services/demo.service", "NAME=demo\nEXEC=/bin/evil\n", 0644);
    CHECK(svcreg_check(root, f, 8, err, sizeof(err)) == 1 && f[0].status == SVCREG_MODIFIED, "check: edited definition detected");
    CHECK(svcreg_sync(root, NULL, 0, err, sizeof(err)) == 0 && exists("/etc/aether/ass/services/demo.service"), "sync: a modified definition is left for the administrator");
    CHECK(svcreg_unregister(root, "demo", msg, sizeof(msg)) == 0 && strstr(msg, "unregistered demo"), "unregister: explicit removal works");
    CHECK(!exists("/etc/aether/ass/services/demo.service") && !exists("/var/lib/aether/ass/registry/demo.reg") && !exists("/var/lib/aether/ass/demo.state"), "unregister: everything removed");
    CHECK(svcreg_unregister(root, "demo", msg, sizeof(msg)) < 0, "unregister: twice -> refused");
    CHECK(svcreg_register(root, "demo", msg, sizeof(msg)) == 0, "register: third time");
    unlink(P("/etc/aether/ass/services/demo.service"));
    CHECK(svcreg_check(root, f, 8, err, sizeof(err)) == 1 && f[0].status == SVCREG_MISSING, "check: missing definition detected");
    CHECK(svcreg_sync(root, NULL, 0, err, sizeof(err)) == 1 && !exists("/var/lib/aether/ass/registry/demo.reg") && !exists("/var/lib/aether/ass/demo.state"), "sync: dangling record removed");

    /* ---- hostile inputs */
    put("/var/lib/aether/ass/registry/junk.reg", "garbage\n", 0644);
    CHECK(svcreg_check(root, f, 8, err, sizeof(err)) == 1 && f[0].status == SVCREG_ORPHAN && strstr(f[0].text, "unreadable"), "check: unreadable record reported, no crash");
    unlink(P("/var/lib/aether/ass/registry/junk.reg"));
    put("/var/lib/aether/ass/registry/Bad..name.reg", "PACKAGE=x\nSOURCE=y\nSHA256=z\n", 0644);
    CHECK(svcreg_check(root, f, 8, err, sizeof(err)) == 0, "check: records with invalid names are ignored");
    unlink(P("/var/lib/aether/ass/registry/Bad..name.reg"));

    if (is_root) {
        install_pkg("demopkg", "1.0-1", "demo", kDef1, 0);
        chmod(P("/usr/lib/aether/services/demo.service"), 0664);
        CHECK(svcreg_register(root, "demo", msg, sizeof(msg)) < 0 && strstr(msg, "rejected"), "register: group-writable packaged definition refused");
        chmod(P("/usr/lib/aether/services/demo.service"), 0644);
        unlink(P("/usr/lib/aether/services/demo.service"));
        put("/elsewhere", kDef1, 0644);
        if (symlink(P("/elsewhere"), P("/usr/lib/aether/services/demo.service")) != 0) perror("symlink");
        CHECK(svcreg_register(root, "demo", msg, sizeof(msg)) < 0, "register: packaged definition that is a symlink refused");
    } else {
        printf("SKIPPED: ownership/mode/symlink refusal checks need root\n");
    }
    if (failures) { printf("\n%d FAILURE(S)\n", failures); return 1; }
    printf("\nALL PASSED (0 failures)\n");
    return 0;
}
