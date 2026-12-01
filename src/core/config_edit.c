/*
 * Aether Core configuration: safe updates, backup and restore.
 * See config.h ("editing"). Uses only the public parse/validate interface of
 * config.c, so a value is accepted here exactly when loading would accept it.
 */
#define _GNU_SOURCE
#include "config.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static void seterr(char *err, size_t sz, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
static void seterr(char *err, size_t sz, const char *fmt, ...)
{
    __builtin_va_list ap;

    if (!err || sz == 0)
        return;
    __builtin_va_start(ap, fmt);
    vsnprintf(err, sz, fmt, ap);
    __builtin_va_end(ap);
}

/* write all of data to path atomically with the given mode */
static int write_atomic(const char *path, const char *data, size_t len,
                        mode_t mode, char *err, size_t errsz)
{
    char tmp[512], dir[512];
    int fd, dfd;
    size_t off = 0;
    const char *slash = strrchr(path, '/');

    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid()) >= (int)sizeof(tmp)) {
        seterr(err, errsz, "path too long: %s", path);
        return -1;
    }
    fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0) {
        seterr(err, errsz, "cannot create %s: %s", tmp, strerror(errno));
        return -1;
    }
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            seterr(err, errsz, "write to %s failed: %s", tmp, strerror(errno));
            close(fd);
            unlink(tmp);
            return -1;
        }
        off += (size_t)n;
    }
    if (fchmod(fd, mode) != 0 || fsync(fd) != 0 || close(fd) != 0) {
        seterr(err, errsz, "cannot flush %s: %s", tmp, strerror(errno));
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        seterr(err, errsz, "cannot replace %s: %s", path, strerror(errno));
        unlink(tmp);
        return -1;
    }
    if (slash && (size_t)(slash - path) < sizeof(dir)) {
        memcpy(dir, path, (size_t)(slash - path));
        dir[slash - path] = '\0';
        dfd = open(dir[0] ? dir : "/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) {
            fsync(dfd);
            close(dfd);
        }
    }
    return 0;
}

enum { RD_OK = 0, RD_MISSING, RD_BAD };

/* Read a config file safely (regular, not a symlink, <= max, no NUL). */
static int read_safe(const char *path, char **out, size_t *len, mode_t *mode,
                     char *err, size_t errsz)
{
    struct stat st;
    int fd;
    char *buf;
    size_t got = 0;

    *out = NULL;
    *len = 0;
    if (lstat(path, &st) != 0) {
        if (errno == ENOENT)
            return RD_MISSING;
        seterr(err, errsz, "%s: %s", path, strerror(errno));
        return RD_BAD;
    }
    if (!S_ISREG(st.st_mode)) {
        seterr(err, errsz, "%s is not a regular file (symlinks are refused)", path);
        return RD_BAD;
    }
    if (st.st_size > AETHER_CONFIG_FILE_MAX) {
        seterr(err, errsz, "%s is larger than %d bytes", path, AETHER_CONFIG_FILE_MAX);
        return RD_BAD;
    }
    fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        seterr(err, errsz, "%s: %s", path, strerror(errno));
        return RD_BAD;
    }
    buf = malloc(AETHER_CONFIG_FILE_MAX + 2);
    if (!buf) {
        close(fd);
        seterr(err, errsz, "out of memory");
        return RD_BAD;
    }
    for (;;) {
        ssize_t n = read(fd, buf + got, AETHER_CONFIG_FILE_MAX + 1 - got);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        got += (size_t)n;
        if (got > AETHER_CONFIG_FILE_MAX)
            break;
    }
    close(fd);
    if (got > AETHER_CONFIG_FILE_MAX || memchr(buf, '\0', got)) {
        free(buf);
        seterr(err, errsz, "%s is corrupted (binary data or too large); "
               "use 'config restore'", path);
        return RD_BAD;
    }
    buf[got] = '\0';
    *out = buf;
    *len = got;
    if (mode)
        *mode = st.st_mode & 07777;
    return RD_OK;
}

static int find_section_for(const char *name, int *section, char *key, size_t ksz)
{
    const char *dot = strchr(name, '.');
    char sec[24];
    AetherConfig scratch;
    char val[AETHER_LOGFILE_MAX + 1];

    if (!dot || dot == name || (size_t)(dot - name) >= sizeof(sec))
        return -1;
    memcpy(sec, name, (size_t)(dot - name));
    sec[dot - name] = '\0';
    *section = -1;
    for (int s = 0; s < AETHER_SECTION_COUNT; s++)
        if (strcasecmp(sec, aether_config_section_name(s)) == 0)
            *section = s;
    aether_config_defaults(&scratch);
    if (*section < 0 || aether_config_get(&scratch, name, val, sizeof(val)) != 0)
        return -1;                            /* unknown section or key */
    if (strlen(dot + 1) >= ksz)
        return -1;
    for (size_t i = 0; dot[1 + i]; i++)
        key[i] = (char)toupper((unsigned char)dot[1 + i]);
    key[strlen(dot + 1)] = '\0';
    return 0;
}

int aether_config_set(const char *dir, const char *name, const char *value,
                      char *err, size_t errsz)
{
    int section, rc = -1;
    char key[48], path[512], val[AETHER_CONFIG_LINE_MAX + 1], line[AETHER_CONFIG_LINE_MAX + 64];
    char *old = NULL, *out = NULL;
    size_t oldlen = 0, outlen = 0, vlen;
    mode_t mode = 0644;
    AetherConfig scratch;
    AetherConfigReport rep;
    int replaced = 0;

    if (!dir)
        dir = AETHER_CONFIG_DIR;
    if (!name || !value) {
        seterr(err, errsz, "name and value are required");
        return -1;
    }
    if (find_section_for(name, &section, key, sizeof(key)) != 0) {
        seterr(err, errsz, "unknown setting '%s' (see 'config show')", name);
        return -1;
    }
    /* normalise: trim, refuse control characters (no line injection) */
    while (*value == ' ' || *value == '\t')
        value++;
    vlen = strlen(value);
    while (vlen > 0 && (value[vlen - 1] == ' ' || value[vlen - 1] == '\t'))
        vlen--;
    if (vlen == 0 || vlen >= sizeof(val) - 1) {
        seterr(err, errsz, "value must be 1-%d characters", (int)sizeof(val) - 2);
        return -1;
    }
    memcpy(val, value, vlen);
    val[vlen] = '\0';
    for (size_t i = 0; i < vlen; i++)
        if ((unsigned char)val[i] < 0x20 || (unsigned char)val[i] == 0x7f) {
            seterr(err, errsz, "value contains a control character");
            return -1;
        }
    /* validate with the loader's own rules */
    snprintf(line, sizeof(line), "%s=%s\n", key, val);
    aether_config_defaults(&scratch);
    memset(&rep, 0, sizeof(rep));
    if (aether_config_parse(section, line, strlen(line), &scratch, &rep) != 0) {
        seterr(err, errsz, "%s: %s", name,
               rep.issue_stored ? rep.issues[0].message : "invalid value");
        return -1;
    }

    {   /* make sure the file exists (commented defaults), never touching existing files */
        int res[AETHER_SECTION_COUNT];

        aether_config_install_defaults(dir, res);
    }
    if (snprintf(path, sizeof(path), "%s/%s", dir, aether_config_section_file(section)) >= (int)sizeof(path)) {
        seterr(err, errsz, "path too long");
        return -1;
    }
    {
        int r = read_safe(path, &old, &oldlen, &mode, err, errsz);

        if (r != RD_OK) {
            if (r == RD_MISSING)
                seterr(err, errsz, "cannot create %s", path);
            return -1;
        }
    }

    out = malloc(oldlen + sizeof(line) + 2);
    if (!out) {
        seterr(err, errsz, "out of memory");
        goto done;
    }
    /* rebuild: replace the first active "KEY=" line, keep everything else */
    for (size_t pos = 0; pos < oldlen;) {
        const char *s = old + pos;
        const char *nl = memchr(s, '\n', oldlen - pos);
        size_t ll = nl ? (size_t)(nl - s) : oldlen - pos;
        size_t kl = strlen(key);
        const char *p = s;

        while (p < s + ll && (*p == ' ' || *p == '\t'))
            p++;
        if (!replaced && (size_t)(s + ll - p) >= kl && memcmp(p, key, kl) == 0) {
            const char *q = p + kl;

            while (q < s + ll && (*q == ' ' || *q == '\t'))
                q++;
            if (q < s + ll && *q == '=') {
                outlen += (size_t)snprintf(out + outlen, sizeof(line) + 2, "%s=%s\n", key, val);
                replaced = 1;
                pos += ll + (nl ? 1 : 0);
                continue;
            }
        }
        memcpy(out + outlen, s, ll);
        outlen += ll;
        out[outlen++] = '\n';
        pos += ll + (nl ? 1 : 0);
    }
    if (!replaced)
        outlen += (size_t)snprintf(out + outlen, sizeof(line) + 2, "%s=%s\n", key, val);
    if (outlen == oldlen && memcmp(out, old, oldlen) == 0) {
        rc = 1;                                       /* already that value */
        goto done;
    }
    {
        char bak[520];

        if (snprintf(bak, sizeof(bak), "%s.bak", path) >= (int)sizeof(bak)) {
            seterr(err, errsz, "path too long");
            goto done;
        }
        if (write_atomic(bak, old, oldlen, mode, err, errsz) != 0)
            goto done;
    }
    if (write_atomic(path, out, outlen, mode, err, errsz) != 0)
        goto done;
    rc = 0;
done:
    free(old);
    free(out);
    return rc;
}

static int ensure_dir(const char *dir, char *err, size_t errsz)
{
    struct stat st;

    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        seterr(err, errsz, "cannot create %s: %s", dir, strerror(errno));
        return -1;
    }
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        seterr(err, errsz, "%s is not a directory", dir);
        return -1;
    }
    return 0;
}

int aether_config_backup(const char *dir, const char *backup_dir,
                         char *err, size_t errsz)
{
    char *data[AETHER_SECTION_COUNT] = { 0 };
    size_t len[AETHER_SECTION_COUNT] = { 0 };
    mode_t mode[AETHER_SECTION_COUNT] = { 0 };
    int saved = 0, rc = -1;

    if (!dir)
        dir = AETHER_CONFIG_DIR;
    if (!backup_dir) {
        seterr(err, errsz, "backup directory required");
        return -1;
    }
    /* Phase 1: read every source. A corrupted file aborts before the existing
     * backup is touched, so a good backup is never half-overwritten. */
    for (int s = 0; s < AETHER_SECTION_COUNT; s++) {
        char src[512];

        snprintf(src, sizeof(src), "%s/%s", dir, aether_config_section_file(s));
        if (read_safe(src, &data[s], &len[s], &mode[s], err, errsz) == RD_BAD)
            goto done;
    }
    if (ensure_dir(backup_dir, err, errsz) != 0)
        goto done;
    for (int s = 0; s < AETHER_SECTION_COUNT; s++) {
        char dst[512];

        if (!data[s])
            continue;
        snprintf(dst, sizeof(dst), "%s/%s", backup_dir, aether_config_section_file(s));
        if (write_atomic(dst, data[s], len[s], mode[s], err, errsz) != 0)
            goto done;
        saved++;
    }
    rc = saved;
done:
    for (int s = 0; s < AETHER_SECTION_COUNT; s++)
        free(data[s]);
    return rc;
}

int aether_config_restore(const char *dir, const char *backup_dir,
                          char *err, size_t errsz)
{
    char *data[AETHER_SECTION_COUNT] = { 0 };
    size_t len[AETHER_SECTION_COUNT] = { 0 };
    mode_t mode[AETHER_SECTION_COUNT] = { 0 };
    int restored = 0, rc = -1;

    if (!dir)
        dir = AETHER_CONFIG_DIR;
    if (!backup_dir) {
        seterr(err, errsz, "backup directory required");
        return -1;
    }
    /* Phase 1: read and check every backup file before touching anything. */
    for (int s = 0; s < AETHER_SECTION_COUNT; s++) {
        char src[512];
        int r;

        snprintf(src, sizeof(src), "%s/%s", backup_dir, aether_config_section_file(s));
        r = read_safe(src, &data[s], &len[s], &mode[s], err, errsz);
        if (r == RD_BAD)
            goto done;
    }
    if (ensure_dir(dir, err, errsz) != 0)
        goto done;
    /* Phase 2: replace; the current file is kept as NAME.pre-restore. */
    for (int s = 0; s < AETHER_SECTION_COUNT; s++) {
        char cur[512], keep[540];

        if (!data[s])
            continue;
        snprintf(cur, sizeof(cur), "%s/%s", dir, aether_config_section_file(s));
        snprintf(keep, sizeof(keep), "%s.pre-restore", cur);
        if (rename(cur, keep) != 0 && errno != ENOENT) {
            seterr(err, errsz, "cannot keep %s: %s", cur, strerror(errno));
            goto done;
        }
        if (write_atomic(cur, data[s], len[s], mode[s] ? mode[s] : 0644, err, errsz) != 0) {
            rename(keep, cur);                /* put the old one back */
            goto done;
        }
        restored++;
    }
    if (restored == 0) {
        seterr(err, errsz, "no configuration files in %s", backup_dir);
        goto done;
    }
    rc = restored;
done:
    for (int s = 0; s < AETHER_SECTION_COUNT; s++)
        free(data[s]);
    return rc;
}
