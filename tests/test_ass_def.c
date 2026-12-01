/* Unit tests: ASS service definition parsing, validation and directory loading. */
#define _GNU_SOURCE
#include "../src/svc/ass.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static int failures;
static char dir[] = "/tmp/ass-def-XXXXXX";

#define CHECK(cond, name) do { \
    if (cond) printf("PASS: %s\n", name); \
    else { printf("FAIL: %s\n", name); failures++; } } while (0)

static void write_file(const char *name, const char *content, mode_t mode)
{
    char path[512];
    FILE *f;

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    f = fopen(path, "w");
    if (!f || fputs(content, f) == EOF) { perror(path); exit(2); }
    fclose(f);
    chmod(path, mode);
}

static int parse(const char *text, AssDef *d, char *err)
{
    return ass_def_parse(text, strlen(text), "t.service", d, err, 256);
}

static int rejects(const char *text, const char *needle)
{
    AssDef d;
    char err[256] = "";
    int rc = parse(text, &d, err);

    if (rc == 0) { printf("  (accepted)\n"); return 0; }
    if (needle && !strstr(err, needle)) { printf("  err was: %s\n", err); return 0; }
    return 1;
}

static void collect(void *ctx, const char *file, const char *msg)
{
    char *buf = ctx;

    snprintf(buf + strlen(buf), 2048 - strlen(buf), "%s|%s\n", file, msg);
}

int main(void)
{
    AssDef d;
    char err[256];

    if (!mkdtemp(dir)) { perror("mkdtemp"); return 2; }

    /* ---- WANTED_BY / boot targets (Core v0.2) ---- */
    CHECK(parse("NAME=w\nEXEC=/bin/w\n", &d, err) == 0 && d.wanted_by == ASS_TARGET_MULTI_USER, "WANTED_BY defaults to multi-user");
    CHECK(parse("NAME=w\nEXEC=/bin/w\nWANTED_BY=graphical\n", &d, err) == 0 && d.wanted_by == ASS_TARGET_GRAPHICAL, "WANTED_BY=graphical");
    CHECK(rejects("NAME=w\nEXEC=/bin/w\nWANTED_BY=rescue\n", "WANTED_BY"), "WANTED_BY=rescue rejected (rescue starts nothing)");
    CHECK(rejects("NAME=w\nEXEC=/bin/w\nWANTED_BY=sometime\n", "WANTED_BY"), "unknown WANTED_BY rejected");
    CHECK(rejects("NAME=w\nEXEC=/bin/w\nWANTED_BY=graphical\nWANTED_BY=graphical\n", NULL), "duplicate WANTED_BY rejected");
    CHECK(ass_target_parse("rescue") == ASS_TARGET_RESCUE && ass_target_parse("multi-user") == ASS_TARGET_MULTI_USER &&
          ass_target_parse("graphical") == ASS_TARGET_GRAPHICAL && ass_target_parse("x") == -1 && ass_target_parse(NULL) == -1 &&
          strcmp(ass_target_name(ASS_TARGET_GRAPHICAL), "graphical") == 0, "target names round-trip");

    /* ---- 1. parsing: defaults and full definition ---- */
    CHECK(parse("NAME=web\nEXEC=/bin/web\n", &d, err) == 0 &&
          strcmp(d.name, "web") == 0 && strcmp(d.exec, "/bin/web") == 0 &&
          d.type == ASS_TYPE_SIMPLE && d.enabled == 1 &&
          d.restart == ASS_RESTART_ON_FAILURE && d.max_restarts == 5 &&
          d.restart_delay_ms == 1000 && d.stop_timeout_ms == 3000 &&
          d.argc == 0 && d.envc == 0 && d.ndeps == 0 &&
          strcmp(d.workdir, "/") == 0, "minimal definition gets documented defaults");

    CHECK(parse("# comment\n\n  NAME = db  \r\nDESCRIPTION=Database server\n"
                "EXEC=/usr/bin/db\nARG=--port\nARG=5432\nARG=a b  c\n"
                "ENV=MODE=prod\nENV=EMPTY=\nWORKDIR=/var/lib/db\nUSER=dbuser\n"
                "GROUP=dbgrp\nTYPE=simple\nENABLED=no\nREQUIRES=net, fs\n"
                "RESTART=always\nMAX_RESTARTS=7\nRESTART_DELAY_MS=250\n"
                "STABLE_MS=5000\nSTOP_TIMEOUT_MS=1500\nSTART_GRACE_MS=20\n"
                "START_TIMEOUT_MS=900\n", &d, err) == 0, "full definition parses");
    CHECK(strcmp(d.name, "db") == 0 && strcmp(d.description, "Database server") == 0 &&
          d.argc == 3 && strcmp(d.args[0], "--port") == 0 &&
          strcmp(d.args[2], "a b  c") == 0, "ARG order and inner spaces preserved");
    CHECK(d.envc == 2 && strcmp(d.env[0], "MODE=prod") == 0 &&
          strcmp(d.env[1], "EMPTY=") == 0, "ENV entries, empty value allowed");
    CHECK(strcmp(d.workdir, "/var/lib/db") == 0 && strcmp(d.user, "dbuser") == 0 &&
          strcmp(d.group, "dbgrp") == 0 && d.enabled == 0 &&
          d.ndeps == 2 && strcmp(d.deps[1], "fs") == 0 &&
          d.restart == ASS_RESTART_ALWAYS && d.max_restarts == 7 &&
          d.restart_delay_ms == 250 && d.stable_ms == 5000 &&
          d.stop_timeout_ms == 1500 && d.start_grace_ms == 20 &&
          d.start_timeout_ms == 900, "all scalar settings applied");
    CHECK(parse("NAME=o\nEXEC=/bin/o\nTYPE=oneshot\n", &d, err) == 0 &&
          d.type == ASS_TYPE_ONESHOT && d.restart == ASS_RESTART_NEVER,
          "oneshot defaults to RESTART=never");
    CHECK(parse("NAME=o\nEXEC=/bin/o\nTYPE=oneshot\nRESTART=on-failure\n", &d, err) == 0 &&
          d.restart == ASS_RESTART_ON_FAILURE, "oneshot may retry on failure");
    CHECK(parse("NAME=x\nEXEC=/bin/x", &d, err) == 0, "no trailing newline accepted");

    /* ---- 2. validation: every rejection, with a useful message ---- */
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nBOGUS=1\n", "unknown setting 'BOGUS'"), "unknown key rejected");
    CHECK(rejects("NAME=a\nNAME=b\nEXEC=/bin/a\n", "duplicate setting 'NAME'"), "duplicate NAME rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nRESTART=never\nRESTART=always\n", "duplicate"), "duplicate RESTART rejected");
    CHECK(rejects("EXEC=/bin/a\n", "missing NAME"), "missing NAME rejected");
    CHECK(rejects("NAME=a\n", "missing EXEC"), "missing EXEC rejected");
    CHECK(rejects("NAME=a\nEXEC=bin/a\n", "absolute"), "relative EXEC rejected");
    CHECK(rejects("NAME=a\nEXEC=/\n", "absolute"), "EXEC=/ rejected");
    CHECK(rejects("NAME=a/b\nEXEC=/bin/a\n", "invalid NAME"), "NAME with slash rejected");
    CHECK(rejects("NAME=a b\nEXEC=/bin/a\n", "invalid NAME"), "NAME with space rejected");
    CHECK(rejects("NAME=\nEXEC=/bin/a\n", "invalid NAME"), "empty NAME rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nRESTART=sometimes\n", "RESTART must be"), "bad RESTART value rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nMAX_RESTARTS=101\n", "MAX_RESTARTS"), "MAX_RESTARTS > 100 rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nMAX_RESTARTS=-1\n", "MAX_RESTARTS"), "negative MAX_RESTARTS rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nMAX_RESTARTS=2x\n", "MAX_RESTARTS"), "non-numeric MAX_RESTARTS rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nRESTART_DELAY_MS=5\n", "RESTART_DELAY_MS"), "too small delay rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nSTOP_TIMEOUT_MS=0\n", "STOP_TIMEOUT_MS"), "zero stop timeout rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nTYPE=forking\n", "TYPE must"), "unsupported TYPE rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nENABLED=maybe\n", "ENABLED"), "bad ENABLED rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nTYPE=oneshot\nRESTART=always\n", "oneshot"), "oneshot + always rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nREQUIRES=a\n", "itself"), "self dependency rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nREQUIRES=b,b\n", "duplicate"), "duplicate dependency rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nREQUIRES=b,,c\n", "empty"), "empty dependency rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nREQUIRES=b,\n", "empty"), "trailing comma rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nREQUIRES=a/b\n", "REQUIRES"), "bad dependency name rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nREQUIRES=d1,d2,d3,d4,d5,d6,d7,d8,d9\n", "too many"), "9 dependencies rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nARG=\n", "ARG must not be empty"), "empty ARG rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nENV=1BAD=x\n", "ENV must be"), "ENV with bad name rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nENV=NOEQUALS\n", "ENV must be"), "ENV without = rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nENV=A=1\nENV=A=2\n", "duplicate variable"), "duplicate ENV rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nENV=AETHER_SERVICE=x\n", "set by the manager"), "reserved ENV rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nUSER=bad user\n", "invalid USER"), "bad USER rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nWORKDIR=rel\n", "WORKDIR"), "relative WORKDIR rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\njust text\n", "expected KEY=VALUE"), "line without = rejected");
    CHECK(rejects("NAME=a\nEXEC=/bin/a\nDESCRIPTION=x\x01y\n", "control character"), "control character rejected");
    {
        char big[2300];
        char many[8000] = "NAME=a\nEXEC=/bin/a\n";

        memset(big, 'x', sizeof(big) - 1);
        big[sizeof(big) - 1] = '\0';
        char text[2400];
        snprintf(text, sizeof(text), "NAME=a\nEXEC=/bin/a\nARG=%s\n", big);
        CHECK(rejects(text, "line too long"), "over-long line rejected");
        for (int i = 0; i < 17; i++)
            strcat(many, "ARG=x\n");
        CHECK(rejects(many, "too many ARG"), "17 ARG lines rejected");
    }
    {
        const char nul[] = "NAME=a\nEXEC=/bin/a\n\0NAME=b\n";
        CHECK(ass_def_parse(nul, sizeof(nul) - 1, "t", &d, err, sizeof(err)) != 0 &&
              strstr(err, "NUL"), "NUL byte rejected");
    }
    memset(&d, 0xAA, sizeof(d));
    CHECK(parse("NAME=a\nEXEC=bad\n", &d, err) != 0 && d.name[0] == '\0' &&
          d.exec[0] == '\0', "failed parse leaves a zeroed definition (no partial result)");

    /* ---- 3. files: name rule, permissions, size ---- */
    write_file("web.service", "NAME=web\nEXEC=/bin/true\n", 0644);
    snprintf(err, sizeof(err), "%s/web.service", dir);
    {
        char path[512];

        snprintf(path, sizeof(path), "%s/web.service", dir);
        CHECK(ass_def_load_file(path, &d, err, sizeof(err)) == 0 &&
              strcmp(d.name, "web") == 0, "definition file loads");
        write_file("other.service", "NAME=web\nEXEC=/bin/true\n", 0644);
        snprintf(path, sizeof(path), "%s/other.service", dir);
        CHECK(ass_def_load_file(path, &d, err, sizeof(err)) != 0 &&
              strstr(err, "does not match the file name"),
              "NAME must equal the file name (unique identifiers)");
        write_file("ww.service", "NAME=ww\nEXEC=/bin/true\n", 0666);
        chmod(dir, 0755);
        snprintf(path, sizeof(path), "%s/ww.service", dir);
        chmod(path, 0666);
        CHECK(ass_def_load_file(path, &d, err, sizeof(err)) != 0 &&
              strstr(err, "insecure"), "world-writable definition refused");
        write_file("gw.service", "NAME=gw\nEXEC=/bin/true\n", 0664);
        snprintf(path, sizeof(path), "%s/gw.service", dir);
        chmod(path, 0664);
        CHECK(ass_def_load_file(path, &d, err, sizeof(err)) != 0, "group-writable definition refused");
        snprintf(path, sizeof(path), "%s/nonexistent.service", dir);
        CHECK(ass_def_load_file(path, &d, err, sizeof(err)) != 0, "missing file reported");
        snprintf(path, sizeof(path), "%s", dir);
        CHECK(ass_def_load_file(path, &d, err, sizeof(err)) != 0 &&
              strstr(err, "not a regular file"), "directory refused");
        {
            char *huge = malloc(ASS_FILE_MAX + 100);

            memset(huge, '#', ASS_FILE_MAX + 99);
            huge[ASS_FILE_MAX + 99] = '\0';
            write_file("huge.service", huge, 0644);
            free(huge);
            snprintf(path, sizeof(path), "%s/huge.service", dir);
            CHECK(ass_def_load_file(path, &d, err, sizeof(err)) != 0 &&
                  strstr(err, "too large"), "oversized file refused");
        }
    }

    /* ---- 4. directory loading ---- */
    {
        char dir2[] = "/tmp/ass-def2-XXXXXX";
        char issues[2048] = "", path[600];
        AssDef defs[8];
        int rejected = -1, n;
        FILE *f;

        mkdtemp(dir2);
#define W(nm, txt, mode) do { snprintf(path, sizeof(path), "%s/%s", dir2, nm); \
            f = fopen(path, "w"); fputs(txt, f); fclose(f); chmod(path, mode); } while (0)
        W("zeta.service", "NAME=zeta\nEXEC=/bin/z\n", 0644);
        W("alpha.service", "NAME=alpha\nEXEC=/bin/a\n", 0644);
        W("broken.service", "NAME=broken\nEXEC=relative\n", 0644);
        W("mismatch.service", "NAME=other\nEXEC=/bin/a\n", 0644);
        W("notes.txt", "not a service", 0644);
        W(".hidden.service", "NAME=hidden\nEXEC=/bin/h\n", 0644);
        n = ass_load_dir(dir2, defs, 8, collect, issues, &rejected);
        CHECK(n == 2 && rejected == 2, "directory load: 2 valid, 2 rejected");
        CHECK(n == 2 && strcmp(defs[0].name, "alpha") == 0 &&
              strcmp(defs[1].name, "zeta") == 0, "directory load is sorted by name (deterministic)");
        CHECK(strstr(issues, "broken.service|") && strstr(issues, "mismatch.service|") &&
              !strstr(issues, "notes.txt") && !strstr(issues, "hidden"),
              "problems reported per file; non-service and hidden files ignored");
        n = ass_load_dir(dir2, defs, 1, collect, issues, &rejected);
        CHECK(n == 1 && rejected >= 1, "capacity limit enforced");
        CHECK(ass_load_dir("/nonexistent-ass-dir", defs, 8, NULL, NULL, &rejected) == -1,
              "unreadable directory reported");
        {
            char cmd[700];
            snprintf(cmd, sizeof(cmd), "rm -rf %s", dir2);
            if (system(cmd) != 0) perror("cleanup");
        }
    }

    /* ---- 5. executable check (missing executables) ---- */
    {
        char path[512];
        AssDef x;

        memset(&x, 0, sizeof(x));
        snprintf(x.exec, sizeof(x.exec), "/nonexistent/prog");
        CHECK(ass_def_check_exec(&x, err, sizeof(err)) != 0 &&
              strstr(err, "No such file"), "missing executable detected");
        snprintf(x.exec, sizeof(x.exec), "%s", dir);
        CHECK(ass_def_check_exec(&x, err, sizeof(err)) != 0 &&
              strstr(err, "not a regular file"), "directory is not an executable");
        snprintf(path, sizeof(path), "%s/data.txt", dir);
        write_file("data.txt", "x", 0644);
        snprintf(x.exec, sizeof(x.exec), "%s", path);
        CHECK(geteuid() == 0 || ass_def_check_exec(&x, err, sizeof(err)) != 0,
              "non-executable file detected");
        snprintf(x.exec, sizeof(x.exec), "/bin/sh");
        CHECK(ass_def_check_exec(&x, err, sizeof(err)) == 0, "real executable passes");
    }

    CHECK(ass_valid_name("a-b_C9") && !ass_valid_name("") && !ass_valid_name("a.b") &&
          !ass_valid_name("../x"), "ass_valid_name");

    {
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
        if (system(cmd) != 0) perror("cleanup");
    }
    printf("%s (%d failure%s)\n", failures ? "FAILED" : "ALL PASSED", failures,
           failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
