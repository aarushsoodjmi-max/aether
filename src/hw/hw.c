#define _GNU_SOURCE
#include "hw.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

/* bounded copy: truncation is intended (fixed-size fields) and silent */
static void cpy(char *dst, size_t sz, const char *src)
{
    size_t n = strlen(src);

    if (sz == 0)
        return;
    if (n >= sz)
        n = sz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static const char *const kClass[HW_CLASS_COUNT] = { "block", "net", "input", "graphics", "pci" };

const char *hw_class_name(HwClass c)
{
    return (c >= 0 && c < HW_CLASS_COUNT) ? kClass[c] : "?";
}

int hw_class_parse(const char *s, HwClass *c)
{
    for (int i = 0; s && i < HW_CLASS_COUNT; i++)
        if (strcmp(s, kClass[i]) == 0) {
            if (c)
                *c = (HwClass)i;
            return 0;
        }
    return -1;
}

void hw_clean(char *s)
{
    size_t n = strlen(s), start = 0;

    while (n > 0 && (isspace((unsigned char)s[n - 1])))
        s[--n] = '\0';
    while (s[start] && isspace((unsigned char)s[start]))
        start++;
    if (start)
        memmove(s, s + start, strlen(s + start) + 1);
    for (char *p = s; *p; p++)
        if ((unsigned char)*p < 0x20 || (unsigned char)*p == 0x7f)
            *p = '?';
}

/* ------------------------------------------------------------------ readers */

static int path_join(char *out, size_t sz, const char *root, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
static int path_join(char *out, size_t sz, const char *root, const char *fmt, ...)
{
    char tail[PATH_MAX];
    __builtin_va_list ap;
    int n;

    __builtin_va_start(ap, fmt);
    n = vsnprintf(tail, sizeof(tail), fmt, ap);
    __builtin_va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(tail))
        return -1;
    n = snprintf(out, sz, "%s%s", root, tail);
    return (n < 0 || (size_t)n >= sz) ? -1 : 0;
}

/* First line of a small file, cleaned. 0 ok, -1 absent/unreadable. */
static int read_line(const char *path, char *out, size_t sz)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    ssize_t n;

    if (fd < 0)
        return -1;
    n = read(fd, out, sz - 1);
    close(fd);
    if (n < 0)
        return -1;
    out[n] = '\0';
    out[strcspn(out, "\n")] = '\0';
    hw_clean(out);
    return 0;
}

static void add_prop(HwDevice *d, const char *key, const char *val)
{
    if (d->nprops >= HW_MAX_PROPS || !val)
        return;
    cpy(d->props[d->nprops].key, HW_KEY_MAX, key);
    cpy(d->props[d->nprops].val, HW_VAL_MAX, val);
    d->nprops++;
}

/* property from a sysfs file, only if readable and non-empty */
static void file_prop(HwDevice *d, const char *key, const char *root, const char *fmt, const char *name)
{
    char path[PATH_MAX], v[HW_VAL_MAX];

    if (path_join(path, sizeof(path), root, fmt, name) == 0 &&
        read_line(path, v, sizeof(v)) == 0 && v[0])
        add_prop(d, key, v);
}

/* basename of a symlink target (e.g. the bound driver), or "" */
static int link_base(const char *path, char *out, size_t sz)
{
    char t[PATH_MAX];
    ssize_t n = readlink(path, t, sizeof(t) - 1);
    const char *b;

    if (n < 0)
        return -1;
    t[n] = '\0';
    b = strrchr(t, '/');
    cpy(out, sz, b ? b + 1 : t);
    return 0;
}

static HwDevice *new_device(HwInventory *inv, HwClass cls, const char *id)
{
    HwDevice *d;

    if (inv->ndevices >= HW_MAX_DEVICES) {
        inv->truncated = 1;
        return NULL;
    }
    d = &inv->devices[inv->ndevices++];
    memset(d, 0, sizeof(*d));
    d->cls = cls;
    cpy(d->id, sizeof(d->id), id);
    return d;
}

/* sorted directory listing so output is deterministic */
static int cmp_str(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

static int list_dir(const char *path, char (*names)[HW_ID_MAX], int max)
{
    DIR *dir = opendir(path);
    struct dirent *e;
    int n = 0;

    if (!dir)
        return 0;
    while ((e = readdir(dir)) && n < max) {
        if (e->d_name[0] == '.' || strlen(e->d_name) >= HW_ID_MAX)
            continue;
        cpy(names[n++], HW_ID_MAX, e->d_name);
    }
    closedir(dir);
    qsort(names, (size_t)n, HW_ID_MAX, cmp_str);
    return n;
}

static void add_node(HwDevice *d, const char *root, const char *node)
{
    char path[PATH_MAX];
    struct stat st;

    if (path_join(path, sizeof(path), root, "/dev/%s", node) == 0 && stat(path, &st) == 0) {
        char v[HW_VAL_MAX];

        snprintf(v, sizeof(v), "/dev/%s", node);
        add_prop(d, "node", v);
    }
}

/* ------------------------------------------------------------------- classes */

static void scan_block(const char *root, unsigned flags, HwInventory *inv)
{
    char (*names)[HW_ID_MAX] = malloc((size_t)HW_MAX_DEVICES * HW_ID_MAX);
    char dir[PATH_MAX];
    int n;

    if (!names)
        return;
    if (path_join(dir, sizeof(dir), root, "/sys/block") != 0) {
        free(names);
        return;
    }
    n = list_dir(dir, names, HW_MAX_DEVICES);
    for (int i = 0; i < n; i++) {
        const char *nm = names[i];
        HwDevice *d;
        char path[PATH_MAX], v[HW_VAL_MAX];
        int parts = 0;
        DIR *dd;
        struct dirent *e;

        if (!(flags & HW_SCAN_VIRTUAL) &&
            (strncmp(nm, "loop", 4) == 0 || strncmp(nm, "ram", 3) == 0 || strncmp(nm, "zram", 4) == 0))
            continue;
        /* the device may vanish between listing and reading */
        if (path_join(path, sizeof(path), root, "/sys/block/%s/dev", nm) != 0 || access(path, R_OK) != 0)
            continue;
        d = new_device(inv, HW_BLOCK, nm);
        if (!d)
            break;
        file_prop(d, "dev", root, "/sys/block/%s/dev", nm);
        if (path_join(path, sizeof(path), root, "/sys/block/%s/size", nm) == 0 &&
            read_line(path, v, sizeof(v)) == 0) {
            char *end;
            unsigned long long sectors = strtoull(v, &end, 10);

            if (*end == '\0' && v[0]) {
                snprintf(v, sizeof(v), "%llu", sectors * 512ULL);
                add_prop(d, "size_bytes", v);
            }
        }
        file_prop(d, "removable", root, "/sys/block/%s/removable", nm);
        file_prop(d, "readonly", root, "/sys/block/%s/ro", nm);
        file_prop(d, "rotational", root, "/sys/block/%s/queue/rotational", nm);
        file_prop(d, "vendor", root, "/sys/block/%s/device/vendor", nm);
        file_prop(d, "model", root, "/sys/block/%s/device/model", nm);
        if (path_join(path, sizeof(path), root, "/sys/block/%s", nm) == 0 && (dd = opendir(path))) {
            size_t l = strlen(nm);

            while ((e = readdir(dd)))
                if (strncmp(e->d_name, nm, l) == 0 && e->d_name[l] != '\0')
                    parts++;
            closedir(dd);
        }
        snprintf(v, sizeof(v), "%d", parts);
        add_prop(d, "partitions", v);
        add_node(d, root, nm);
    }
    free(names);
}

static void scan_net(const char *root, HwInventory *inv)
{
    char (*names)[HW_ID_MAX] = malloc((size_t)HW_MAX_DEVICES * HW_ID_MAX);
    char dir[PATH_MAX];
    int n;

    if (!names)
        return;
    if (path_join(dir, sizeof(dir), root, "/sys/class/net") != 0) {
        free(names);
        return;
    }
    n = list_dir(dir, names, HW_MAX_DEVICES);
    for (int i = 0; i < n; i++) {
        const char *nm = names[i];
        HwDevice *d;
        char path[PATH_MAX], v[HW_VAL_MAX];

        if (path_join(path, sizeof(path), root, "/sys/class/net/%s/type", nm) != 0 || access(path, R_OK) != 0)
            continue;
        d = new_device(inv, HW_NET, nm);
        if (!d)
            break;
        if (read_line(path, v, sizeof(v)) == 0) {
            const char *kind = strcmp(v, "772") == 0 ? "loopback" : "ethernet-like";

            add_prop(d, "type", kind);
        }
        file_prop(d, "state", root, "/sys/class/net/%s/operstate", nm);
        file_prop(d, "mac", root, "/sys/class/net/%s/address", nm);
        file_prop(d, "mtu", root, "/sys/class/net/%s/mtu", nm);
        if (path_join(path, sizeof(path), root, "/sys/class/net/%s/device/driver", nm) == 0 &&
            link_base(path, v, sizeof(v)) == 0)
            add_prop(d, "driver", v);
        if (path_join(path, sizeof(path), root, "/sys/class/net/%s/wireless", nm) == 0 && access(path, F_OK) == 0)
            add_prop(d, "wireless", "yes");
        if (path_join(path, sizeof(path), root, "/sys/class/net/%s/device", nm) == 0)
            add_prop(d, "bus-backed", access(path, F_OK) == 0 ? "yes" : "no");
    }
    free(names);
}

static void scan_input(const char *root, HwInventory *inv)
{
    char (*names)[HW_ID_MAX] = malloc((size_t)HW_MAX_DEVICES * HW_ID_MAX);
    char dir[PATH_MAX];
    int n;

    if (!names)
        return;
    if (path_join(dir, sizeof(dir), root, "/sys/class/input") != 0) {
        free(names);
        return;
    }
    n = list_dir(dir, names, HW_MAX_DEVICES);
    for (int i = 0; i < n; i++) {
        const char *nm = names[i];
        HwDevice *d;
        char path[PATH_MAX], v[HW_VAL_MAX], ev[HW_VAL_MAX] = "";
        DIR *dd;
        struct dirent *e;

        if (strncmp(nm, "input", 5) != 0 || !isdigit((unsigned char)nm[5]))
            continue;                              /* eventN/mouseN are children of inputN */
        if (path_join(path, sizeof(path), root, "/sys/class/input/%s/name", nm) != 0 || access(path, R_OK) != 0)
            continue;
        d = new_device(inv, HW_INPUT, nm);
        if (!d)
            break;
        file_prop(d, "name", root, "/sys/class/input/%s/name", nm);
        file_prop(d, "phys", root, "/sys/class/input/%s/phys", nm);
        file_prop(d, "bus", root, "/sys/class/input/%s/id/bustype", nm);
        file_prop(d, "vendor", root, "/sys/class/input/%s/id/vendor", nm);
        file_prop(d, "product", root, "/sys/class/input/%s/id/product", nm);
        if (path_join(path, sizeof(path), root, "/sys/class/input/%s", nm) == 0 && (dd = opendir(path))) {
            while ((e = readdir(dd)))
                if (strncmp(e->d_name, "event", 5) == 0 && isdigit((unsigned char)e->d_name[5]))
                    cpy(ev, sizeof(ev), e->d_name);
            closedir(dd);
        }
        if (ev[0]) {
            snprintf(v, sizeof(v), "/dev/input/%.60s", ev);
            add_prop(d, "event", v);
        }
    }
    free(names);
}

static void scan_graphics(const char *root, HwInventory *inv)
{
    char (*names)[HW_ID_MAX] = malloc((size_t)HW_MAX_DEVICES * HW_ID_MAX);
    char dir[PATH_MAX];
    int n;

    if (!names)
        return;
    if (path_join(dir, sizeof(dir), root, "/sys/class/drm") == 0) {
        n = list_dir(dir, names, HW_MAX_DEVICES);
        for (int i = 0; i < n; i++) {
            const char *nm = names[i];
            HwDevice *d;
            char path[PATH_MAX], v[HW_VAL_MAX], conns[HW_VAL_MAX] = "";

            if (strncmp(nm, "card", 4) != 0 || !isdigit((unsigned char)nm[4]) || strchr(nm, '-'))
                continue;                          /* cardN-CONNECTOR entries are connectors */
            d = new_device(inv, HW_GRAPHICS, nm);
            if (!d)
                break;
            if (path_join(path, sizeof(path), root, "/sys/class/drm/%s/device/driver", nm) == 0 &&
                link_base(path, v, sizeof(v)) == 0)
                add_prop(d, "driver", v);
            file_prop(d, "pci-vendor", root, "/sys/class/drm/%s/device/vendor", nm);
            file_prop(d, "pci-device", root, "/sys/class/drm/%s/device/device", nm);
            for (int j = 0; j < n; j++) {
                size_t l = strlen(nm);
                char st[HW_VAL_MAX];

                if (strncmp(names[j], nm, l) != 0 || names[j][l] != '-')
                    continue;
                if (path_join(path, sizeof(path), root, "/sys/class/drm/%s/status", names[j]) == 0 &&
                    read_line(path, st, sizeof(st)) == 0) {
                    size_t used = strlen(conns);
                    char one[HW_VAL_MAX];

                    snprintf(one, sizeof(one), "%.40s:%.40s", names[j] + l + 1, st);
                    if (used + strlen(one) + 2 < sizeof(conns))   /* whole entries only */
                        snprintf(conns + used, sizeof(conns) - used, "%s%.90s", used ? "," : "", one);
                }
            }
            if (conns[0])
                add_prop(d, "connectors", conns);
            add_node(d, root, nm);                 /* /dev/dri/cardN lives under dri/ */
            if (path_join(path, sizeof(path), root, "/dev/dri/%s", nm) == 0 && access(path, F_OK) == 0) {
                snprintf(v, sizeof(v), "/dev/dri/%s", nm);
                for (int k = 0; k < d->nprops; k++)
                    if (strcmp(d->props[k].key, "node") == 0)
                        cpy(d->props[k].val, HW_VAL_MAX, v);
                if (!hw_prop(d, "node"))
                    add_prop(d, "node", v);
            }
        }
    }
    if (path_join(dir, sizeof(dir), root, "/sys/class/graphics") == 0) {
        n = list_dir(dir, names, HW_MAX_DEVICES);
        for (int i = 0; i < n; i++) {
            HwDevice *d;

            if (strncmp(names[i], "fb", 2) != 0 || !isdigit((unsigned char)names[i][2]))
                continue;
            d = new_device(inv, HW_GRAPHICS, names[i]);
            if (!d)
                break;
            file_prop(d, "name", root, "/sys/class/graphics/%s/name", names[i]);
            file_prop(d, "resolution", root, "/sys/class/graphics/%s/virtual_size", names[i]);
            file_prop(d, "bpp", root, "/sys/class/graphics/%s/bits_per_pixel", names[i]);
            add_node(d, root, names[i]);
        }
    }
    free(names);
}

static void scan_pci(const char *root, HwInventory *inv)
{
    char (*names)[HW_ID_MAX] = malloc((size_t)HW_MAX_DEVICES * HW_ID_MAX);
    char dir[PATH_MAX];
    int n;

    if (!names)
        return;
    if (path_join(dir, sizeof(dir), root, "/sys/bus/pci/devices") != 0) {
        free(names);
        return;
    }
    n = list_dir(dir, names, HW_MAX_DEVICES);
    for (int i = 0; i < n; i++) {
        HwDevice *d;
        char path[PATH_MAX], v[HW_VAL_MAX];

        if (path_join(path, sizeof(path), root, "/sys/bus/pci/devices/%s/vendor", names[i]) != 0 ||
            access(path, R_OK) != 0)
            continue;
        d = new_device(inv, HW_PCI, names[i]);
        if (!d)
            break;
        file_prop(d, "vendor", root, "/sys/bus/pci/devices/%s/vendor", names[i]);
        file_prop(d, "device", root, "/sys/bus/pci/devices/%s/device", names[i]);
        file_prop(d, "class", root, "/sys/bus/pci/devices/%s/class", names[i]);
        if (path_join(path, sizeof(path), root, "/sys/bus/pci/devices/%s/driver", names[i]) == 0 &&
            link_base(path, v, sizeof(v)) == 0)
            add_prop(d, "driver", v);
    }
    free(names);
}

static void scan_cpu(const char *root, HwInventory *inv)
{
    char path[PATH_MAX], line[512];
    FILE *f;
    struct utsname u;

    memset(&inv->cpu, 0, sizeof(inv->cpu));
    if (uname(&u) == 0 && strcmp(root, "") == 0)
        cpy(inv->cpu.arch, sizeof(inv->cpu.arch), u.machine);
    if (path_join(path, sizeof(path), root, "/proc/cpuinfo") != 0 || !(f = fopen(path, "r")))
        return;
    while (fgets(line, sizeof(line), f)) {
        char *colon = strchr(line, ':'), *val;

        if (!colon)
            continue;
        *colon = '\0';
        val = colon + 1;
        hw_clean(line);
        hw_clean(val);
        if (strcmp(line, "processor") == 0)
            inv->cpu.logical++;
        else if (strcmp(line, "model name") == 0 && !inv->cpu.model[0])
            cpy(inv->cpu.model, sizeof(inv->cpu.model), val);
        else if (strcmp(line, "vendor_id") == 0 && !inv->cpu.vendor[0])
            cpy(inv->cpu.vendor, sizeof(inv->cpu.vendor), val);
    }
    fclose(f);
}

static void scan_memory(const char *root, HwInventory *inv)
{
    char path[PATH_MAX], line[256];
    FILE *f;

    inv->memory.total_kb = inv->memory.available_kb = -1;
    inv->memory.swap_total_kb = inv->memory.swap_free_kb = -1;
    if (path_join(path, sizeof(path), root, "/proc/meminfo") != 0 || !(f = fopen(path, "r")))
        return;
    while (fgets(line, sizeof(line), f)) {
        long long v;
        char key[32];

        if (sscanf(line, "%31[^:]: %lld", key, &v) != 2)
            continue;
        if (strcmp(key, "MemTotal") == 0)
            inv->memory.total_kb = v;
        else if (strcmp(key, "MemAvailable") == 0)
            inv->memory.available_kb = v;
        else if (strcmp(key, "SwapTotal") == 0)
            inv->memory.swap_total_kb = v;
        else if (strcmp(key, "SwapFree") == 0)
            inv->memory.swap_free_kb = v;
    }
    fclose(f);
}

static void scan_system(const char *root, HwInventory *inv)
{
    char path[PATH_MAX];

    if (path_join(path, sizeof(path), root, "/sys/class/dmi/id/sys_vendor") == 0)
        read_line(path, inv->system.vendor, sizeof(inv->system.vendor));
    if (path_join(path, sizeof(path), root, "/sys/class/dmi/id/product_name") == 0)
        read_line(path, inv->system.product, sizeof(inv->system.product));
    if (path_join(path, sizeof(path), root, "/sys/class/dmi/id/board_name") == 0)
        read_line(path, inv->system.board, sizeof(inv->system.board));
}

int hw_scan(const char *root, unsigned flags, HwInventory *inv)
{
    if (!root)
        root = "";
    memset(inv, 0, sizeof(*inv));
    scan_system(root, inv);
    scan_cpu(root, inv);
    scan_memory(root, inv);
    scan_block(root, flags, inv);
    scan_net(root, inv);
    scan_input(root, inv);
    scan_graphics(root, inv);
    scan_pci(root, inv);
    return inv->ndevices;
}

/* ------------------------------------------------------------------- lookup */

const char *hw_prop(const HwDevice *d, const char *key)
{
    for (int i = 0; i < d->nprops; i++)
        if (strcmp(d->props[i].key, key) == 0)
            return d->props[i].val;
    return NULL;
}

const HwDevice *hw_find(const HwInventory *inv, const char *name)
{
    const HwDevice *hit = NULL;
    const char *colon;
    HwClass cls;
    char buf[HW_ID_MAX + 8];

    if (!name || !*name)
        return NULL;
    if (strncmp(name, "/dev/", 5) == 0) {
        for (int i = 0; i < inv->ndevices; i++) {
            const char *node = hw_prop(&inv->devices[i], "node");

            if (node && strcmp(node, name) == 0)
                return &inv->devices[i];
        }
        name += 5;
    }
    colon = strchr(name, ':');
    if (colon && colon != name && (size_t)(colon - name) < sizeof(buf)) {
        memcpy(buf, name, (size_t)(colon - name));
        buf[colon - name] = '\0';
        if (hw_class_parse(buf, &cls) == 0) {
            for (int i = 0; i < inv->ndevices; i++)
                if (inv->devices[i].cls == cls && strcmp(inv->devices[i].id, colon + 1) == 0)
                    return &inv->devices[i];
            return NULL;
        }
    }
    for (int i = 0; i < inv->ndevices; i++)
        if (strcmp(inv->devices[i].id, name) == 0) {
            if (hit)
                return NULL;                       /* ambiguous across classes */
            hit = &inv->devices[i];
        }
    return hit;
}

/* ---------------------------------------------------------------- formatting */

typedef struct { char *buf; size_t size, used; int overflow; } Sb;

static void sb_put(Sb *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sb_put(Sb *s, const char *fmt, ...)
{
    __builtin_va_list ap;
    int n;

    if (s->overflow)
        return;
    __builtin_va_start(ap, fmt);
    n = vsnprintf(s->buf + s->used, s->size - s->used, fmt, ap);
    __builtin_va_end(ap);
    if (n < 0 || (size_t)n >= s->size - s->used) {
        s->overflow = 1;
        return;
    }
    s->used += (size_t)n;
}

static void sb_text_value(Sb *s, const char *v)
{
    int plain = v[0] != '\0';

    for (const char *p = v; *p; p++)
        if (*p == ' ' || *p == '"' || *p == '\\' || *p == '=')
            plain = 0;
    if (plain) {
        sb_put(s, "%s", v);
        return;
    }
    sb_put(s, "\"");
    for (const char *p = v; *p; p++) {
        if (*p == '"' || *p == '\\')
            sb_put(s, "\\%c", *p);
        else
            sb_put(s, "%c", *p);
    }
    sb_put(s, "\"");
}

static void sb_json_string(Sb *s, const char *v)
{
    sb_put(s, "\"");
    for (const unsigned char *p = (const unsigned char *)v; *p; p++) {
        if (*p == '"' || *p == '\\')
            sb_put(s, "\\%c", *p);
        else if (*p < 0x20)
            sb_put(s, "\\u%04x", *p);
        else
            sb_put(s, "%c", *p);
    }
    sb_put(s, "\"");
}

int hw_format_text(const HwInventory *inv, unsigned classes, char *buf, size_t size)
{
    Sb s = { buf, size, 0, 0 };

    if (size == 0)
        return -1;
    buf[0] = '\0';
    if (classes == 0) {
        sb_put(&s, "system vendor=");
        sb_text_value(&s, inv->system.vendor);
        sb_put(&s, " product=");
        sb_text_value(&s, inv->system.product);
        sb_put(&s, " board=");
        sb_text_value(&s, inv->system.board);
        sb_put(&s, "\ncpu arch=");
        sb_text_value(&s, inv->cpu.arch);
        sb_put(&s, " vendor=");
        sb_text_value(&s, inv->cpu.vendor);
        sb_put(&s, " model=");
        sb_text_value(&s, inv->cpu.model);
        sb_put(&s, " logical=%d\n", inv->cpu.logical);
        sb_put(&s, "memory total_kb=%lld available_kb=%lld swap_total_kb=%lld swap_free_kb=%lld\n",
               inv->memory.total_kb, inv->memory.available_kb, inv->memory.swap_total_kb,
               inv->memory.swap_free_kb);
    }
    for (int i = 0; i < inv->ndevices; i++) {
        const HwDevice *d = &inv->devices[i];

        if (classes && !(classes & (1u << d->cls)))
            continue;
        sb_put(&s, "%s %s", hw_class_name(d->cls), d->id);
        for (int k = 0; k < d->nprops; k++) {
            sb_put(&s, " %s=", d->props[k].key);
            sb_text_value(&s, d->props[k].val);
        }
        sb_put(&s, "\n");
    }
    if (inv->truncated && classes == 0)
        sb_put(&s, "# more than %d devices; list truncated\n", HW_MAX_DEVICES);
    return s.overflow ? -1 : (int)s.used;
}

int hw_format_json(const HwInventory *inv, unsigned classes, char *buf, size_t size)
{
    Sb s = { buf, size, 0, 0 };
    int first = 1;

    if (size == 0)
        return -1;
    buf[0] = '\0';
    sb_put(&s, "{\n");
    if (classes == 0) {
        sb_put(&s, "  \"system\": {\"vendor\": ");
        sb_json_string(&s, inv->system.vendor);
        sb_put(&s, ", \"product\": ");
        sb_json_string(&s, inv->system.product);
        sb_put(&s, ", \"board\": ");
        sb_json_string(&s, inv->system.board);
        sb_put(&s, "},\n  \"cpu\": {\"arch\": ");
        sb_json_string(&s, inv->cpu.arch);
        sb_put(&s, ", \"vendor\": ");
        sb_json_string(&s, inv->cpu.vendor);
        sb_put(&s, ", \"model\": ");
        sb_json_string(&s, inv->cpu.model);
        sb_put(&s, ", \"logical\": %d},\n", inv->cpu.logical);
        sb_put(&s, "  \"memory\": {\"total_kb\": %lld, \"available_kb\": %lld, "
                   "\"swap_total_kb\": %lld, \"swap_free_kb\": %lld},\n",
               inv->memory.total_kb, inv->memory.available_kb, inv->memory.swap_total_kb,
               inv->memory.swap_free_kb);
    }
    sb_put(&s, "  \"devices\": [");
    for (int i = 0; i < inv->ndevices; i++) {
        const HwDevice *d = &inv->devices[i];

        if (classes && !(classes & (1u << d->cls)))
            continue;
        sb_put(&s, "%s\n    {\"class\": \"%s\", \"id\": ", first ? "" : ",", hw_class_name(d->cls));
        sb_json_string(&s, d->id);
        for (int k = 0; k < d->nprops; k++) {
            sb_put(&s, ", ");
            sb_json_string(&s, d->props[k].key);
            sb_put(&s, ": ");
            sb_json_string(&s, d->props[k].val);
        }
        sb_put(&s, "}");
        first = 0;
    }
    sb_put(&s, "%s]%s\n}\n", first ? "" : "\n  ", inv->truncated ? "" : "");
    return s.overflow ? -1 : (int)s.used;
}

int hw_format_device(const HwDevice *d, char *buf, size_t size)
{
    Sb s = { buf, size, 0, 0 };

    if (size == 0)
        return -1;
    buf[0] = '\0';
    sb_put(&s, "class: %s\nid: %s\n", hw_class_name(d->cls), d->id);
    for (int k = 0; k < d->nprops; k++)
        sb_put(&s, "%s: %s\n", d->props[k].key, d->props[k].val);
    return s.overflow ? -1 : (int)s.used;
}
