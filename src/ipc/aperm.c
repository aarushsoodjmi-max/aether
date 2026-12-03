/* aperm - permission and validation conventions. See aperm.h and docs/security.md. */
#define _GNU_SOURCE
#include "aperm.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void set_err(char *err, size_t sz, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void set_err(char *err, size_t sz, const char *fmt, ...)
{
    va_list ap;

    if (!err || sz == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(err, sz, fmt, ap);
    va_end(ap);
}

static int lower(char c) { return c >= 'a' && c <= 'z'; }
static int digit(char c) { return c >= '0' && c <= '9'; }

int aperm_valid_username(const char *s)
{
    size_t n = s ? strlen(s) : 0;

    if (n == 0 || n > 32 || !(lower(s[0]) || s[0] == '_'))
        return 0;
    for (size_t i = 1; i < n; i++)
        if (!(lower(s[i]) || digit(s[i]) || s[i] == '_' || s[i] == '-'))
            return 0;
    return 1;
}

int aperm_valid_abs_path(const char *s, size_t max)
{
    size_t n = s ? strlen(s) : 0, start = 1;

    if (n == 0 || n > max || s[0] != '/')
        return 0;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] < 0x21 || (unsigned char)s[i] > 0x7e)
            return 0;               /* control characters, spaces, non-ASCII */
    if (n == 1)
        return 1;
    if (s[n - 1] == '/')
        return 0;
    for (size_t i = 1; i <= n; i++) {
        if (s[i] == '/' || s[i] == '\0') {
            size_t len = i - start;

            if (len == 0)
                return 0;           /* empty component ("//") */
            if (len == 1 && s[start] == '.')
                return 0;
            if (len == 2 && s[start] == '.' && s[start + 1] == '.')
                return 0;
            start = i + 1;
        }
    }
    return 1;
}

int aperm_valid_devname(const char *s)
{
    size_t n = s ? strlen(s) : 0;

    if (n == 0 || n > 32 || !lower(s[0]))
        return 0;
    for (size_t i = 1; i < n; i++)
        if (!(lower(s[i]) || digit(s[i]) || s[i] == '_' || s[i] == '-'))
            return 0;
    return 1;
}

int aperm_valid_fstype(const char *s)
{
    size_t n = s ? strlen(s) : 0;

    if (n == 0 || n > 16)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!(lower(s[i]) || digit(s[i])))
            return 0;
    return 1;
}

int aperm_valid_ifname(const char *s)
{
    size_t n = s ? strlen(s) : 0;

    if (n == 0 || n > 15 || strcmp(s, ".") == 0 || strcmp(s, "..") == 0)
        return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];

        if (c < 0x21 || c > 0x7e || c == '/' || c == ':')
            return 0;
    }
    return 1;
}

static int check_node(const char *path, uid_t owner, mode_t forbid, int want_dir,
                      char *err, size_t errsz)
{
    struct stat st;

    if (!path || lstat(path, &st) < 0) {
        set_err(err, errsz, "%s: %s", path ? path : "(null)", strerror(errno));
        return -1;
    }
    if (S_ISLNK(st.st_mode)) {
        set_err(err, errsz, "%s: is a symbolic link", path);
        return -1;
    }
    if (want_dir ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)) {
        set_err(err, errsz, "%s: not a %s", path, want_dir ? "directory" : "regular file");
        return -1;
    }
    if (st.st_uid != 0 && st.st_uid != owner) {
        set_err(err, errsz, "%s: owned by uid %u (expected root)", path, (unsigned)st.st_uid);
        return -1;
    }
    if (st.st_mode & forbid) {
        set_err(err, errsz, "%s: mode %04o has forbidden bits %04o", path,
                (unsigned)(st.st_mode & 07777), (unsigned)(st.st_mode & forbid));
        return -1;
    }
    return 0;
}

int aperm_check_file(const char *path, uid_t owner, mode_t forbid, char *err, size_t errsz)
{
    return check_node(path, owner, forbid, 0, err, errsz);
}

int aperm_check_dir(const char *path, uid_t owner, mode_t forbid, char *err, size_t errsz)
{
    return check_node(path, owner, forbid, 1, err, errsz);
}

int aperm_ensure_dir(const char *path, mode_t mode, uid_t uid, gid_t gid, char *err, size_t errsz)
{
    int fd;
    struct stat st;

    if (!aperm_valid_abs_path(path, 4095) || strcmp(path, "/") == 0) {
        set_err(err, errsz, "invalid directory path");
        return -1;
    }
    if (mkdir(path, 0700) < 0 && errno != EEXIST) {
        set_err(err, errsz, "%s: %s", path, strerror(errno));
        return -1;
    }
    fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        set_err(err, errsz, "%s: %s", path, errno == ELOOP || errno == ENOTDIR
                ? "exists and is not a plain directory" : strerror(errno));
        return -1;
    }
    if (fstat(fd, &st) < 0 ||
        ((st.st_mode & 07777) != mode && fchmod(fd, mode) < 0) ||
        ((st.st_uid != uid || st.st_gid != gid) && fchown(fd, uid, gid) < 0)) {
        set_err(err, errsz, "%s: cannot set owner/mode: %s", path, strerror(errno));
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

char *aperm_read_file(const char *path, size_t max, size_t *len, char *err, size_t errsz)
{
    struct stat st;
    char *buf;
    size_t got = 0;
    int fd;

    if (!path) {
        set_err(err, errsz, "no path");
        return NULL;
    }
    fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) {
        set_err(err, errsz, "%s: %s", path, strerror(errno));
        return NULL;
    }
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        set_err(err, errsz, "%s: not a regular file", path);
        close(fd);
        return NULL;
    }
    if (st.st_size < 0 || (unsigned long long)st.st_size > max) {
        set_err(err, errsz, "%s: larger than %zu bytes", path, max);
        close(fd);
        return NULL;
    }
    buf = malloc((size_t)st.st_size + 1);
    if (!buf) {
        set_err(err, errsz, "out of memory");
        close(fd);
        return NULL;
    }
    while (got < (size_t)st.st_size) {
        ssize_t n = read(fd, buf + got, (size_t)st.st_size - got);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    close(fd);
    buf[got] = '\0';
    if (len)
        *len = got;
    return buf;
}

int aperm_write_file_atomic(const char *path, const void *data, size_t len, mode_t mode,
                            uid_t uid, gid_t gid, char *err, size_t errsz)
{
    char tmp[4200], dirp[4200], *slash;
    const char *p = data;
    size_t off = 0;
    int fd, dfd;

    if (!path || strlen(path) > 4000 || !strchr(path, '/')) {
        set_err(err, errsz, "invalid path");
        return -1;
    }
    snprintf(dirp, sizeof(dirp), "%s", path);
    slash = strrchr(dirp, '/');
    if (slash == dirp)
        slash[1] = '\0';
    else
        *slash = '\0';
    snprintf(tmp, sizeof(tmp), "%s.aether-tmp.%ld", path, (long)getpid());
    fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        set_err(err, errsz, "%s: %s", tmp, strerror(errno));
        return -1;
    }
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            set_err(err, errsz, "write %s: %s", tmp, strerror(errno));
            goto fail;
        }
        off += (size_t)n;
    }
    if (fchmod(fd, mode) < 0 ||
        ((uid != (uid_t)-1 || gid != (gid_t)-1) && fchown(fd, uid, gid) < 0)) {
        set_err(err, errsz, "%s: cannot set owner/mode: %s", tmp, strerror(errno));
        goto fail;
    }
    if (fsync(fd) < 0 || close(fd) < 0) {
        set_err(err, errsz, "sync %s: %s", tmp, strerror(errno));
        fd = -1;
        goto fail;
    }
    fd = -1;
    if (rename(tmp, path) < 0) {
        set_err(err, errsz, "rename to %s: %s", path, strerror(errno));
        unlink(tmp);
        return -1;
    }
    dfd = open(dirp, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        (void)fsync(dfd);
        close(dfd);
    }
    return 0;
fail:
    if (fd >= 0)
        close(fd);
    unlink(tmp);
    return -1;
}
