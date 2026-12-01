/*
 * ASS service definitions: NAME.service, strict KEY=VALUE (same conventions
 * as the init service files in /etc/aether/services: '#' comments, unknown keys rejected, a
 * file with any error is rejected as a whole and never partially applied).
 * Specification and key table: docs/aether-system-services.md.
 */
#define _GNU_SOURCE
#include "ass.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define LINE_MAX_LEN 1023

int ass_valid_name(const char *name)
{
    size_t len = strlen(name);

    if (len == 0 || len > ASS_NAME_MAX)
        return 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '_' || *p == '-'))
            return 0;
    }
    return 1;
}

static int valid_id(const char *s)          /* USER / GROUP */
{
    size_t len = strlen(s);
    int digits = 1;

    if (len == 0 || len > ASS_ID_MAX)
        return 0;
    for (const char *p = s; *p; p++)
        if (*p < '0' || *p > '9')
            digits = 0;
    if (digits)
        return 1;
    if (!((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z') ||
          s[0] == '_'))
        return 0;
    for (const char *p = s; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '_' || *p == '-'))
            return 0;
    }
    return 1;
}

static int valid_env_key(const char *k, size_t len)
{
    if (len == 0)
        return 0;
    for (size_t i = 0; i < len; i++) {
        char c = k[i];

        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
              (i > 0 && c >= '0' && c <= '9')))
            return 0;
    }
    return 1;
}

static int clean_text(const char *s)        /* no control characters */
{
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if ((*p < 0x20 && *p != '\t') || *p == 0x7f)
            return 0;
    return 1;
}

static int abs_path_ok(const char *p)
{
    size_t len = strlen(p);

    return len >= 1 && p[0] == '/' && clean_text(p) &&
           (len == 1 || p[len - 1] != '/');
}

static int parse_long(const char *s, long lo, long hi, long *out)
{
    char *end;
    long v;

    if (!*s)
        return 0;
    for (const char *p = s; *p; p++)
        if (*p < '0' || *p > '9')
            return 0;
    errno = 0;
    v = strtol(s, &end, 10);
    if (errno || *end || v < lo || v > hi)
        return 0;
    *out = v;
    return 1;
}

enum {
    K_NAME, K_DESCRIPTION, K_EXEC, K_WORKDIR, K_USER, K_GROUP, K_TYPE,
    K_ENABLED, K_REQUIRES, K_RESTART, K_MAX_RESTARTS, K_RESTART_DELAY_MS,
    K_STABLE_MS, K_STOP_TIMEOUT_MS, K_START_GRACE_MS, K_START_TIMEOUT_MS,
    K_ARG, K_ENV, K_WANTED_BY, K_COUNT
};

static const char *const key_names[K_COUNT] = {
    "NAME", "DESCRIPTION", "EXEC", "WORKDIR", "USER", "GROUP", "TYPE",
    "ENABLED", "REQUIRES", "RESTART", "MAX_RESTARTS", "RESTART_DELAY_MS",
    "STABLE_MS", "STOP_TIMEOUT_MS", "START_GRACE_MS", "START_TIMEOUT_MS",
    "ARG", "ENV", "WANTED_BY"
};

static void set_defaults(AssDef *d)
{
    memset(d, 0, sizeof(*d));
    snprintf(d->workdir, sizeof(d->workdir), "/");
    d->type = ASS_TYPE_SIMPLE;
    d->enabled = 1;
    d->restart = ASS_RESTART_ON_FAILURE;
    d->max_restarts = 5;
    d->restart_delay_ms = 1000;
    d->stable_ms = 60000;
    d->stop_timeout_ms = 3000;
    d->start_grace_ms = 100;
    d->start_timeout_ms = 30000;
    d->wanted_by = ASS_TARGET_MULTI_USER;
}

int ass_target_parse(const char *name)
{
    if (!name)
        return -1;
    if (strcmp(name, "rescue") == 0)
        return ASS_TARGET_RESCUE;
    if (strcmp(name, "multi-user") == 0)
        return ASS_TARGET_MULTI_USER;
    if (strcmp(name, "graphical") == 0)
        return ASS_TARGET_GRAPHICAL;
    return -1;
}

const char *ass_target_name(int target)
{
    switch (target) {
    case ASS_TARGET_RESCUE:     return "rescue";
    case ASS_TARGET_MULTI_USER: return "multi-user";
    case ASS_TARGET_GRAPHICAL:  return "graphical";
    default:                    return "any";
    }
}

static char *trim(char *s)
{
    char *e;

    while (*s == ' ' || *s == '\t')
        s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t'))
        *--e = '\0';
    return s;
}

/* Apply one KEY=VALUE. Returns NULL or a static message. */
static const char *apply(AssDef *d, int key, char *value, int *seen_restart)
{
    long n;

    if (!clean_text(value))
        return "control character in value";

    switch (key) {
    case K_NAME:
        if (!ass_valid_name(value))
            return "invalid NAME (use [A-Za-z0-9_-], 1-63 characters)";
        snprintf(d->name, sizeof(d->name), "%s", value);
        break;
    case K_DESCRIPTION:
        if (strlen(value) > ASS_DESC_MAX)
            return "DESCRIPTION too long (max 120)";
        snprintf(d->description, sizeof(d->description), "%s", value);
        break;
    case K_EXEC:
        if (!abs_path_ok(value) || strlen(value) < 2)
            return "EXEC must be an absolute path to a program";
        if (strlen(value) > ASS_PATH_MAX)
            return "EXEC too long";
        snprintf(d->exec, sizeof(d->exec), "%s", value);
        break;
    case K_WORKDIR:
        if (!abs_path_ok(value) || strlen(value) > ASS_PATH_MAX)
            return "WORKDIR must be an absolute directory path";
        snprintf(d->workdir, sizeof(d->workdir), "%s", value);
        break;
    case K_USER:
        if (!valid_id(value))
            return "invalid USER";
        snprintf(d->user, sizeof(d->user), "%s", value);
        break;
    case K_GROUP:
        if (!valid_id(value))
            return "invalid GROUP";
        snprintf(d->group, sizeof(d->group), "%s", value);
        break;
    case K_TYPE:
        if (strcmp(value, "simple") == 0)
            d->type = ASS_TYPE_SIMPLE;
        else if (strcmp(value, "oneshot") == 0)
            d->type = ASS_TYPE_ONESHOT;
        else
            return "TYPE must be simple or oneshot";
        break;
    case K_ENABLED:
        if (strcmp(value, "yes") == 0)
            d->enabled = 1;
        else if (strcmp(value, "no") == 0)
            d->enabled = 0;
        else
            return "ENABLED must be yes or no";
        break;
    case K_WANTED_BY: {
        int t = ass_target_parse(value);

        /* rescue is a boot target, not something a service can be wanted by:
         * rescue starts nothing. */
        if (t != ASS_TARGET_MULTI_USER && t != ASS_TARGET_GRAPHICAL)
            return "WANTED_BY must be multi-user or graphical";
        d->wanted_by = t;
        break;
    }
    case K_REQUIRES: {
        char *save = NULL, *tok;
        char copy[(ASS_NAME_MAX + 1) * ASS_DEPS_MAX + ASS_DEPS_MAX + 8];

        if (strlen(value) >= sizeof(copy))
            return "REQUIRES: too many dependencies (max 8)";
        snprintf(copy, sizeof(copy), "%s", value);
        if (copy[0] == '\0' || copy[0] == ',' || copy[strlen(copy) - 1] == ',')
            return "REQUIRES: empty dependency name";
        for (tok = strtok_r(copy, ",", &save); tok;
             tok = strtok_r(NULL, ",", &save)) {
            tok = trim(tok);
            if (!ass_valid_name(tok))
                return "REQUIRES: invalid or empty service name";
            if (d->ndeps >= ASS_DEPS_MAX)
                return "REQUIRES: too many dependencies (max 8)";
            for (int i = 0; i < d->ndeps; i++)
                if (strcmp(d->deps[i], tok) == 0)
                    return "REQUIRES: duplicate dependency";
            snprintf(d->deps[d->ndeps++], sizeof(d->deps[0]), "%s", tok);
        }
        if (strstr(value, ",,"))
            return "REQUIRES: empty dependency name";
        break;
    }
    case K_RESTART:
        *seen_restart = 1;
        if (strcmp(value, "never") == 0)
            d->restart = ASS_RESTART_NEVER;
        else if (strcmp(value, "on-failure") == 0)
            d->restart = ASS_RESTART_ON_FAILURE;
        else if (strcmp(value, "always") == 0)
            d->restart = ASS_RESTART_ALWAYS;
        else
            return "RESTART must be never, on-failure or always";
        break;
    case K_MAX_RESTARTS:
        if (!parse_long(value, 0, 100, &n))
            return "MAX_RESTARTS must be 0-100";
        d->max_restarts = (int)n;
        break;
    case K_RESTART_DELAY_MS:
        if (!parse_long(value, 10, 60000, &n))
            return "RESTART_DELAY_MS must be 10-60000";
        d->restart_delay_ms = n;
        break;
    case K_STABLE_MS:
        if (!parse_long(value, 10, 3600000, &n))
            return "STABLE_MS must be 10-3600000";
        d->stable_ms = n;
        break;
    case K_STOP_TIMEOUT_MS:
        if (!parse_long(value, 10, 60000, &n))
            return "STOP_TIMEOUT_MS must be 10-60000";
        d->stop_timeout_ms = n;
        break;
    case K_START_GRACE_MS:
        if (!parse_long(value, 0, 10000, &n))
            return "START_GRACE_MS must be 0-10000";
        d->start_grace_ms = n;
        break;
    case K_START_TIMEOUT_MS:
        if (!parse_long(value, 100, 600000, &n))
            return "START_TIMEOUT_MS must be 100-600000";
        d->start_timeout_ms = n;
        break;
    case K_ARG:
        if (value[0] == '\0')
            return "ARG must not be empty";
        if (d->argc >= ASS_ARG_COUNT)
            return "too many ARG lines (max 16)";
        if (strlen(value) > ASS_ARG_LEN)
            return "ARG too long (max 255)";
        snprintf(d->args[d->argc++], sizeof(d->args[0]), "%s", value);
        break;
    case K_ENV: {
        char *eq = strchr(value, '=');

        if (!eq || !valid_env_key(value, (size_t)(eq - value)))
            return "ENV must be NAME=VALUE with NAME in [A-Za-z_][A-Za-z0-9_]*";
        if (strlen(value) > ASS_ENV_LEN)
            return "ENV too long (max 255)";
        if (d->envc >= ASS_ENV_COUNT)
            return "too many ENV lines (max 16)";
        if (strncmp(value, "AETHER_SERVICE=", 15) == 0)
            return "ENV: AETHER_SERVICE is set by the manager";
        for (int i = 0; i < d->envc; i++) {
            size_t kl = (size_t)(eq - value);

            if (strncmp(d->env[i], value, kl + 1) == 0)
                return "ENV: duplicate variable";
        }
        snprintf(d->env[d->envc++], sizeof(d->env[0]), "%s", value);
        break;
    }
    default:
        return "internal error";
    }
    return NULL;
}

int ass_def_validate(const AssDef *d, char *err, size_t errsz)
{
    if (!ass_valid_name(d->name)) {
        ass_seterr(err, errsz, "missing or invalid NAME");
        return -1;
    }
    if (d->exec[0] != '/') {
        ass_seterr(err, errsz, "missing or invalid EXEC");
        return -1;
    }
    if (d->type == ASS_TYPE_ONESHOT && d->restart == ASS_RESTART_ALWAYS) {
        ass_seterr(err, errsz, "RESTART=always is not valid for TYPE=oneshot "
                   "(a oneshot that succeeded is finished)");
        return -1;
    }
    for (int i = 0; i < d->ndeps; i++) {
        if (strcmp(d->deps[i], d->name) == 0) {
            ass_seterr(err, errsz, "service cannot require itself");
            return -1;
        }
    }
    return 0;
}

int ass_def_parse(const char *text, size_t len, const char *origin,
                  AssDef *out, char *err, size_t errsz)
{
    AssDef d;
    int seen[K_COUNT] = { 0 };
    int seen_restart = 0;
    size_t pos = 0;
    int line_no = 0;

    set_defaults(&d);
    memset(out, 0, sizeof(*out));

    if (memchr(text, '\0', len)) {
        ass_seterr(err, errsz, "%s: NUL byte in file", origin);
        return -1;
    }

    while (pos < len) {
        char line[LINE_MAX_LEN + 2];
        size_t end = pos;
        size_t n;
        char *key, *value, *eq;
        int k;
        const char *msg;

        while (end < len && text[end] != '\n')
            end++;
        n = end - pos;
        line_no++;
        if (n > LINE_MAX_LEN) {
            ass_seterr(err, errsz, "%s:%d: line too long", origin, line_no);
            return -1;
        }
        memcpy(line, text + pos, n);
        line[n] = '\0';
        pos = end < len ? end + 1 : end;
        if (n > 0 && line[n - 1] == '\r')
            line[n - 1] = '\0';

        key = trim(line);
        if (*key == '\0' || *key == '#')
            continue;
        eq = strchr(key, '=');
        if (!eq) {
            ass_seterr(err, errsz, "%s:%d: expected KEY=VALUE", origin, line_no);
            return -1;
        }
        *eq = '\0';
        value = trim(eq + 1);
        key = trim(key);

        for (k = 0; k < K_COUNT; k++)
            if (strcmp(key, key_names[k]) == 0)
                break;
        if (k == K_COUNT) {
            ass_seterr(err, errsz, "%s:%d: unknown setting '%s'", origin,
                       line_no, key);
            return -1;
        }
        if (k != K_ARG && k != K_ENV && seen[k]++) {
            ass_seterr(err, errsz, "%s:%d: duplicate setting '%s'", origin,
                       line_no, key);
            return -1;
        }
        msg = apply(&d, k, value, &seen_restart);
        if (msg) {
            ass_seterr(err, errsz, "%s:%d: %s", origin, line_no, msg);
            return -1;
        }
    }

    if (!seen[K_NAME]) {
        ass_seterr(err, errsz, "%s: missing NAME", origin);
        return -1;
    }
    if (!seen[K_EXEC]) {
        ass_seterr(err, errsz, "%s: missing EXEC", origin);
        return -1;
    }
    if (d.type == ASS_TYPE_ONESHOT && !seen_restart)
        d.restart = ASS_RESTART_NEVER;     /* a oneshot default */

    {
        char verr[160];

        if (ass_def_validate(&d, verr, sizeof(verr)) != 0) {
            ass_seterr(err, errsz, "%s: %s", origin, verr);
            return -1;
        }
    }
    *out = d;
    return 0;
}

int ass_def_load_file(const char *path, AssDef *out, char *err, size_t errsz)
{
    char text[ASS_FILE_MAX + 1];
    struct stat st;
    size_t got = 0;
    int fd;
    const char *base = strrchr(path, '/');
    size_t blen;

    memset(out, 0, sizeof(*out));
    base = base ? base + 1 : path;
    blen = strlen(base);

    fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) {
        ass_seterr(err, errsz, "%s: %s", path, strerror(errno));
        return -1;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ass_seterr(err, errsz, "%s: not a regular file", path);
        close(fd);
        return -1;
    }
    if (st.st_size > ASS_FILE_MAX) {
        ass_seterr(err, errsz, "%s: file too large (max %d bytes)", path,
                   ASS_FILE_MAX);
        close(fd);
        return -1;
    }
    /* A definition is a command line run with the manager's privileges: it
     * must not be writable by anyone else. */
    if ((st.st_mode & (S_IWGRP | S_IWOTH)) ||
        (st.st_uid != 0 && st.st_uid != geteuid())) {
        ass_seterr(err, errsz, "%s: insecure ownership or permissions "
                   "(must be owned by root/manager and not group/world "
                   "writable)", path);
        close(fd);
        return -1;
    }
    while (got < (size_t)st.st_size) {
        ssize_t r = read(fd, text + got, (size_t)st.st_size - got);

        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        got += (size_t)r;
    }
    close(fd);

    if (ass_def_parse(text, got, base, out, err, errsz) != 0)
        return -1;
    if (blen != strlen(out->name) + 8 ||
        strncmp(base, out->name, strlen(out->name)) != 0 ||
        strcmp(base + strlen(out->name), ".service") != 0) {
        ass_seterr(err, errsz, "%s: NAME '%s' does not match the file name "
                   "(expected %s.service)", base, out->name, out->name);
        memset(out, 0, sizeof(*out));
        return -1;
    }
    return 0;
}

int ass_def_check_exec(const AssDef *d, char *err, size_t errsz)
{
    struct stat st;

    if (stat(d->exec, &st) != 0) {
        ass_seterr(err, errsz, "executable %s: %s", d->exec, strerror(errno));
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        ass_seterr(err, errsz, "executable %s is not a regular file", d->exec);
        return -1;
    }
    if (access(d->exec, X_OK) != 0) {
        ass_seterr(err, errsz, "executable %s: %s", d->exec, strerror(errno));
        return -1;
    }
    return 0;
}

static int str_cmp(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

int ass_load_dir(const char *dir, AssDef *defs, int max, AssIssueFn report,
                 void *ctx, int *rejected)
{
    DIR *dp = opendir(dir);
    struct dirent *de;
    char **names = NULL;
    size_t nn = 0, cap = 0;
    int count = 0, skipped = 0;

    if (rejected)
        *rejected = 0;
    if (!dp)
        return -1;

    while ((de = readdir(dp)) != NULL) {
        size_t len = strlen(de->d_name);

        if (de->d_name[0] == '.' || len <= 8 ||
            strcmp(de->d_name + len - 8, ".service") != 0)
            continue;
        if (nn == cap) {
            char **tmp = realloc(names, (cap ? cap * 2 : 16) * sizeof(*names));

            if (!tmp) {
                closedir(dp);
                goto oom;
            }
            names = tmp;
            cap = cap ? cap * 2 : 16;
        }
        names[nn] = strdup(de->d_name);
        if (!names[nn]) {
            closedir(dp);
            goto oom;
        }
        nn++;
    }
    closedir(dp);
    if (nn > 1)
        qsort(names, nn, sizeof(*names), str_cmp);

    for (size_t i = 0; i < nn; i++) {
        char path[1024], err[256];
        int pl = snprintf(path, sizeof(path), "%s/%s", dir, names[i]);

        if (pl < 0 || (size_t)pl >= sizeof(path)) {
            if (report)
                report(ctx, names[i], "path too long");
            skipped++;
            continue;
        }
        if (count >= max) {
            if (report)
                report(ctx, names[i], "service limit reached; ignored");
            skipped++;
            continue;
        }
        if (ass_def_load_file(path, &defs[count], err, sizeof(err)) != 0) {
            if (report)
                report(ctx, names[i], err);
            skipped++;
            continue;
        }
        count++;
    }
    for (size_t i = 0; i < nn; i++)
        free(names[i]);
    free(names);
    if (rejected)
        *rejected = skipped;
    return count;

oom:
    for (size_t i = 0; i < nn; i++)
        free(names[i]);
    free(names);
    errno = ENOMEM;
    return -1;
}
