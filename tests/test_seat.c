/* Unit tests: seat management (src/seat). The seat code, SCM_RIGHTS descriptor passing and SO_PEERCRED identity are real;
 * the kernel-facing calls (DRM master, VT ioctls) are a fake that records them; "devices" are socketpairs, and revoking one
 * is shutdown() on the shared open file description, which is the same property EVIOCREVOKE gives for evdev. */
#define _GNU_SOURCE
#include "../src/seat/seat.h"
#include "../src/ipc/aperm.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(c, n) do { if (c) printf("PASS: %s\n", n); else { printf("FAIL: %s\n", n); failures++; } } while (0)

static char root[] = "/tmp/aether-seat-XXXXXX";
static char sock[300];
static char *P(const char *rel) { static char b[8][400]; static int i; i = (i + 1) % 8; snprintf(b[i], 400, "%s%s", root, rel); return b[i]; }
static void put(const char *rel, const char *txt, mode_t mode)
{
    int fd = open(P(rel), O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0 || write(fd, txt, strlen(txt)) < 0) { perror(rel); exit(2); }
    close(fd); chmod(P(rel), mode);
}
static void fake_proc(int pid, int ppid, unsigned long long start)
{
    char dir[300], file[300], txt[300];
    snprintf(dir, sizeof(dir), "/proc/%d", pid);
    mkdir(P("/proc"), 0755); mkdir(P(dir), 0755);
    snprintf(file, sizeof(file), "/proc/%d/stat", pid);
    snprintf(txt, sizeof(txt), "%d (fake) S %d 1 1 0 -1 4194560 0 0 0 0 0 0 0 0 20 0 1 0 %llu 0 0\n", pid, ppid, start);
    put(file, txt, 0644);
}

/* ---- fake kernel ---- */
static int n_revoke_drm, n_revoke_input, n_grant_drm, n_vt_setup, n_vt_release, n_switch, n_ack_allow, n_ack_acq, cur_vt = 1;
static int fk_open(void *ud, const char *path, SeatDevKind *k)
{
    int sv[2];
    (void)ud;
    *k = seat_classify_path(path);
    if (*k == SEAT_DEV_NONE || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0) return -1;
    if (write(sv[1], "A", 1) < 0) return -1;
    return sv[0];                       /* the other end stays open on purpose: it is the "device" */
}
static void fk_revoke(void *ud, int fd, SeatDevKind k)
{
    (void)ud;
    if (k == SEAT_DEV_DRM) { n_revoke_drm++; return; }      /* DROP_MASTER: the descriptor itself stays usable */
    if (k == SEAT_DEV_INPUT) n_revoke_input++;
    shutdown(fd, SHUT_RDWR);                                /* EVIOCREVOKE-like: dead for every holder of the description */
}
static void fk_grant(void *ud, int fd, SeatDevKind k) { (void)ud; (void)fd; if (k == SEAT_DEV_DRM) n_grant_drm++; }
static int fk_vt_setup(void *ud, int vt) { (void)ud; (void)vt; n_vt_setup++; return 0; }
static void fk_vt_release(void *ud, int vt) { (void)ud; (void)vt; n_vt_release++; }
static int fk_vt_switch(void *ud, int vt) { (void)ud; n_switch++; cur_vt = vt; return 0; }
static void fk_vt_ack(void *ud, int vt, int w) { (void)ud; (void)vt; if (w == 2) n_ack_acq++; else if (w == 1) n_ack_allow++; }
static int fk_vt_current(void *ud) { (void)ud; return cur_vt; }
static SeatOps fake = { NULL, fk_open, fk_revoke, fk_grant, fk_vt_setup, fk_vt_release, fk_vt_switch, fk_vt_ack, fk_vt_current };

static Seat *g_seat;
static void pump(int ms)
{
    struct pollfd pf[32];
    int n = seat_poll_fds(g_seat, pf, 32);
    if (poll(pf, (nfds_t)n, ms) > 0) seat_poll_ready(g_seat, pf, n);
}

/* ---- a forked "compositor": executes one command per line from the parent and reports one line back ---- */
typedef struct { pid_t pid; int to, from; } Child;

static int connect_seat(void)
{
    struct sockaddr_un sa;
    int fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    memset(&sa, 0, sizeof(sa)); sa.sun_family = AF_UNIX; strcpy(sa.sun_path, sock);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) { close(fd); return -1; }
    return fd;
}
static void child_main(int rfd, int wfd)
{
    FILE *in = fdopen(rfd, "r");
    char line[300], rb[200];
    int sfd = -1, held[8], nheld = 0;
    while (fgets(line, sizeof(line), in)) {
        char out[300] = "?";
        line[strcspn(line, "\n")] = 0;
        if (!strcmp(line, "connect")) {
            sfd = connect_seat();
            if (sfd >= 0) { ssize_t n = recv(sfd, rb, sizeof(rb) - 1, 0); rb[n > 0 ? n : 0] = 0; snprintf(out, sizeof(out), "%s", n > 0 ? rb : "fail"); }
            else snprintf(out, sizeof(out), "fail");
        } else if (!strncmp(line, "req ", 4)) {                        /* send a request, take the reply (+ fd) */
            struct msghdr mh; struct iovec iov = { rb, sizeof(rb) - 1 }; char cb[CMSG_SPACE(sizeof(int))]; ssize_t n;
            send(sfd, line + 4, strlen(line + 4), 0);
            for (;;) {
                memset(&mh, 0, sizeof(mh)); mh.msg_iov = &iov; mh.msg_iovlen = 1; mh.msg_control = cb; mh.msg_controllen = sizeof(cb);
                n = recvmsg(sfd, &mh, 0);
                if (n <= 0) { snprintf(out, sizeof(out), "closed"); break; }
                rb[n] = 0;
                if (!strcmp(rb, "enable") || !strcmp(rb, "disable")) continue;
                snprintf(out, sizeof(out), "%s", rb);
                { struct cmsghdr *c = CMSG_FIRSTHDR(&mh); if (c && c->cmsg_type == SCM_RIGHTS && nheld < 8) { memcpy(&held[nheld], CMSG_DATA(c), sizeof(int)); snprintf(out + strlen(out), sizeof(out) - strlen(out), " fd#%d", nheld); nheld++; } }
                break;
            }
        } else if (!strncmp(line, "read ", 5)) {                       /* read a held device descriptor */
            int i = atoi(line + 5); char c;
            ssize_t n = recv(held[i], &c, 1, MSG_DONTWAIT);
            snprintf(out, sizeof(out), n == 1 ? "DATA %c" : n == 0 ? "EOF" : "AGAIN", c);
        } else if (!strcmp(line, "event")) {
            ssize_t n = recv(sfd, rb, sizeof(rb) - 1, MSG_DONTWAIT);
            if (n > 0) { rb[n] = 0; snprintf(out, sizeof(out), "%s", rb); } else snprintf(out, sizeof(out), "none");
        } else if (!strcmp(line, "ack")) { send(sfd, "disabled", 8, 0); snprintf(out, sizeof(out), "sent"); }
        dprintf(wfd, "%s\n", out);
    }
    _exit(0);
}
static Child spawn(void)
{
    int a[2], b[2]; Child c;
    if (pipe(a) < 0 || pipe(b) < 0) exit(2);
    c.pid = fork();
    if (c.pid == 0) { close(a[1]); close(b[0]); child_main(a[0], b[1]); }
    close(a[0]); close(b[1]);
    c.to = a[1]; c.from = b[0];
    return c;
}
static const char *ask(Child *c, const char *cmd)
{
    static char r[300];
    struct pollfd p = { c->from, POLLIN, 0 };
    int n;
    dprintf(c->to, "%s\n", cmd);
    for (int i = 0; i < 400; i++) {
        pump(5);
        if (poll(&p, 1, 0) > 0) break;
    }
    n = (int)read(c->from, r, sizeof(r) - 1);
    r[n > 0 ? n : 0] = 0; r[strcspn(r, "\n")] = 0;
    return r;
}
static void reap(Child *c) { close(c->to); close(c->from); kill(c->pid, SIGKILL); waitpid(c->pid, NULL, 0); }

int main(void)
{
    Users *u; Seat *s; char err[200], pw[400], rq[300], out[AIPC_REPLY_MAX];
    AipcCaller R = { 0, 0, 1 };
    Child A, B, X;
    uid_t me = geteuid();

    if (!mkdtemp(root)) { perror("mkdtemp"); return 2; }
    mkdir(P("/etc"), 0755); mkdir(P("/var"), 0755); mkdir(P("/var/lib"), 0755); mkdir(P("/var/log"), 0755); mkdir(P("/run"), 0755); mkdir(P("/run/aether"), 0755);
    snprintf(pw, sizeof(pw), "root:x:0:0:R:/root:/bin/sh\ntester:x:%u:%u:T:/home/t:/bin/sh\n", (unsigned)me, (unsigned)getegid());
    put("/etc/passwd", pw, 0644); put("/etc/group", "root:x:0:\n", 0644); put("/etc/shadow", "root:!::::::\n", 0600);
    u = users_new(root);
    s = seat_new(u, &fake, root); g_seat = s;
    seat_attach(s, u);
    snprintf(sock, sizeof(sock), "%s/run/aether/seat.sock", root);
    CHECK(seat_listen(s, sock, err, sizeof(err)) >= 0, "listen: seat socket created");

    /* ---- allow-list */
    CHECK(seat_classify_path("/dev/dri/card0") == SEAT_DEV_DRM && seat_classify_path("/dev/dri/card12") == SEAT_DEV_DRM, "classify: DRM card nodes");
    CHECK(seat_classify_path("/dev/input/event3") == SEAT_DEV_INPUT && seat_classify_path("/dev/snd/pcmC0D0p") == SEAT_DEV_AUDIO &&
          seat_classify_path("/dev/snd/controlC1") == SEAT_DEV_AUDIO && seat_classify_path("/dev/snd/timer") == SEAT_DEV_AUDIO, "classify: input and sound nodes");
    CHECK(seat_classify_path("/dev/sda") == SEAT_DEV_NONE && seat_classify_path("/dev/mem") == SEAT_DEV_NONE && seat_classify_path("/dev/input/mice") == SEAT_DEV_NONE &&
          seat_classify_path("/dev/input/../sda") == SEAT_DEV_NONE && seat_classify_path("/dev/dri/card0/../../sda") == SEAT_DEV_NONE && seat_classify_path("/dev/dri/cardX") == SEAT_DEV_NONE &&
          seat_classify_path("/dev/input/event") == SEAT_DEV_NONE && seat_classify_path("/dev/tty0") == SEAT_DEV_NONE && seat_classify_path("/etc/shadow") == SEAT_DEV_NONE &&
          seat_classify_path("/dev/snd/../mem") == SEAT_DEV_NONE && seat_classify_path("/dev/dri//card0") == SEAT_DEV_NONE && seat_classify_path("/dev/snd/pcmC0D0pX") == SEAT_DEV_NONE,
          "classify: everything else refused (disks, mem, ttys, traversal)");

    /* ---- two sessions, each with its own compositor process */
    A = spawn(); B = spawn(); X = spawn();
    fake_proc(A.pid, 1, 4001); fake_proc(B.pid, 1, 4002); fake_proc(X.pid, 1, 4003);
    snprintf(rq, sizeof(rq), "aipc1 session-open tester graphical pid=%d vt=7 authenticated=yes", (int)A.pid);
    CHECK(aipc_handle_request(users_service(), u, &R, rq, out, sizeof(out)) == AIPC_OK && n_vt_setup == 1, "session s1 opened; its VT is prepared (KD_GRAPHICS, K_OFF, VT_PROCESS)");
    CHECK(!strcmp(seat_active(s), "s1") && n_switch == 1 && cur_vt == 7, "the first graphical session becomes active and the seat switches to its VT");
    snprintf(rq, sizeof(rq), "aipc1 session-open tester graphical pid=%d vt=8 authenticated=yes", (int)B.pid);
    CHECK(aipc_handle_request(users_service(), u, &R, rq, out, sizeof(out)) == AIPC_OK && n_vt_setup == 2 && !strcmp(seat_active(s), "s1"), "session s2 opened; it does not steal the seat");

    /* ---- identity */
    CHECK(!strcmp(ask(&X, "connect"), "fail") || strncmp(ask(&X, "connect"), "ok", 2) != 0, "a process that belongs to no session is refused");
    CHECK(!strcmp(ask(&A, "connect"), "ok enabled"), "the active session's compositor is accepted and told it is enabled");
    CHECK(!strcmp(ask(&B, "connect"), "ok disabled"), "the other session's compositor is accepted but told it is disabled");

    /* ---- the active session gets devices */
    {
        const char *r = ask(&A, "req open /dev/input/event0");
        CHECK(!strncmp(r, "ok 1 fd#0", 9), "active session receives an input fd");
        CHECK(!strcmp(ask(&A, "read 0"), "DATA A"), "the passed descriptor works");
        r = ask(&A, "req open /dev/dri/card0");
        CHECK(!strncmp(r, "ok 2 fd#1", 9) && n_grant_drm == 1, "DRM node passed; the seat made it master");
        CHECK(!strncmp(ask(&A, "req open /dev/snd/pcmC0D0p"), "ok 3 fd#2", 9) && !strcmp(ask(&A, "read 2"), "DATA A"), "sound device passed and usable");
        CHECK(!strncmp(ask(&A, "req open /dev/sda"), "err", 3) && !strncmp(ask(&A, "req open /dev/input/../sda"), "err", 3) && !strncmp(ask(&A, "req open /dev/tty0"), "err", 3), "disks, traversal and ttys are refused");
        CHECK(seat_device_count(s, "s1") == 3, "the seat tracks the three devices");
    }
    /* ---- the inactive session gets nothing */
    CHECK(!strncmp(ask(&B, "req open /dev/input/event0"), "err session is not active", 25), "inactive session: open refused");
    CHECK(!strncmp(ask(&B, "req switch 2"), "err", 3), "inactive session: VT switch refused");
    CHECK(seat_device_count(s, "s2") == 0, "inactive session holds no devices");

    /* ---- switch s1 -> s2: s1's access is revoked in the kernel sense, s2 receives access */
    n_revoke_input = n_revoke_drm = 0;
    CHECK(seat_activate(s, "s2", err, sizeof(err)) == 0 && !strcmp(seat_active(s), "s2"), "activate s2");
    CHECK(!strcmp(ask(&A, "event"), "disable"), "s1's compositor was told to disable");
    CHECK(n_revoke_input == 1 && n_revoke_drm == 1, "s1's input revoked and DRM master dropped");
    CHECK(!strcmp(ask(&A, "read 0"), "EOF"), "s1's EARLIER input descriptor is dead for good (no further events reach it)");
    CHECK(!strcmp(ask(&A, "read 2"), "EOF"), "(test double) s1's sound descriptor revoked here; real ALSA fds cannot be -- documented limitation");
    CHECK(seat_device_count(s, "s1") == 1, "s1 keeps only its DRM description, without master; input and audio are dropped from the seat");
    CHECK(!strncmp(ask(&A, "req open /dev/input/event0"), "err session is not active", 25), "s1 can no longer open anything");
    CHECK(!strcmp(ask(&B, "event"), "enable"), "s2's compositor was told to enable");
    CHECK(!strncmp(ask(&B, "req open /dev/input/event0"), "ok 1 fd#0", 9) && !strcmp(ask(&B, "read 0"), "DATA A"), "s2 now receives devices");
    CHECK(!strncmp(ask(&B, "req open /dev/dri/card0"), "ok 2", 4) && n_grant_drm >= 2, "s2 becomes DRM master");

    /* ---- and back */
    CHECK(seat_activate(s, "s1", err, sizeof(err)) == 0 && !strcmp(ask(&B, "read 0"), "EOF"), "switching back revokes s2's descriptor in turn");
    CHECK(!strcmp(ask(&A, "event"), "enable") && n_grant_drm >= 3, "s1 enabled again; its DRM master restored");
    CHECK(seat_activate(s, "s7", err, sizeof(err)) < 0 && seat_activate(s, "s1", err, sizeof(err)) == 0, "unknown session refused; activating the active one is a no-op");

    /* ---- VT signals */
    cur_vt = 8; n_ack_allow = n_ack_acq = 0;
    seat_vt_release_requested(s);
    CHECK(n_ack_allow == 1 && seat_active(s)[0] == 0, "VT release request: the active session is deactivated, then the kernel is told to proceed");
    seat_vt_acquired(s);
    CHECK(n_ack_acq == 1 && !strcmp(seat_active(s), "s2"), "VT acquire: the session owning the new foreground VT becomes active");
    cur_vt = 55; n_ack_acq = 0;
    seat_vt_release_requested(s);
    seat_vt_acquired(s);
    CHECK(n_ack_acq == 0 && seat_active(s)[0] == 0, "switching to a text VT: nobody holds the seat");
    CHECK(!strncmp(ask(&A, "req open /dev/input/event0"), "err session is not active", 25) && !strncmp(ask(&B, "req open /dev/input/event0"), "err session is not active", 25), "while nobody is active nobody can open devices");

    /* ---- termination */
    seat_activate(s, "s1", err, sizeof(err));
    ask(&A, "req open /dev/input/event1");
    n_vt_release = 0;
    CHECK(aipc_handle_request(users_service(), u, &R, "aipc1 session-close s1", out, sizeof(out)) == AIPC_OK && n_vt_release == 1 && seat_device_count(s, "s1") == 0 && seat_active(s)[0] == 0,
          "closing the active session drops its devices, releases its VT, leaves the seat idle");
    CHECK(!strcmp(ask(&A, "read 0"), "EOF"), "its descriptors are revoked");
    reap(&A); reap(&B); reap(&X);
    seat_free(s); users_free(u);
    (void)system("rm -rf /tmp/aether-seat-*");
    printf("%s\n", failures ? "FAILURES" : "ALL PASSED (0 failures)");
    return failures ? 1 : 0;
}
