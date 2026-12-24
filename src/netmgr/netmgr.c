/* netmgr - Aether network management layer. See netmgr.h and docs/networking.md. */
#define _GNU_SOURCE
/* Every snprintf into a fixed field here truncates on purpose (names, sysfs values come from the
 * outside and are length-bounded); silence the compiler's "may be truncated" notice for this file. */
#pragma GCC diagnostic ignored "-Wformat-truncation"
#include "netmgr.h"
#include "environment.h"
#include "../ipc/aperm.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NM_MAX_IF     32
#define NM_MAX_ADDR   4
#define NM_EVENTS     16
#define NM_PROFILE_MAX 4096
#define NM_NAME       16               /* IFNAMSIZ */

/* ------------------------------------------------------------------ types */

typedef struct {
    char name[NM_NAME];
    char oper[16];                      /* operstate: up down unknown dormant ... */
    int  carrier;                       /* 1, 0 or -1 unknown */
    int  mtu;                           /* 0 unknown */
    int  speed;                         /* Mb/s, -1 unknown */
    unsigned flags;
    int  type;                          /* ARPHRD_* */
    int  wireless;
    char driver[64];
    int  loopback;
    char mac[24];
    int  naddr;
    char addr[NM_MAX_ADDR][INET6_ADDRSTRLEN + 5];         /* "a.b.c.d/n" */
} IfInfo;

typedef struct {
    char   name[NM_NAME];
    char   oper[16];
    char   addrs[NM_MAX_ADDR * 25];
    time_t since;
    unsigned flaps;
} Track;

typedef struct { time_t when; char iface[NM_NAME]; char text[120]; } Event;

typedef struct {
    char iface[NM_NAME];
    int  has_addr;  struct in_addr addr;  int prefix;
    int  has_gw;    struct in_addr gw;
    int  has_addr6; struct in6_addr addr6; int prefix6;
    int  has_gw6;   struct in6_addr gw6;
    int  ndns;      struct in_addr dns[3];
    int  ndns6;     struct in6_addr dns6[3];
    int  dhcp;
    int  dhcp6, slaac;
    int has_wifi; char wifi_ssid[33], wifi_psk[65], wifi_country[3];
} Profile;

typedef struct {
    int  has_default;
    char gw[INET6_ADDRSTRLEN];          /* "" when on-link */
    int family;
    char dev[NM_NAME];
    long metric;
} RouteInfo;

typedef struct { int n; char ns[8][INET6_ADDRSTRLEN]; } DnsInfo;

struct NetMgr {
    char     root[1024];
    IfInfo   cur[NM_MAX_IF];
    int      ncur;
    Track    tr[NM_MAX_IF];
    int      ntr;
    Event    ev[NM_EVENTS];
    int      ev_next, ev_count;
    int      baseline;
    long long last_tick_ms;
    time_t   started;
    char     snap[8192];
    AetherEnvironment environment;
};

/* ---------------------------------------------------------------- helpers */

static void rl(AipcReply *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void rl(AipcReply *r, const char *fmt, ...)
{
    char buf[900];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    aipc_reply_line(r, "%s", buf);
}

static int pjoin(const NetMgr *nm, char *out, size_t sz, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static int pjoin(const NetMgr *nm, char *out, size_t sz, const char *fmt, ...)
{
    char tail[512];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(tail, sizeof(tail), fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(tail))
        return -1;
    n = snprintf(out, sz, "%s%s", nm->root, tail);
    return (n < 0 || (size_t)n >= sz) ? -1 : 0;
}

static long long mono_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Bounded read for sysfs/procfs files (their st_size is not the content size). */
static int slurp(const char *path, char *buf, size_t sz)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY);
    size_t got = 0;

    if (fd < 0)
        return -1;
    while (got + 1 < sz) {
        ssize_t n = read(fd, buf + got, sz - 1 - got);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    close(fd);
    buf[got] = '\0';
    return (int)got;
}

static char *trim(char *s)
{
    char *e;

    while (*s == ' ' || *s == '\t')
        s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        *--e = '\0';
    return s;
}

static void fmt_time(time_t t, char *out, size_t sz)
{
    struct tm tmv;

    if (!gmtime_r(&t, &tmv) || strftime(out, sz, "%Y-%m-%d %H:%M:%S UTC", &tmv) == 0)
        snprintf(out, sz, "?");
}

static int parse_ipv4(const char *s, struct in_addr *a)
{
    return s && *s && strlen(s) <= 15 && inet_pton(AF_INET, s, a) == 1;
}

static int parse_prefix(const char *s, int *prefix)
{
    long v = 0;

    if (!s || !*s || strlen(s) > 2)
        return 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9')
            return 0;
        v = v * 10 + (*p - '0');
    }
    if (v > 32)
        return 0;
    *prefix = (int)v;
    return 1;
}

static int parse_cidr(const char *s, struct in_addr *a, int *prefix)
{
    char tmp[32], *slash;

    if (!s || strlen(s) >= sizeof(tmp))
        return 0;
    snprintf(tmp, sizeof(tmp), "%s", s);
    slash = strchr(tmp, '/');
    if (!slash)
        return 0;
    *slash++ = '\0';
    return parse_ipv4(tmp, a) && parse_prefix(slash, prefix);
}

static uint32_t prefix_mask(int prefix)             /* network byte order */
{
    return prefix == 0 ? 0 : htonl(~0u << (32 - prefix));
}

static int parse_cidr6(const char *s, struct in6_addr *a, int *prefix)
{
    char tmp[INET6_ADDRSTRLEN + 8], *slash, *e;
    unsigned long p;
    if (strlen(s) >= sizeof(tmp)) return 0;
    snprintf(tmp, sizeof(tmp), "%s", s);
    slash = strchr(tmp, '/');
    if (!slash) return 0;
    *slash++ = '\0';
    errno = 0; p = strtoul(slash, &e, 10);
    if (!*slash || *e || errno || p > 128 || inet_pton(AF_INET6, tmp, a) != 1) return 0;
    *prefix = (int)p;
    return 1;
}

static int mask_prefix(uint32_t mask_nbo)
{
    uint32_t m = ntohl(mask_nbo);
    int n = 0;

    while (m & 0x80000000u) {
        n++;
        m <<= 1;
    }
    return n;
}

static void addr_str(struct in_addr a, char *out)   /* out >= 16 */
{
    inet_ntop(AF_INET, &a, out, 16);
}

/* ------------------------------------------------------------ interfaces */

static int attr(const NetMgr *nm, const char *ifn, const char *name, char *out, size_t sz)
{
    char path[1400];

    if (pjoin(nm, path, sizeof(path), "/sys/class/net/%s/%s", ifn, name) < 0)
        return -1;
    if (slurp(path, out, sz) < 0)
        return -1;
    {
        char *t = trim(out);

        memmove(out, t, strlen(t) + 1);        /* overlapping: not snprintf */
    }
    return 0;
}

static int cmp_if(const void *a, const void *b)
{
    return strcmp(((const IfInfo *)a)->name, ((const IfInfo *)b)->name);
}

static void load_iface(const NetMgr *nm, IfInfo *ii)
{
    char b[64];
    char path[1400];
    struct stat st;

    snprintf(ii->oper, sizeof(ii->oper), "unknown");
    ii->carrier = -1;
    ii->speed = -1;
    if (attr(nm, ii->name, "operstate", b, sizeof(b)) == 0 && b[0]) {
        for (size_t i = 0; b[i]; i++)
            if (!((b[i] >= 'a' && b[i] <= 'z') || (b[i] >= '0' && b[i] <= '9')))
                b[i] = '?';
        snprintf(ii->oper, sizeof(ii->oper), "%s", b);
    }
    if (attr(nm, ii->name, "carrier", b, sizeof(b)) == 0)
        ii->carrier = b[0] == '1' ? 1 : b[0] == '0' ? 0 : -1;
    if (attr(nm, ii->name, "mtu", b, sizeof(b)) == 0) {
        long v = strtol(b, NULL, 10);

        ii->mtu = (v > 0 && v < 1000000) ? (int)v : 0;
    }
    if (attr(nm, ii->name, "speed", b, sizeof(b)) == 0) {
        long v = strtol(b, NULL, 10);

        ii->speed = (v > 0 && v < 10000000) ? (int)v : -1;
    }
    if (attr(nm, ii->name, "flags", b, sizeof(b)) == 0)
        ii->flags = (unsigned)strtoul(b, NULL, 16);
    if (attr(nm, ii->name, "type", b, sizeof(b)) == 0)
        ii->type = (int)strtol(b, NULL, 10);
    if (attr(nm, ii->name, "address", b, sizeof(b)) == 0) {
        int ok = strlen(b) == 17;

        for (size_t i = 0; ok && i < 17; i++)
            ok = (i % 3 == 2) ? b[i] == ':' : ((b[i] >= '0' && b[i] <= '9') || (b[i] >= 'a' && b[i] <= 'f'));
        snprintf(ii->mac, sizeof(ii->mac), "%s", ok ? b : "");
    }
    if (pjoin(nm, path, sizeof(path), "/sys/class/net/%s/wireless", ii->name) == 0 && stat(path, &st) == 0)
        ii->wireless = 1;
    if (pjoin(nm, path, sizeof(path), "/sys/class/net/%s/phy80211", ii->name) == 0 && stat(path, &st) == 0)
        ii->wireless = 1;
    if (pjoin(nm, path, sizeof(path), "/sys/class/net/%s/device/driver", ii->name) == 0) {
        char target[256];
        ssize_t nr = readlink(path, target, sizeof(target) - 1);
        if (nr > 0) {
            char *base;
            target[nr] = '\0';
            base = strrchr(target, '/');
            snprintf(ii->driver, sizeof(ii->driver), "%s", base ? base + 1 : target);
        }
    }
    ii->loopback = (ii->flags & IFF_LOOPBACK) || ii->type == 772 || strcmp(ii->name, "lo") == 0;
}


static int mask_prefix6(const struct in6_addr *mask)
{
    int bits = 0, zero_seen = 0;
    for (size_t i = 0; i < sizeof(mask->s6_addr); i++) {
        for (int b = 7; b >= 0; b--) {
            int set = (mask->s6_addr[i] >> b) & 1;
            if (!set) zero_seen = 1;
            else if (zero_seen) return -1;
            else bits++;
        }
    }
    return bits;
}

static void add_addr6(IfInfo *ii, const struct in6_addr *a, int prefix)
{
    char b[INET6_ADDRSTRLEN];
    if (ii->naddr >= NM_MAX_ADDR || !inet_ntop(AF_INET6, a, b, sizeof(b))) return;
    snprintf(ii->addr[ii->naddr++], sizeof(ii->addr[0]), "%s/%d", b, prefix);
}

static void add_addr(IfInfo *ii, struct in_addr a, int prefix)
{
    char b[16];

    if (ii->naddr >= NM_MAX_ADDR)
        return;
    addr_str(a, b);
    snprintf(ii->addr[ii->naddr++], sizeof(ii->addr[0]), "%s/%d", b, prefix);
}

static void fill_addrs(const NetMgr *nm, IfInfo *ifs, int n)
{
    if (nm->root[0] == '\0') {
        struct ifaddrs *ifa, *p;

        if (getifaddrs(&ifa) != 0)
            return;
        for (p = ifa; p; p = p->ifa_next) {
            for (int i = 0; i < n; i++) {
                if (!p->ifa_addr || !p->ifa_netmask || strcmp(ifs[i].name, p->ifa_name) != 0) continue;
                if (p->ifa_addr->sa_family == AF_INET) {
                    add_addr(&ifs[i], ((struct sockaddr_in *)(void *)p->ifa_addr)->sin_addr,
                             mask_prefix(((struct sockaddr_in *)(void *)p->ifa_netmask)->sin_addr.s_addr));
                } else if (p->ifa_addr->sa_family == AF_INET6) {
                    int prefix = mask_prefix6(&((struct sockaddr_in6 *)(void *)p->ifa_netmask)->sin6_addr);
                    if (prefix >= 0)
                        add_addr6(&ifs[i], &((struct sockaddr_in6 *)(void *)p->ifa_addr)->sin6_addr, prefix);
                }
            }
        }
        freeifaddrs(ifa);
    } else {
        /* Offline / test trees: getifaddrs describes the running kernel, so a tree supplies
         * addresses as "IFACE a.b.c.d/n" lines in <root>/run/aether/addrs. */
        char path[1400], buf[8192], *save = NULL;

        if (pjoin(nm, path, sizeof(path), "/run/aether/addrs") < 0 || slurp(path, buf, sizeof(buf)) < 0)
            return;
        for (char *l = strtok_r(buf, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
            char ifn[NM_NAME], cidr[64];
            struct in_addr a4;
            struct in6_addr a6;
            int prefix;

            if (sscanf(l, "%15s %63s", ifn, cidr) != 2 || !aperm_valid_ifname(ifn))
                continue;
            for (int i = 0; i < n; i++) {
                if (strcmp(ifs[i].name, ifn) != 0) continue;
                if (parse_cidr(cidr, &a4, &prefix)) add_addr(&ifs[i], a4, prefix);
                else if (parse_cidr6(cidr, &a6, &prefix)) add_addr6(&ifs[i], &a6, prefix);
            }
        }
    }
}

static int scan_ifaces(const NetMgr *nm, IfInfo *out, int max)
{
    char dir[1300];
    DIR *d;
    struct dirent *de;
    int n = 0;

    if (pjoin(nm, dir, sizeof(dir), "/sys/class/net") < 0 || !(d = opendir(dir)))
        return 0;
    while ((de = readdir(d)) != NULL && n < max) {
        if (de->d_name[0] == '.' || !aperm_valid_ifname(de->d_name))
            continue;
        memset(&out[n], 0, sizeof(out[n]));
        snprintf(out[n].name, sizeof(out[n].name), "%s", de->d_name);
        load_iface(nm, &out[n]);
        n++;
    }
    closedir(d);
    qsort(out, (size_t)n, sizeof(out[0]), cmp_if);
    fill_addrs(nm, out, n);
    return n;
}

static int usable(const IfInfo *i)
{
    return !i->loopback && (strcmp(i->oper, "up") == 0 || (strcmp(i->oper, "unknown") == 0 && i->carrier == 1));
}

static const char *type_name(const IfInfo *i)
{
    return i->loopback ? "loopback" : i->wireless ? "wifi" : i->type == 1 ? "ethernet" : "other";
}

static void join_addrs(const IfInfo *i, char *out, size_t sz)
{
    out[0] = '\0';
    for (int k = 0; k < i->naddr; k++) {
        size_t l = strlen(out);

        snprintf(out + l, sz - l, "%s%s", k ? "," : "", i->addr[k]);
    }
}

/* ------------------------------------------------------- route and resolver */

static void load_route(const NetMgr *nm, RouteInfo *ri)
{
    char path[1400], *buf, *save = NULL;
    int first = 1;

    memset(ri, 0, sizeof(*ri));
    ri->metric = -1;
    buf = malloc(32768);
    if (!buf)
        return;
    if (pjoin(nm, path, sizeof(path), "/proc/net/route") < 0 || slurp(path, buf, 32768) < 0) {
        free(buf);
        return;
    }
    for (char *l = strtok_r(buf, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char dev[NM_NAME];
        unsigned long dst, gw, flags, mask;
        long metric;
        int refcnt, use;

        if (first) {
            first = 0;
            continue;
        }
        if (sscanf(l, "%15s %lx %lx %lx %d %d %ld %lx", dev, &dst, &gw, &flags, &refcnt, &use, &metric, &mask) != 8)
            continue;
        if (dst != 0 || mask != 0 || !(flags & 1) || !aperm_valid_ifname(dev))
            continue;
        if (ri->has_default && metric >= ri->metric)
            continue;
        ri->has_default = 1;
        ri->family = AF_INET;
        ri->metric = metric;
        snprintf(ri->dev, sizeof(ri->dev), "%s", dev);
        if ((flags & 2) && gw != 0)
            snprintf(ri->gw, sizeof(ri->gw), "%lu.%lu.%lu.%lu", gw & 255, (gw >> 8) & 255, (gw >> 16) & 255, (gw >> 24) & 255);
        else
            ri->gw[0] = '\0';
    }
    if (!ri->has_default &&
        pjoin(nm, path, sizeof(path), "/proc/net/ipv6_route") == 0 &&
        slurp(path, buf, 32768) >= 0) {
        for (char *l = strtok_r(buf, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
            char dst[33], dpre[3], src[33], spre[3], next[33], met[9], ref[9], use[9], flags_s[9], dev[NM_NAME];
            unsigned long metric, flags;
            unsigned char bytes[16];
            int zero = 1;
            if (sscanf(l, "%32s %2s %32s %2s %32s %8s %8s %8s %8s %15s",
                       dst,dpre,src,spre,next,met,ref,use,flags_s,dev) != 10) continue;
            if (strcmp(dpre, "00") || !aperm_valid_ifname(dev)) continue;
            for (int k = 0; k < 32; k++) if (dst[k] != '0') zero = 0;
            if (!zero) continue;
            errno = 0; metric = strtoul(met, NULL, 16);
            flags = strtoul(flags_s, NULL, 16);
            if (errno || !(flags & 1ul) || (ri->has_default && (long)metric >= ri->metric)) continue;
            zero = 1;
            for (int k = 0; k < 32; k++) if (next[k] != '0') zero = 0;
            ri->has_default = 1;
            ri->family = AF_INET6;
            ri->metric = (long)metric;
            snprintf(ri->dev, sizeof(ri->dev), "%s", dev);
            ri->gw[0] = '\0';
            if (!zero) {
                int valid = 1;
                for (int k = 0; k < 16; k++) {
                    char pair[3] = { next[k*2], next[k*2+1], 0 };
                    char *ep = NULL;
                    unsigned long v = strtoul(pair, &ep, 16);
                    if (!ep || *ep) { valid = 0; break; }
                    bytes[k] = (unsigned char)v;
                }
                if (!valid || !inet_ntop(AF_INET6, bytes, ri->gw, sizeof(ri->gw)))
                    ri->gw[0] = '\0';
            }
        }
    }
    free(buf);
}

static void load_dns(const NetMgr *nm, DnsInfo *di)
{
    char path[1400], *buf, *save = NULL;
    memset(di, 0, sizeof(*di));
    buf = malloc(16384);
    if (!buf) return;
    if (pjoin(nm, path, sizeof(path), "/etc/resolv.conf") < 0 || slurp(path, buf, 16384) < 0) {
        free(buf);
        return;
    }
    for (char *l = strtok_r(buf, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char *t = trim(l), *v;
        struct in_addr a4;
        struct in6_addr a6;
        if (strncmp(t, "nameserver", 10) != 0 || (t[10] != ' ' && t[10] != '\t')) continue;
        v = trim(t + 10);
        if (di->n >= 8) break;
        if (parse_ipv4(v, &a4)) {
            addr_str(a4, di->ns[di->n]);
            di->n++;
        } else if (inet_pton(AF_INET6, v, &a6) == 1) {
            inet_ntop(AF_INET6, &a6, di->ns[di->n], sizeof(di->ns[di->n]));
            di->n++;
        }
    }
    free(buf);
}

/* ---------------------------------------------------------------- profiles */

static int profile_validate(const Profile *p, char *err, size_t esz)
{
    if (p->dhcp && (p->has_addr || p->has_gw)) {
        snprintf(err, esz, "DHCP=yes conflicts with ADDRESS/GATEWAY");
        return -1;
    }
    if (p->has_gw && !p->has_addr) {
        snprintf(err, esz, "GATEWAY requires ADDRESS");
        return -1;
    }
    if (p->has_gw && ((p->gw.s_addr ^ p->addr.s_addr) & prefix_mask(p->prefix)) != 0) {
        snprintf(err, esz, "GATEWAY is not on the ADDRESS subnet");
        return -1;
    }
    if (p->has_gw6 && !p->has_addr6) {
        snprintf(err, esz, "GATEWAY6 requires ADDRESS6"); return -1;
    }
    if (p->dhcp6 && (p->has_addr6 || p->has_gw6)) {
        snprintf(err, esz, "DHCP6=yes conflicts with static IPv6 settings"); return -1;
    }
    if (!p->dhcp && !p->has_addr && !p->has_addr6 && !p->dhcp6 && !p->slaac) {
        snprintf(err, esz, "need ADDRESS, ADDRESS6, DHCP=yes, DHCP6=yes or SLAAC=yes");
        return -1;
    }
    return 0;
}

static int parse_dns_list(const char *v, Profile *p, char *err, size_t esz)
{
    char tmp[256], *save = NULL;
    if (strlen(v) >= sizeof(tmp)) { snprintf(err, esz, "DNS list too long"); return -1; }
    snprintf(tmp, sizeof(tmp), "%s", v);
    p->ndns = p->ndns6 = 0;
    for (char *t = strtok_r(tmp, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        t = trim(t);
        if (inet_pton(AF_INET, t, &p->dns[p->ndns]) == 1) {
            if (p->ndns >= 3) { snprintf(err, esz, "at most 3 IPv4 DNS servers"); return -1; }
            p->ndns++;
        } else if (inet_pton(AF_INET6, t, &p->dns6[p->ndns6]) == 1) {
            if (p->ndns6 >= 3) { snprintf(err, esz, "at most 3 IPv6 DNS servers"); return -1; }
            p->ndns6++;
        } else { snprintf(err, esz, "DNS: invalid IPv4/IPv6 address"); return -1; }
    }
    if (!p->ndns && !p->ndns6) { snprintf(err, esz, "DNS list is empty"); return -1; }
    return 0;
}

/* Same grammar and rules as aether-net's load_cfg (src/net/aether-net.c). */
static int profile_parse(const char *text, Profile *p, char *err, size_t esz)
{
    const char *s = text;
    int ln = 0, seen_iface = 0, seen_dns = 0, seen_dhcp = 0, seen_dhcp6 = 0, seen_slaac = 0;

    memset(p, 0, sizeof(*p));
    while (*s) {
        const char *nl = strchr(s, '\n');
        size_t len = nl ? (size_t)(nl - s) : strlen(s);
        char line[300], *k, *v, e2[96];

        ln++;
        s += len + (nl ? 1 : 0);
        if (len >= 256) {
            snprintf(err, esz, "line %d: too long", ln);
            return -1;
        }
        memcpy(line, s - len - (nl ? 1 : 0), len);
        line[len] = '\0';
        k = trim(line);
        if (!*k || *k == '#')
            continue;
        v = strchr(k, '=');
        if (!v) {
            snprintf(err, esz, "line %d: expected KEY=VALUE", ln);
            return -1;
        }
        *v++ = '\0';
        k = trim(k);
        v = trim(v);
        e2[0] = '\0';
        if (!strcmp(k, "IFACE")) {
            if (seen_iface++ || !aperm_valid_ifname(v)) {
                snprintf(err, esz, "line %d: bad or duplicate IFACE", ln);
                return -1;
            }
            snprintf(p->iface, sizeof(p->iface), "%s", v);
        } else if (!strcmp(k, "ADDRESS")) {
            if (p->has_addr || !parse_cidr(v, &p->addr, &p->prefix)) {
                snprintf(err, esz, "line %d: bad or duplicate ADDRESS (want a.b.c.d/n)", ln);
                return -1;
            }
            p->has_addr = 1;
        } else if (!strcmp(k, "GATEWAY")) {
            if (p->has_gw || !parse_ipv4(v, &p->gw)) {
                snprintf(err, esz, "line %d: bad or duplicate GATEWAY", ln);
                return -1;
            }
            p->has_gw = 1;
        } else if (!strcmp(k, "ADDRESS6")) {
            if (p->has_addr6 || !parse_cidr6(v, &p->addr6, &p->prefix6)) {
                snprintf(err, esz, "line %d: bad or duplicate ADDRESS6 (want IPv6/prefix)", ln);
                return -1;
            }
            p->has_addr6 = 1;
        } else if (!strcmp(k, "GATEWAY6")) {
            if (p->has_gw6 || inet_pton(AF_INET6, v, &p->gw6) != 1) {
                snprintf(err, esz, "line %d: bad or duplicate GATEWAY6", ln);
                return -1;
            }
            p->has_gw6 = 1;
        } else if (!strcmp(k, "DNS")) {
            if (seen_dns++ || parse_dns_list(v, p, e2, sizeof(e2)) < 0) {
                snprintf(err, esz, "line %d: %s", ln, e2[0] ? e2 : "duplicate DNS");
                return -1;
            }
        } else if (!strcmp(k, "DHCP")) {
            if (seen_dhcp++ || (strcmp(v, "yes") && strcmp(v, "no"))) {
                snprintf(err, esz, "line %d: DHCP must be yes or no (once)", ln); return -1;
            }
            p->dhcp = strcmp(v, "yes") == 0;
        } else if (!strcmp(k, "DHCP6")) {
            if (seen_dhcp6++ || (strcmp(v, "yes") && strcmp(v, "no"))) { snprintf(err, esz, "line %d: DHCP6 must be yes or no", ln); return -1; }
            p->dhcp6 = strcmp(v, "yes") == 0;
        } else if (!strcmp(k, "SLAAC")) {
            if (seen_slaac++ || (strcmp(v, "yes") && strcmp(v, "no"))) { snprintf(err, esz, "line %d: SLAAC must be yes or no", ln); return -1; }
            p->slaac = strcmp(v, "yes") == 0;
        } else if (!strcmp(k, "WIFI_SSID")) {
            if (p->has_wifi || !*v || strlen(v) > 32) { snprintf(err, esz, "line %d: bad or duplicate WIFI_SSID", ln); return -1; }
            snprintf(p->wifi_ssid, sizeof(p->wifi_ssid), "%s", v); p->has_wifi = 1;
        } else if (!strcmp(k, "WIFI_PSK")) {
            if (!*v || strlen(v) < 8 || strlen(v) > 64) { snprintf(err, esz, "line %d: WIFI_PSK must be 8..64 characters", ln); return -1; }
            snprintf(p->wifi_psk, sizeof(p->wifi_psk), "%s", v);
        } else if (!strcmp(k, "WIFI_COUNTRY")) {
            if (strlen(v) != 2 || !isalpha((unsigned char)v[0]) || !isalpha((unsigned char)v[1])) { snprintf(err, esz, "line %d: WIFI_COUNTRY must be two letters", ln); return -1; }
            p->wifi_country[0] = (char)toupper((unsigned char)v[0]); p->wifi_country[1] = (char)toupper((unsigned char)v[1]);
        } else {
            snprintf(err, esz, "line %d: unknown key", ln);
            return -1;
        }
    }
    if (!seen_iface) {
        snprintf(err, esz, "IFACE is required");
        return -1;
    }
    if (p->has_wifi != (p->wifi_psk[0] != '\0')) {
        snprintf(err, esz, "WIFI_SSID and WIFI_PSK must be configured together"); return -1;
    }
    return profile_validate(p, err, esz);
}

static void profile_render(const Profile *p, char *out, size_t sz)
{
    char b[16];
    size_t l;

    l = (size_t)snprintf(out, sz, "# Written by `aether network profile-set`. Format: see aether-net(8) / docs/networking.md.\nIFACE=%s\n", p->iface);
    if (p->has_addr) {
        addr_str(p->addr, b);
        l += (size_t)snprintf(out + l, sz - l, "ADDRESS=%s/%d\n", b, p->prefix);
    }
    if (p->has_gw) {
        addr_str(p->gw, b);
        l += (size_t)snprintf(out + l, sz - l, "GATEWAY=%s\n", b);
    }
    if (p->has_addr6) {
        char a6[INET6_ADDRSTRLEN];
        inet_ntop(AF_INET6, &p->addr6, a6, sizeof(a6));
        l += (size_t)snprintf(out + l, sz - l, "ADDRESS6=%s/%d\n", a6, p->prefix6);
    }
    if (p->has_gw6) {
        char g6[INET6_ADDRSTRLEN];
        inet_ntop(AF_INET6, &p->gw6, g6, sizeof(g6));
        l += (size_t)snprintf(out + l, sz - l, "GATEWAY6=%s\n", g6);
    }
    if (p->ndns || p->ndns6) {
        l += (size_t)snprintf(out + l, sz - l, "DNS=");
        for (int i = 0; i < p->ndns; i++) {
            addr_str(p->dns[i], b);
            l += (size_t)snprintf(out + l, sz - l, "%s%s", i ? "," : "", b);
        }
        for (int i = 0; i < p->ndns6; i++) {
            char a6[INET6_ADDRSTRLEN];
            inet_ntop(AF_INET6, &p->dns6[i], a6, sizeof(a6));
            l += (size_t)snprintf(out + l, sz - l, "%s%s", (p->ndns || i) ? "," : "", a6);
        }
        l += (size_t)snprintf(out + l, sz - l, "\n");
    }
    if (p->dhcp) l += (size_t)snprintf(out + l, sz - l, "DHCP=yes\n");
    if (p->dhcp6) l += (size_t)snprintf(out + l, sz - l, "DHCP6=yes\n");
    if (p->slaac) l += (size_t)snprintf(out + l, sz - l, "SLAAC=yes\n");
    if (p->has_wifi) {
        l += (size_t)snprintf(out + l, sz - l, "WIFI_SSID=%s\nWIFI_PSK=%s\n", p->wifi_ssid, p->wifi_psk);
        if (p->wifi_country[0]) (void)snprintf(out + l, sz - l, "WIFI_COUNTRY=%s\n", p->wifi_country);
    }
}

static void profile_summary(const Profile *p, char *out, size_t sz)
{
    char a[INET6_ADDRSTRLEN + 8], g[INET6_ADDRSTRLEN];
    if (p->has_wifi) {
        snprintf(out, sz, "wifi %s", p->wifi_ssid);
        return;
    }
    if (p->dhcp || p->dhcp6 || p->slaac) {
        snprintf(out, sz, "%s%s%s", p->dhcp ? "dhcp4" : "", p->dhcp6 ? (p->dhcp ? "+dhcp6" : "dhcp6") : "", p->slaac ? ((p->dhcp || p->dhcp6) ? "+slaac" : "slaac") : "");
        return;
    }
    if (p->has_addr6) {
        char ip[INET6_ADDRSTRLEN];
        (void)inet_ntop(AF_INET6, &p->addr6, ip, sizeof(ip));
        snprintf(a, sizeof(a), "%s/%d", ip, p->prefix6);
        if (p->has_gw6) {
            (void)inet_ntop(AF_INET6, &p->gw6, g, sizeof(g));
            snprintf(out, sz, "static6 %s gateway %s", a, g);
        } else snprintf(out, sz, "static6 %s", a);
        return;
    }
    addr_str(p->addr, a);
    if (p->has_gw) {
        addr_str(p->gw, g);
        snprintf(out, sz, "static %s/%d gateway %s", a, p->prefix, g);
    } else snprintf(out, sz, "static %s/%d", a, p->prefix);
}

/* Load <root>/etc/aether/network/IFACE.conf. 0 ok, 1 absent, -1 unusable (err set). */
static int profile_load(const NetMgr *nm, const char *ifn, Profile *p, char *err, size_t esz)
{
    char path[1400], *txt;

    if (pjoin(nm, path, sizeof(path), "/etc/aether/network/%s.conf", ifn) < 0) {
        snprintf(err, esz, "path too long");
        return -1;
    }
    if (access(path, F_OK) != 0 && errno == ENOENT)
        return 1;
    if (aperm_check_file(path, geteuid(), 022, err, esz) < 0)
        return -1;
    txt = aperm_read_file(path, NM_PROFILE_MAX, NULL, err, esz);
    if (!txt)
        return -1;
    if (profile_parse(txt, p, err, esz) < 0) {
        free(txt);
        return -1;
    }
    free(txt);
    if (p->wifi_psk[0]) {
        struct stat st;
        if (stat(path, &st) != 0 || (st.st_mode & 0077)) {
            snprintf(err, esz, "Wi-Fi PSK profile must be mode 0600"); return -1;
        }
    }
    if (strcmp(p->iface, ifn) != 0) {
        snprintf(err, esz, "IFACE=%s does not match the file name", p->iface);
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------- tracking */

static void push_event(NetMgr *nm, const char *ifn, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void push_event(NetMgr *nm, const char *ifn, const char *fmt, ...)
{
    Event *e = &nm->ev[nm->ev_next];
    va_list ap;

    e->when = time(NULL);
    snprintf(e->iface, sizeof(e->iface), "%s", ifn);
    va_start(ap, fmt);
    vsnprintf(e->text, sizeof(e->text), fmt, ap);
    va_end(ap);
    nm->ev_next = (nm->ev_next + 1) % NM_EVENTS;
    if (nm->ev_count < NM_EVENTS)
        nm->ev_count++;
}

static Track *find_track(NetMgr *nm, const char *name)
{
    for (int i = 0; i < nm->ntr; i++)
        if (strcmp(nm->tr[i].name, name) == 0)
            return &nm->tr[i];
    return NULL;
}

static void compute_state(const NetMgr *nm, const RouteInfo *ri, char *state, size_t ssz, char *reason, size_t rsz)
{
    int have_up = 0, have_addr = 0;

    for (int i = 0; i < nm->ncur; i++) {
        if (!usable(&nm->cur[i]))
            continue;
        have_up = 1;
        if (nm->cur[i].naddr > 0)
            have_addr = 1;
    }
    if (have_addr && ri->has_default) {
        snprintf(state, ssz, "online");
        snprintf(reason, rsz, "address and default route present");
    } else if (have_addr) {
        snprintf(state, ssz, "limited");
        snprintf(reason, rsz, "no default route (local network only)");
    } else {
        snprintf(state, ssz, "offline");
        snprintf(reason, rsz, have_up ? "link is up but no IPv4 address" : "no usable network interface");
    }
}

static void write_snapshot(NetMgr *nm, const RouteInfo *ri)
{
    char snap[8192], state[16], reason[64], path[1400], dir[1400], line[300], ab[200];
    struct stat st;
    size_t l;

    compute_state(nm, ri, state, sizeof(state), reason, sizeof(reason));
    l = (size_t)snprintf(snap, sizeof(snap), "# aether network snapshot (netmgr)\nstatus=%s\ndefault_route=%s%s%s\n", state,
                         ri->has_default ? ri->dev : "none", ri->has_default && ri->gw[0] ? " via " : "", ri->has_default ? ri->gw : "");
    for (int i = 0; i < nm->ncur && l < sizeof(snap) - 400; i++) {
        const Track *t = find_track(nm, nm->cur[i].name);

        join_addrs(&nm->cur[i], ab, sizeof(ab));
        snprintf(line, sizeof(line), "iface=%s oper=%s carrier=%d addr=%s since=%lld flaps=%u\n", nm->cur[i].name, nm->cur[i].oper,
                 nm->cur[i].carrier, ab[0] ? ab : "-", t ? (long long)t->since : 0LL, t ? t->flaps : 0u);
        l += (size_t)snprintf(snap + l, sizeof(snap) - l, "%s", line);
    }
    if (strcmp(snap, nm->snap) == 0)
        return;
    if (pjoin(nm, dir, sizeof(dir), "/run/aether") < 0 || stat(dir, &st) != 0 || !S_ISDIR(st.st_mode))
        return;
    if (pjoin(nm, path, sizeof(path), "/run/aether/network.state") < 0)
        return;
    {
        char err[128];

        if (aperm_write_file_atomic(path, snap, strlen(snap), 0644, (uid_t)-1, (gid_t)-1, err, sizeof(err)) == 0)
            snprintf(nm->snap, sizeof(nm->snap), "%s", snap);
    }
}

void netmgr_refresh(NetMgr *nm)
{
    IfInfo ifs[NM_MAX_IF];
    int n = scan_ifaces(nm, ifs, NM_MAX_IF);
    RouteInfo ri;
    time_t now = time(NULL);
    Track keep[NM_MAX_IF];
    int nkeep = 0;

    memcpy(nm->cur, ifs, sizeof(IfInfo) * (size_t)n);
    nm->ncur = n;

    for (int i = 0; i < n; i++) {
        char ab[NM_MAX_ADDR * 25];
        Track *t = find_track(nm, ifs[i].name);
        Track nt;

        join_addrs(&ifs[i], ab, sizeof(ab));
        if (!t) {
            memset(&nt, 0, sizeof(nt));
            snprintf(nt.name, sizeof(nt.name), "%s", ifs[i].name);
            snprintf(nt.oper, sizeof(nt.oper), "%s", ifs[i].oper);
            snprintf(nt.addrs, sizeof(nt.addrs), "%s", ab);
            nt.since = nm->baseline ? now : nm->started;
            if (nm->baseline)
                push_event(nm, ifs[i].name, "appeared (%s%s%s)", ifs[i].oper, ab[0] ? ", " : "", ab);
        } else {
            nt = *t;
            if (strcmp(nt.oper, ifs[i].oper) != 0) {
                push_event(nm, ifs[i].name, "operstate %s -> %s", nt.oper, ifs[i].oper);
                if (strcmp(nt.oper, "up") == 0 || strcmp(ifs[i].oper, "up") == 0)
                    nt.flaps++;
                snprintf(nt.oper, sizeof(nt.oper), "%s", ifs[i].oper);
                nt.since = now;
            }
            if (strcmp(nt.addrs, ab) != 0) {
                push_event(nm, ifs[i].name, "address %s -> %s", nt.addrs[0] ? nt.addrs : "none", ab[0] ? ab : "none");
                snprintf(nt.addrs, sizeof(nt.addrs), "%s", ab);
                nt.since = now;
            }
        }
        keep[nkeep++] = nt;
    }
    for (int i = 0; i < nm->ntr; i++) {
        int still = 0;

        for (int j = 0; j < n; j++)
            if (strcmp(nm->tr[i].name, ifs[j].name) == 0)
                still = 1;
        if (!still && nm->baseline)
            push_event(nm, nm->tr[i].name, "removed");
    }
    memcpy(nm->tr, keep, sizeof(Track) * (size_t)nkeep);
    nm->ntr = nkeep;
    nm->baseline = 1;
    load_route(nm, &ri);
    write_snapshot(nm, &ri);
}

void netmgr_tick(NetMgr *nm)
{
    long long now = mono_ms();

    if (nm->last_tick_ms && now - nm->last_tick_ms < 1000)
        return;
    nm->last_tick_ms = now;
    netmgr_refresh(nm);
}

NetMgr *netmgr_new(const char *root)
{
    NetMgr *nm = calloc(1, sizeof(*nm));
    size_t n;

    if (!nm)
        return NULL;
    if (root && *root) {
        n = strlen(root);
        if (n >= sizeof(nm->root) - 200) {
            free(nm);
            return NULL;
        }
        memcpy(nm->root, root, n + 1);
        while (n > 0 && nm->root[n - 1] == '/')
            nm->root[--n] = '\0';
    }
    nm->started = time(NULL);
    {
        const char *ov = getenv("AETHER_ENV");

        /* A bad or contradictory override is rejected, never obeyed. Networking still starts, labelled unknown. */
        if (aether_environment_detect(nm->root, ov, &nm->environment) < 0) {
            memset(&nm->environment, 0, sizeof(nm->environment));
            snprintf(nm->environment.evidence, sizeof(nm->environment.evidence),
                     "override AETHER_ENV='%.32s' rejected (invalid, or contradicts detected hardware)", ov ? ov : "");
        }
    }
    netmgr_refresh(nm);
    return nm;
}

void netmgr_free(NetMgr *nm)
{
    free(nm);
}

void netmgr_publish_environment(const NetMgr *nm)
{
    char dir[1300], path[1400];

    if (pjoin(nm, dir, sizeof(dir), "/run/aether") < 0 || pjoin(nm, path, sizeof(path), "/run/aether/environment") < 0)
        return;
    if (mkdir(dir, 0755) != 0 && errno == ENOENT) {     /* bare tree: create <root>/run first */
        char run[1300];

        if (pjoin(nm, run, sizeof(run), "/run") < 0)
            return;
        (void)mkdir(run, 0755);
        (void)mkdir(dir, 0755);
    }
    (void)aether_environment_save(path, &nm->environment);
}

void netmgr_adopt_environment(NetMgr *nm)
{
    char path[1400];
    AetherEnvironment e;

    if (pjoin(nm, path, sizeof(path), "/run/aether/environment") == 0 && aether_environment_load(path, &e) == 0)
        nm->environment = e;
}

const AetherEnvironment *netmgr_environment(const NetMgr *nm)
{
    return nm ? &nm->environment : NULL;
}

/* ---------------------------------------------------------------- handlers */

static int m_environment(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    NetMgr *nm = ctx;
    (void)who; (void)argc; (void)argv;
    rl(r, "environment: %s", aether_environment_name(nm->environment.kind));
    rl(r, "selection: %s", nm->environment.overridden ? "explicit override" : "automatic");
    rl(r, "evidence: %s", nm->environment.evidence);
    rl(r, "capability discovery: live kernel devices (independent of environment label)");
    return 0;
}

static const IfInfo *find_if(const NetMgr *nm, const char *name)
{
    for (int i = 0; i < nm->ncur; i++)
        if (strcmp(nm->cur[i].name, name) == 0)
            return &nm->cur[i];
    return NULL;
}

static void report_rfkill(NetMgr *nm, AipcReply *r)
{
    char dirpath[512];
    DIR *d;
    struct dirent *de;
    int found = 0;

    if (pjoin(nm, dirpath, sizeof(dirpath), "/sys/class/rfkill") < 0 ||
        !(d = opendir(dirpath))) {
        rl(r, "rfkill: no rfkill devices exposed by kernel");
        return;
    }
    while ((de = readdir(d)) != NULL) {
        char path[640], type[64], name[128], soft[32], hard[32];
        const char *fields[] = { "type", "name", "soft", "hard" };
        char *values[] = { type, name, soft, hard };
        const size_t caps[] = { sizeof(type), sizeof(name), sizeof(soft), sizeof(hard) };
        int ok = 1;

        if (strncmp(de->d_name, "rfkill", 6) != 0 ||
            !isdigit((unsigned char)de->d_name[6]))
            continue;
        for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
            if (pjoin(nm, path, sizeof(path), "/sys/class/rfkill/%s/%s",
                      de->d_name, fields[i]) < 0 ||
                slurp(path, values[i], caps[i]) < 0) {
                ok = 0;
                break;
            }
            (void)trim(values[i]);
        }
        if (!ok)
            continue;
        rl(r, "rfkill %s: type=%s name=%s soft_blocked=%s hard_blocked=%s",
           de->d_name, type, name,
           strcmp(soft, "1") == 0 ? "yes" : strcmp(soft, "0") == 0 ? "no" : "unknown",
           strcmp(hard, "1") == 0 ? "yes" : strcmp(hard, "0") == 0 ? "no" : "unknown");
        found++;
    }
    closedir(d);
    if (!found)
        rl(r, "rfkill: no rfkill devices exposed by kernel");
}

static int m_capabilities(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    NetMgr *nm = ctx;
    (void)who; (void)argc; (void)argv;
    netmgr_refresh(nm);
    rl(r, "environment hint: %s (does not imply device availability)",
       aether_environment_name(nm->environment.kind));
    report_rfkill(nm, r);
    if (!nm->ncur) {
        rl(r, "no network interfaces discovered");
        return 0;
    }
    for (int i = 0; i < nm->ncur; i++) {
        const IfInfo *ii = &nm->cur[i];
        const char *kind = ii->loopback ? "loopback" : ii->wireless ? "wifi" :
                           ii->type == 1 ? "ethernet" : "other";
        rl(r, "%s: %s driver=%s carrier=%s mtu=%d", ii->name, kind,
           ii->driver[0] ? ii->driver : "unknown",
           ii->carrier < 0 ? "unknown" : ii->carrier ? "yes" : "no", ii->mtu);
    }
    rl(r, "wireless capability is reported only when the kernel exposes sysfs wireless/phy80211");
    return 0;
}

/* Apply the already-validated shared profile set through the existing bring-up engine.
 * No shell is involved and the path/arguments are fixed. This method is root-only. */
static int m_apply(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    pid_t pid;
    int status = 0;
    char *const av[] = { (char *)"/bin/aether-net", (char *)"up",
                         (char *)"/etc/aether/network", NULL };
    NetMgr *nm = ctx;

    (void)who; (void)argc; (void)argv;
    if (nm->root[0])
        return aipc_fail(r, AIPC_E_FAILED,
                         "live network apply is disabled for an alternate root");
    pid = fork();
    if (pid < 0)
        return aipc_fail(r, AIPC_E_FAILED, "cannot start network configuration: %s", strerror(errno));
    if (pid == 0) {
        execv(av[0], av);
        _exit(127);
    }
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        return aipc_fail(r, AIPC_E_FAILED, "cannot wait for network configuration: %s", strerror(errno));
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return aipc_fail(r, AIPC_E_FAILED, "network configuration failed (exit=%d signal=%d)",
                         WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                         WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    rl(r, "network profiles applied using aether-net");
    return 0;
}

static int m_status(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    NetMgr *nm = ctx;
    RouteInfo ri;
    DnsInfo di;
    char state[16], reason[64], ab[200];

    (void)who; (void)argc; (void)argv;
    netmgr_refresh(nm);
    load_route(nm, &ri);
    load_dns(nm, &di);
    compute_state(nm, &ri, state, sizeof(state), reason, sizeof(reason));
    rl(r, "state: %s (%s)", state, reason);
    if (ri.has_default)
        rl(r, "default route: %s%s%s%s", ri.gw[0] ? "via " : "dev ", ri.gw[0] ? ri.gw : ri.dev, ri.gw[0] ? " dev " : "", ri.gw[0] ? ri.dev : "");
    else
        rl(r, "default route: none");
    if (di.n) {
        char list[200] = "";

        for (int i = 0; i < di.n; i++)
            snprintf(list + strlen(list), sizeof(list) - strlen(list), "%s%s", i ? ", " : "", di.ns[i]);
        rl(r, "dns: %s", list);
    } else {
        rl(r, "dns: none configured");
    }
    rl(r, "interfaces:");
    for (int i = 0; i < nm->ncur; i++) {
        join_addrs(&nm->cur[i], ab, sizeof(ab));
        rl(r, "  %-10s %-8s %s", nm->cur[i].name, nm->cur[i].oper, ab[0] ? ab : "no address");
    }
    if (nm->ncur == 0)
        rl(r, "  (none found)");
    return 0;
}

static int m_interfaces(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    NetMgr *nm = ctx;
    char ab[200];

    (void)who; (void)argc; (void)argv;
    netmgr_refresh(nm);
    rl(r, "%-10s %-9s %-8s %-7s %-5s %-17s %s", "IFACE", "TYPE", "STATE", "CARRIER", "MTU", "MAC", "ADDRESS");
    for (int i = 0; i < nm->ncur; i++) {
        const IfInfo *ii = &nm->cur[i];

        join_addrs(ii, ab, sizeof(ab));
        rl(r, "%-10s %-9s %-8s %-7s %-5d %-17s %s", ii->name, type_name(ii), ii->oper,
           ii->carrier == 1 ? "yes" : ii->carrier == 0 ? "no" : "?", ii->mtu, ii->mac[0] ? ii->mac : "-", ab[0] ? ab : "-");
    }
    if (nm->ncur == 0)
        rl(r, "(no interfaces found)");
    return 0;
}

static int m_show(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    NetMgr *nm = ctx;
    const IfInfo *ii;
    const Track *t;
    Profile p;
    char err[160], tm[40], ab[200];
    int pr;

    (void)who; (void)argc;
    if (!aperm_valid_ifname(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid interface name");
    netmgr_refresh(nm);
    ii = find_if(nm, argv[0]);
    if (!ii)
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no such interface: %s", argv[0]);
    t = find_track(nm, ii->name);
    rl(r, "interface: %s", ii->name);
    rl(r, "type: %s", type_name(ii));
    rl(r, "state: %s", ii->oper);
    rl(r, "carrier: %s", ii->carrier == 1 ? "yes" : ii->carrier == 0 ? "no" : "unknown");
    rl(r, "mac: %s", ii->mac[0] ? ii->mac : "none");
    rl(r, "mtu: %d", ii->mtu);
    if (ii->speed > 0)
        rl(r, "speed: %d Mb/s", ii->speed);
    else
        rl(r, "speed: unknown");
    join_addrs(ii, ab, sizeof(ab));
    if (ii->naddr == 0)
        rl(r, "ipv4: none");
    for (int i = 0; i < ii->naddr; i++)
        rl(r, "ipv4: %s", ii->addr[i]);
    if (t) {
        fmt_time(t->since, tm, sizeof(tm));
        rl(r, "last change: %s", tm);
        rl(r, "link flaps: %u", t->flaps);
    }
    pr = profile_load(nm, ii->name, &p, err, sizeof(err));
    if (pr == 0) {
        char sm[96];

        profile_summary(&p, sm, sizeof(sm));
        rl(r, "profile: %s", sm);
    } else if (pr == 1) {
        rl(r, "profile: none");
    } else {
        rl(r, "profile: INVALID (%s)", err);
    }
    return 0;
}

static int m_events(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    NetMgr *nm = ctx;
    long want = NM_EVENTS;
    int start;

    (void)who;
    if (argc == 1) {
        char *end;

        errno = 0;
        want = strtol(argv[0], &end, 10);
        if (errno || *end || strlen(argv[0]) > 3 || want < 1 || want > NM_EVENTS)
            return aipc_fail(r, AIPC_E_INVALID_ARG, "N must be 1..%d", NM_EVENTS);
    }
    netmgr_refresh(nm);
    if (nm->ev_count == 0) {
        rl(r, "(no network changes recorded since netd started)");
        return 0;
    }
    if (want > nm->ev_count)
        want = nm->ev_count;
    start = (nm->ev_next - (int)want + NM_EVENTS * 2) % NM_EVENTS;
    for (int i = 0; i < (int)want; i++) {
        const Event *e = &nm->ev[(start + i) % NM_EVENTS];
        char tm[40];

        fmt_time(e->when, tm, sizeof(tm));
        rl(r, "%s %s: %s", tm, e->iface, e->text);
    }
    return 0;
}

static int m_profiles(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    NetMgr *nm = ctx;
    char dir[1300], names[64][NM_NAME + 8];
    int n = 0;
    DIR *d;
    struct dirent *de;

    (void)who; (void)argc; (void)argv;
    if (pjoin(nm, dir, sizeof(dir), "/etc/aether/network") < 0 || !(d = opendir(dir))) {
        rl(r, "(no profiles: /etc/aether/network is absent)");
        return 0;
    }
    while ((de = readdir(d)) != NULL && n < 64) {
        size_t l = strlen(de->d_name);

        if (l < 6 || l - 5 >= NM_NAME || strcmp(de->d_name + l - 5, ".conf") != 0 || de->d_name[0] == '.')
            continue;
        memcpy(names[n], de->d_name, l - 5);
        names[n][l - 5] = '\0';
        if (aperm_valid_ifname(names[n]))
            n++;
    }
    closedir(d);
    if (n == 0) {
        rl(r, "(no profiles)");
        return 0;
    }
    qsort(names, (size_t)n, sizeof(names[0]), (int (*)(const void *, const void *))strcmp);
    for (int i = 0; i < n; i++) {
        Profile p;
        char err[160], sm[96];
        int pr = profile_load(nm, names[i], &p, err, sizeof(err));

        if (pr == 0) {
            profile_summary(&p, sm, sizeof(sm));
            rl(r, "%-10s %s", names[i], sm);
        } else {
            rl(r, "%-10s INVALID: %s", names[i], err);
        }
    }
    return 0;
}

static int m_profile(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    NetMgr *nm = ctx;
    Profile p;
    char err[160], b[16];
    int pr;

    (void)who; (void)argc;
    if (!aperm_valid_ifname(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid interface name");
    pr = profile_load(nm, argv[0], &p, err, sizeof(err));
    if (pr == 1)
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no profile for %s", argv[0]);
    if (pr < 0)
        return aipc_fail(r, AIPC_E_FAILED, "profile unusable: %s", err);
    rl(r, "interface: %s", p.iface);
    rl(r, "method: %s", p.dhcp ? "dhcp" : "static");
    if (p.has_addr) {
        addr_str(p.addr, b);
        rl(r, "address: %s/%d", b, p.prefix);
    }
    if (p.has_gw) {
        addr_str(p.gw, b);
        rl(r, "gateway: %s", b);
    }
    if (p.has_addr6) {
        char a6[INET6_ADDRSTRLEN];
        inet_ntop(AF_INET6, &p.addr6, a6, sizeof(a6));
        rl(r, "address6: %s/%d", a6, p.prefix6);
    }
    if (p.has_gw6) {
        char g6[INET6_ADDRSTRLEN];
        inet_ntop(AF_INET6, &p.gw6, g6, sizeof(g6));
        rl(r, "gateway6: %s", g6);
    }
    for (int i = 0; i < p.ndns; i++) {
        addr_str(p.dns[i], b);
        rl(r, "dns: %s", b);
    }
    if (p.has_addr6) {
        char a6[INET6_ADDRSTRLEN]; (void)inet_ntop(AF_INET6, &p.addr6, a6, sizeof(a6));
        rl(r, "address6: %s/%d", a6, p.prefix6);
    }
    if (p.has_gw6) {
        char g6[INET6_ADDRSTRLEN]; (void)inet_ntop(AF_INET6, &p.gw6, g6, sizeof(g6));
        rl(r, "gateway6: %s", g6);
    }
    if (p.dhcp6) rl(r, "dhcp6: yes");
    if (p.slaac) rl(r, "slaac: yes");
    if (p.has_wifi) rl(r, "wifi: %s (WPA personal; PSK hidden)", p.wifi_ssid);
    for (int i = 0; i < p.ndns6; i++) {
        char a6[INET6_ADDRSTRLEN];
        inet_ntop(AF_INET6, &p.dns6[i], a6, sizeof(a6));
        rl(r, "dns: %s", a6);
    }
    return 0;
}

static int m_profile_set(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    NetMgr *nm = ctx;
    Profile p;
    char err[160], dir[1300], path[1400], text[1024];
    int method = 0, dhcp_key = -1, seen[9] = { 0 };
    struct stat st;

    (void)who;
    if (!aperm_valid_ifname(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid interface name");
    memset(&p, 0, sizeof(p));
    snprintf(p.iface, sizeof(p.iface), "%s", argv[0]);
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '='), *k = argv[i], *v;
        static const char *const keys[9] = { "ADDRESS", "GATEWAY", "DNS", "DHCP", "METHOD", "ADDRESS6", "GATEWAY6", "DHCP6", "SLAAC" };
        int ki = -1;

        if (!eq)
            return aipc_fail(r, AIPC_E_INVALID_ARG, "expected KEY=VALUE, got '%s'", argv[i]);
        *eq = '\0';
        v = eq + 1;
        for (int j = 0; j < 9; j++)
            if (strcmp(k, keys[j]) == 0)
                ki = j;
        if (ki < 0)
            return aipc_fail(r, AIPC_E_INVALID_ARG, "unknown key '%s' (ADDRESS GATEWAY DNS DHCP METHOD ADDRESS6 GATEWAY6 DHCP6 SLAAC)", k);
        if (seen[ki]++)
            return aipc_fail(r, AIPC_E_INVALID_ARG, "%s given twice", k);
        if (ki == 0) {
            if (!parse_cidr(v, &p.addr, &p.prefix))
                return aipc_fail(r, AIPC_E_INVALID_ARG, "ADDRESS must be a.b.c.d/n");
            p.has_addr = 1;
        } else if (ki == 1) {
            if (!parse_ipv4(v, &p.gw))
                return aipc_fail(r, AIPC_E_INVALID_ARG, "GATEWAY must be an IPv4 address");
            p.has_gw = 1;
        } else if (ki == 2) {
            if (parse_dns_list(v, &p, err, sizeof(err)) < 0)
                return aipc_fail(r, AIPC_E_INVALID_ARG, "%s", err);
        } else if (ki == 3) {
            if (strcmp(v, "yes") && strcmp(v, "no"))
                return aipc_fail(r, AIPC_E_INVALID_ARG, "DHCP must be yes or no");
            dhcp_key = strcmp(v, "yes") == 0;
        } else if (ki == 4) {
            if (strcmp(v, "static") == 0) method = 1;
            else if (strcmp(v, "dhcp") == 0) method = 2;
            else return aipc_fail(r, AIPC_E_INVALID_ARG, "METHOD must be static or dhcp");
        } else if (ki == 5) {
            if (!parse_cidr6(v, &p.addr6, &p.prefix6)) return aipc_fail(r, AIPC_E_INVALID_ARG, "ADDRESS6 must be IPv6/prefix");
            p.has_addr6 = 1;
        } else if (ki == 6) {
            if (inet_pton(AF_INET6, v, &p.gw6) != 1) return aipc_fail(r, AIPC_E_INVALID_ARG, "GATEWAY6 must be an IPv6 address");
            p.has_gw6 = 1;
        } else if (ki == 7) {
            if (strcmp(v, "yes") && strcmp(v, "no")) return aipc_fail(r, AIPC_E_INVALID_ARG, "DHCP6 must be yes or no");
            p.dhcp6 = strcmp(v, "yes") == 0;
        } else if (ki == 8) {
            if (strcmp(v, "yes") && strcmp(v, "no")) return aipc_fail(r, AIPC_E_INVALID_ARG, "SLAAC must be yes or no");
            p.slaac = strcmp(v, "yes") == 0;
        }
    }
    if ((method == 2 && dhcp_key == 0) || (method == 1 && dhcp_key == 1))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "METHOD and DHCP disagree");
    p.dhcp = method == 2 || dhcp_key == 1;
    if (profile_validate(&p, err, sizeof(err)) < 0)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "%s", err);
    {
        Profile old;
        char oe[160];
        int rc = profile_load(nm, p.iface, &old, oe, sizeof(oe));

        if (rc == 0 && old.has_wifi) {
            p.has_wifi = 1;
            memcpy(p.wifi_ssid, old.wifi_ssid, sizeof(p.wifi_ssid));
            memcpy(p.wifi_psk, old.wifi_psk, sizeof(p.wifi_psk));
            memcpy(p.wifi_country, old.wifi_country, sizeof(p.wifi_country));
        }
    }
    profile_render(&p, text, sizeof(text));
    if (pjoin(nm, dir, sizeof(dir), "/etc/aether/network") < 0 || pjoin(nm, path, sizeof(path), "/etc/aether/network/%s.conf", p.iface) < 0)
        return aipc_fail(r, AIPC_E_FAILED, "path too long");
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        if (aperm_ensure_dir(dir, 0755, geteuid(), getegid(), err, sizeof(err)) < 0)
            return aipc_fail(r, AIPC_E_FAILED, "cannot prepare profile directory: %s", err);
    }
    if (aperm_write_file_atomic(path, text, strlen(text), p.has_wifi ? 0600 : APERM_MODE_CONFIG, (uid_t)-1, (gid_t)-1, err, sizeof(err)) < 0)
        return aipc_fail(r, AIPC_E_FAILED, "cannot write profile: %s", err);
    rl(r, "wrote /etc/aether/network/%s.conf", p.iface);
    rl(r, "live interfaces were not changed; the profile is applied by `aether-net up` (next boot or run it manually)");
    return 0;
}

static int m_profile_remove(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    NetMgr *nm = ctx;
    char path[1400];
    struct stat st;

    (void)who; (void)argc;
    if (!aperm_valid_ifname(argv[0]))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "invalid interface name");
    if (pjoin(nm, path, sizeof(path), "/etc/aether/network/%s.conf", argv[0]) < 0)
        return aipc_fail(r, AIPC_E_FAILED, "path too long");
    if (lstat(path, &st) != 0)
        return aipc_fail(r, AIPC_E_NOT_FOUND, "no profile for %s", argv[0]);
    if (!S_ISREG(st.st_mode))
        return aipc_fail(r, AIPC_E_FAILED, "profile for %s is not a regular file; refusing", argv[0]);
    if (unlink(path) != 0)
        return aipc_fail(r, AIPC_E_FAILED, "cannot remove profile: %s", strerror(errno));
    rl(r, "removed /etc/aether/network/%s.conf", argv[0]);
    rl(r, "live interfaces were not changed");
    return 0;
}

static int m_probe(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    struct sockaddr_in sa;
    struct pollfd pf;
    long port;
    char *end;
    long long t0;
    int fd, rc, soerr = 0;
    socklen_t sl = sizeof(soerr);

    (void)ctx; (void)who; (void)argc;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    if (!parse_ipv4(argv[0], &sa.sin_addr))
        return aipc_fail(r, AIPC_E_INVALID_ARG, "ADDR must be an IPv4 literal");
    errno = 0;
    port = strtol(argv[1], &end, 10);
    if (errno || *end || strlen(argv[1]) > 5 || port < 1 || port > 65535)
        return aipc_fail(r, AIPC_E_INVALID_ARG, "PORT must be 1..65535");
    sa.sin_port = htons((uint16_t)port);
    fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return aipc_fail(r, AIPC_E_FAILED, "socket: %s", strerror(errno));
    t0 = mono_ms();
    rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (rc < 0 && errno != EINPROGRESS) {
        int e = errno;

        close(fd);
        return aipc_fail(r, AIPC_E_FAILED, "connect to %s:%ld failed: %s", argv[0], port, strerror(e));
    }
    if (rc < 0) {
        pf.fd = fd;
        pf.events = POLLOUT;
        pf.revents = 0;
        rc = poll(&pf, 1, 2000);
        if (rc <= 0) {
            close(fd);
            return aipc_fail(r, AIPC_E_FAILED, "connect to %s:%ld timed out after 2 s", argv[0], port);
        }
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) < 0 || soerr != 0) {
            close(fd);
            return aipc_fail(r, AIPC_E_FAILED, "connect to %s:%ld failed: %s", argv[0], port, strerror(soerr ? soerr : errno));
        }
    }
    close(fd);
    rl(r, "connected to %s:%ld in %lld ms", argv[0], port, mono_ms() - t0);
    return 0;
}

/* diagnose ---------------------------------------------------------------- */

typedef struct { int ok, warn, fail; } Tally;

static void check(AipcReply *r, Tally *t, int level, const char *name, const char *hint, const char *fmt, ...) __attribute__((format(printf, 6, 7)));
static void check(AipcReply *r, Tally *t, int level, const char *name, const char *hint, const char *fmt, ...)
{
    char msg[300];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    rl(r, "[%s] %s: %s", level == 0 ? " OK " : level == 1 ? "WARN" : "FAIL", name, msg);
    if (level && hint && *hint)
        rl(r, "       hint: %s", hint);
    if (level == 0)
        t->ok++;
    else if (level == 1)
        t->warn++;
    else
        t->fail++;
}

static int m_diagnose(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r)
{
    NetMgr *nm = ctx;
    RouteInfo ri;
    DnsInfo di;
    Tally t = { 0, 0, 0 };
    int nreal = 0, nup = 0, naddr = 0, nbad_profile = 0;
    char upnames[200] = "", downnames[200] = "";

    (void)who; (void)argc; (void)argv;
    netmgr_refresh(nm);
    load_route(nm, &ri);
    load_dns(nm, &di);
    for (int i = 0; i < nm->ncur; i++) {
        const IfInfo *ii = &nm->cur[i];

        if (ii->loopback)
            continue;
        nreal++;
        if (usable(ii)) {
            nup++;
            snprintf(upnames + strlen(upnames), sizeof(upnames) - strlen(upnames), "%s%s", upnames[0] ? ", " : "", ii->name);
            if (ii->naddr)
                naddr++;
        } else {
            snprintf(downnames + strlen(downnames), sizeof(downnames) - strlen(downnames), "%s%s(%s)", downnames[0] ? ", " : "", ii->name, ii->oper);
        }
    }
    if (nreal == 0)
        check(r, &t, 2, "interfaces", "no network device is present; check the driver/kernel config (`aether device list`)", "no network interface besides loopback");
    else
        check(r, &t, 0, "interfaces", NULL, "%d interface(s) present", nreal);

    if (nreal == 0)
        check(r, &t, 2, "link", "nothing to bring up", "no interface to check");
    else if (nup == 0)
        check(r, &t, 2, "link", "bring the interface up with `aether-net up` or check the cable/virtual NIC", "no interface is up (%s)", downnames);
    else if (downnames[0])
        check(r, &t, 1, "link", "interfaces listed as down are unused", "up: %s; not up: %s", upnames, downnames);
    else
        check(r, &t, 0, "link", NULL, "up: %s", upnames);

    if (nup == 0)
        check(r, &t, 2, "address", "an address needs a link first", "no usable interface to hold an address");
    else if (naddr == 0)
        check(r, &t, 2, "address", "configure ADDRESS or DHCP=yes in /etc/aether/network/IFACE.conf (`aether network profile-set`) and run `aether-net up`", "interface is up but has no IPv4 address");
    else
        check(r, &t, 0, "address", NULL, "%d interface(s) with an IPv4 address", naddr);

    if (ri.has_default)
        check(r, &t, 0, "route", NULL, "default route %s%s%s%s", ri.gw[0] ? "via " : "dev ", ri.gw[0] ? ri.gw : ri.dev, ri.gw[0] ? " dev " : "", ri.gw[0] ? ri.dev : "");
    else
        check(r, &t, 1, "route", "add GATEWAY to the profile for off-link access", "no default route (local network only)");

    if (di.n)
        check(r, &t, 0, "resolver", NULL, "%d nameserver(s) in /etc/resolv.conf", di.n);
    else
        check(r, &t, 1, "resolver", "add DNS=... to the profile; names cannot be resolved without a nameserver", "no nameserver configured");

    for (int i = 0; i < nm->ncur; i++) {
        Profile p;
        char err[160];

        if (nm->cur[i].loopback)
            continue;
        if (profile_load(nm, nm->cur[i].name, &p, err, sizeof(err)) < 0) {
            nbad_profile++;
            check(r, &t, 1, "profile", "fix or remove the file (`aether network profile-remove`)", "%s: %s", nm->cur[i].name, err);
        }
    }
    if (!nbad_profile)
        check(r, &t, 0, "profiles", NULL, "no invalid profile for a present interface");
    rl(r, "result: %s (%d ok, %d warning, %d failed)", t.fail ? "broken" : t.warn ? "degraded" : "healthy", t.ok, t.warn, t.fail);
    return 0;
}

/* ------------------------------------------------------------ method table */

static const AipcMethod kMethods[] = {
    { "environment",    AIPC_ACL_ANY,  0, 0, m_environment,    "detected execution environment and evidence" },
    { "capabilities",   AIPC_ACL_ANY,  0, 0, m_capabilities,   "live network device and driver capabilities" },
    { "apply",          AIPC_ACL_ROOT, 0, 0, m_apply,          "apply validated network profiles using aether-net" },
    { "status",         AIPC_ACL_ANY,  0, 0, m_status,         "overall state, default route, DNS, interfaces" },
    { "interfaces",     AIPC_ACL_ANY,  0, 0, m_interfaces,     "table of interfaces" },
    { "show",           AIPC_ACL_ANY,  1, 1, m_show,           "show IFACE: details of one interface" },
    { "events",         AIPC_ACL_ANY,  0, 1, m_events,         "events [N]: recent state changes" },
    { "profiles",       AIPC_ACL_ANY,  0, 0, m_profiles,       "list connection profiles" },
    { "profile",        AIPC_ACL_ANY,  1, 1, m_profile,        "profile IFACE: show one profile" },
    { "diagnose",       AIPC_ACL_ANY,  0, 0, m_diagnose,       "read-only connectivity checks" },
    { "profile-set",    AIPC_ACL_ROOT, 2, 10, m_profile_set,    "profile-set IFACE KEY=VALUE...: write a profile" },
    { "profile-remove", AIPC_ACL_ROOT, 1, 1, m_profile_remove, "profile-remove IFACE: delete a profile" },
    { "probe",          AIPC_ACL_ROOT, 2, 2, m_probe,          "probe ADDR PORT: TCP connect test" },
};

static const AipcService kService = { "netd", kMethods, sizeof(kMethods) / sizeof(kMethods[0]), 0 };

const AipcService *netmgr_service(void)
{
    return &kService;
}
