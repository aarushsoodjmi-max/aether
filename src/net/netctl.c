/*
 * aether-netctl: privileged, argv-only network administration (docs/networking.md).
 * rfkill, the captive-portal check, RTC and one-shot time sync work with the Aether image as built.
 * wpa_cli, iw, wg-quick, openvpn, nft, openssl, ssh are NOT in that image: those subcommands run the tool
 * if it has been installed and say so if not. Configuration lives under /etc/aether; no shell is used.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <limits.h>
#include <signal.h>
#include <ctype.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/time.h>

static int valid_name(const char *s)
{
    size_t n = strlen(s);
    if (!n || n > 32 || s[0] == '.') return 0;
    for (; *s; s++) if (!isalnum((unsigned char)*s) && *s != '_' && *s != '-') return 0;
    return 1;
}

static int root_only(void)
{
    if (geteuid() == 0) return 0;
    fprintf(stderr, "aether-netctl: this operation requires root\n");
    return -1;
}

static int run(char *const av[])
{
    pid_t p = fork();
    int st = 0;
    if (p < 0) { perror("fork"); return 1; }
    if (!p) {
        static const char *const dirs[] = { "/usr/sbin", "/usr/bin", "/sbin", "/bin" };
        if (strchr(av[0], '/')) execv(av[0], av);
        else {
            char path[PATH_MAX];
            for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
                if (snprintf(path, sizeof(path), "%s/%s", dirs[i], av[0]) >= (int)sizeof(path)) continue;
                execv(path, av);
                if (errno != ENOENT && errno != ENOTDIR) break;
            }
        }
        if (errno == ENOENT)
            fprintf(stderr, "aether-netctl: %s is not installed on this system\n", av[0]);
        else
            fprintf(stderr, "aether-netctl: %s: %s\n", av[0], strerror(errno));
        _exit(127);
    }
    while (waitpid(p, &st, 0) < 0) if (errno != EINTR) { perror("waitpid"); return 1; }
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    if (WIFSIGNALED(st)) fprintf(stderr, "aether-netctl: %s terminated by signal %d\n", av[0], WTERMSIG(st));
    return 1;
}

static int path_for(char *out, size_t n, const char *dir, const char *name, const char *suffix)
{
    int k;
    if (!valid_name(name)) return -1;
    k = snprintf(out, n, "%s/%s%s", dir, name, suffix);
    return k > 0 && (size_t)k < n ? 0 : -1;
}

static int secure_config(const char *path, mode_t forbidden)
{
    struct stat sb;
    if (lstat(path, &sb) < 0 || !S_ISREG(sb.st_mode) || sb.st_uid != 0 || (sb.st_mode & forbidden) != 0) {
        fprintf(stderr, "aether-netctl: config must be a root-owned regular file with restricted permissions: %s\n", path);
        return -1;
    }
    return 0;
}

static int stop_pidfile(const char *path, const char *expected)
{
    FILE *f;
    struct stat sb;
    long pid;
    char line[64], proc[64], cmd[512];
    if (lstat(path, &sb) < 0 || !S_ISREG(sb.st_mode) || sb.st_uid != 0 || (sb.st_mode & 022) != 0) {
        fprintf(stderr, "aether-netctl: safe pid file not found: %s\n", path);
        return 1;
    }
    f = fopen(path, "r");
    if (!f) return 1;
    if (!fgets(line, sizeof(line), f)) { fclose(f); return 1; }
    fclose(f);
    char *end = NULL;
    errno = 0;
    pid = strtol(line, &end, 10);
    if (errno || end == line || (*end && *end != '\n') || pid <= 1 || pid > INT_MAX) return 1;
    snprintf(proc, sizeof(proc), "/proc/%ld/cmdline", pid);
    f = fopen(proc, "r");
    if (!f) return 1;
    size_t n = fread(cmd, 1, sizeof(cmd)-1, f);
    fclose(f);
    cmd[n] = '\0';
    if (!strstr(cmd, expected)) {
        fprintf(stderr, "aether-netctl: pid %ld does not match expected process %s\n", pid, expected);
        return 1;
    }
    if (kill((pid_t)pid, SIGTERM) < 0 && errno != ESRCH) { perror("kill"); return 1; }
    unlink(path);
    return 0;
}

static int ensure_run_dir(void)
{
    struct stat sb;
    if (lstat("/run/aether", &sb) == 0)
        return S_ISDIR(sb.st_mode) && sb.st_uid == 0 && (sb.st_mode & 022) == 0 ? 0 : -1;
    if (errno != ENOENT || mkdir("/run/aether", 0755) < 0) return -1;
    return 0;
}

/* linux/rfkill.h ABI: one event with op CHANGE_ALL (3) and type WLAN (1). */
static int rfkill_wifi(int block)
{
    unsigned char ev[8] = { 0, 0, 0, 0, 1, 3, 0, 0 };
    int fd;

    ev[6] = (unsigned char)(block != 0);
    fd = open("/dev/rfkill", O_WRONLY | O_CLOEXEC);
    if (fd < 0 || write(fd, ev, sizeof(ev)) != (ssize_t)sizeof(ev)) {
        fprintf(stderr, "aether-netctl: /dev/rfkill: %s\n", strerror(errno));
        if (fd >= 0) close(fd);
        return 1;
    }
    close(fd);
    return 0;
}

static int wifi(int argc, char **argv)
{
    char cfg[PATH_MAX], pidfile[PATH_MAX];
    char *av[10];

    if (argc == 1 && (!strcmp(argv[0], "block") || !strcmp(argv[0], "unblock")))
        return root_only() ? 1 : rfkill_wifi(!strcmp(argv[0], "block"));
    if (argc == 2 && !strcmp(argv[0], "scan")) {
        if (!valid_name(argv[1])) return 2;
        if (root_only()) return 1;
        av[0]="iw"; av[1]="dev"; av[2]=argv[1]; av[3]="scan"; av[4]=NULL;
        return run(av);
    }
    /* Hand-written wpa_supplicant profiles (WPA3-only, 802.1X, several networks, roaming). */
    if (argc == 3 && !strcmp(argv[0], "connect")) {
        if (!valid_name(argv[1]) || path_for(cfg, sizeof(cfg), "/etc/aether/wifi", argv[2], ".conf") ||
            path_for(pidfile, sizeof(pidfile), "/run/aether/wpa-", argv[1], ".pid")) return 2;
        if (root_only() || secure_config(cfg, 077) < 0 || ensure_run_dir() < 0) return 1;
        av[0]="wpa_supplicant"; av[1]="-B"; av[2]="-i"; av[3]=argv[1];
        av[4]="-c"; av[5]=cfg; av[6]="-P"; av[7]=pidfile; av[8]=NULL;
        return run(av);
    }
    if (argc == 2 && !strcmp(argv[0], "disconnect")) {
        if (!valid_name(argv[1]) || path_for(pidfile, sizeof(pidfile), "/run/aether/wpa-", argv[1], ".pid")) return 2;
        if (root_only()) return 1;
        return stop_pidfile(pidfile, "wpa_supplicant");
    }
    fprintf(stderr, "usage: aether-netctl wifi scan IFACE | connect IFACE PROFILE | disconnect IFACE | block | unblock\n");
    return 2;
}

static int named_service(const char *op, const char *action, const char *name)
{
    char cfg[PATH_MAX], pidfile[PATH_MAX];
    char *av[8];
    if (root_only()) return 1;
    if (!strcmp(op,"wireguard")) {
        if (strcmp(action,"up") && strcmp(action,"down")) return 2;
        if (path_for(cfg,sizeof(cfg),"/etc/aether/wireguard",name,".conf")) return 2;
        if (secure_config(cfg, 077) < 0) return 1;
        av[0]="wg-quick"; av[1]=(char *)action; av[2]=cfg; av[3]=NULL;
        return run(av);
    }
    if (!strcmp(op,"openvpn")) {
        if (strcmp(action,"start") && strcmp(action,"stop")) return 2;
        if (path_for(cfg,sizeof(cfg),"/etc/aether/openvpn",name,".conf")) return 2;
        if (secure_config(cfg, 077) < 0) return 1;
        if (ensure_run_dir() < 0) return 1;
        if (path_for(pidfile,sizeof(pidfile),"/run/aether/openvpn-",name,".pid")) return 2;
        if (!strcmp(action,"stop")) return stop_pidfile(pidfile, "openvpn");
        av[0]="openvpn"; av[1]="--config"; av[2]=cfg; av[3]="--daemon";
        av[4]="--writepid"; av[5]=pidfile; av[6]=NULL;
        return run(av);
    }
    return 2;
}

static int firewall_apply(void)
{
    char *av[4];

    if (root_only() || secure_config("/etc/aether/firewall.nft", 022) < 0) return 1;
    av[0]="nft"; av[1]="-f"; av[2]="/etc/aether/firewall.nft"; av[3]=NULL;
    return run(av);
}

/* One plain HTTP request; no redirect is followed. 0 = the expected 204, 1 = anything else. */
static int captive_probe(int argc, char **argv)
{
    const char *host = argc > 0 ? argv[0] : "connectivitycheck.gstatic.com";
    const char *port = argc > 1 ? argv[1] : "80";
    struct addrinfo hints, *res = NULL, *a;
    struct timeval tv = { 5, 0 };
    char req[400], buf[64];
    size_t got = 0;
    int fd = -1, code = 0, k;

    k = snprintf(req, sizeof(req), "GET /generate_204 HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n", host);
    if (k < 0 || (size_t)k >= sizeof(req) || strpbrk(host, "\r\n ")) return 2;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0) {
        puts("connectivity: offline (name lookup failed)");
        return 1;
    }
    for (a = res; a; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
        if (fd < 0) continue;
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));   /* also bounds connect on Linux */
        if (connect(fd, a->ai_addr, a->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0 || send(fd, req, (size_t)k, MSG_NOSIGNAL) != (ssize_t)k) {
        if (fd >= 0) close(fd);
        puts("connectivity: offline (cannot connect)");
        return 1;
    }
    while (got < sizeof(buf) - 1) {
        ssize_t n = recv(fd, buf + got, sizeof(buf) - 1 - got, 0);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    buf[got] = '\0';
    if (strncmp(buf, "HTTP/1.", 7) == 0 && got >= 12)
        code = atoi(buf + 9);
    if (code == 204) {
        puts("connectivity: internet reachable; no captive portal detected");
        return 0;
    }
    if (code)
        printf("connectivity: captive portal suspected (HTTP %d)\n", code);
    else
        puts("connectivity: inconclusive (no HTTP response)");
    return 1;
}

static int time_manage(int argc, char **argv)
{
    char *av[6];
    if (argc == 2 && !strcmp(argv[0],"rtc")) {
        if (root_only()) return 1;
        if (!strcmp(argv[1],"write")) {
            av[0]="hwclock"; av[1]="-w"; av[2]="-u"; av[3]=NULL;
        } else if (!strcmp(argv[1],"read")) {
            av[0]="hwclock"; av[1]="-s"; av[2]="-u"; av[3]=NULL;
        } else return 2;
        return run(av);
    }
    if (argc == 1 && !strcmp(argv[0],"sync")) {
        if (root_only()) return 1;
        av[0]="ntpd"; av[1]="-n"; av[2]="-q"; av[3]="-p"; av[4]="pool.ntp.org"; av[5]=NULL;
        return run(av);
    }
    if (argc == 3 && !strcmp(argv[0],"zone") && !strcmp(argv[1],"set")) {
        char src[PATH_MAX], resolved[PATH_MAX], tmp[PATH_MAX];
        const char *prefix="/usr/share/zoneinfo/";
        size_t plen=strlen(prefix);
        struct stat sb;
        if (root_only()) return 1;
        if (!*argv[2] || argv[2][0]=='/' || strstr(argv[2],"..")) return 2;
        for (const char *q=argv[2]; *q; q++)
            if (!(isalnum((unsigned char)*q) || *q=='/' || *q=='_' || *q=='-' || *q=='+')) return 2;
        if (snprintf(src,sizeof(src),"%s%s",prefix,argv[2]) >= (int)sizeof(src) ||
            !realpath(src,resolved) || strncmp(resolved,prefix,plen) || stat(resolved,&sb)<0 || !S_ISREG(sb.st_mode)) return 1;
        if (snprintf(tmp,sizeof(tmp),"/etc/localtime.aether.%ld",(long)getpid()) >= (int)sizeof(tmp)) return 1;
        unlink(tmp);
        if (symlink(resolved,tmp)<0 || rename(tmp,"/etc/localtime")<0) { unlink(tmp); return 1; }
        return 0;
    }
    fprintf(stderr,"usage: aether-netctl time zone set AREA/CITY | time rtc read|write | time sync\n");
    return 2;
}

static int cert_manage(int argc, char **argv)
{
    const char *dst = "/etc/aether/certs/ca-bundle.crt";
    struct stat sb, dsb;
    if (argc == 2 && !strcmp(argv[0],"install-ca")) {
        char tmp[PATH_MAX], buf[16384];
        int in = -1, out = -1, rc = 1;
        if (root_only()) return 1;
        if (argv[1][0] != '/' || lstat(argv[1], &sb) < 0 || !S_ISREG(sb.st_mode) || sb.st_size <= 0 || sb.st_size > 4*1024*1024) {
            fprintf(stderr,"aether-netctl: CA source must be an absolute path to a regular file (max 4 MiB)\n");
            return 2;
        }
        char *verify[] = { "openssl", "x509", "-in", argv[1], "-noout", NULL };
        if (run(verify) != 0) { fprintf(stderr,"aether-netctl: source is not a readable PEM X.509 certificate\n"); return 1; }
        if (lstat("/etc/aether/certs", &dsb) < 0) {
            if (errno != ENOENT || mkdir("/etc/aether/certs",0755) < 0) return 1;
        } else if (!S_ISDIR(dsb.st_mode) || dsb.st_uid != 0 || (dsb.st_mode & 022)) return 1;
        if (snprintf(tmp,sizeof(tmp),"%s.tmp.%ld",dst,(long)getpid()) >= (int)sizeof(tmp)) return 1;
        in = open(argv[1],O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
        if (in < 0 || fstat(in,&sb) < 0 || !S_ISREG(sb.st_mode) || sb.st_size <= 0 || sb.st_size > 4*1024*1024) goto done;
        out = open(tmp,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
        if (out < 0) goto done;
        for (;;) {
            ssize_t n = read(in,buf,sizeof(buf));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) goto done;
            if (!n) break;
            for (ssize_t off=0; off<n;) {
                ssize_t w=write(out,buf+off,(size_t)(n-off));
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) goto done;
                off += w;
            }
        }
        if (fsync(out) < 0 || fchown(out,0,0) < 0 || fchmod(out,0644) < 0) goto done;
        if (close(out) < 0) { out=-1; goto done; }
        out=-1;
        if (rename(tmp,dst) < 0) goto done;
        rc=0;
done:
        if (in>=0) close(in);
        if (out>=0) close(out);
        if (rc) { unlink(tmp); perror("aether-netctl: install CA"); }
        else puts("installed /etc/aether/certs/ca-bundle.crt");
        return rc;
    }
    if (argc == 1 && !strcmp(argv[0],"remove-ca")) {
        if (root_only()) return 1;
        if (lstat(dst,&sb) < 0) return errno==ENOENT ? 0 : 1;
        if (!S_ISREG(sb.st_mode) || sb.st_uid != 0 || (sb.st_mode & 022)) return 1;
        return unlink(dst)==0 ? 0 : 1;
    }
    if (argc == 1 && !strcmp(argv[0],"show-ca")) {
        char *av[]={"openssl","x509","-in",(char *)dst,"-noout","-subject","-issuer","-dates",NULL};
        if (lstat(dst,&sb) < 0 || !S_ISREG(sb.st_mode) || sb.st_uid != 0 || (sb.st_mode & 022)) return 1;
        return run(av);
    }
    fprintf(stderr,"usage: aether-netctl cert install-ca ABSOLUTE_PEM | remove-ca | show-ca\n");
    return 2;
}

static int ssh_client(int argc, char **argv)
{
    char *av[12];
    if (argc == 1 && !strcmp(argv[0],"keygen")) {
        av[0]="ssh-keygen"; av[1]="-t"; av[2]="ed25519"; av[3]="-a"; av[4]="64"; av[5]=NULL;
        return run(av);
    }
    if (argc == 2 && !strcmp(argv[0],"connect")) {
        const char *d=argv[1];
        if (!*d || *d=='-' || strlen(d)>255) return 2;
        for (const char *p=d; *p; p++)
            if (!(isalnum((unsigned char)*p) || *p=='.' || *p=='-' || *p=='_' || *p=='@' || *p==':' || *p=='[' || *p==']'))
                return 2;
        av[0]="ssh"; av[1]="-o"; av[2]="StrictHostKeyChecking=ask";
        av[3]="-o"; av[4]="PasswordAuthentication=no"; av[5]="-o"; av[6]="KbdInteractiveAuthentication=no";
        av[7]="-o"; av[8]="PreferredAuthentications=publickey"; av[9]="--"; av[10]=(char *)d; av[11]=NULL;
        return run(av);
    }
    fprintf(stderr,"usage: aether-netctl ssh keygen | ssh connect USER@HOST\n");
    return 2;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "wifi")) return wifi(argc - 2, argv + 2);
    if (argc == 4 && (!strcmp(argv[1], "wireguard") || !strcmp(argv[1], "openvpn")))
        return named_service(argv[1], argv[2], argv[3]);
    if (argc == 3 && !strcmp(argv[1], "firewall") && !strcmp(argv[2], "apply")) return firewall_apply();
    if (argc >= 2 && !strcmp(argv[1], "ssh")) return ssh_client(argc - 2, argv + 2);
    if (argc >= 2 && !strcmp(argv[1], "cert")) return cert_manage(argc - 2, argv + 2);
    if (argc >= 2 && !strcmp(argv[1], "time")) return time_manage(argc - 2, argv + 2);
    if (argc >= 2 && argc <= 4 && !strcmp(argv[1], "captive")) return captive_probe(argc - 2, argv + 2);
    fprintf(stderr,
      "usage: aether-netctl wifi scan IFACE | connect IFACE PROFILE | disconnect IFACE | block | unblock\n"
      "       aether-netctl firewall apply | wireguard up|down PROFILE | openvpn start|stop PROFILE\n"
      "       aether-netctl ssh keygen | ssh connect USER@HOST\n"
      "       aether-netctl cert install-ca ABSOLUTE_PEM | remove-ca | show-ca\n"
      "       aether-netctl time zone set AREA/CITY | time rtc read|write | time sync\n"
      "       aether-netctl captive [HOST [PORT]]\n");
    return 2;
}
