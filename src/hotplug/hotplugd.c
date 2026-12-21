/*
 * aether-hotplugd - hotplug event daemon (ASS service "hotplugd"). docs/hotplug.md.
 *
 * Listens to the kernel's own uevent multicast group (no udev) and acts:
 *   block add     -> after a short settle delay, ask aether-stored to `usb-mount` it (removable/USB media only; stored decides)
 *   block remove  -> ask stored to unmount whatever is still mounted from it
 *   drm change    -> bump /run/aether/hotplug/display (the compositor also listens itself; this is the record and the fallback)
 *   usb/input/sound/net/video add/remove -> event log
 * Cold-plug: at start it asks stored for removable media that is already present and mounts it.
 * /etc/aether/hotplug.conf: automount=yes|no (default yes).
 */
#define _GNU_SOURCE
#include "hotplug.h"
#include "../hwd/hwd_common.h"
#include "../ipc/aipc.h"
#include "../ipc/aipc_daemon.h"
#include "../ipc/aperm.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/netlink.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_PENDING 16
#define MAX_LOG 50

typedef struct { char dev[48]; time_t due; int attempts; } Pending;

typedef struct {
    const char *root;
    const char *ipc_dir;
    int         nl;
    int         automount;
    Pending     pend[MAX_PENDING];
    int         npend;
    char        log[MAX_LOG][160];
    int         nlog;
    long long   n_events, n_mount, n_mount_fail, n_umount, n_display;
    time_t      last_publish;
} Hotplugd;

static Hotplugd H;

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...)
{
    va_list ap;
    char line[160];

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fprintf(stderr, "hotplugd: %s\n", line);
    if (H.nlog == MAX_LOG) {
        memmove(H.log[0], H.log[1], sizeof(H.log[0]) * (MAX_LOG - 1));
        H.nlog--;
    }
    snprintf(H.log[H.nlog++], sizeof(H.log[0]), "%s", line);
}

static void conf_line(const char *k, const char *v, void *ctx)
{
    (void)ctx;
    if (strcmp(k, "automount") == 0)
        H.automount = strcmp(v, "no") != 0 && strcmp(v, "0") != 0 && strcmp(v, "off") != 0;
}

static void load_conf(void)
{
    char p[PATH_MAX], *txt;

    H.automount = 1;
    if (hwd_path(p, sizeof(p), H.root, "/etc/aether/hotplug.conf") == 0 && (txt = aperm_read_file(p, 4096, NULL, NULL, 0))) {
        hwd_parse_conf(txt, conf_line, NULL);
        free(txt);
    }
}

static int stored(const char *method, const char *arg, char *out, size_t osz)
{
    char sock[PATH_MAX];
    const char *args[1] = { arg };
    AipcResult res;

    if (aipc_socket_path(sock, sizeof(sock), H.ipc_dir, "stored") != 0)
        return -1;
    return aipc_call(sock, method, args, arg ? 1 : 0, 8000, out, osz, &res) == AIPC_OK ? 0 : -1;
}

static void publish(void)
{
    char dir[PATH_MAX], p[PATH_MAX], tmp[PATH_MAX + 8];
    FILE *f;

    hwd_path(dir, sizeof(dir), H.root, "/run/aether/hotplug");
    aperm_ensure_dir(dir, 0755, 0, 0, NULL, 0);
    hwd_path(p, sizeof(p), H.root, "/run/aether/hotplug/status");
    snprintf(tmp, sizeof(tmp), "%s.tmp", p);
    f = fopen(tmp, "w");
    if (!f)
        return;
    fprintf(f, "events=%lld\nmounts=%lld\nmount_failures=%lld\numounts=%lld\ndisplay_changes=%lld\nautomount=%s\n", H.n_events,
            H.n_mount, H.n_mount_fail, H.n_umount, H.n_display, H.automount ? "yes" : "no");
    if (fclose(f) == 0)
        rename(tmp, p);
    /* the display counter lives in its own file so a compositor can stat() it cheaply */
    hwd_path(p, sizeof(p), H.root, "/run/aether/hotplug/display");
    snprintf(tmp, sizeof(tmp), "%lld\n", H.n_display);
    aperm_write_file_atomic(p, tmp, strlen(tmp), 0644, 0, 0, NULL, 0);
}

static void queue_mount(const char *dev, int delay_ms)
{
    for (int i = 0; i < H.npend; i++)
        if (strcmp(H.pend[i].dev, dev) == 0)
            return;
    if (H.npend >= MAX_PENDING)
        return;
    snprintf(H.pend[H.npend].dev, sizeof(H.pend[0].dev), "%s", dev);
    H.pend[H.npend].due = time(NULL) + (delay_ms + 999) / 1000;
    H.pend[H.npend].attempts = 0;
    H.npend++;
}

static void handle_event(const HotplugEvent *ev)
{
    HotplugVerb v = hotplug_classify(ev, H.automount);

    H.n_events++;
    switch (v) {
    case HP_MOUNT:
        logf_("block %s %s (%s): mount queued", ev->action, ev->devname, ev->devtype);
        /* a whole disk with a partition table gets its partitions announced right after: the disk itself is refused by stored then */
        queue_mount(ev->devname, strcmp(ev->devtype, "disk") == 0 ? 2000 : 500);
        break;
    case HP_UNMOUNT: {
        char out[256];

        logf_("block %s removed", ev->devname);
        if (stored("usb-umount", ev->devname, out, sizeof(out)) == 0)
            H.n_umount++;
        break;
    }
    case HP_DISPLAY:
        H.n_display++;
        logf_("display %s on %s", ev->action, ev->devname[0] ? ev->devname : ev->devpath);
        break;
    case HP_LOG:
        logf_("%s %s %s %s", ev->subsystem, ev->action, ev->devtype[0] ? ev->devtype : "-", ev->devname[0] ? ev->devname : ev->devpath);
        break;
    default:
        break;
    }
    publish();
}

static void run_pending(void)
{
    time_t now = time(NULL);

    for (int i = 0; i < H.npend;) {
        char out[512];
        int rc;

        if (H.pend[i].due > now) {
            i++;
            continue;
        }
        rc = stored("usb-mount", H.pend[i].dev, out, sizeof(out));
        if (rc == 0) {
            H.n_mount++;
            logf_("mounted %s", H.pend[i].dev);
        } else if (++H.pend[i].attempts < 3) {
            H.pend[i].due = now + 2;                                  /* stored may still be starting, or the node is not settled */
            i++;
            continue;
        } else if (strncmp(H.pend[i].dev, "sr", 2) == 0) {
            logf_("%s: no readable medium in the optical drive (nothing to mount)", H.pend[i].dev);   /* an empty drive is not a failure */
        } else {
            H.n_mount_fail++;
            logf_("could not mount %s (stored refused or is not running)", H.pend[i].dev);
        }
        H.pend[i] = H.pend[--H.npend];
    }
}

static void coldplug(void)
{
    char out[4096], *save = NULL, *ln;

    if (!H.automount || stored("removable", NULL, out, sizeof(out)) != 0)
        return;
    for (ln = strtok_r(out, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        char dev[48];

        if (strstr(ln, "mounted=-") && sscanf(ln, "%47s", dev) == 1 && aperm_valid_devname(dev))
            queue_mount(dev, 0);
    }
}

static int open_netlink(void)
{
    struct sockaddr_nl a;
    int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    int buf = 1 << 20;

    if (fd < 0)
        return -1;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &buf, sizeof(buf));
    memset(&a, 0, sizeof(a));
    a.nl_family = AF_NETLINK;
    a.nl_groups = 1;                                                  /* kernel events */
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void read_nl(void)
{
    for (int k = 0; k < 64; k++) {
        unsigned char buf[8192];
        struct sockaddr_nl from;
        struct iovec iov = { buf, sizeof(buf) };
        struct msghdr m;
        ssize_t n;
        HotplugEvent ev;

        memset(&m, 0, sizeof(m));
        m.msg_name = &from;
        m.msg_namelen = sizeof(from);
        m.msg_iov = &iov;
        m.msg_iovlen = 1;
        n = recvmsg(H.nl, &m, 0);
        if (n <= 0)
            return;
        if (from.nl_pid != 0)
            continue;                                                 /* only the kernel: nothing a process sent into the group */
        if (hotplug_parse(buf, (size_t)n, &ev) == 0)
            handle_event(&ev);
    }
}

static int extra_fds(void *ctx, struct pollfd *pf, int max)
{
    (void)ctx;
    if (H.nl < 0 || max < 1)
        return 0;
    pf[0].fd = H.nl;
    pf[0].events = POLLIN;
    pf[0].revents = 0;
    return 1;
}

static void extra_ready(void *ctx, const struct pollfd *pf, int n)
{
    (void)ctx;
    if (n > 0 && (pf[0].revents & POLLIN))
        read_nl();
}

static void tick(void *ctx)
{
    (void)ctx;
    if (H.npend)
        run_pending();
}

static int h_status(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    (void)c; (void)w; (void)argc; (void)argv;
    aipc_reply_line(r, "events %lld", H.n_events);
    aipc_reply_line(r, "mounts %lld failures %lld umounts %lld", H.n_mount, H.n_mount_fail, H.n_umount);
    aipc_reply_line(r, "display_changes %lld", H.n_display);
    aipc_reply_line(r, "automount %s", H.automount ? "yes" : "no");
    aipc_reply_line(r, "pending %d", H.npend);
    return 0;
}

static int h_events(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    (void)c; (void)w; (void)argc; (void)argv;
    for (int i = 0; i < H.nlog; i++)
        aipc_reply_line(r, "%s", H.log[i]);
    if (H.nlog == 0)
        aipc_reply_line(r, "no events yet");
    return 0;
}

static int h_rescan(void *c, const AipcCaller *w, int argc, char **argv, AipcReply *r)
{
    (void)c; (void)w; (void)argc; (void)argv;
    load_conf();
    coldplug();
    aipc_reply_line(r, "rescanned, %d mount(s) queued", H.npend);
    return 0;
}

static const AipcMethod kMethods[] = {
    { "status", AIPC_ACL_ANY,  0, 0, h_status, "event counters" },
    { "events", AIPC_ACL_ANY,  0, 0, h_events, "the last 50 hotplug events" },
    { "rescan", AIPC_ACL_ROOT, 0, 0, h_rescan, "re-read hotplug.conf and mount removable media that is present but unmounted" },
};
static const AipcService kService = { "hotplugd", kMethods, sizeof(kMethods) / sizeof(kMethods[0]), 0 };

static void started(void *ctx)
{
    (void)ctx;
    load_conf();
    H.nl = open_netlink();
    if (H.nl < 0)
        logf_("cannot open the kernel uevent socket: %s (hotplug events will not be seen)", strerror(errno));
    coldplug();
    publish();
    logf_("ready (automount %s)", H.automount ? "on" : "off");
}

static void stopping(void *ctx)
{
    (void)ctx;
    if (H.nl >= 0)
        close(H.nl);
}

int main(int argc, char **argv)
{
    AipcDaemon d;

    H.root = "";
    H.nl = -1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc)
            H.root = argv[++i];
        else if (strcmp(argv[i], "--ipc-dir") == 0 && i + 1 < argc)
            H.ipc_dir = argv[++i];
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            puts("usage: aether-hotplugd [--root DIR] [--ipc-dir DIR]\n  Kernel uevent listener: USB automount, display change record (docs/hotplug.md).");
            return 0;
        } else {
            fprintf(stderr, "aether-hotplugd: unknown argument '%s'\n", argv[i]);
            return 2;
        }
    }
    memset(&d, 0, sizeof(d));
    d.name = "hotplugd";
    d.svc = &kService;
    d.sock_mode = 0666;
    d.tick_ms = 500;
    d.tick = tick;
    d.started = started;
    d.extra_fds = extra_fds;
    d.extra_ready = extra_ready;
    d.stopping = stopping;
    return aipc_daemon_run(&d, H.ipc_dir);
}
