#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DNS_PORT 53
#define DNS_PACKET 4096
#define CACHE_SIZE 128
#define CACHE_TTL_MAX 3600u

typedef struct {
    unsigned char query[DNS_PACKET], answer[DNS_PACKET];
    size_t qlen, alen;
    time_t inserted, expires;
    int used;
} CacheEntry;
static CacheEntry cache[CACHE_SIZE];
static unsigned cache_next;
static struct sockaddr_storage upstream[4];
static socklen_t upstream_len[4];
static size_t upstream_count;

static uint16_t rd16(const unsigned char *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static uint32_t rd32(const unsigned char *p) { return ((uint32_t)rd16(p) << 16) | rd16(p + 2); }
static void wr16(unsigned char *p, uint16_t v) { p[0] = (unsigned char)(v >> 8); p[1] = (unsigned char)v; }

static int question_end(const unsigned char *p, size_t n, size_t *end)
{
    if (n < 17 || rd16(p + 4) != 1) return -1;
    size_t i = 12; unsigned jumps = 0;
    while (i < n && p[i] != 0) {
        unsigned l = p[i++];
        if ((l & 0xc0u) != 0 || l > 63 || i + l > n || ++jumps > 127) return -1;
        i += l;
    }
    if (i + 5 > n) return -1;
    *end = i + 5;
    return 0;
}

/* Advances *i past one (possibly compressed) name. */
static int skip_name(const unsigned char *p, size_t n, size_t *i)
{
    while (*i < n) {
        unsigned l = p[*i];
        if ((l & 0xc0u) == 0xc0u) { *i += 2; return *i <= n ? 0 : -1; }
        if (l & 0xc0u) return -1;
        *i += 1 + l;
        if (!l) return *i <= n ? 0 : -1;
    }
    return -1;
}

static unsigned response_ttl(const unsigned char *p, size_t n)
{
    if (n < 12 || (rd16(p + 2) & 0x8000u) == 0) return 0;
    unsigned an = rd16(p + 6), ns = rd16(p + 8), ar = rd16(p + 10);
    size_t i = 12, qend;
    if (question_end(p, n, &qend) < 0) return 0;
    i = qend; unsigned min = CACHE_TTL_MAX;
    unsigned total = an + ns + ar;
    for (unsigned k = 0; k < total; k++) {
        if (i >= n) return 0;
        if (skip_name(p, n, &i) < 0) return 0;
        if (i + 10 > n) return 0;
        uint16_t type = rd16(p + i), cls = rd16(p + i + 2);
        uint32_t ttl = rd32(p + i + 4); uint16_t rdlen = rd16(p + i + 8);
        i += 10;
        if (i + rdlen > n) return 0;
        if (cls == 1 && type != 41 && ttl < min) min = ttl;
        i += rdlen;
    }
    if (!an || min == 0 || (p[2] & 0x02u) || (p[3] & 0x0fu)) return 0;   /* no answer, truncated or error */
    return min;
}

static int load_upstreams(void)
{
    const char *path = getenv("AETHER_DNS_UPSTREAM_FILE");
    const char *port_env = getenv("AETHER_DNS_UPSTREAM_PORT");
    unsigned long port = 53;
    FILE *f;
    char line[256];
    if (port_env && *port_env) { char *end; errno = 0; port = strtoul(port_env, &end, 10); if (errno || *end || port < 1 || port > 65535) return -1; }
    if (!path) path = "/etc/aether/resolv.upstream";
    upstream_count = 0;
    f = fopen(path, "r");
    if (!f) return -1;
    while (fgets(line, sizeof(line), f) && upstream_count < 4) {
        char *p = line; while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "nameserver", 10)) continue;
        p += 10; while (*p == ' ' || *p == '\t') p++;
        char *e = p; while (*e && *e != '\n' && *e != ' ' && *e != '\t') e++; *e = 0;
        struct sockaddr_in a4; struct sockaddr_in6 a6;
        memset(&a4, 0, sizeof(a4)); memset(&a6, 0, sizeof(a6));
        a4.sin_family = AF_INET; a4.sin_port = htons((uint16_t)port);
        a6.sin6_family = AF_INET6; a6.sin6_port = htons((uint16_t)port);
        if (inet_pton(AF_INET, p, &a4.sin_addr) == 1 && (ntohl(a4.sin_addr.s_addr) != INADDR_LOOPBACK || getenv("AETHER_DNS_ALLOW_LOOPBACK_UPSTREAM"))) {
            memcpy(&upstream[upstream_count], &a4, sizeof(a4)); upstream_len[upstream_count++] = sizeof(a4);
        } else if (inet_pton(AF_INET6, p, &a6.sin6_addr) == 1 && !IN6_IS_ADDR_LOOPBACK(&a6.sin6_addr)) {
            memcpy(&upstream[upstream_count], &a6, sizeof(a6)); upstream_len[upstream_count++] = sizeof(a6);
        }
    }
    fclose(f);
    return upstream_count ? 0 : -1;
}

/* DHCP replaces the upstream file after this daemon has started, so follow it. A change drops the cache. */
static void refresh_upstreams(void)
{
    static struct stat last;
    static int loaded;
    const char *path = getenv("AETHER_DNS_UPSTREAM_FILE");
    struct stat st;

    if (!path) path = "/etc/aether/resolv.upstream";
    if (stat(path, &st) != 0) return;
    if (loaded && st.st_ino == last.st_ino && st.st_size == last.st_size &&
        st.st_mtim.tv_sec == last.st_mtim.tv_sec && st.st_mtim.tv_nsec == last.st_mtim.tv_nsec)
        return;
    last = st;
    loaded = 1;
    (void)load_upstreams();
    memset(cache, 0, sizeof(cache));
    fprintf(stderr, "dnsd: %zu upstream(s) loaded\n", upstream_count);
}

static int same_upstream(const struct sockaddr_storage *from, const struct sockaddr_storage *want)
{
    if (from->ss_family != want->ss_family) return 0;
    if (from->ss_family == AF_INET) {
        const struct sockaddr_in *a = (const struct sockaddr_in *)from;
        const struct sockaddr_in *b = (const struct sockaddr_in *)want;
        return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
    }
    if (from->ss_family == AF_INET6) {
        const struct sockaddr_in6 *a = (const struct sockaddr_in6 *)from;
        const struct sockaddr_in6 *b = (const struct sockaddr_in6 *)want;
        return !memcmp(&a->sin6_addr, &b->sin6_addr, sizeof(a->sin6_addr)) && a->sin6_port == b->sin6_port;
    }
    return 0;
}

static void age_response_ttls(unsigned char *p, size_t n, unsigned age)
{
    unsigned total;
    size_t i, qend;
    if (n < 12 || question_end(p, n, &qend) < 0) return;
    total = (unsigned)rd16(p + 6) + (unsigned)rd16(p + 8) + (unsigned)rd16(p + 10);
    i = qend;
    for (unsigned k = 0; k < total; k++) {
        if (i >= n) return;
        if (skip_name(p, n, &i) < 0) return;
        if (i + 10 > n) return;
        uint16_t type = rd16(p + i), rdlen = rd16(p + i + 8);
        uint32_t ttl = rd32(p + i + 4);
        if (type != 41) {
            ttl = ttl > age ? ttl - age : 0;
            p[i + 4] = (unsigned char)(ttl >> 24); p[i + 5] = (unsigned char)(ttl >> 16);
            p[i + 6] = (unsigned char)(ttl >> 8); p[i + 7] = (unsigned char)ttl;
        }
        i += 10;
        if (i + rdlen > n) return;
        i += rdlen;
    }
}

static int cache_find(const unsigned char *q, size_t qlen, unsigned char *out, size_t *olen)
{
    if (qlen < 2) return 0;
    for (unsigned i = 0; i < CACHE_SIZE; i++) {
        CacheEntry *e = &cache[i];
        if (e->used && e->expires > time(NULL) && e->qlen == qlen &&
            !memcmp(e->query + 2, q + 2, qlen - 2)) {
            memcpy(out, e->answer, e->alen); memcpy(out, q, 2);
            age_response_ttls(out, e->alen, (unsigned)(time(NULL) - e->inserted));
            *olen = e->alen; return 1;
        }
    }
    return 0;
}

static void cache_put(const unsigned char *q, size_t qlen, const unsigned char *a, size_t alen)
{
    unsigned ttl = response_ttl(a, alen);
    if (!ttl || qlen > DNS_PACKET || alen > DNS_PACKET) return;
    CacheEntry *e = &cache[cache_next++ % CACHE_SIZE];
    memcpy(e->query, q, qlen); memcpy(e->answer, a, alen);
    e->qlen = qlen; e->alen = alen; e->inserted = time(NULL); e->expires = e->inserted + ttl; e->used = 1;
}

int main(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) { perror("dnsd: socket"); return 1; }
    int one = 1; (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in local; memset(&local, 0, sizeof(local));
    const char *listen_env = getenv("AETHER_DNS_LISTEN_PORT");
    unsigned long listen_port = DNS_PORT;
    if (listen_env && *listen_env) { char *end; errno = 0; listen_port = strtoul(listen_env, &end, 10); if (errno || *end || listen_port < 1 || listen_port > 65535) { fprintf(stderr, "dnsd: invalid listen port\n"); return 2; } }
    local.sin_family = AF_INET; local.sin_port = htons((uint16_t)listen_port); local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0) { perror("dnsd: bind 127.0.0.1:53"); close(fd); return 1; }
    refresh_upstreams();
    fprintf(stderr, "dnsd: listening on 127.0.0.1:%lu with %zu upstream(s)\n", listen_port, upstream_count);
    for (;;) {
        unsigned char q[DNS_PACKET], a[DNS_PACKET]; struct sockaddr_in client; socklen_t clen = sizeof(client);
        ssize_t qn = recvfrom(fd, q, sizeof(q), 0, (struct sockaddr *)&client, &clen);
        if (qn < 0) { if (errno == EINTR) continue; perror("dnsd: recvfrom"); continue; }
        size_t qend, an = 0;
        if (question_end(q, (size_t)qn, &qend) < 0 || (rd16(q + 2) & 0x7800u)) continue;
        refresh_upstreams();
        if (cache_find(q, (size_t)qn, a, &an)) { (void)sendto(fd, a, an, 0, (struct sockaddr *)&client, clen); continue; }
        for (size_t u = 0; u < upstream_count; u++) {
            int upfd = socket(upstream[u].ss_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
            if (upfd < 0) continue;
            if (sendto(upfd, q, (size_t)qn, 0, (struct sockaddr *)&upstream[u], upstream_len[u]) < 0) { close(upfd); continue; }
            struct pollfd pfd = { .fd = upfd, .events = POLLIN };
            int pr = poll(&pfd, 1, 2500); if (pr <= 0) { close(upfd); continue; }
            struct sockaddr_storage from; socklen_t flen = sizeof(from);
            ssize_t rn = recvfrom(upfd, a, sizeof(a), 0, (struct sockaddr *)&from, &flen);
            close(upfd);
            if (rn < 12 || !same_upstream(&from, &upstream[u]) || rd16(a) != rd16(q)) continue;
            an = (size_t)rn; cache_put(q, (size_t)qn, a, an);
            (void)sendto(fd, a, an, 0, (struct sockaddr *)&client, clen); break;
        }
        if (!an) {
            /* SERVFAIL preserves the original question and transaction ID. */
            memcpy(a, q, (size_t)qn); wr16(a + 2, (uint16_t)(0x8002u | (rd16(q + 2) & 0x0100u)));
            wr16(a + 6, 0); wr16(a + 8, 0); wr16(a + 10, 0);
            (void)sendto(fd, a, (size_t)qn, 0, (struct sockaddr *)&client, clen);
        }
    }
}
