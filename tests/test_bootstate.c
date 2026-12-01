/* Unit tests: boot target selection, runtime directories, boot-state files. */
#define _GNU_SOURCE
#include "../src/core/bootstate.h"
#include "../src/core/config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
#define CHECK(c, n) do { if (c) printf("PASS: %s\n", n); else { printf("FAIL: %s\n", n); failures++; } } while (0)
static char dir[] = "/tmp/aether-bs-XXXXXX";
static char *slurp(const char *rel) { static char b[4096], p[400]; snprintf(p, sizeof(p), "%s%s", dir, rel); FILE *f = fopen(p, "r"); size_t n = f ? fread(b, 1, sizeof(b) - 1, f) : 0; if (f) fclose(f); b[n] = 0; return f ? b : NULL; }

int main(void)
{
    char out[32], bad[64];
    AetherTargetSource src;
    int cb;

    if (!mkdtemp(dir)) return 2;

    CHECK(aether_cmdline_target("console=ttyS0 aether.target=rescue quiet", out, sizeof(out)) == 0 && strcmp(out, "rescue") == 0, "cmdline: target found among other options");
    CHECK(aether_cmdline_target("console=ttyS0 quiet", out, sizeof(out)) == -1, "cmdline: absent");
    CHECK(aether_cmdline_target("xaether.target=rescue", out, sizeof(out)) == -1, "cmdline: only a whole word matches");
    CHECK(aether_cmdline_target("aether.target=bogus", out, sizeof(out)) == 1 && strcmp(out, "bogus") == 0, "cmdline: invalid value reported");
    CHECK(aether_cmdline_target("aether.target=graphical aether.target=rescue", out, sizeof(out)) == 0 && strcmp(out, "rescue") == 0, "cmdline: last occurrence wins");
    CHECK(aether_cmdline_target("aether.target=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", out, sizeof(out)) == 1, "cmdline: overlong value is invalid, not a buffer overflow");
    CHECK(aether_cmdline_target("aether.target=\n", out, sizeof(out)) == 1, "cmdline: empty value invalid");

    aether_select_target("aether.target=rescue", "graphical", out, sizeof(out), &src, &cb);
    CHECK(strcmp(out, "rescue") == 0 && src == AETHER_TSRC_CMDLINE && !cb, "select: command line beats configuration");
    aether_select_target("quiet", "graphical", out, sizeof(out), &src, &cb);
    CHECK(strcmp(out, "graphical") == 0 && src == AETHER_TSRC_CONFIG, "select: configuration used without a command-line option");
    aether_select_target("aether.target=nope", "graphical", out, sizeof(out), &src, &cb);
    CHECK(strcmp(out, "graphical") == 0 && cb == 1, "select: invalid command line ignored and flagged");
    aether_select_target(NULL, NULL, out, sizeof(out), &src, &cb);
    CHECK(strcmp(out, "multi-user") == 0 && src == AETHER_TSRC_DEFAULT, "select: default multi-user");
    aether_select_target(NULL, "garbage", out, sizeof(out), &src, &cb);
    CHECK(strcmp(out, "multi-user") == 0, "select: invalid configured value falls back to default");

    CHECK(aether_runtime_dirs_ensure(dir, bad, sizeof(bad)) == 0, "runtime dirs: created");
    {
        struct stat st;
        char p[400];
        snprintf(p, sizeof(p), "%s/run/aether", dir);
        CHECK(stat(p, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 0777) == 0755, "runtime dirs: /run/aether is 0755");
        snprintf(p, sizeof(p), "%s/var/lib/aether/ass", dir);
        CHECK(stat(p, &st) == 0 && S_ISDIR(st.st_mode), "runtime dirs: persistent ASS state dir exists");
        chmod(p, 0777);
        aether_runtime_dirs_ensure(dir, NULL, 0);
        stat(p, &st);
        CHECK((st.st_mode & 0777) == 0755, "runtime dirs: wrong mode on an existing directory is corrected");
    }
    CHECK(aether_runtime_dirs_ensure(dir, bad, sizeof(bad)) == 0, "runtime dirs: idempotent");
    {   /* a file where a directory must go is reported, never removed */
        char d2[] = "/tmp/aether-bs2-XXXXXX", p[400];
        FILE *f;
        mkdtemp(d2);
        snprintf(p, sizeof(p), "%s/run", d2);
        f = fopen(p, "w"); fputs("x", f); fclose(f);
        CHECK(aether_runtime_dirs_ensure(d2, bad, sizeof(bad)) >= 1 && strcmp(bad, "/run/aether") == 0 && access(p, F_OK) == 0,
              "runtime dirs: obstruction reported with its path, file untouched");
    }

    {
        AetherBootState bs;

        aether_boot_state_init(&bs, "multi-user", AETHER_TSRC_CONFIG);
        aether_boot_stage(&bs, "early-mounts", 1, 400, NULL);
        aether_boot_stage(&bs, "config", 0, 410, "bad file");
        aether_boot_stage(&bs, "up", 1, 900, NULL);
        CHECK(bs.problems == 1 && strcmp(bs.first_problem, "config: bad file") == 0, "stages: failure counted with its reason");
        CHECK(aether_boot_state_write(&bs, dir) == 0, "state files written");
        {
            char *s = slurp("/run/aether/boot-status");
            CHECK(s && strstr(s, "target=multi-user\n") && strstr(s, "target_source=config\n") && strstr(s, "stage=up\n") && strstr(s, "degraded=yes\n") &&
                  strstr(s, "stage.early-mounts=ok 400\n") && strstr(s, "stage.config=fail 410\n") && strstr(s, "first_problem=config: bad file\n"),
                  "boot-status content");
        }
        CHECK(slurp("/run/aether/boot-target") && strcmp(slurp("/run/aether/boot-target"), "multi-user\n") == 0, "boot-target is one word");
        for (int i = 0; i < 30; i++) aether_boot_stage(&bs, "x", 1, i, NULL);
        CHECK(bs.nstages == AETHER_BOOT_STAGES_MAX && aether_boot_state_write(&bs, dir) == 0, "stage list is bounded");
        {
            char p[400];
            snprintf(p, sizeof(p), "%s/run/aether/boot-status.tmp", dir);
            CHECK(access(p, F_OK) != 0, "atomic write leaves no temporary file");
        }
        CHECK(aether_boot_state_write(&bs, "/nonexistent-root") != 0, "write failure reported");
    }
    printf(failures ? "FAILED (%d)\n" : "ALL PASSED (%d failures)\n", failures);
    return failures ? 1 : 0;
}
