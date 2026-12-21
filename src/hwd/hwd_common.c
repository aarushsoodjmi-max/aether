#define _GNU_SOURCE
#include "hwd_common.h"
#include "../ipc/aperm.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int hwd_path(char *out, size_t sz, const char *root, const char *fmt, ...)
{
    char tail[PATH_MAX];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(tail, sizeof(tail), fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(tail))
        return -1;
    n = snprintf(out, sz, "%s%s", root ? root : "", tail);
    return (n < 0 || (size_t)n >= sz) ? -1 : 0;
}

int hwd_read_str(const char *path, char *out, size_t sz)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    ssize_t n;
    size_t len;

    if (fd < 0 || sz == 0)
        return -1;
    n = read(fd, out, sz - 1);
    close(fd);
    if (n <= 0)
        return -1;
    out[n] = '\0';
    out[strcspn(out, "\n")] = '\0';
    len = strlen(out);
    while (len > 0 && isspace((unsigned char)out[len - 1]))
        out[--len] = '\0';
    for (char *p = out; *p; p++)
        if ((unsigned char)*p < 0x20 || (unsigned char)*p == 0x7f)
            *p = '?';
    return len ? 0 : -1;
}

char *hwd_read_text(const char *path, size_t max)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    char *buf;
    size_t got = 0;

    if (fd < 0 || max == 0)
        return NULL;
    buf = malloc(max + 1);
    if (!buf) {
        close(fd);
        return NULL;
    }
    while (got < max) {
        ssize_t n = read(fd, buf + got, max - got);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    close(fd);
    buf[got] = '\0';
    return buf;
}

int hwd_read_ll(const char *path, long long *v)
{
    char s[48], *end;
    long long x;

    if (hwd_read_str(path, s, sizeof(s)) != 0)
        return -1;
    errno = 0;
    x = strtoll(s, &end, 10);
    if (errno || end == s || *end != '\0')
        return -1;
    *v = x;
    return 0;
}

int hwd_write_str(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);   /* O_TRUNC is a no-op on sysfs and makes fixture files behave like attributes */
    size_t len = strlen(s);
    ssize_t n;
    int saved;

    if (fd < 0)
        return -1;
    n = write(fd, s, len);
    saved = errno;
    if (close(fd) != 0 && n >= 0)
        saved = errno, n = -1;
    if (n < 0 || (size_t)n != len) {
        errno = n < 0 ? saved : EIO;
        return -1;
    }
    return 0;
}

int hwd_write_ll(const char *path, long long v)
{
    char s[32];

    snprintf(s, sizeof(s), "%lld", v);
    return hwd_write_str(path, s);
}

int hwd_valid_component(const char *name)
{
    size_t n = name ? strlen(name) : 0;

    if (n == 0 || n > 47 || name[0] == '.')
        return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];

        if (!(isalnum(c) || c == '_' || c == '-' || c == '.' || c == ':' || c == '@' || c == '+'))
            return 0;
    }
    return 1;
}

static int cmp48(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

int hwd_list(const char *dir, char (*names)[48], int max)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    int n = 0;

    if (!d)
        return 0;
    while ((e = readdir(d)) && n < max) {
        if (e->d_name[0] == '.' || strlen(e->d_name) >= 48)
            continue;
        memcpy(names[n], e->d_name, strlen(e->d_name) + 1);
        n++;
    }
    closedir(d);
    qsort(names, (size_t)n, 48, cmp48);
    return n;
}

int hwd_uid_is_active_user(const char *root, uid_t uid)
{
    char dir[PATH_MAX], path[PATH_MAX + 64];
    DIR *d;
    struct dirent *e;
    int ok = 0;

    if (uid == 0)
        return 1;
    if (hwd_path(dir, sizeof(dir), root, "/run/aether/sessions") != 0 || !(d = opendir(dir)))
        return 0;
    while (!ok && (e = readdir(d))) {
        char *txt, *save = NULL, *ln;
        long suid = -1;
        int active = 0;

        if (e->d_name[0] != 's' || strlen(e->d_name) > 8)
            continue;
        if (snprintf(path, sizeof(path), "%s/%.15s", dir, e->d_name) >= (int)sizeof(path))
            continue;
        txt = aperm_read_file(path, 4096, NULL, NULL, 0);
        if (!txt)
            continue;
        for (ln = strtok_r(txt, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
            if (strncmp(ln, "UID=", 4) == 0)
                suid = strtol(ln + 4, NULL, 10);
            else if (strcmp(ln, "ACTIVE=1") == 0)
                active = 1;
        }
        free(txt);
        if (active && suid >= 0 && (uid_t)suid == uid)
            ok = 1;
    }
    closedir(d);
    return ok;
}

int hwd_active_session(const char *root, uid_t *uid, gid_t *gid)
{
    char dir[PATH_MAX], path[PATH_MAX];
    DIR *d;
    struct dirent *e;
    int found = -1;

    if (hwd_path(dir, sizeof(dir), root, "/run/aether/sessions") != 0 || !(d = opendir(dir)))
        return -1;
    while (found != 0 && (e = readdir(d))) {
        char *txt, *save = NULL, *ln;
        long u = -1, g = -1;
        int active = 0;

        if (e->d_name[0] != 's' || strlen(e->d_name) > 8)
            continue;
        if (snprintf(path, sizeof(path), "%s/%.15s", dir, e->d_name) >= (int)sizeof(path))
            continue;
        txt = aperm_read_file(path, 4096, NULL, NULL, 0);
        if (!txt)
            continue;
        for (ln = strtok_r(txt, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
            if (strncmp(ln, "UID=", 4) == 0)
                u = strtol(ln + 4, NULL, 10);
            else if (strncmp(ln, "GID=", 4) == 0)
                g = strtol(ln + 4, NULL, 10);
            else if (strcmp(ln, "ACTIVE=1") == 0)
                active = 1;
        }
        free(txt);
        if (active && u > 0 && g >= 0) {
            *uid = (uid_t)u;
            *gid = (gid_t)g;
            found = 0;
        }
    }
    closedir(d);
    return found;
}

static int valid_key(const char *k)
{
    size_t n = k ? strlen(k) : 0;

    if (n == 0 || n > 40)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!(islower((unsigned char)k[i]) || isdigit((unsigned char)k[i]) || k[i] == '_' || k[i] == '.' || k[i] == '-'))
            return 0;
    return 1;
}

static int valid_val(const char *v)
{
    size_t n = v ? strlen(v) : 0;

    if (n > 120)
        return 0;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)v[i] < 0x20 || (unsigned char)v[i] > 0x7e)
            return 0;
    return 1;
}

int hwd_state_get(const char *path, const char *key, char *out, size_t sz)
{
    char *txt, *save = NULL, *ln;
    size_t kl = key ? strlen(key) : 0;
    int found = -1;

    txt = aperm_read_file(path, 16384, NULL, NULL, 0);
    if (!txt)
        return -1;
    for (ln = strtok_r(txt, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save))
        if (strncmp(ln, key, kl) == 0 && ln[kl] == '=') {
            snprintf(out, sz, "%s", ln + kl + 1);
            found = 0;
        }
    free(txt);
    return found;
}

int hwd_state_set(const char *path, const char *key, const char *val)
{
    char *old, *save = NULL, *ln, *buf;
    size_t cap, used = 0, kl;
    int rc, replaced = 0;

    if (!valid_key(key) || !valid_val(val))
        return -1;
    kl = strlen(key);
    old = aperm_read_file(path, 16384, NULL, NULL, 0);
    cap = (old ? strlen(old) : 0) + strlen(key) + strlen(val) + 8;
    buf = calloc(1, cap);
    if (!buf) {
        free(old);
        return -1;
    }
    if (old)
        for (ln = strtok_r(old, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
            if (strncmp(ln, key, kl) == 0 && ln[kl] == '=') {
                used += (size_t)snprintf(buf + used, cap - used, "%s=%s\n", key, val);
                replaced = 1;
            } else if (ln[0]) {
                used += (size_t)snprintf(buf + used, cap - used, "%s\n", ln);
            }
        }
    if (!replaced)
        used += (size_t)snprintf(buf + used, cap - used, "%s=%s\n", key, val);
    rc = aperm_write_file_atomic(path, buf, used, 0644, geteuid(), getegid(), NULL, 0);   /* root daemons: root-owned; a test run as a normal user: owned by that user */
    free(buf);
    free(old);
    return rc;
}

int hwd_parse_conf(const char *text, void (*fn)(const char *, const char *, void *), void *ctx)
{
    char *copy = strdup(text ? text : ""), *save = NULL, *ln;
    int n = 0;

    if (!copy)
        return 0;
    for (ln = strtok_r(copy, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        char *eq, *k, *v;
        size_t l;

        while (isspace((unsigned char)*ln))
            ln++;
        if (*ln == '#' || *ln == '\0')
            continue;
        eq = strchr(ln, '=');
        if (!eq)
            continue;
        *eq = '\0';
        k = ln;
        v = eq + 1;
        l = strlen(k);
        while (l > 0 && isspace((unsigned char)k[l - 1]))
            k[--l] = '\0';
        while (isspace((unsigned char)*v))
            v++;
        l = strlen(v);
        while (l > 0 && isspace((unsigned char)v[l - 1]))
            v[--l] = '\0';
        if (!valid_key(k))
            continue;
        fn(k, v, ctx);
        n++;
    }
    free(copy);
    return n;
}
