#define _GNU_SOURCE
#include "hotplug.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void put(char *dst, size_t sz, const char *src)
{
    size_t n = strlen(src);

    if (n >= sz)
        n = sz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)dst[i] < 0x20 || (unsigned char)dst[i] > 0x7e)
            dst[i] = '?';
}

const char *hotplug_get(const HotplugEvent *ev, const char *key)
{
    for (int i = 0; i < ev->nkv; i++)
        if (strcmp(ev->key[i], key) == 0)
            return ev->val[i];
    return NULL;
}

int hotplug_parse(const unsigned char *buf, size_t len, HotplugEvent *ev)
{
    size_t pos = 0;
    const char *at;
    int first = 1;

    memset(ev, 0, sizeof(*ev));
    if (len < 8 || len > 8192)
        return -1;
    if (memcmp(buf, "libudev", 8) == 0)
        return -1;                                     /* a udev-processed event: not a kernel one */
    if (buf[len - 1] != '\0')
        return -1;
    while (pos < len) {
        const char *s = (const char *)buf + pos;
        size_t l = strlen(s);

        if (first) {
            const char *a = memchr(s, '@', l);

            if (!a || a == s)
                return -1;
            first = 0;
            {
                char act[16];
                size_t al = (size_t)(a - s);

                if (al >= sizeof(act))
                    return -1;
                memcpy(act, s, al);
                act[al] = '\0';
                put(ev->action, sizeof(ev->action), act);
            }
            put(ev->devpath, sizeof(ev->devpath), a + 1);
        } else if (l > 0) {
            const char *eq = strchr(s, '=');

            if (eq && eq != s && ev->nkv < HP_MAX_KV) {
                char k[24];
                size_t kl = (size_t)(eq - s);

                if (kl < sizeof(k)) {
                    memcpy(k, s, kl);
                    k[kl] = '\0';
                    put(ev->key[ev->nkv], sizeof(ev->key[0]), k);
                    put(ev->val[ev->nkv], sizeof(ev->val[0]), eq + 1);
                    ev->nkv++;
                }
            }
        }
        pos += l + 1;
    }
    if (first)
        return -1;
    at = hotplug_get(ev, "SUBSYSTEM");
    if (!at)
        return -1;
    put(ev->subsystem, sizeof(ev->subsystem), at);
    if ((at = hotplug_get(ev, "DEVTYPE")))
        put(ev->devtype, sizeof(ev->devtype), at);
    if ((at = hotplug_get(ev, "DEVNAME"))) {
        const char *b = strrchr(at, '/');

        put(ev->devname, sizeof(ev->devname), b ? b + 1 : at);
    }
    if ((at = hotplug_get(ev, "ACTION")) && strcmp(at, ev->action) != 0)
        return -1;                                     /* header and body must agree */
    return 0;
}

int hotplug_block_candidate(const char *n)
{
    if (!n || !n[0])
        return 0;
    return strncmp(n, "sd", 2) == 0 || strncmp(n, "sr", 2) == 0 || strncmp(n, "mmcblk", 6) == 0 || strncmp(n, "nvme", 4) == 0 ||
           strncmp(n, "vd", 2) == 0;
}

HotplugVerb hotplug_classify(const HotplugEvent *ev, int automount)
{
    if (strcmp(ev->subsystem, "block") == 0) {
        if (!hotplug_block_candidate(ev->devname))
            return HP_IGNORE;
        if (strcmp(ev->action, "add") == 0 && automount)
            return (strcmp(ev->devtype, "partition") == 0 || strcmp(ev->devtype, "disk") == 0) ? HP_MOUNT : HP_IGNORE;
        if (strcmp(ev->action, "remove") == 0)
            return HP_UNMOUNT;
        return HP_IGNORE;
    }
    if (strcmp(ev->subsystem, "drm") == 0)
        return (strcmp(ev->action, "change") == 0 || strcmp(ev->action, "add") == 0 || strcmp(ev->action, "remove") == 0) &&
               strcmp(ev->devtype, "drm_minor") == 0 ? HP_DISPLAY : HP_IGNORE;
    if (strcmp(ev->subsystem, "usb") == 0 || strcmp(ev->subsystem, "input") == 0 || strcmp(ev->subsystem, "sound") == 0 ||
        strcmp(ev->subsystem, "net") == 0 || strcmp(ev->subsystem, "video4linux") == 0 || strcmp(ev->subsystem, "typec") == 0 ||
        strcmp(ev->subsystem, "thunderbolt") == 0)
        return (strcmp(ev->action, "add") == 0 || strcmp(ev->action, "remove") == 0) ? HP_LOG : HP_IGNORE;
    return HP_IGNORE;
}
