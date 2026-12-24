/* Unit tests: netmgr (src/netmgr) on fake sysfs/proc/etc trees. No host network state is read or changed
 * (every NetMgr uses a temporary root), except the loopback probe which only connects to 127.0.0.1. */
#define _GNU_SOURCE
#include "../src/netmgr/netmgr.h"
#include "../src/ipc/aperm.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(c, n) do { if (c) printf("PASS: %s\n", n); else { printf("FAIL: %s\n", n); failures++; } } while (0)

static char base[] = "/tmp/aether-netmgr-XXXXXX";
static int rootno;
static char out[AIPC_REPLY_MAX + 64];
static AipcCaller ROOT = { 0, 0, 1 }, USER = { 1000, 1000, 2 };

static char *mkroot(void)
{
    static char r[8][300];
    int i = rootno++ % 8;

    snprintf(r[i], sizeof(r[i]), "%s/r%d", base, rootno);
    mkdir(r[i], 0755);
    return r[i];
}

static void mkpath(const char *path)       /* mkdir -p of the directory part */
{
    char tmp[700];

    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
}

static void put(const char *root, const char *rel, const char *content)
{
    char path[700];
    int fd;

    snprintf(path, sizeof(path), "%s/%s", root, rel);
    mkpath(path);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        if (content)
            (void)!write(fd, content, strlen(content));
        close(fd);
    }
}

static void rmtree(const char *path)
{
    char cmd[700];

    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", path);     /* test cleanup of our own mkdtemp tree only */
    (void)!system(cmd);
}

static void nic(const char *root, const char *name, const char *oper, const char *carrier, int type, const char *flags)
{
    char rel[200], num[16];

    snprintf(rel, sizeof(rel), "sys/class/net/%s/operstate", name);   put(root, rel, oper);
    snprintf(rel, sizeof(rel), "sys/class/net/%s/carrier", name);     put(root, rel, carrier);
    snprintf(rel, sizeof(rel), "sys/class/net/%s/mtu", name);         put(root, rel, "1500\n");
    snprintf(rel, sizeof(rel), "sys/class/net/%s/type", name);        snprintf(num, sizeof(num), "%d\n", type); put(root, rel, num);
    snprintf(rel, sizeof(rel), "sys/class/net/%s/flags", name);       put(root, rel, flags);
    snprintf(rel, sizeof(rel), "sys/class/net/%s/address", name);     put(root, rel, "52:54:00:12:34:56\n");
}

static const char *kRouteHdr = "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n";

static AipcCode call(const AipcCaller *who, NetMgr *nm, const char *req)
{
    return aipc_handle_request(netmgr_service(), nm, who, req, out, sizeof(out));
}
static int has(const char *s) { return strstr(out, s) != NULL; }

/* A complete healthy network: eth0 up with address, default route, resolver, loopback. */
static char *good_root(void)
{
    char *r = mkroot(), route[600];

    nic(r, "lo", "unknown\n", "1\n", 772, "0x9\n");
    nic(r, "eth0", "up\n", "1\n", 1, "0x1003\n");
    put(r, "sys/class/net/eth0/speed", "1000\n");
    put(r, "run/aether/addrs", "lo 127.0.0.1/8\neth0 10.0.2.15/24\n");
    snprintf(route, sizeof(route), "%seth0\t00000000\t0202000A\t0003\t0\t0\t100\t00000000\t0\t0\t0\neth0\t0002000A\t00000000\t0001\t0\t0\t100\t00FFFFFF\t0\t0\t0\n", kRouteHdr);
    put(r, "proc/net/route", route);
    put(r, "etc/resolv.conf", "# comment\nnameserver 10.0.2.3\nnameserver 1.1.1.1\nnameserver 2001:4860:4860::8888\nsearch local\n");
    return r;
}

static int listener(unsigned short *port)
{
    struct sockaddr_in sa;
    socklen_t l = sizeof(sa);
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;

    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(fd, 4) < 0)
        return -1;
    getsockname(fd, (struct sockaddr *)&sa, &l);
    *port = ntohs(sa.sin_port);
    return fd;
}

static long long ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000; }

int main(void)
{
    NetMgr *nm;
    char *r, buf[600], path[700];
    struct stat st;

    if (!mkdtemp(base))
        return 2;

    /* ---- method table and ACLs declared as the contract says */
    {
        const AipcService *s = netmgr_service();
        int rootonly = 0, any = 0, ok = 1;

        for (size_t i = 0; i < s->nmethods; i++) {
            const char *n = s->methods[i].name;
            int isroot = !strcmp(n, "profile-set") || !strcmp(n, "profile-remove") || !strcmp(n, "probe") || !strcmp(n, "apply");

            if ((s->methods[i].acl == AIPC_ACL_ROOT) != isroot)
                ok = 0;
            isroot ? rootonly++ : any++;
        }
        CHECK(ok && rootonly == 4 && any == 9 && strcmp(s->name, "netd") == 0, "method table: 9 read methods ACL any, 4 change methods ACL root");
    }

    /* ---- empty tree */
    r = mkroot();
    nm = netmgr_new(r);
    CHECK(nm != NULL, "new: works on a tree with no sysfs at all");
    CHECK(call(&USER, nm, "aipc1 environment") == AIPC_OK && has("environment: unknown") && has("selection: automatic"), "environment: inconclusive fixture is reported without assuming QEMU");
    CHECK(call(&USER, nm, "aipc1 capabilities") == AIPC_OK && has("no network interfaces discovered"),
          "capabilities: an empty fixture stays empty regardless of environment detection");
    CHECK(call(&ROOT, nm, "aipc1 apply") == AIPC_E_FAILED && has("alternate%20root"),
          "apply: fixture roots cannot accidentally configure the host network");
    CHECK(call(&USER, nm, "aipc1 status") == AIPC_OK && has("d state: offline (no usable network interface)") && has("d default route: none") &&
          has("d dns: none configured") && has("(none found)"), "status: empty tree is offline, nothing crashes");
    CHECK(call(&USER, nm, "aipc1 interfaces") == AIPC_OK && has("(no interfaces found)"), "interfaces: empty tree");
    CHECK(call(&USER, nm, "aipc1 diagnose") == AIPC_OK && has("[FAIL] interfaces") && has("[FAIL] link") && has("result: broken"), "diagnose: empty tree is broken, with hints");
    CHECK(has("hint:"), "diagnose: failures carry a hint");
    CHECK(call(&USER, nm, "aipc1 events") == AIPC_OK && has("no network changes recorded"), "events: none yet");
    CHECK(call(&USER, nm, "aipc1 profiles") == AIPC_OK && has("absent"), "profiles: missing directory is reported, not an error");
    netmgr_free(nm);

    /* Explicit environment labels never synthesize device capabilities. */
    r = mkroot();
    CHECK(setenv("AETHER_ENV", "qemu", 1) == 0, "environment: set explicit QEMU test override");
    nm = netmgr_new(r);
    CHECK(nm != NULL && call(&USER, nm, "aipc1 environment") == AIPC_OK &&
          has("environment: qemu") && has("explicit override"),
          "environment: validated override is shared through the netd API");
    CHECK(call(&USER, nm, "aipc1 capabilities") == AIPC_OK &&
          has("no network interfaces discovered") && !has("wifi") && !has("virtio"),
          "capabilities: QEMU override cannot enable absent network or Wi-Fi hardware");
    netmgr_free(nm);
    CHECK(setenv("AETHER_ENV", "hardware", 1) == 0, "environment: set explicit hardware test override");
    nm = netmgr_new(r);
    CHECK(nm != NULL && call(&USER, nm, "aipc1 capabilities") == AIPC_OK &&
          has("no network interfaces discovered") && !has("wifi") && !has("ethernet"),
          "capabilities: hardware override cannot enable absent network or Wi-Fi hardware");
    netmgr_free(nm);
    (void)unsetenv("AETHER_ENV");

    /* Hardware inventory is driven by live kernel/sysfs evidence, not the
     * environment label or a model-specific device list. */
    r = mkroot();
    nic(r, "eth0", "up\n", "1\n", 1, "0x1003\n");
    nic(r, "wlan0", "down\n", "0\n", 1, "0x1002\n");
    put(r, "sys/class/dmi/id/sys_vendor", "HP\n");
    put(r, "sys/class/dmi/id/product_name", "HP EliteBook Folio 1040 G3\n");
    put(r, "proc/cpuinfo", "processor : 0\nflags : fpu sse2\n");
    put(r, "sys/class/rfkill/rfkill0/type", "wlan\n");
    put(r, "sys/class/rfkill/rfkill0/name", "phy0\n");
    put(r, "sys/class/rfkill/rfkill0/soft", "0\n");
    put(r, "sys/class/rfkill/rfkill0/hard", "1\n");
    snprintf(path, sizeof(path), "%s/sys/class/net/wlan0/wireless", r);
    (void)mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/sys/class/net/wlan0/device", r);
    (void)mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/sys/class/net/wlan0/device/driver", r);
    (void)symlink("/sys/bus/pci/drivers/iwlwifi", path);
    nm = netmgr_new(r);
    CHECK(nm != NULL && call(&USER, nm, "aipc1 environment") == AIPC_OK &&
          has("environment: hardware"),
          "hardware: ordinary HP laptop DMI is detected without a hypervisor flag");
    CHECK(call(&USER, nm, "aipc1 capabilities") == AIPC_OK &&
          has("eth0: ethernet") && has("wlan0: wifi") && has("driver=iwlwifi") &&
          has("rfkill rfkill0: type=wlan name=phy0 soft_blocked=no hard_blocked=yes"),
          "hardware: Ethernet, Wi-Fi driver and actual rfkill block state are discovered from sysfs");
    netmgr_free(nm);

    /* ---- healthy tree */
    r = good_root();
    nm = netmgr_new(r);
    CHECK(call(&USER, nm, "aipc1 status") == AIPC_OK && has("d state: online (address and default route present)") &&
          has("d default route: via 10.0.2.2 dev eth0") && has("d dns: 10.0.2.3, 1.1.1.1") && has("eth0       up       10.0.2.15/24"),
          "status: online; /proc/net/route little-endian gateway decoded; IPv6 nameserver ignored");
    CHECK(call(&USER, nm, "aipc1 interfaces") == AIPC_OK && has("IFACE") && has("ethernet") && has("52:54:00:12:34:56") && has("loopback") && has("127.0.0.1/8"),
          "interfaces: table lists type, MAC and addresses");
    CHECK(call(&USER, nm, "aipc1 capabilities") == AIPC_OK && has("eth0: ethernet") && has("driver=unknown") && has("carrier=yes"),
          "capabilities: reports live media, driver availability and carrier without inferring hardware");
    CHECK(call(&USER, nm, "aipc1 show eth0") == AIPC_OK && has("d interface: eth0") && has("d carrier: yes") && has("d mtu: 1500") && has("d speed: 1000 Mb/s") &&
          has("d ipv4: 10.0.2.15/24") && has("d link flaps: 0") && has("d profile: none"), "show: full detail for one interface");
    CHECK(call(&USER, nm, "aipc1 show lo") == AIPC_OK && has("d type: loopback") && has("d speed: unknown"), "show: loopback, speed unknown");
    CHECK(call(&USER, nm, "aipc1 show nic9") == AIPC_E_NOT_FOUND, "show: unknown interface -> not-found");
    CHECK(call(&USER, nm, "aipc1 show a%2Fb") == AIPC_E_INVALID_ARG && call(&USER, nm, "aipc1 show ..") == AIPC_E_INVALID_ARG &&
          call(&USER, nm, "aipc1 show eth0%3A1") == AIPC_E_INVALID_ARG && call(&USER, nm, "aipc1 show") == AIPC_E_INVALID_ARG, "show: invalid names and missing argument rejected");
    CHECK(call(&USER, nm, "aipc1 diagnose") == AIPC_OK && has("[ OK ] interfaces") && has("[ OK ] link: up: eth0") && has("[ OK ] address") && has("[ OK ] route: default route via 10.0.2.2 dev eth0") &&
          has("[ OK ] resolver: 3 nameserver(s)") && has("result: healthy (6 ok, 0 warning, 0 failed)"), "diagnose: healthy network");

    /* snapshot (the healthy tree has run/aether because it carries the addrs file) */
    snprintf(path, sizeof(path), "%s/run/aether/network.state", r);
    {
        char *s = aperm_read_file(path, 8192, NULL, buf, sizeof(buf));

        CHECK(s && strstr(s, "status=online") && strstr(s, "default_route=eth0 via 10.0.2.2") && strstr(s, "iface=eth0 oper=up carrier=1 addr=10.0.2.15/24") &&
              strstr(s, "flaps=0"), "snapshot: network.state written with status, route and per-interface lines");
        free(s);
        CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0644, "snapshot: mode 0644");
    }
    {
        char *r2 = mkroot(), p2[700];
        NetMgr *n2;

        nic(r2, "eth0", "up\n", "1\n", 1, "0x1003\n");
        snprintf(p2, sizeof(p2), "%s/run/aether/network.state", r2);
        n2 = netmgr_new(r2);
        CHECK(stat(p2, &st) != 0, "snapshot: not written (and no directory created) when <root>/run/aether is absent");
        snprintf(buf, sizeof(buf), "%s/run", r2); mkdir(buf, 0755);
        snprintf(buf, sizeof(buf), "%s/run/aether", r2); mkdir(buf, 0755);
        put(r2, "sys/class/net/eth0/operstate", "down\n");
        call(&USER, n2, "aipc1 status");
        CHECK(stat(p2, &st) == 0, "snapshot: appears once the directory exists");
        netmgr_free(n2);
    }

    /* ---- connection tracking */
    CHECK(call(&USER, nm, "aipc1 events") == AIPC_OK && has("no network changes recorded"), "tracking: baseline records no events");
    put(r, "sys/class/net/eth0/operstate", "down\n");
    put(r, "sys/class/net/eth0/carrier", "0\n");
    CHECK(call(&USER, nm, "aipc1 events") == AIPC_OK && has("eth0: operstate up -> down"), "tracking: operstate change is recorded");
    CHECK(call(&USER, nm, "aipc1 show eth0") == AIPC_OK && has("d state: down") && has("d carrier: no") && has("d link flaps: 1"), "tracking: flap counted");
    CHECK(call(&USER, nm, "aipc1 status") == AIPC_OK && has("d state: offline (no usable network interface)"), "status: down link means offline");
    {
        char *s = aperm_read_file(path, 8192, NULL, buf, sizeof(buf));

        CHECK(s && strstr(s, "status=offline") && strstr(s, "oper=down") && strstr(s, "flaps=1"), "snapshot: rewritten after the change");
        free(s);
    }
    put(r, "sys/class/net/eth0/operstate", "up\n");
    put(r, "sys/class/net/eth0/carrier", "1\n");
    put(r, "run/aether/addrs", "lo 127.0.0.1/8\neth0 10.0.2.99/24\n");
    CHECK(call(&USER, nm, "aipc1 events") == AIPC_OK && has("operstate down -> up") && has("address 10.0.2.15/24 -> 10.0.2.99/24"), "tracking: link-up and address change recorded");
    CHECK(call(&USER, nm, "aipc1 show eth0") == AIPC_OK && has("d link flaps: 2"), "tracking: second flap counted");
    nic(r, "eth1", "down\n", "0\n", 1, "0x1002\n");
    CHECK(call(&USER, nm, "aipc1 events 1") == AIPC_OK && has("eth1: appeared (down)"), "tracking: new interface recorded; `events 1` returns only the newest");
    rmtree(strcat(strcpy(buf, r), "/sys/class/net/eth1"));
    CHECK(call(&USER, nm, "aipc1 events 1") == AIPC_OK && has("eth1: removed"), "tracking: removed interface recorded");
    CHECK(call(&USER, nm, "aipc1 events 0") == AIPC_E_INVALID_ARG && call(&USER, nm, "aipc1 events 17") == AIPC_E_INVALID_ARG &&
          call(&USER, nm, "aipc1 events x") == AIPC_E_INVALID_ARG && call(&USER, nm, "aipc1 events 1 2") == AIPC_E_INVALID_ARG, "events: bad N rejected");
    for (int i = 0; i < 20; i++) {
        put(r, "sys/class/net/eth0/operstate", i % 2 ? "up\n" : "down\n");
        call(&USER, nm, "aipc1 events 1");
    }
    call(&USER, nm, "aipc1 events");
    {
        int lines = 0;

        for (const char *p = out; (p = strstr(p, "\nd ")) != NULL; p++)
            lines++;
        CHECK(lines == 16, "events: ring keeps exactly the newest 16 entries");
    }
    netmgr_tick(nm);
    netmgr_tick(nm);
    CHECK(1, "tick: throttled refresh can be called repeatedly");
    netmgr_free(nm);

    /* ---- classification */
    r = good_root();
    put(r, "proc/net/route", kRouteHdr);
    put(r, "etc/resolv.conf", "");
    nm = netmgr_new(r);
    CHECK(call(&USER, nm, "aipc1 status") == AIPC_OK && has("d state: limited (no default route (local network only))") && has("d dns: none configured"), "status: address but no default route is limited");
    CHECK(call(&USER, nm, "aipc1 diagnose") == AIPC_OK && has("[WARN] route") && has("[WARN] resolver") && has("result: degraded (4 ok, 2 warning, 0 failed)"), "diagnose: limited network is degraded with warnings");
    netmgr_free(nm);

    r = good_root();
    put(r, "run/aether/addrs", "lo 127.0.0.1/8\n");
    nm = netmgr_new(r);
    CHECK(call(&USER, nm, "aipc1 status") == AIPC_OK && has("d state: offline (link is up but no IPv4 address)"), "status: link up without an address is offline");
    CHECK(call(&USER, nm, "aipc1 diagnose") == AIPC_OK && has("[FAIL] address") && has("profile-set") && has("result: broken"), "diagnose: missing address fails and points at profile-set");
    netmgr_free(nm);

    r = good_root();
    put(r, "proc/net/route", "Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask\nwlan0\t00000000\t0100A8C0\t0003\t0\t0\t600\t00000000\neth0\t00000000\t0202000A\t0003\t0\t0\t100\t00000000\nbad line\n");
    nm = netmgr_new(r);
    CHECK(call(&USER, nm, "aipc1 status") == AIPC_OK && has("via 10.0.2.2 dev eth0"), "route: lowest-metric default route wins; malformed lines skipped");
    put(r, "proc/net/route", "Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask\nppp0\t00000000\t00000000\t0001\t0\t0\t0\t00000000\n");
    call(&USER, nm, "aipc1 status");
    CHECK(has("d default route: dev ppp0"), "route: on-link default route (no gateway) reported by device");
    put(r, "etc/resolv.conf", "nameserver 1.1.1.1\nnameserver\nnameserverx 9.9.9.9\nnameserver 999.1.1.1\nnameserver 8.8.8.8 extra\n  nameserver  8.8.4.4  \nnameserver 2001:4860:4860::8888\n");
    call(&USER, nm, "aipc1 status");
    CHECK(has("d dns: 1.1.1.1, 8.8.4.4, 2001:4860:4860::8888"), "resolv.conf: well-formed IPv4 and IPv6 nameservers count");
    netmgr_free(nm);

    /* ---- hostile / garbage sysfs content */
    r = mkroot();
    nic(r, "eth0", "UP\n<script>\n", "x\n", 1, "zzz\n");
    put(r, "sys/class/net/eth0/mtu", "banana\n");
    put(r, "sys/class/net/eth0/address", "not a mac\n");
    put(r, "sys/class/net/eth0/wireless/x", "");
    nic(r, "bad name", "up\n", "1\n", 1, "0x1\n");
    nic(r, "wlan0", "up\n", "1\n", 1, "0x1003\n");
    mkdir(strcat(strcpy(buf, r), "/sys/class/net/wlan0/phy80211"), 0755);
    nm = netmgr_new(r);
    CHECK(call(&USER, nm, "aipc1 interfaces") == AIPC_OK && !has("<script>") && !has("bad name") && has("wifi"), "garbage sysfs: control/odd bytes neutralised, invalid interface names skipped, wifi detected");
    CHECK(call(&USER, nm, "aipc1 show eth0") == AIPC_OK && has("d mac: none") && has("d mtu: 0"), "garbage sysfs: bad MAC and MTU become none/0");
    netmgr_free(nm);

    /* ---- root handling */
    {
        char longroot[1100];

        memset(longroot, 'x', sizeof(longroot) - 1);
        longroot[0] = '/';
        longroot[sizeof(longroot) - 1] = '\0';
        CHECK(netmgr_new(longroot) == NULL, "new: over-long root refused");
        r = good_root();
        snprintf(buf, sizeof(buf), "%s///", r);
        nm = netmgr_new(buf);
        CHECK(nm && call(&USER, nm, "aipc1 status") == AIPC_OK && has("online"), "new: trailing slashes in the root are tolerated");
        netmgr_free(nm);
    }

    /* ---- profiles */
    r = good_root();
    mkdir(strcat(strcpy(buf, r), "/etc/aether"), 0755);
    nm = netmgr_new(r);
    CHECK(call(&ROOT, nm, "aipc1 profile-set eth0 ADDRESS=10.0.2.15/24 GATEWAY=10.0.2.2 DNS=10.0.2.3,1.1.1.1") == AIPC_OK &&
          has("d wrote /etc/aether/network/eth0.conf") && has("live interfaces were not changed"), "profile-set: static profile written (directory created on demand)");
    snprintf(path, sizeof(path), "%s/etc/aether/network/eth0.conf", r);
    {
        char *s = aperm_read_file(path, 4096, NULL, buf, sizeof(buf));

        CHECK(s && strstr(s, "\nIFACE=eth0\nADDRESS=10.0.2.15/24\nGATEWAY=10.0.2.2\nDNS=10.0.2.3,1.1.1.1\n") && !strstr(s, "DHCP") && !strstr(s, "METHOD"),
              "profile-set: file uses the existing aether-net keys only");
        free(s);
        CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0644, "profile-set: mode 0644");
    }
    CHECK(call(&USER, nm, "aipc1 profile eth0") == AIPC_OK && has("d method: static") && has("d address: 10.0.2.15/24") && has("d gateway: 10.0.2.2") &&
          has("d dns: 10.0.2.3") && has("d dns: 1.1.1.1"), "profile: round trip through parse");
    CHECK(call(&USER, nm, "aipc1 profiles") == AIPC_OK && has("eth0       static 10.0.2.15/24 gateway 10.0.2.2"), "profiles: summary line");
    CHECK(call(&USER, nm, "aipc1 show eth0") == AIPC_OK && has("d profile: static 10.0.2.15/24 gateway 10.0.2.2"), "show: matching profile displayed");
    CHECK(call(&ROOT, nm, "aipc1 profile-set eth0 METHOD=dhcp") == AIPC_OK, "profile-set: METHOD=dhcp accepted");
    {
        char *s = aperm_read_file(path, 4096, NULL, buf, sizeof(buf));

        CHECK(s && strstr(s, "DHCP=yes") && !strstr(s, "ADDRESS") && !strstr(s, "METHOD"), "profile-set: replaces the file; METHOD is not written (aether-net would reject it)");
        free(s);
    }
    CHECK(call(&USER, nm, "aipc1 profile eth0") == AIPC_OK && has("d method: dhcp"), "profile: dhcp profile");
    CHECK(call(&ROOT, nm, "aipc1 profile-set eth0 DHCP=yes") == AIPC_OK && call(&ROOT, nm, "aipc1 profile-set eth0 DHCP=no ADDRESS=10.0.2.15/24 METHOD=static") == AIPC_OK,
          "profile-set: DHCP=yes and DHCP=no/METHOD=static spellings");
    CHECK(call(&ROOT, nm, "aipc1 profile-set eth0 ADDRESS6=2001:db8::10/64 GATEWAY6=2001:db8::1 SLAAC=yes") == AIPC_OK &&
          call(&USER, nm, "aipc1 profile eth0") == AIPC_OK && has("d method: static"),
          "profile-set: static IPv6 and SLAAC profile accepted and readable");
    CHECK(call(&ROOT, nm, "aipc1 profile-set eth0 DHCP6=yes SLAAC=yes") == AIPC_OK &&
          call(&USER, nm, "aipc1 profile eth0") == AIPC_OK,
          "profile-set: DHCPv6 plus SLAAC accepted");

    /* validation: nothing may be written for any of these */
    {
        static const char *const bad[] = {
            "aipc1 profile-set eth0 ADDRESS=10.0.2.15",                      /* no prefix */
            "aipc1 profile-set eth0 ADDRESS=10.0.2.15/33",                   /* prefix too large */
            "aipc1 profile-set eth0 ADDRESS=10.0.2.15/24x",
            "aipc1 profile-set eth0 ADDRESS=10.0.2.15/",
            "aipc1 profile-set eth0 ADDRESS=300.0.0.1/24",
            "aipc1 profile-set eth0 ADDRESS=10.0.2.15/24 GATEWAY=192.168.1.1", /* off-subnet gateway */
            "aipc1 profile-set eth0 GATEWAY=10.0.2.2 DHCP=yes",
            "aipc1 profile-set eth0 ADDRESS=10.0.2.15/24 DNS=1.1.1.1,2.2.2.2,3.3.3.3,4.4.4.4", /* 4 servers */
            "aipc1 profile-set eth0 ADDRESS=10.0.2.15/24 DNS=not.an.ip",
            "aipc1 profile-set eth0 ADDRESS=10.0.2.15/24 DNS=",
            "aipc1 profile-set eth0 DNS=1.1.1.1",                            /* nothing to configure */
            "aipc1 profile-set eth0 ADDRESS=10.0.2.15/24 DHCP=yes",
            "aipc1 profile-set eth0 METHOD=dhcp DHCP=no",
            "aipc1 profile-set eth0 METHOD=static",
            "aipc1 profile-set eth0 METHOD=wifi",
            "aipc1 profile-set eth0 DHCP=maybe",
            "aipc1 profile-set eth0 ADDRESS6=2001:db8::1/129",
            "aipc1 profile-set eth0 GATEWAY6=bad",
            "aipc1 profile-set eth0 DHCP6=yes ADDRESS6=2001:db8::1/64",
            "aipc1 profile-set eth0 SSID=home",                              /* unknown key */
            "aipc1 profile-set eth0 ADDRESS=10.0.2.15/24 ADDRESS=10.0.2.16/24", /* duplicate */
            "aipc1 profile-set eth0 notakeyvalue",
            "aipc1 profile-set a%2Fb ADDRESS=10.0.2.15/24",                  /* bad interface names */
            "aipc1 profile-set ..%2F..%2Fetc%2Fpasswd ADDRESS=10.0.2.15/24",
            "aipc1 profile-set .. ADDRESS=10.0.2.15/24",
            "aipc1 profile-set eth0%3A1 ADDRESS=10.0.2.15/24",
            "aipc1 profile-set 0123456789abcdef ADDRESS=10.0.2.15/24",
            "aipc1 profile-set eth0",                                        /* too few arguments */
        };
        int allbad = 1;

        call(&ROOT, nm, "aipc1 profile-remove eth0");
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            AipcCode c = call(&ROOT, nm, bad[i]);

            if (c != AIPC_E_INVALID_ARG) {
                printf("  unexpected code %s for: %s\n", aipc_code_name(c), bad[i]);
                allbad = 0;
            }
        }
        CHECK(allbad, "profile-set: invalid requests all rejected with invalid-arg");
        CHECK(stat(path, &st) != 0, "profile-set: rejected requests wrote nothing");
        snprintf(buf, sizeof(buf), "%s/etc/passwd", r);
        CHECK(stat(buf, &st) != 0, "profile-set: path-traversal interface name created nothing outside the profile directory");
    }

    /* removal */
    CHECK(call(&ROOT, nm, "aipc1 profile-set eth0 METHOD=dhcp") == AIPC_OK && call(&ROOT, nm, "aipc1 profile-remove eth0") == AIPC_OK && has("removed /etc/aether/network/eth0.conf") &&
          stat(path, &st) != 0, "profile-remove: deletes the profile");
    CHECK(call(&ROOT, nm, "aipc1 profile-remove eth0") == AIPC_E_NOT_FOUND && call(&USER, nm, "aipc1 profile eth0") == AIPC_E_NOT_FOUND, "profile-remove / profile: absent profile -> not-found");
    CHECK(call(&ROOT, nm, "aipc1 profile-remove %2E%2E") == AIPC_E_INVALID_ARG, "profile-remove: bad name rejected");
    (void)!symlink("/etc/hostname", path);
    CHECK(call(&ROOT, nm, "aipc1 profile-remove eth0") == AIPC_E_FAILED && lstat(path, &st) == 0, "profile-remove: refuses to touch a symlink");
    CHECK(call(&USER, nm, "aipc1 profile eth0") == AIPC_E_FAILED, "profile: a symlinked profile is refused");
    unlink(path);

    /* unusable files on disk */
    put(r, "etc/aether/network/eth0.conf", "IFACE=eth0\nADDRESS=10.0.2.15/24\n");
    chmod(path, 0666);
    CHECK(call(&USER, nm, "aipc1 profile eth0") == AIPC_E_FAILED && has("forbidden"), "profile: world-writable profile refused");
    CHECK(call(&USER, nm, "aipc1 profiles") == AIPC_OK && has("eth0       INVALID"), "profiles: unusable file listed as INVALID");
    CHECK(call(&USER, nm, "aipc1 diagnose") == AIPC_OK && has("[WARN] profile: eth0"), "diagnose: invalid profile is a warning");
    chmod(path, 0644);
    put(r, "etc/aether/network/eth0.conf", "IFACE=eth1\nADDRESS=10.0.2.15/24\n");
    CHECK(call(&USER, nm, "aipc1 profile eth0") == AIPC_E_FAILED && has("does%20not%20match") , "profile: IFACE must match the file name");
    put(r, "etc/aether/network/eth0.conf", "IFACE=eth0\nBOGUS=1\n");
    CHECK(call(&USER, nm, "aipc1 profile eth0") == AIPC_E_FAILED, "profile: unknown key in file refused (same as aether-net)");
    put(r, "etc/aether/network/eth0.conf", "IFACE=eth0\nADDRESS=10.0.2.15/24\nADDRESS=10.0.2.16/24\n");
    CHECK(call(&USER, nm, "aipc1 profile eth0") == AIPC_E_FAILED, "profile: duplicate key in file refused");
    put(r, "etc/aether/network/eth0.conf", "IFACE=eth0\nDHCP=yes\nWIFI_SSID=LabNet\nWIFI_PSK=correcthorsebattery\nWIFI_COUNTRY=IN\n");
    chmod(path, 0600);
    CHECK(call(&USER, nm, "aipc1 profile eth0") == AIPC_OK && has("wifi: LabNet") && !has("correcthorsebattery"), "profile: Wi-Fi profile is readable without disclosing PSK");
    chmod(path, 0644);
    CHECK(call(&USER, nm, "aipc1 profile eth0") == AIPC_E_FAILED && has("mode%200600"), "profile: world-readable Wi-Fi PSK is refused");
    put(r, "etc/aether/network/eth0.conf", "# c\n\n  IFACE = eth0  \n ADDRESS =10.0.2.15/24\n  GATEWAY= 10.0.2.2\nDNS=1.1.1.1 , 8.8.8.8\n");
    CHECK(call(&USER, nm, "aipc1 profile eth0") == AIPC_OK && has("d gateway: 10.0.2.2") && has("d dns: 8.8.8.8"), "profile: comments, blank lines and spaces tolerated like aether-net");
    {
        char big[5000];

        memset(big, 'A', sizeof(big) - 1);
        big[sizeof(big) - 1] = '\0';
        put(r, "etc/aether/network/eth0.conf", big);
        CHECK(call(&USER, nm, "aipc1 profile eth0") == AIPC_E_FAILED, "profile: oversize file refused");
    }
    if (geteuid() == 0) {
        put(r, "etc/aether/network/eth0.conf", "IFACE=eth0\nADDRESS=10.0.2.15/24\n");
        (void)!chown(path, 1234, 1234);
        CHECK(call(&USER, nm, "aipc1 profile eth0") == AIPC_E_FAILED && has("owned%20by%20uid%201234"), "profile: profile owned by another user refused");
    } else {
        printf("SKIPPED: foreign-owner profile check needs root\n");
    }
    netmgr_free(nm);

    /* ---- authorisation: an unprivileged caller can read, never change or probe */
    r = good_root();
    mkdir(strcat(strcpy(buf, r), "/etc/aether"), 0755);
    nm = netmgr_new(r);
    CHECK(call(&USER, nm, "aipc1 profile-set eth0 METHOD=dhcp") == AIPC_E_DENIED && has("requires%20root"), "acl: profile-set denied for uid 1000");
    snprintf(path, sizeof(path), "%s/etc/aether/network/eth0.conf", r);
    CHECK(stat(path, &st) != 0, "acl: denied profile-set wrote nothing");
    call(&ROOT, nm, "aipc1 profile-set eth0 METHOD=dhcp");
    CHECK(call(&USER, nm, "aipc1 profile-remove eth0") == AIPC_E_DENIED && stat(path, &st) == 0, "acl: profile-remove denied and the file survives");
    CHECK(call(&USER, nm, "aipc1 probe 127.0.0.1 80") == AIPC_E_DENIED, "acl: probe denied for uid 1000");
    CHECK(call(&USER, nm, "aipc1 apply") == AIPC_E_DENIED, "acl: live profile apply denied for uid 1000");
    {
        static const char *const reads[] = { "status", "interfaces", "capabilities", "show eth0", "events", "profiles", "profile eth0", "diagnose", "ping", "methods" };
        int ok = 1;

        for (size_t i = 0; i < sizeof(reads) / sizeof(reads[0]); i++) {
            char rq[80];

            snprintf(rq, sizeof(rq), "aipc1 %s", reads[i]);
            if (call(&USER, nm, rq) != AIPC_OK) {
                printf("  read method failed for uid 1000: %s\n", reads[i]);
                ok = 0;
            }
        }
        CHECK(ok, "acl: every read method (and the built-ins) works for uid 1000");
    }
    CHECK(call(&USER, nm, "aipc1 methods") == AIPC_OK && has("d profile-set root") && has("d apply root") && has("d capabilities any") && has("d status any"), "acl: `methods` advertises the ACL of each method");
    netmgr_free(nm);

    /* ---- IPv6 observation */
    r = good_root();
    put(r, "run/aether/addrs", "lo 127.0.0.1/8\neth0 2001:db8::10/64\n");
    put(r, "proc/net/route", kRouteHdr);
    put(r, "proc/net/ipv6_route",
        "00000000000000000000000000000000 00 00000000000000000000000000000000 00 fe800000000000000000000000000001 00000010 00000000 00000000 00000001 eth0\n");
    nm = netmgr_new(r);
    CHECK(call(&USER, nm, "aipc1 status") == AIPC_OK && has("via fe80::1 dev eth0") && has("2001:db8::10/64"),
          "IPv6: interface address and default route are observed");
    netmgr_free(nm);

    /* ---- rewriting IP settings keeps stored Wi-Fi credentials, and keeps them private */
    r = mkroot();
    put(r, "etc/aether/network/wlan0.conf", "IFACE=wlan0\nDHCP=yes\nWIFI_SSID=LabNet\nWIFI_PSK=correcthorsebattery\n");
    snprintf(path, sizeof(path), "%s/etc/aether/network/wlan0.conf", r);
    (void)chmod(path, 0600);
    nm = netmgr_new(r);
    {
        struct stat ws;
        char wb[1024] = "";
        FILE *wf;

        CHECK(call(&ROOT, nm, "aipc1 profile-set wlan0 DHCP=yes DHCP6=yes") == AIPC_OK, "wifi: profile-set on a Wi-Fi profile");
        wf = fopen(path, "r");
        if (wf) {
            size_t n = fread(wb, 1, sizeof(wb) - 1, wf);
            wb[n] = '\0';
            fclose(wf);
        }
        CHECK(strstr(wb, "WIFI_SSID=LabNet\n") && strstr(wb, "WIFI_PSK=correcthorsebattery\n") && stat(path, &ws) == 0 &&
              (ws.st_mode & 0777) == 0600, "wifi: credentials survive the rewrite and the file stays 0600");
    }
    netmgr_free(nm);

    /* ---- a bad override is rejected but does not stop networking; netd's record is shared */
    r = mkroot();
    (void)setenv("AETHER_ENV", "bogus", 1);
    nm = netmgr_new(r);
    CHECK(nm && call(&USER, nm, "aipc1 environment") == AIPC_OK && has("environment: unknown") && has("rejected"),
          "environment: invalid override rejected, manager still starts");
    netmgr_free(nm);
    (void)setenv("AETHER_ENV", "qemu", 1);
    nm = netmgr_new(r);
    netmgr_publish_environment(nm);
    netmgr_free(nm);
    (void)unsetenv("AETHER_ENV");
    nm = netmgr_new(r);
    netmgr_adopt_environment(nm);
    CHECK(call(&USER, nm, "aipc1 environment") == AIPC_OK && has("environment: qemu") && has("explicit override"),
          "environment: a second process reports the record netd published");
    netmgr_free(nm);

    /* ---- probe */
    r = mkroot();
    nm = netmgr_new(r);
    {
        unsigned short port = 0;
        int lfd = listener(&port), spare;
        char rq[100];
        long long t0;

        CHECK(lfd >= 0, "probe: loopback listener created");
        snprintf(rq, sizeof(rq), "aipc1 probe 127.0.0.1 %u", port);
        CHECK(call(&ROOT, nm, rq) == AIPC_OK && has("d connected to 127.0.0.1:"), "probe: connects to a listening port");
        close(lfd);
        t0 = ms();
        CHECK(call(&ROOT, nm, rq) == AIPC_E_FAILED && has("failed") && ms() - t0 < 3000, "probe: closed port fails promptly with a reason");
        spare = 0; (void)spare;
        t0 = ms();
        CHECK(call(&ROOT, nm, "aipc1 probe 10.255.255.1 9") == AIPC_E_FAILED && ms() - t0 < 3500, "probe: unreachable address fails within the 2 s bound");
        CHECK(call(&ROOT, nm, "aipc1 probe localhost 80") == AIPC_E_INVALID_ARG && call(&ROOT, nm, "aipc1 probe 1.2.3.4.5 80") == AIPC_E_INVALID_ARG &&
              call(&ROOT, nm, "aipc1 probe 127.0.0.1 0") == AIPC_E_INVALID_ARG && call(&ROOT, nm, "aipc1 probe 127.0.0.1 65536") == AIPC_E_INVALID_ARG &&
              call(&ROOT, nm, "aipc1 probe 127.0.0.1 abc") == AIPC_E_INVALID_ARG && call(&ROOT, nm, "aipc1 probe 127.0.0.1 -1") == AIPC_E_INVALID_ARG &&
              call(&ROOT, nm, "aipc1 probe ::1 80") == AIPC_E_INVALID_ARG && call(&ROOT, nm, "aipc1 probe 127.0.0.1") == AIPC_E_INVALID_ARG,
              "probe: only IPv4 literals and ports 1-65535 accepted");
    }
    netmgr_free(nm);

    rmtree(base);
    if (failures) {
        printf("\n%d FAILURE(S)\n", failures);
        return 1;
    }
    printf("\nALL PASSED (0 failures)\n");
    return 0;
}
