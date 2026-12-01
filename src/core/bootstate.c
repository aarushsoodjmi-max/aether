#define _GNU_SOURCE
#include "bootstate.h"
#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Persistent state is created too, so services never race for these paths. */
const AetherRuntimeDir aether_runtime_dirs[] = {
    { "/run/aether",            0755 },   /* world-readable state: boot-target, boot-status */
    { "/var/log/aether",        0755 },
    { "/var/lib/aether",        0755 },
    { "/var/lib/aether/ass",    0755 },   /* ASS enable/disable overrides */
};
const int aether_runtime_dir_count = (int)(sizeof(aether_runtime_dirs) / sizeof(aether_runtime_dirs[0]));

static int mkdir_p_mode(const char *path, mode_t mode)
{
    char tmp[512];

    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp))
        return -1;
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
            return -1;
        *p = '/';
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

int aether_runtime_dirs_ensure(const char *root, char *bad, size_t badsz)
{
    int failures = 0;

    if (!root)
        root = "";
    for (int i = 0; i < aether_runtime_dir_count; i++) {
        char path[512];
        struct stat st;
        int ok = 0;

        if (snprintf(path, sizeof(path), "%s%s", root, aether_runtime_dirs[i].path) < (int)sizeof(path) &&
            mkdir_p_mode(path, aether_runtime_dirs[i].mode) == 0 &&
            stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            if ((st.st_mode & 07777) != aether_runtime_dirs[i].mode)
                (void)chmod(path, aether_runtime_dirs[i].mode);
            ok = 1;
        }
        if (!ok) {
            if (failures == 0 && bad && badsz)
                snprintf(bad, badsz, "%s", aether_runtime_dirs[i].path);
            failures++;
        }
    }
    return failures;
}

const char *aether_target_source_name(AetherTargetSource s)
{
    switch (s) {
    case AETHER_TSRC_CONFIG:  return "config";
    case AETHER_TSRC_CMDLINE: return "cmdline";
    default:                  return "default";
    }
}

int aether_cmdline_target(const char *cmdline, char *out, size_t outsz)
{
    static const char key[] = "aether.target=";
    int rc = -1;
    const char *p = cmdline;

    if (!cmdline || outsz == 0)
        return -1;
    while (*p) {
        const char *w;
        size_t n;

        while (*p == ' ' || *p == '\t' || *p == '\n')
            p++;
        w = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n')
            p++;
        n = (size_t)(p - w);
        if (n >= sizeof(key) - 1 && memcmp(w, key, sizeof(key) - 1) == 0) {
            size_t vl = n - (sizeof(key) - 1);
            char v[AETHER_TARGET_MAX + 1];

            if (vl > AETHER_TARGET_MAX)
                vl = AETHER_TARGET_MAX;
            memcpy(v, w + sizeof(key) - 1, vl);
            v[vl] = '\0';
            rc = (n - (sizeof(key) - 1) <= AETHER_TARGET_MAX && aether_config_valid_target(v)) ? 0 : 1;
            snprintf(out, outsz, "%s", v);
        }
    }
    return rc;
}

void aether_select_target(const char *cmdline, const char *configured,
                          char *out, size_t outsz, AetherTargetSource *src,
                          int *cmdline_bad)
{
    char v[AETHER_TARGET_MAX + 1] = "";
    int r = aether_cmdline_target(cmdline, v, sizeof(v));

    if (cmdline_bad)
        *cmdline_bad = (r == 1);
    if (r == 0) {
        snprintf(out, outsz, "%s", v);
        if (src) *src = AETHER_TSRC_CMDLINE;
    } else if (configured && aether_config_valid_target(configured)) {
        snprintf(out, outsz, "%s", configured);
        if (src) *src = AETHER_TSRC_CONFIG;
    } else {
        snprintf(out, outsz, "multi-user");
        if (src) *src = AETHER_TSRC_DEFAULT;
    }
}

void aether_boot_state_init(AetherBootState *bs, const char *target, AetherTargetSource src)
{
    memset(bs, 0, sizeof(*bs));
    snprintf(bs->target, sizeof(bs->target), "%s", target);
    bs->source = src;
}

void aether_boot_stage(AetherBootState *bs, const char *name, int ok, long long at_ms, const char *why)
{
    if (bs->nstages < AETHER_BOOT_STAGES_MAX) {
        AetherStage *s = &bs->stages[bs->nstages++];

        snprintf(s->name, sizeof(s->name), "%s", name);
        s->ok = ok;
        s->at_ms = at_ms;
    }
    if (!ok) {
        if (bs->problems++ == 0 && why)
            snprintf(bs->first_problem, sizeof(bs->first_problem), "%s: %s", name, why);
    }
}

static int write_atomic(const char *path, const char *data, size_t len, mode_t mode)
{
    char tmp[540];
    int fd;
    size_t off = 0;

    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    unlink(tmp);
    fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0)
        return -1;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            close(fd);
            unlink(tmp);
            return -1;
        }
        off += (size_t)n;
    }
    if (close(fd) != 0 || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

int aether_boot_state_write(const AetherBootState *bs, const char *root)
{
    char path[512], text[1536], tgt[32];
    size_t n = 0;
    int w;

    if (!root)
        root = "";
    w = snprintf(text, sizeof(text),
                 "format=1\ntarget=%s\ntarget_source=%s\nstage=%s\ndegraded=%s\n",
                 bs->target, aether_target_source_name(bs->source),
                 bs->nstages ? bs->stages[bs->nstages - 1].name : "none",
                 bs->problems ? "yes" : "no");
    n = (size_t)w;
    for (int i = 0; i < bs->nstages && n < sizeof(text); i++) {
        w = snprintf(text + n, sizeof(text) - n, "stage.%s=%s %lld\n",
                     bs->stages[i].name, bs->stages[i].ok ? "ok" : "fail",
                     bs->stages[i].at_ms);
        if (w < 0 || (size_t)w >= sizeof(text) - n)
            break;
        n += (size_t)w;
    }
    if (bs->problems && n < sizeof(text)) {
        w = snprintf(text + n, sizeof(text) - n, "problems=%d\nfirst_problem=%s\n",
                     bs->problems, bs->first_problem);
        if (w > 0 && (size_t)w < sizeof(text) - n)
            n += (size_t)w;
    }
    snprintf(path, sizeof(path), "%s%s", root, AETHER_BOOT_STATUS);
    if (write_atomic(path, text, n, 0644) != 0)
        return -1;
    snprintf(path, sizeof(path), "%s%s", root, AETHER_BOOT_TARGET);
    w = snprintf(tgt, sizeof(tgt), "%s\n", bs->target);
    return write_atomic(path, tgt, (size_t)w, 0644);
}
