/* boot_util.c - shared helpers of the boot and install modules: path joining, tool lookup, the injectable program runner. */
#define _GNU_SOURCE
#include "boot.h"

#include <stdarg.h>
#include <string.h>
#include <unistd.h>

void boot_scpy(char *dst, size_t n, const char *src)
{
    if (n == 0)
        return;
    snprintf(dst, n, "%s", src ? src : "");
}

void boot_errf(char *err, size_t n, const char *fmt, ...)
{
    va_list ap;

    if (!err || n == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(err, n, fmt, ap);
    va_end(ap);
}

int boot_init(Boot *b, const char *root, const BootOps *ops)
{
    memset(b, 0, sizeof(*b));
    if (root && strlen(root) >= sizeof(b->root) - 64)
        return -1;
    boot_scpy(b->root, sizeof(b->root), root);
    if (ops)
        b->ops = *ops;
    return 0;
}

int boot_run(const Boot *b, const char *const *argv, const char *input, int timeout_ms, StorageRunResult *res)
{
    if (b->ops.run)
        return b->ops.run(argv, input, timeout_ms, res);
    return storage_run_program(argv, input, timeout_ms, res);
}

int boot_path(const Boot *b, const char *rel, char *out, size_t sz)
{
    int n;

    if (!rel || rel[0] != '/')
        return -1;
    n = snprintf(out, sz, "%s%s", b->root, rel);
    return (n < 0 || (size_t)n >= sz) ? -1 : 0;
}

int boot_find_tool(const Boot *b, const char *name, char *out, size_t sz)
{
    const char *dirs = b->tooldirs[0] ? b->tooldirs : "/usr/sbin:/sbin:/usr/bin:/bin";
    char list[PATH_MAX], *save = NULL, *d;

    if (!name || !name[0] || strchr(name, '/'))
        return -1;
    boot_scpy(list, sizeof(list), dirs);
    for (d = strtok_r(list, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
        int n = snprintf(out, sz, "%s/%s", d, name);

        if (n > 0 && (size_t)n < sz && d[0] == '/' && access(out, X_OK) == 0)
            return 0;
    }
    return -1;
}
