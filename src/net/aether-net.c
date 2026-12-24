/*
 * aether-net - minimal network bring-up for Aether.
 *
 *   aether-net up [DIR]      configure lo and every .conf file in DIR (default
 *                            /etc/aether/network)
 *   aether-net check [DIR]   validate configuration only
 *   aether-net status        list interfaces (state, IPv4 address)
 *
 * Interface file (KEY=VALUE, '#' comments):
 *   IFACE=eth0                  required, name as in the kernel (<= 15 chars)
 *   ADDRESS=10.0.2.15/24        static IPv4 address with prefix length
 *   GATEWAY=10.0.2.2            optional default route (needs ADDRESS)
 *   DNS=10.0.2.3,1.1.1.1        optional, up to 3, written to $AETHER_RESOLV_CONF
 *                               (default /etc/resolv.conf)
 *   DHCP=yes                    run "udhcpc" instead of ADDRESS/GATEWAY
 * Uses ioctl(2) directly; no dependency on iproute2/ifconfig.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <dirent.h>
#include <unistd.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/route.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <signal.h>

typedef struct {
    char iface[IFNAMSIZ];
    struct in_addr addr, mask, gw, dns[3];
    struct in6_addr addr6, gw6, dns6[3];
    int n_dns6;
    unsigned prefix6;
    int has_addr, has_gw, n_dns, has_addr6, has_gw6, dhcp, dhcp6, slaac;
    char wifi_ssid[33], wifi_psk[65], wifi_country[4];
    int has_wifi;
} NetCfg;

static int valid_iface(const char *s)
{
    size_t n = strlen(s);

    if (n == 0 || n >= IFNAMSIZ)
        return 0;
    for (; *s; s++)
        if (*s == '/' || *s == ' ' || *s == ':' || (unsigned char)*s < 0x21)
            return 0;
    return 1;
}

static int prefix_to_mask(unsigned long len, struct in_addr *mask)
{
    if (len > 32)
        return -1;
    mask->s_addr = len == 0 ? 0 : htonl(~0u << (32 - len));
    return 0;
}

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        *--e = '\0';
    return s;
}

static int load_cfg(const char *path, NetCfg *c)
{
    FILE *f = fopen(path, "r");
    char line[256];
    int ln = 0, seen_iface = 0;
    struct stat st;

    if (!f) { fprintf(stderr, "%s: %s\n", path, strerror(errno)); return -1; }
    if (fstat(fileno(f), &st) < 0) { fclose(f); return -1; }
    memset(c, 0, sizeof(*c));

    while (fgets(line, sizeof(line), f)) {
        ln++;
        if (!strchr(line, '\n') && !feof(f)) goto bad_line;
        char *k = trim(line);
        if (!*k || *k == '#') continue;
        char *v = strchr(k, '=');
        if (!v) goto bad_line;
        *v++ = '\0';
        k = trim(k); v = trim(v);

        if (!strcmp(k, "IFACE")) {
            if (seen_iface++ || !valid_iface(v)) goto bad_line;
            snprintf(c->iface, sizeof(c->iface), "%s", v);
        } else if (!strcmp(k, "ADDRESS")) {
            char *slash = strchr(v, '/');
            char *end;
            if (c->has_addr || !slash) goto bad_line;
            *slash++ = '\0';
            unsigned long len = strtoul(slash, &end, 10);
            if (*slash == '\0' || *end || inet_pton(AF_INET, v, &c->addr) != 1 ||
                prefix_to_mask(len, &c->mask) < 0) goto bad_line;
            c->has_addr = 1;
        } else if (!strcmp(k, "GATEWAY")) {
            if (c->has_gw || inet_pton(AF_INET, v, &c->gw) != 1) goto bad_line;
            c->has_gw = 1;
        } else if (!strcmp(k, "DNS")) {
            char *save = NULL;
            if (c->n_dns || c->n_dns6) goto bad_line;
            for (char *t = strtok_r(v, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
                t = trim(t);
                if (c->n_dns < 3 && inet_pton(AF_INET, t, &c->dns[c->n_dns]) == 1) c->n_dns++;
                else if (c->n_dns6 < 3 && inet_pton(AF_INET6, t, &c->dns6[c->n_dns6]) == 1) c->n_dns6++;
                else goto bad_line;
            }
            if (!c->n_dns && !c->n_dns6) goto bad_line;
        } else if (!strcmp(k, "ADDRESS6")) {
            char *slash = strchr(v, '/'), *end; unsigned long prefix;
            if (c->has_addr6 || !slash) goto bad_line;
            *slash++ = '\0'; prefix = strtoul(slash, &end, 10);
            if (!*slash || *end || prefix > 128 || inet_pton(AF_INET6, v, &c->addr6) != 1) goto bad_line;
            c->prefix6 = (unsigned)prefix; c->has_addr6 = 1;
        } else if (!strcmp(k, "GATEWAY6")) {
            if (c->has_gw6 || inet_pton(AF_INET6, v, &c->gw6) != 1) goto bad_line;
            c->has_gw6 = 1;
        } else if (!strcmp(k, "DHCP")) {
            if (!strcmp(v, "yes")) c->dhcp = 1;
            else if (strcmp(v, "no")) goto bad_line;
        } else if (!strcmp(k, "DHCP6")) {
            if (!strcmp(v, "yes")) c->dhcp6 = 1;
            else if (strcmp(v, "no")) goto bad_line;
        } else if (!strcmp(k, "SLAAC")) {
            if (!strcmp(v, "yes")) c->slaac = 1;
            else if (strcmp(v, "no")) goto bad_line;
        } else if (!strcmp(k, "WIFI_SSID")) {
            if (c->has_wifi || !*v || strlen(v) > 32) goto bad_line;
            snprintf(c->wifi_ssid, sizeof(c->wifi_ssid), "%s", v);
            c->has_wifi = 1;
        } else if (!strcmp(k, "WIFI_PSK")) {
            if (strlen(v) < 8 || strlen(v) > 64) goto bad_line;
            if (strlen(v) == 64 && strspn(v, "0123456789abcdefABCDEF") != 64) goto bad_line;
            snprintf(c->wifi_psk, sizeof(c->wifi_psk), "%s", v);
        } else if (!strcmp(k, "WIFI_COUNTRY")) {
            if (strlen(v) != 2 || !((v[0] >= 'A' && v[0] <= 'Z') || (v[0] >= 'a' && v[0] <= 'z')) || !((v[1] >= 'A' && v[1] <= 'Z') || (v[1] >= 'a' && v[1] <= 'z'))) goto bad_line;
            c->wifi_country[0] = (char)(v[0] >= 'a' && v[0] <= 'z' ? v[0] - 32 : v[0]);
            c->wifi_country[1] = (char)(v[1] >= 'a' && v[1] <= 'z' ? v[1] - 32 : v[1]);
        } else {
            goto bad_line;
        }
        continue;
bad_line:
        fprintf(stderr, "%s:%d: invalid or duplicate setting\n", path, ln);
        fclose(f);
        return -1;
    }
    fclose(f);
    if (c->wifi_psk[0] && (st.st_mode & 0077)) {
        fprintf(stderr, "%s: Wi-Fi PSK profiles must be mode 0600 (no group/other access)\n", path);
        return -1;
    }

    if (!seen_iface) { fprintf(stderr, "%s: IFACE is required\n", path); return -1; }
    if (c->has_gw && !c->has_addr) {
        fprintf(stderr, "%s: GATEWAY requires ADDRESS\n", path);
        return -1;
    }
    if (c->has_gw && c->has_addr &&
        ((c->gw.s_addr ^ c->addr.s_addr) & c->mask.s_addr) != 0) {
        fprintf(stderr, "%s: GATEWAY is not on the ADDRESS subnet\n", path);
        return -1;
    }
    if (c->has_gw6 && !c->has_addr6) {
        fprintf(stderr, "%s: GATEWAY6 requires ADDRESS6\n", path); return -1;
    }
    if (c->dhcp && (c->has_addr || c->has_gw)) {
        fprintf(stderr, "%s: DHCP=yes conflicts with static IPv4 settings\n", path); return -1;
    }
    if (c->dhcp6 && (c->has_addr6 || c->has_gw6)) {
        fprintf(stderr, "%s: DHCP6=yes conflicts with static IPv6 settings\n", path); return -1;
    }
    if (c->has_wifi && !c->wifi_psk[0]) {
        fprintf(stderr, "%s: WIFI_SSID requires WIFI_PSK (WPA2/WPA3 personal only)\n", path); return -1;
    }
    if (c->wifi_psk[0] && !c->has_wifi) {
        fprintf(stderr, "%s: WIFI_PSK requires WIFI_SSID\n", path); return -1;
    }
    if (!c->dhcp && !c->has_addr && !c->has_addr6 && !c->dhcp6 && !c->slaac) {
        fprintf(stderr, "%s: need ADDRESS, ADDRESS6, DHCP=yes, DHCP6=yes or SLAAC=yes\n", path); return -1;
    }
    return 0;
}

static void set_sin(struct sockaddr *sa, struct in_addr a)
{
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr = a;
    memcpy(sa, &sin, sizeof(sin));
}

static int iface_up(int s, const char *name)
{
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", name);
    if (ioctl(s, SIOCGIFFLAGS, &ifr) < 0) return -1;
    ifr.ifr_flags = (short)(ifr.ifr_flags | IFF_UP | IFF_RUNNING);
    return ioctl(s, SIOCSIFFLAGS, &ifr);
}

static int iface_addr(int s, const char *name, struct in_addr a, struct in_addr m)
{
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", name);
    set_sin(&ifr.ifr_addr, a);
    if (ioctl(s, SIOCSIFADDR, &ifr) < 0) return -1;
    set_sin(&ifr.ifr_netmask, m);
    return ioctl(s, SIOCSIFNETMASK, &ifr);
}

static int add_default_route(int s, const char *name, struct in_addr gw)
{
    struct rtentry rt;
    struct in_addr zero = { 0 };
    char dev[IFNAMSIZ];

    memset(&rt, 0, sizeof(rt));
    set_sin(&rt.rt_dst, zero);
    set_sin(&rt.rt_genmask, zero);
    set_sin(&rt.rt_gateway, gw);
    rt.rt_flags = RTF_UP | RTF_GATEWAY;
    snprintf(dev, sizeof(dev), "%s", name);
    rt.rt_dev = dev;
    if (ioctl(s, SIOCADDRT, &rt) < 0 && errno != EEXIST) return -1;
    return 0;
}

static int write_resolv(const NetCfg *c)
{
    const char *path = getenv("AETHER_RESOLV_CONF");
    const char *upath = getenv("AETHER_UPSTREAM_RESOLV_CONF");
    char tmp[512], utmp[512];
    if (!path) path = "/etc/resolv.conf";
    if (!upath) upath = "/etc/aether/resolv.upstream";
    if (snprintf(tmp, sizeof(tmp), "%s.aether.tmp", path) >= (int)sizeof(tmp) ||
        snprintf(utmp, sizeof(utmp), "%s.aether.tmp", upath) >= (int)sizeof(utmp)) return -1;
    FILE *u = fopen(utmp, "w");
    if (!u) { fprintf(stderr, "%s: %s\n", utmp, strerror(errno)); return -1; }
    char buf[INET_ADDRSTRLEN];
    for (int i = 0; i < c->n_dns; i++)
        fprintf(u, "nameserver %s\n", inet_ntop(AF_INET, &c->dns[i], buf, sizeof(buf)));
    for (int i = 0; i < c->n_dns6; i++) {
        char buf6[INET6_ADDRSTRLEN];
        fprintf(u, "nameserver %s\n", inet_ntop(AF_INET6, &c->dns6[i], buf6, sizeof(buf6)));
    }
    if (fclose(u) != 0 || rename(utmp, upath) != 0) { unlink(utmp); return -1; }
    FILE *f = fopen(tmp, "w");
    if (!f) { fprintf(stderr, "%s: %s\n", tmp, strerror(errno)); return -1; }
    fprintf(f, "nameserver 127.0.0.1\noptions timeout:2 attempts:2\n");
    if (fclose(f) != 0 || rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
}

static int run_ip6(int route, const char *value, const char *iface)
{
    pid_t pid = fork(); int st = 0;
    if (pid < 0) return -1;
    if (pid == 0) {
        if (route) execl("/bin/ip", "ip", "-6", "route", "replace", "default", "via", value, "dev", iface, (char *)NULL);
        else execl("/bin/ip", "ip", "-6", "addr", "replace", value, "dev", iface, (char *)NULL);
        _exit(127);
    }
    while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) return -1;
    return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
}

static int run_dhcp(const char *iface)
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execl("/bin/udhcpc", "udhcpc", "-i", iface, "-n", "-q", "-s",
              "/etc/aether/udhcpc.script", (char *)NULL);
        _exit(127);
    }
    int st;
    pid_t waited;

    do {
        waited = waitpid(pid, &st, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0)
        return -1;
    return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
}

static int write_slaac_policy(const char *iface)
{
    char path[256];
    const char *settings[] = { "accept_ra", "autoconf" };
    for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); i++) {
        snprintf(path, sizeof(path), "/proc/sys/net/ipv6/conf/%s/%s", iface, settings[i]);
        int fd = open(path, O_WRONLY | O_CLOEXEC);
        if (fd < 0) return -1;
        const char *value = "2\n"; /* accept RA even when forwarding is enabled */
        if (i == 1) value = "1\n";
        ssize_t n = write(fd, value, strlen(value));
        int saved = errno;
        close(fd);
        if (n != (ssize_t)strlen(value)) { errno = saved ? saved : EIO; return -1; }
    }
    return 0;
}

static int run_dhcp6(const char *iface)
{
    pid_t pid = fork(); int st = 0;
    if (pid < 0) return -1;
    if (pid == 0) {
        execl("/bin/udhcpc6", "udhcpc6", "-i", iface, "-n", "-q", "-s",
              "/etc/aether/udhcpc6.script", (char *)NULL);
        _exit(127);
    }
    while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) return -1;
    return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
}

static int write_wifi_config(const NetCfg *c, char *path, size_t pathlen)
{
    int fd;
    if (snprintf(path, pathlen, "/run/aether/wpa-%s.conf", c->iface) >= (int)pathlen) return -1;
    if (mkdir("/run/aether", 0700) < 0 && errno != EEXIST) return -1;
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    FILE *f = fdopen(fd, "w");
    if (!f) { close(fd); return -1; }
    fprintf(f, "ctrl_interface=/run/wpa_supplicant\nupdate_config=0\n");
    if (c->wifi_country[0]) fprintf(f, "country=%s\n", c->wifi_country);
    fprintf(f, "network={\n ssid=\"%s", c->wifi_ssid);
    fprintf(f, "\"\n psk=");
    if (strlen(c->wifi_psk) == 64) {            /* load_cfg accepts 64 characters only as raw hex */
        fputs(c->wifi_psk, f);
        fputs("\n key_mgmt=WPA-PSK", f);
    } else {
        fputc('"', f);
        fputs(c->wifi_psk, f);                  /* wpa_supplicant takes the text up to the last quote verbatim */
        fputs("\"\n key_mgmt=WPA-PSK SAE", f);
    }
    fprintf(f, "\n ieee80211w=1\n}\n");
    if (fclose(f) != 0) { unlink(path); return -1; }
    return 0;
}

static int run_wifi(const NetCfg *c)
{
    static const char *const bins[] = { "/sbin/wpa_supplicant", "/bin/wpa_supplicant",
                                        "/usr/sbin/wpa_supplicant", "/usr/bin/wpa_supplicant" };
    char path[128], pidfile[128];
    const char *bin = NULL;
    pid_t pid; int st = 0;
    long old = 0;
    FILE *pf;

    for (size_t i = 0; i < sizeof(bins) / sizeof(bins[0]) && !bin; i++)
        if (access(bins[i], X_OK) == 0) bin = bins[i];
    if (!bin) {
        fprintf(stderr, "%s: wpa_supplicant is not installed on this system\n", c->iface);
        return -1;
    }
    if (write_wifi_config(c, path, sizeof(path)) < 0) return -1;
    snprintf(pidfile, sizeof(pidfile), "/run/aether/wpa-%s.pid", c->iface);
    pf = fopen(pidfile, "r");
    if (pf) {
        char line[32], proc[64], cmd[64] = "";
        if (fgets(line, sizeof(line), pf)) old = strtol(line, NULL, 10);
        fclose(pf);
        snprintf(proc, sizeof(proc), "/proc/%ld/comm", old);
        pf = old > 1 ? fopen(proc, "r") : NULL;
        if (pf) {
            if (!fgets(cmd, sizeof(cmd), pf)) cmd[0] = '\0';
            fclose(pf);
        }
        if (!strncmp(cmd, "wpa_supplicant", 14))
            return kill((pid_t)old, SIGHUP);    /* already running: reload the rewritten file */
    }
    pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execl(bin, "wpa_supplicant", "-B", "-P", pidfile, "-i", c->iface, "-c", path, (char *)NULL);
        _exit(127);
    }
    while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) return -1;
    return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
}

static int dir_configs(const char *dir, NetCfg **out, int *n)
{
    DIR *d = opendir(dir);
    struct dirent *de;
    char *names[64];
    int cnt = 0, rc = 0;

    *n = 0;
    *out = NULL;
    if (!d) {
        if (errno == ENOENT) return 0;     /* no network config: lo only */
        fprintf(stderr, "%s: %s\n", dir, strerror(errno));
        return -1;
    }
    while ((de = readdir(d)) != NULL && cnt < 64) {
        size_t l = strlen(de->d_name);
        if (l > 5 && !strcmp(de->d_name + l - 5, ".conf"))
            names[cnt++] = strdup(de->d_name);
    }
    closedir(d);
    for (int i = 0; i < cnt; i++)         /* sort for determinism */
        for (int j = i + 1; j < cnt; j++)
            if (strcmp(names[i], names[j]) > 0) { char *t = names[i]; names[i] = names[j]; names[j] = t; }

    *out = calloc(65, sizeof(NetCfg));
    for (int i = 0; i < cnt; i++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
        NetCfg c;
        if (load_cfg(path, &c) < 0) { rc = -1; free(names[i]); continue; }
        for (int j = 0; j < *n; j++)
            if (!strcmp((*out)[j].iface, c.iface)) {
                fprintf(stderr, "%s: interface %s configured twice\n", path, c.iface);
                rc = -1;
            }
        (*out)[(*n)++] = c;
        free(names[i]);
    }
    return rc;
}

static int cmd_up(const char *dir, int check_only)
{
    NetCfg *cfgs; int n;
    int rc = dir_configs(dir, &cfgs, &n);

    if (check_only) {
        printf("check: %d interface(s), %s\n", n, rc ? "FAILED" : "ok");
        return rc ? 1 : 0;
    }
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) { perror("socket"); return 1; }

    struct in_addr lo = { htonl(INADDR_LOOPBACK) }, lomask = { htonl(0xff000000u) };
    if (iface_addr(s, "lo", lo, lomask) < 0 || iface_up(s, "lo") < 0) {
        fprintf(stderr, "lo: %s\n", strerror(errno));
        rc = -1;
    } else {
        printf("lo: up 127.0.0.1/8\n");
    }

    for (int i = 0; i < n; i++) {
        NetCfg *c = &cfgs[i];
        if (c->has_wifi && run_wifi(c) < 0) {
            fprintf(stderr, "%s: could not start Wi-Fi (association itself is asynchronous)\n", c->iface);
            rc = -1;
            continue;
        }
        if (iface_up(s, c->iface) < 0) {
            fprintf(stderr, "%s: cannot bring up: %s\n", c->iface, strerror(errno));
            rc = -1;
            continue;
        }
        if (c->slaac && write_slaac_policy(c->iface) < 0) {
            fprintf(stderr, "%s: cannot enable IPv6 router advertisements/SLAAC: %s\n", c->iface, strerror(errno)); rc = -1;
        }
        if (c->dhcp6 && run_dhcp6(c->iface) < 0) {
            fprintf(stderr, "%s: DHCPv6 failed (udhcpc6 unavailable or no lease)\n", c->iface); rc = -1;
        }
        if (c->dhcp) {
            if (run_dhcp(c->iface) < 0) { fprintf(stderr, "%s: DHCPv4 failed\n", c->iface); rc = -1; }
            else printf("%s: up (dhcpv4)\n", c->iface);
        } else if (c->has_addr && iface_addr(s, c->iface, c->addr, c->mask) < 0) {
            fprintf(stderr, "%s: cannot set IPv4 address: %s\n", c->iface, strerror(errno)); rc = -1; continue;
        }
        if (c->has_gw && add_default_route(s, c->iface, c->gw) < 0) { fprintf(stderr, "%s: cannot add IPv4 default route: %s\n", c->iface, strerror(errno)); rc = -1; }
        if (c->has_addr6) {
            char a6[INET6_ADDRSTRLEN], cidr[INET6_ADDRSTRLEN + 8];
            if (inet_ntop(AF_INET6, &c->addr6, a6, sizeof(a6))) {
                snprintf(cidr, sizeof(cidr), "%s/%u", a6, c->prefix6);
                if (run_ip6(0, cidr, c->iface) < 0) { fprintf(stderr, "%s: IPv6 address setup failed (ip command unavailable or rejected it)\n", c->iface); rc = -1; }
                else printf("%s: IPv6 %s\n", c->iface, cidr);
            } else rc = -1;
        }
        if (c->has_gw6) {
            char gw6[INET6_ADDRSTRLEN];
            if (!inet_ntop(AF_INET6, &c->gw6, gw6, sizeof(gw6)) || run_ip6(1, gw6, c->iface) < 0) { fprintf(stderr, "%s: IPv6 default route setup failed\n", c->iface); rc = -1; }
        }
        if ((c->n_dns || c->n_dns6) && write_resolv(c) < 0) rc = -1;
        if (c->has_addr) { char a[INET_ADDRSTRLEN]; printf("%s: up %s/%d\n", c->iface, inet_ntop(AF_INET, &c->addr, a, sizeof(a)), __builtin_popcount(ntohl(c->mask.s_addr))); }
    }
    close(s);
    return rc ? 1 : 0;
}

static int cmd_status(void)
{
    struct ifaddrs *ifa, *p;
    if (getifaddrs(&ifa) < 0) { perror("getifaddrs"); return 1; }
    for (p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
        char a[INET_ADDRSTRLEN];
        struct sockaddr_in sin;
        memcpy(&sin, p->ifa_addr, sizeof(sin));
        printf("%s: %s %s %s\n", p->ifa_name, (p->ifa_flags & IFF_UP) ? "up" : "down",
               inet_ntop(AF_INET, &sin.sin_addr, a, sizeof(a)),
               (p->ifa_flags & IFF_LOOPBACK) ? "loopback" : "");
    }
    freeifaddrs(ifa);
    return 0;
}

int main(int argc, char **argv)
{
    const char *dir = "/etc/aether/network";
    const char *slash = strrchr(argv[0], '/');

    /* Installed as /bin/aether-net-up: the service entry point (no arguments). */
    if (argc == 1 && !strcmp(slash ? slash + 1 : argv[0], "aether-net-up"))
        return cmd_up(dir, 0);

    if (argc >= 2 && !strcmp(argv[1], "status") && argc == 2) return cmd_status();
    if (argc >= 2 && argc <= 3 && (!strcmp(argv[1], "up") || !strcmp(argv[1], "check")))
        return cmd_up(argc == 3 ? argv[2] : dir, !strcmp(argv[1], "check"));
    fprintf(stderr, "Usage: aether-net up|check [DIR] | status\n");
    return 2;
}
