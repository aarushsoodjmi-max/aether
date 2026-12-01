/* Unit tests: safe configuration updates, backup and restore. */
#define _GNU_SOURCE
#include "../src/core/config.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
#define CHECK(c, n) do { if (c) printf("PASS: %s\n", n); else { printf("FAIL: %s\n", n); failures++; } } while (0)
static char dir[] = "/tmp/aether-ce-XXXXXX";
static char *P(const char *n) { static char b[8][300]; static int i; i = (i + 1) % 8; snprintf(b[i], 300, "%s/%s", dir, n); return b[i]; }
static void put(const char *path, const char *s) { FILE *f = fopen(path, "w"); fputs(s, f); fclose(f); }
static char *slurp(const char *path) { static char b[8192]; FILE *f = fopen(path, "r"); size_t n = f ? fread(b, 1, sizeof(b) - 1, f) : 0; if (f) fclose(f); b[n] = 0; return f ? b : NULL; }
static int count_tmp(void) { char cmd[400]; snprintf(cmd, sizeof(cmd), "ls %s %s/bk 2>/dev/null | grep -c '\\.tmp'", dir, dir); FILE *p = popen(cmd, "r"); int n = 0; if (fscanf(p, "%d", &n) != 1) n = 0; pclose(p); return n; }

int main(void)
{
    char err[256];
    AetherConfig cfg;
    AetherConfigReport rep;

    if (!mkdtemp(dir)) return 2;

    put(P("boot.conf"), "# my boot settings\nBANNER=no\n\n# keep me\nTARGET=multi-user\n");
    CHECK(aether_config_set(dir, "boot.target", "graphical", err, sizeof(err)) == 0, "set: valid value accepted");
    CHECK(strcmp(slurp(P("boot.conf")), "# my boot settings\nBANNER=no\n\n# keep me\nTARGET=graphical\n") == 0, "set: line replaced in place, comments and other keys preserved");
    CHECK(strcmp(slurp(P("boot.conf.bak")), "# my boot settings\nBANNER=no\n\n# keep me\nTARGET=multi-user\n") == 0, "set: previous file kept as .bak");
    aether_config_load(dir, &cfg, &rep);
    CHECK(rep.issue_count == 0 && strcmp(cfg.boot.target, "graphical") == 0 && cfg.boot.banner == 0, "set: result loads cleanly with the new value");
    CHECK(aether_config_set(dir, "boot.target", "graphical", err, sizeof(err)) == 1, "set: same value reports unchanged");
    CHECK(aether_config_set(dir, "BOOT.target", " rescue ", err, sizeof(err)) == 0 && strstr(slurp(P("boot.conf")), "TARGET=rescue\n"), "set: section/key case-insensitive, value trimmed");

    CHECK(aether_config_set(dir, "boot.target", "bogus", err, sizeof(err)) == -1 && strstr(err, "expected"), "set: invalid value rejected with the loader's message");
    CHECK(strstr(slurp(P("boot.conf")), "TARGET=rescue\n") != NULL, "set: rejected value leaves file untouched");
    CHECK(aether_config_set(dir, "boot.nothing", "1", err, sizeof(err)) == -1 && strstr(err, "unknown"), "set: unknown key rejected");
    CHECK(aether_config_set(dir, "nosection.x", "1", err, sizeof(err)) == -1, "set: unknown section rejected");
    CHECK(aether_config_set(dir, "system.hostname", "evil\nTARGET=rescue", err, sizeof(err)) == -1 && strstr(err, "control"), "set: newline injection refused");
    CHECK(aether_config_set(dir, "system.hostname", "", err, sizeof(err)) == -1, "set: empty value refused");
    CHECK(aether_config_set(dir, "system.hostname", "bad host!", err, sizeof(err)) == -1, "set: hostname validated by loader rules");

    /* creates a missing file from commented defaults, and appends a missing key */
    CHECK(aether_config_set(dir, "logging.level", "debug", err, sizeof(err)) == 0 && strstr(slurp(P("logging.conf")), "LEVEL=debug\n") != NULL, "set: missing file created from defaults, then edited");
    put(P("services.conf"), "# only a comment\n");
    CHECK(aether_config_set(dir, "services.stop_grace_ms", "3000", err, sizeof(err)) == 0 && strcmp(slurp(P("services.conf")), "# only a comment\nSTOP_GRACE_MS=3000\n") == 0, "set: missing key appended");
    put(P("system.conf"), "HOSTNAME=a");
    CHECK(aether_config_set(dir, "system.hostname", "b", err, sizeof(err)) == 0 && strcmp(slurp(P("system.conf")), "HOSTNAME=b\n") == 0, "set: file without trailing newline");

    /* corrupted and hostile targets */
    {
        FILE *f = fopen(P("logging.conf"), "w"); fwrite("LEVEL=info\0\0junk", 1, 16, f); fclose(f);
    }
    CHECK(aether_config_set(dir, "logging.level", "warn", err, sizeof(err)) == -1 && strstr(err, "corrupted") && strstr(err, "restore"), "set: corrupted file refused, restore suggested");
    unlink(P("services.conf"));
    symlink("/etc/hostname", P("services.conf"));
    CHECK(aether_config_set(dir, "services.stop_grace_ms", "2000", err, sizeof(err)) == -1 && strstr(err, "symlink"), "set: symlink refused");
    unlink(P("services.conf"));

    /* backup / restore */
    put(P("system.conf"), "HOSTNAME=original\n");
    put(P("boot.conf"), "BANNER=yes\n");
    put(P("logging.conf"), "LEVEL=error\n");
    CHECK(aether_config_backup(dir, P("bk"), err, sizeof(err)) == 3, "backup: saves the 3 existing files");
    CHECK(strcmp(slurp(P("bk/system.conf")), "HOSTNAME=original\n") == 0, "backup: content identical");
    put(P("system.conf"), "HOSTNAME=changed\n");
    {
        FILE *f = fopen(P("boot.conf"), "w"); fwrite("\0\0\0", 1, 3, f); fclose(f);
    }
    CHECK(aether_config_backup(dir, P("bk"), err, sizeof(err)) == -1 && strcmp(slurp(P("bk/system.conf")), "HOSTNAME=original\n") == 0,
          "backup: a corrupted source never overwrites the good backup");
    CHECK(aether_config_restore(dir, P("bk"), err, sizeof(err)) == 3, "restore: restores all files");
    CHECK(strcmp(slurp(P("system.conf")), "HOSTNAME=original\n") == 0 && strcmp(slurp(P("boot.conf")), "BANNER=yes\n") == 0, "restore: content back (corruption repaired)");
    CHECK(strcmp(slurp(P("system.conf.pre-restore")), "HOSTNAME=changed\n") == 0, "restore: replaced file kept as .pre-restore");
    put(P("bk/system.conf"), "HOSTNAME=x\n");
    {
        FILE *f = fopen(P("bk/boot.conf"), "w"); fwrite("a\0b", 1, 3, f); fclose(f);
    }
    put(P("system.conf"), "HOSTNAME=live\n");
    CHECK(aether_config_restore(dir, P("bk"), err, sizeof(err)) == -1 && strcmp(slurp(P("system.conf")), "HOSTNAME=live\n") == 0,
          "restore: one corrupt backup file aborts before anything is replaced");
    CHECK(aether_config_restore(dir, P("empty-none"), err, sizeof(err)) == -1, "restore: missing backup directory refused");
    CHECK(count_tmp() == 0, "no temporary files left behind");
    printf(failures ? "FAILED (%d)\n" : "ALL PASSED (%d failures)\n", failures);
    return failures ? 1 : 0;
}
