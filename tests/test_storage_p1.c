/* Unit tests, Phase 1 (P1.3 + P1.4): program runner, fstab parser, GPT reader, fsck policy, fstab/definition mount pipeline
 * (fsck by PASS, read-only fallback, persistent degraded state, boot pass, orderly shutdown), partition/mkfs safety gates.
 * Everything runs against a fake root tree with fake mount/run ops; the runner tests execute /bin/true, /bin/sleep, ... .
 * No device and no external storage tool is touched. Built with ASan+UBSan and -Werror. */
#define _GNU_SOURCE
#include "../src/storage/storage.h"
#include "../src/ipc/aperm.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int failures, checks;
static char out[AIPC_REPLY_MAX];   /* last IPC reply, shown when a check fails */
#define CHECK(c, n) do { checks++; if (c) printf("PASS: %s\n", n); else { printf("FAIL: %s\n      last reply: %.400s\n", n, out); failures++; } } while (0)

static char root[] = "/tmp/aether-storp1-XXXXXX";
static char *P(const char *rel) { static char b[8][400]; static int i; i = (i + 1) % 8; snprintf(b[i], 400, "%s%s", root, rel); return b[i]; }
static void wfile(const char *path, const void *d, size_t n, mode_t mode)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0 || (n && write(fd, d, n) != (ssize_t)n)) { perror(path); exit(2); }
    fchmod(fd, mode);
    close(fd);
}
static void wstr(const char *rel, const char *s, mode_t mode) { wfile(P(rel), s, strlen(s), mode); }
static void mk(const char *rel) { mkdir(P(rel), 0755); }

/* ---- images ---- */
static void ext_image(const char *path, size_t len)
{
    unsigned char *b = calloc(1, len);
    unsigned compat = 0x4, incompat = 0x40;
    b[1080] = 0x53; b[1081] = 0xEF;
    memcpy(b + 1116, &compat, 4); memcpy(b + 1120, &incompat, 4);
    wfile(path, b, len, 0644);
    free(b);
}
static void blank_image(const char *path, size_t len) { unsigned char *b = calloc(1, len); wfile(path, b, len, 0644); free(b); }
static void sparse_image(const char *path, size_t len) { int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644); if (fd < 0 || ftruncate(fd, (off_t)len) < 0) { perror(path); exit(2); } close(fd); }
static void vfat_image(const char *path, size_t len)
{
    unsigned char *b = calloc(1, len);
    b[510] = 0x55; b[511] = 0xAA; memcpy(b + 82, "FAT32   ", 8);
    wfile(path, b, len, 0644);
    free(b);
}
static void swap_image(const char *path, size_t len)
{
    unsigned char *b = calloc(1, len);
    memcpy(b + 4086, "SWAPSPACE2", 10);
    wfile(path, b, len, 0644);
    free(b);
}

/* ---- GPT builder (test side; independent of src/storage/gpt.c except for the CRC32 primitive) ---- */
static void guid_bytes(const char *t, unsigned char o[16])
{
    unsigned a, b, c, d[8];
    sscanf(t, "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &a, &b, &c, &d[0], &d[1], &d[2], &d[3], &d[4], &d[5], &d[6], &d[7]);
    o[0] = (unsigned char)a; o[1] = (unsigned char)(a >> 8); o[2] = (unsigned char)(a >> 16); o[3] = (unsigned char)(a >> 24);
    o[4] = (unsigned char)b; o[5] = (unsigned char)(b >> 8); o[6] = (unsigned char)c; o[7] = (unsigned char)(c >> 8);
    for (int i = 0; i < 8; i++) o[8 + i] = (unsigned char)d[i];
}
static void put32(unsigned char *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (unsigned char)(v >> (8 * i)); }
static void put64(unsigned char *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (unsigned char)(v >> (8 * i)); }
typedef struct { const char *type; unsigned long long first, last; const char *name; } GP;
static void make_gpt(const char *path, size_t bytes, const GP *g, int n, int corrupt_hdr, int corrupt_ents)
{
    size_t tbl = 1024 + 128 * 128;                  /* MBR + header + 128 entries: all a GPT reader looks at */
    unsigned char *img = calloc(1, tbl);
    unsigned char *hdr = img + 512, *ents = img + 1024;
    uint64_t lbas = bytes / 512;

    img[510] = 0x55; img[511] = 0xAA;
    for (int i = 0; i < n; i++) {
        unsigned char *e = ents + i * 128;
        guid_bytes(g[i].type, e);
        guid_bytes("11111111-2222-3333-4444-555555555555", e + 16);
        e[16] = (unsigned char)(0x10 + i);
        put64(e + 32, g[i].first); put64(e + 40, g[i].last);
        for (size_t k = 0; k < strlen(g[i].name) && k < 36; k++) e[56 + k * 2] = (unsigned char)g[i].name[k];
    }
    memcpy(hdr, "EFI PART", 8);
    put32(hdr + 8, 0x10000); put32(hdr + 12, 92);
    put64(hdr + 24, 1); put64(hdr + 32, lbas - 1); put64(hdr + 40, 34); put64(hdr + 48, lbas - 34);
    guid_bytes("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee", hdr + 56);
    put64(hdr + 72, 2); put32(hdr + 80, 128); put32(hdr + 84, 128);
    put32(hdr + 88, (uint32_t)storage_crc32(ents, 128 * 128));
    put32(hdr + 16, 0);
    put32(hdr + 16, (uint32_t)storage_crc32(hdr, 92));
    if (corrupt_hdr) hdr[40] ^= 0xFF;
    if (corrupt_ents) ents[5] ^= 0xFF;
    { /* write only the table; keep (or create, sparse) the file at `bytes` so size-based checks see a real disk */
        struct stat sb; int fd = open(path, O_WRONLY | O_CREAT, 0644);
        if (fd < 0 || pwrite(fd, img, tbl, 0) != (ssize_t)tbl || (fstat(fd, &sb) == 0 && (size_t)sb.st_size < bytes && ftruncate(fd, (off_t)bytes) < 0)) { perror(path); exit(2); }
        close(fd);
    }
    free(img);
}

/* ---- fake ops ---- */
static int n_mount, n_umount, mount_errno, mount_errno_rw_only;
static char l_tgt[400], l_data[64], events[4096];
static unsigned long l_flags;
static int f_mount(const char *s, const char *t, const char *ty, unsigned long fl, const char *d)
{
    (void)s; (void)ty;
    n_mount++; snprintf(l_tgt, sizeof(l_tgt), "%s", t); l_flags = fl; snprintf(l_data, sizeof(l_data), "%s", d ? d : "");
    if (fl & MS_REMOUNT) { char e[420]; snprintf(e, sizeof(e), "remount-ro:%s;", t + strlen(root)); strncat(events, e, sizeof(events) - strlen(events) - 1); return 0; }
    if (mount_errno || (mount_errno_rw_only && !(fl & MS_RDONLY))) { errno = mount_errno ? mount_errno : mount_errno_rw_only; return -1; }
    { char e[420]; snprintf(e, sizeof(e), "mount:%s%s;", t + strlen(root), (fl & MS_RDONLY) ? "(ro)" : ""); strncat(events, e, sizeof(events) - strlen(events) - 1); }
    return 0;
}
static char busy_target[200];
static int f_umount(const char *t)
{
    n_umount++;
    if (busy_target[0] && strcmp(t + strlen(root), busy_target) == 0) { errno = EBUSY; return -1; }
    { char e[420]; snprintf(e, sizeof(e), "umount:%s;", t + strlen(root)); strncat(events, e, sizeof(events) - strlen(events) - 1); }
    return 0;
}
static int run_calls, run_argc, exit_default, exit_vdb, exit_vdc, run_timeout_flag, run_spawn_errno;
static char run_argv[12][300], run_input[2048], run_output[200];
static void (*run_hook)(const char *const *argv, const char *input);
static int f_run(const char *const *argv, const char *input, int timeout_ms, StorageRunResult *res)
{
    int ex = exit_default;
    (void)timeout_ms;
    run_calls++; run_argc = 0;
    for (int i = 0; argv[i] && i < 12; i++) { snprintf(run_argv[i], sizeof(run_argv[i]), "%s", argv[i]); run_argc++; }
    snprintf(run_input, sizeof(run_input), "%s", input ? input : "");
    memset(res, 0, sizeof(*res));
    res->exit_code = ex; snprintf(res->output, sizeof(res->output), "%s", run_output);
    if (strstr(argv[0], "e2fsck")) {
        const char *node = argv[run_argc - 1];
        size_t l = strlen(node);
        char e[420];
        if (l >= 3 && strcmp(node + l - 3, "vdb") == 0) res->exit_code = exit_vdb;
        if (l >= 3 && strcmp(node + l - 3, "vdc") == 0) res->exit_code = exit_vdc;
        snprintf(e, sizeof(e), "fsck:%s;", node + strlen(root)); strncat(events, e, sizeof(events) - strlen(events) - 1);
        res->timed_out = run_timeout_flag;
        res->spawn_errno = run_spawn_errno;
        if (run_spawn_errno) res->exit_code = -1;
    }
    if (run_hook) run_hook(argv, input);
    return res->spawn_errno ? -1 : 0;
}
static const StorageOps kFake = { f_mount, f_umount, f_run };

static AipcCaller kRoot = { 0, 0, 1 }, kUser = { 1000, 1000, 2 };
static void unesc_errors(char *s)
{
    char *w, *rd;
    if (strncmp(s, "aipc1 err ", 10) != 0) return;
    w = s + 10;
    while (*w && *w != ' ') w++;
    if (*w == ' ') w++;
    for (rd = w; ; rd++) {
        if (rd[0] == '%' && rd[1] && rd[2]) { char h[3] = { rd[1], rd[2], 0 }; *w++ = (char)strtol(h, NULL, 16); rd += 2; }
        else { *w++ = *rd; if (!*rd) break; }
    }
}
static AipcCode call(Storage *st, const AipcCaller *who, const char *req)
{
    AipcCode c = aipc_handle_request(storage_service(), st, who, req, out, sizeof(out));
    unesc_errors(out);
    return c;
}
static void reset(void)
{
    n_mount = n_umount = mount_errno = mount_errno_rw_only = 0; l_flags = 0; l_tgt[0] = l_data[0] = 0; events[0] = 0;
    run_calls = run_argc = 0; exit_default = exit_vdb = exit_vdc = 0; run_timeout_flag = run_spawn_errno = 0; run_output[0] = 0;
    run_input[0] = 0; busy_target[0] = 0; run_hook = NULL;
}
static void set_mi(const char *txt) { wstr("/proc/self/mountinfo", txt, 0644); }
static void state_clear(void) { unlink(P("/run/aether/storage-state")); }
static int has(const char *needle) { return strstr(out, needle) != NULL; }

static void disk(const char *name, const char *sectors)
{
    char rel[128];
    snprintf(rel, sizeof(rel), "/sys/block/%s", name); mk(rel);
    snprintf(rel, sizeof(rel), "/sys/block/%s/size", name); wstr(rel, sectors, 0644);
    snprintf(rel, sizeof(rel), "/sys/block/%s/ro", name); wstr(rel, "0\n", 0644);
    snprintf(rel, sizeof(rel), "/sys/block/%s/removable", name); wstr(rel, "0\n", 0644);
}
static void part(const char *dsk, const char *name, const char *sectors)
{
    char rel[160];
    snprintf(rel, sizeof(rel), "/sys/block/%s/%s", dsk, name); mk(rel);
    snprintf(rel, sizeof(rel), "/sys/block/%s/%s/partition", dsk, name); wstr(rel, "1\n", 0644);
    snprintf(rel, sizeof(rel), "/sys/block/%s/%s/size", dsk, name); wstr(rel, sectors, 0644);
}

/* ---- emulated external tools: write what the real tool would, so the verification path runs for real ---- */
static void hook_mkfs(const char *const *argv, const char *input)
{
    const char *node = argv[run_argc - 1]; (void)input;
    if (strstr(argv[0], "mke2fs")) ext_image((char *)node, 40 << 20);
    else if (strstr(argv[0], "mkfs.fat")) vfat_image((char *)node, 40 << 20);
    else if (strstr(argv[0], "mkswap")) swap_image((char *)node, 40 << 20);
}

static void hook_sfdisk(const char *const *argv, const char *input)
{
    GP gp[3]; static char nm[3][40]; int n = 0; unsigned long long next = 2048, lbas;
    char *copy = strdup(input), *save = NULL, *l;
    for (l = strtok_r(copy, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        unsigned long long mib = 0; char guid[64] = "", name[40] = ""; char *p;
        if (strncmp(l, "label:", 6) == 0) continue;
        if ((p = strstr(l, "size="))) mib = strtoull(p + 5, NULL, 10);
        if ((p = strstr(l, "type="))) sscanf(p + 5, "%63[^,]", guid);
        if ((p = strstr(l, "name=\""))) sscanf(p + 6, "%39[^\"]", name);
        snprintf(nm[n], 40, "%s", name);
        gp[n].type = strcmp(guid, "C12A7328-F81F-11D2-BA4B-00A0C93EC93B") == 0 ? STORAGE_GUID_ESP : strcmp(guid, "0657FD6D-A4AB-43C4-84E5-0933C84B4F4F") == 0 ? STORAGE_GUID_SWAP : STORAGE_GUID_LINUX;
        gp[n].first = next; gp[n].name = nm[n];
        lbas = (uint64_t)(400u << 20) / 512;
        gp[n].last = mib ? next + mib * 2048 - 1 : lbas - 34 - 1 - ((lbas - 34 - 1 - next + 1) % 2048);
        next = gp[n].last + 1; n++;
    }
    free(copy);
    make_gpt((char *)argv[run_argc - 1], 400u << 20, gp, n, 0, 0);
}

    static void hook_sfdisk_wrong(const char *const *argv, const char *input)
    {
        GP g1[] = { { STORAGE_GUID_SWAP, 2048, 2048 + 100 * 2048 - 1, "oops" }, { STORAGE_GUID_LINUX, 2048 + 100 * 2048, 100000, "r" } };
        (void)input; make_gpt((char *)argv[run_argc - 1], 400u << 20, g1, 2, 0, 0);
    }


int main(void)
{
    char err[256];
    Storage *st;
    StorageRunResult rr;

    if (!mkdtemp(root)) return 2;
    chmod(root, 0755);
    mk("/dev"); mk("/sys"); mk("/sys/block"); mk("/sys/dev"); mk("/sys/dev/block"); mk("/proc"); mk("/proc/self"); mk("/etc"); mk("/etc/aether");
    mk("/etc/aether/mounts.d"); mk("/mnt"); mk("/run"); mk("/run/aether"); mk("/tools"); mk("/images"); mk("/data"); mk("/boot");
    setenv("AETHER_STORAGE_TOOLS", P("/tools"), 1);
    st = storage_new(root, &kFake);
    set_mi("22 1 8:1 / / rw - rootfs rootfs rw\n");
    wstr("/proc/swaps", "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n", 0644);

    /* ================================================================ crc32 + runner */
    CHECK(storage_crc32("123456789", 9) == 0xCBF43926UL, "crc32: the standard check value of '123456789'");
    CHECK(storage_crc32("", 0) == 0, "crc32: empty input");
    {
        const char *t[] = { "/bin/true", NULL }, *f[] = { "/bin/false", NULL }, *rel[] = { "true", NULL }, *nx[] = { "/nonexistent/tool", NULL };
        CHECK(storage_run_program(t, NULL, 5000, &rr) == 0 && rr.exit_code == 0 && !rr.timed_out && !rr.spawn_errno, "run: /bin/true exits 0");
        CHECK(storage_run_program(f, NULL, 5000, &rr) == 0 && rr.exit_code == 1, "run: /bin/false exit status 1 reported (not an error of the runner)");
        CHECK(storage_run_program(rel, NULL, 5000, &rr) == -1 && rr.spawn_errno == EINVAL, "run: relative path refused (no PATH search)");
        CHECK(storage_run_program(nx, NULL, 5000, &rr) == -1 && rr.spawn_errno == ENOENT, "run: missing program -> spawn_errno ENOENT");
        CHECK(storage_run_program(t, NULL, 0, &rr) == -1, "run: timeout 0 refused");
        CHECK(storage_run_program(t, NULL, 4000000, &rr) == -1, "run: timeout over one hour refused");
        CHECK(storage_run_program(NULL, NULL, 1000, &rr) == -1, "run: NULL argv refused");
    }
    {
        const char *sh[] = { "/bin/sh", "-c", "echo out; echo err >&2; exit 3", NULL };
        CHECK(storage_run_program(sh, NULL, 5000, &rr) == 0 && rr.exit_code == 3 && strstr(rr.output, "out") && strstr(rr.output, "err"), "run: exit code 3 and stdout+stderr captured");
    }
    {
        const char *cat[] = { "/bin/cat", NULL };
        CHECK(storage_run_program(cat, "label: gpt\nsize=1MiB\n", 5000, &rr) == 0 && strcmp(rr.output, "label: gpt\nsize=1MiB\n") == 0, "run: stdin is delivered (cat echoes it)");
        {
            char *big = malloc(300000); memset(big, 'x', 299999); big[299999] = 0;
            CHECK(storage_run_program(cat, big, 10000, &rr) == 0 && rr.exit_code == 0 && !rr.timed_out, "run: 300 kB on stdin does not deadlock (pipe-full path) and cat exits 0");
            CHECK(strlen(rr.output) > 1000 && strlen(rr.output) < sizeof(rr.output) && rr.output[strlen(rr.output) - 1] == 'x', "run: and only the tail of its 300 kB echo is kept");
            free(big);
        }
    }
    {
        const char *sh[] = { "/bin/sh", "-c", "i=0; while [ $i -lt 3000 ]; do echo line-$i-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx; i=$((i+1)); done; echo THE-END", NULL };
        CHECK(storage_run_program(sh, NULL, 10000, &rr) == 0 && strstr(rr.output, "THE-END") && strlen(rr.output) < sizeof(rr.output), "run: long output keeps the LAST bytes (the verdict is at the end)");
    }
    {
        const char *sh[] = { "/bin/sh", "-c", "printf 'a\\001b\\033[31mc\\n'", NULL };
        CHECK(storage_run_program(sh, NULL, 5000, &rr) == 0 && !strchr(rr.output, '\033') && !strchr(rr.output, '\001') && strstr(rr.output, "a?b?[31mc"), "run: control characters are replaced (log/terminal injection)");
    }
    {
        const char *sh[] = { "/bin/sh", "-c", "echo \"PATH=$PATH LC=$LC_ALL HOME=${HOME-unset} USER=${USER-unset}\"", NULL };
        CHECK(storage_run_program(sh, NULL, 5000, &rr) == 0 && strstr(rr.output, "LC=C") && strstr(rr.output, "HOME=unset") && strstr(rr.output, "USER=unset"), "run: minimal environment (LC_ALL=C, nothing inherited)");
    }
    {
        const char *sl[] = { "/bin/sleep", "30", NULL };
        struct timespec a, b; double dt;
        clock_gettime(CLOCK_MONOTONIC, &a);
        CHECK(storage_run_program(sl, NULL, 400, &rr) == 0 && rr.timed_out == 1 && rr.term_signal != 0, "run: a program over its timeout is killed and reported timed_out");
        clock_gettime(CLOCK_MONOTONIC, &b);
        dt = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9;
        CHECK(dt < 4.0, "run: the timeout is honoured promptly (not 30 s)");
    }
    {
        const char *sh[] = { "/bin/sh", "-c", "sleep 30 & sleep 30 & wait", NULL };
        struct timespec a, b; double dt;
        clock_gettime(CLOCK_MONOTONIC, &a);
        CHECK(storage_run_program(sh, NULL, 400, &rr) == 0 && rr.timed_out == 1, "run: timeout kills the whole process group (children too)");
        clock_gettime(CLOCK_MONOTONIC, &b);
        dt = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9;
        CHECK(dt < 6.0, "run: a group of sleeping children does not hang the runner");
    }
    {
        const char *sh[] = { "/bin/sh", "-c", "trap '' TERM; sleep 30", NULL };
        struct timespec a, b; double dt;
        clock_gettime(CLOCK_MONOTONIC, &a);
        CHECK(storage_run_program(sh, NULL, 300, &rr) == 0 && rr.timed_out == 1, "run: a program that ignores SIGTERM is escalated to SIGKILL");
        clock_gettime(CLOCK_MONOTONIC, &b);
        dt = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9;
        CHECK(dt < 8.0, "run: SIGKILL escalation completes within seconds");
    }
    {
        const char *sh[] = { "/bin/sh", "-c", "kill -SEGV $$", NULL };
        CHECK(storage_run_program(sh, NULL, 5000, &rr) == 0 && rr.term_signal == SIGSEGV && rr.exit_code == -1, "run: death by signal reported (exit_code -1, term_signal 11)");
    }
    {
        const char *sh[] = { "/bin/sh", "-c", "ls /proc/self/fd | wc -l", NULL };
        int leak = open("/dev/null", O_RDONLY);          /* an inheritable-looking fd in the parent */
        fcntl(leak, F_SETFD, 0);
        CHECK(storage_run_program(sh, NULL, 5000, &rr) == 0 && atoi(rr.output) <= 5, "run: no stray file descriptors leak into the child");
        close(leak);
    }

    /* ================================================================== fstab parser */
    {
        StorageFstabEnt e[16];
        int n = storage_parse_fstab("# comment\n\n"
                                    "/dev/vdb /data ext4 defaults,noatime 0 2\n"
                                    "UUID=1234-ABCD /boot/efi vfat rw,nofail 0 1 # trailing comment\n"
                                    "LABEL=bulk /mnt/bulk ext4\n"
                                    "tmpfs /tmp tmpfs nosuid,nodev,size=64m 0 0\n"
                                    "/dev/vda1 / ext4 defaults 0 1\n", e, 16);
        CHECK(n == 5, "fstab: five entries parsed (comments and blank lines skipped)");
        CHECK(e[0].managed && e[0].valid && strcmp(e[0].source, "/dev/vdb") == 0 && strcmp(e[0].target, "/data") == 0 && e[0].pass == 2 && e[0].dump == 0, "fstab: /dev/vdb entry, PASS 2");
        CHECK(e[0].line == 3 && e[1].line == 4, "fstab: line numbers count comments and blanks");
        CHECK(e[1].managed && e[1].valid && e[1].pass == 1 && strcmp(e[1].options, "rw,nofail") == 0, "fstab: UUID= entry, inline comment stripped");
        CHECK(e[2].managed && e[2].valid && e[2].pass == 0 && strcmp(e[2].options, "defaults") == 0, "fstab: omitted OPTIONS default to 'defaults', PASS 0");
        CHECK(!e[3].managed && e[3].valid, "fstab: tmpfs entry is init's (managed=0), untouched");
        CHECK(!e[4].managed && e[4].valid, "fstab: the root entry is not managed by stored (init/initramfs own it)");
    }
    {
        StorageFstabEnt e[16];
        const char *bad[][2] = {
            { "/dev/vdb /data", "two fields" },
            { "/dev/vdb /data ext4 defaults 0 2 extra x", "eight fields" },
            { "/dev/vdb /data ext4 defaults 0 3", "pass 3" },
            { "/dev/vdb /data ext4 defaults 2 1", "dump 2" },
            { "/dev/vdb /data ext4 defaults 0 x", "pass not a digit" },
            { "/dev/vdb data ext4", "relative target" },
            { "/dev/vdb /a/../etc ext4", "dotdot in target" },
            { "/dev/vdb /proc/x ext4", "target below /proc" },
            { "/dev/vdb /dev ext4", "target /dev" },
            { "/dev/vdb /run ext4", "target /run" },
            { "/dev/vdb /sys ext4", "target /sys" },
            { "PARTUUID=abc /data ext4", "PARTUUID unsupported" },
            { "/dev/vdb /data ext4 suid", "suid option" },
            { "/dev/vdb /data ext4 ro,rw", "ro and rw" },
            { "/dev/vdb /data ext4 noexec,exec", "exec and noexec" },
            { "/dev/vdb /data ext4 ro,,rw", "empty option" },
            { "/dev/vdb /data reiserfs", "type not allowed" },
            { "/dev/../x /data ext4", "device with dotdot" },
            { "UUID=a;b /data ext4", "uuid with ;" },
            { "LABEL= /data ext4", "empty label" },
        };
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            int n = storage_parse_fstab(bad[i][0], e, 16);
            char nm[100];
            snprintf(nm, sizeof(nm), "fstab: rejects %s", bad[i][1]);
            CHECK(n == 1 && !e[0].valid && e[0].err[0], nm);
        }
        CHECK(storage_parse_fstab("/dev/vdb /data ext4 defaults,nosuid,nodev,noauto,nofail", e, 16) == 1 && e[0].valid, "fstab: defaults/nosuid/nodev/noauto/nofail are accepted");
        CHECK(storage_parse_fstab("", e, 16) == 0 && storage_parse_fstab(NULL, e, 16) == 0, "fstab: empty and NULL text -> 0 entries");
        CHECK(storage_parse_fstab("/dev/a /a ext4\n/dev/b /b ext4\n/dev/c /c ext4\n", e, 2) == 2, "fstab: output capped at max");
        {
            char longl[600]; memset(longl, 'a', sizeof(longl) - 1); longl[sizeof(longl) - 1] = 0;
            char line[800]; snprintf(line, sizeof(line), "%s /data ext4\n", longl);
            CHECK(storage_parse_fstab(line, e, 16) == 1 && !e[0].valid, "fstab: over-long field rejected, not truncated");
        }
        CHECK(storage_fstab_is_block_source("/dev/sda1") && storage_fstab_is_block_source("UUID=x") && storage_fstab_is_block_source("LABEL=x") &&
              !storage_fstab_is_block_source("tmpfs") && !storage_fstab_is_block_source("proc") && !storage_fstab_is_block_source(NULL), "fstab: block-source classification");
    }

    /* ================================================================== GPT reader */
    {
        static StorageGpt g;
        GP parts[] = { { STORAGE_GUID_ESP, 2048, 1050623, "EFI System" }, { STORAGE_GUID_LINUX, 1050624, 16000, "aether-root" } };
        parts[1].last = 16000;
        make_gpt(P("/images/g1.img"), 8 << 20, parts, 2, 0, 0);
        CHECK(storage_gpt_read(P("/images/g1.img"), &g, err, sizeof(err)) == 0 && g.valid && g.nparts == 2, "gpt: a valid table is read (2 partitions)");
        CHECK(strcmp(g.parts[0].type_guid, STORAGE_GUID_ESP) == 0 && g.parts[0].first_lba == 2048 && strcmp(g.parts[0].name, "EFI System") == 0, "gpt: ESP type GUID, first LBA, name decoded");
        CHECK(strcmp(g.parts[1].type_guid, STORAGE_GUID_LINUX) == 0 && strcmp(g.disk_guid, "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee") == 0, "gpt: Linux type GUID and disk GUID (mixed-endian text) decoded");
        CHECK(g.disk_lbas == (8u << 20) / 512, "gpt: disk size from the header");
        make_gpt(P("/images/g2.img"), 8 << 20, parts, 2, 1, 0);
        CHECK(storage_gpt_read(P("/images/g2.img"), &g, err, sizeof(err)) == -1 && !g.valid && g.signature && strstr(err, "header CRC"), "gpt: header CRC mismatch is reported as damaged");
        make_gpt(P("/images/g3.img"), 8 << 20, parts, 2, 0, 1);
        CHECK(storage_gpt_read(P("/images/g3.img"), &g, err, sizeof(err)) == -1 && strstr(err, "entry array CRC"), "gpt: entry-array CRC mismatch is reported as damaged");
        blank_image(P("/images/g4.img"), 1 << 20);
        CHECK(storage_gpt_read(P("/images/g4.img"), &g, err, sizeof(err)) == 1, "gpt: blank image -> 1 (no GPT)");
        wstr("/images/g5.img", "tiny", 0644);
        CHECK(storage_gpt_read(P("/images/g5.img"), &g, err, sizeof(err)) == 1, "gpt: file shorter than two sectors -> 1");
        CHECK(storage_gpt_read(P("/images/none.img"), &g, err, sizeof(err)) == -1, "gpt: missing file -> -1");
        symlink(P("/images/g1.img"), P("/images/link.img"));
        CHECK(storage_gpt_read(P("/images/link.img"), &g, err, sizeof(err)) == -1, "gpt: symbolic link not followed (O_NOFOLLOW)");
        {   /* header says entry size 64 */
            make_gpt(P("/images/g6.img"), 8 << 20, parts, 2, 0, 0);
            int fd = open(P("/images/g6.img"), O_RDWR); unsigned char b[512]; pread(fd, b, 512, 512);
            put32(b + 84, 64); put32(b + 16, 0); put32(b + 16, (uint32_t)storage_crc32(b, 92)); pwrite(fd, b, 512, 512); close(fd);
            CHECK(storage_gpt_read(P("/images/g6.img"), &g, err, sizeof(err)) == -1 && strstr(err, "entry array parameters"), "gpt: unsupported entry size rejected even with a valid header CRC");
        }
        {   /* 129 entries */
            make_gpt(P("/images/g7.img"), 8 << 20, parts, 2, 0, 0);
            int fd = open(P("/images/g7.img"), O_RDWR); unsigned char b[512]; pread(fd, b, 512, 512);
            put32(b + 80, 129); put32(b + 16, 0); put32(b + 16, (uint32_t)storage_crc32(b, 92)); pwrite(fd, b, 512, 512); close(fd);
            CHECK(storage_gpt_read(P("/images/g7.img"), &g, err, sizeof(err)) == -1, "gpt: more than 128 entries rejected (no oversized allocation)");
        }
        {   /* header size 8 */
            make_gpt(P("/images/g8.img"), 8 << 20, parts, 2, 0, 0);
            int fd = open(P("/images/g8.img"), O_RDWR); unsigned char b[512]; pread(fd, b, 512, 512);
            put32(b + 12, 8); pwrite(fd, b, 512, 512); close(fd);
            CHECK(storage_gpt_read(P("/images/g8.img"), &g, err, sizeof(err)) == -1 && strstr(err, "header size"), "gpt: implausible header size rejected before the CRC is computed over it");
        }
    }

    /* ============================================================ fsck classification */
    {
        StorageRunResult r;
        struct { int code; StorageFsckVerdict v; int rw; const char *nm; } t[] = {
            { 0, STORAGE_FSCK_OK, 1, "exit 0 -> clean" }, { 1, STORAGE_FSCK_CORRECTED, 1, "exit 1 -> corrected" },
            { 2, STORAGE_FSCK_CORRECTED_REBOOT, 1, "exit 2 -> corrected, reboot advised (still mountable)" },
            { 3, STORAGE_FSCK_CORRECTED_REBOOT, 1, "exit 3 (1|2) -> corrected, reboot advised" },
            { 4, STORAGE_FSCK_FAILED, 0, "exit 4 -> failed (uncorrected)" }, { 5, STORAGE_FSCK_FAILED, 0, "exit 5 (1|4) -> failed even though some errors were fixed" },
            { 8, STORAGE_FSCK_FAILED, 0, "exit 8 -> failed (operational error)" }, { 12, STORAGE_FSCK_FAILED, 0, "exit 12 -> failed" },
            { 16, STORAGE_FSCK_FAILED, 0, "exit 16 -> failed (usage)" }, { 32, STORAGE_FSCK_FAILED, 0, "exit 32 -> failed (cancelled)" },
            { 128, STORAGE_FSCK_FAILED, 0, "exit 128 -> failed (library error)" }, { 127, STORAGE_FSCK_FAILED, 0, "exit 127 -> failed" },
            { 255, STORAGE_FSCK_FAILED, 0, "exit 255 -> failed" },
        };
        for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
            memset(&r, 0, sizeof(r)); r.exit_code = t[i].code;
            CHECK(storage_fsck_classify(&r) == t[i].v && storage_fsck_allows_rw(t[i].v) == t[i].rw, t[i].nm);
        }
        memset(&r, 0, sizeof(r)); r.exit_code = -1; r.term_signal = 11;
        CHECK(storage_fsck_classify(&r) == STORAGE_FSCK_FAILED, "fsck: killed by a signal -> failed");
        memset(&r, 0, sizeof(r)); r.exit_code = 0; r.timed_out = 1;
        CHECK(storage_fsck_classify(&r) == STORAGE_FSCK_TIMEOUT && !storage_fsck_allows_rw(STORAGE_FSCK_TIMEOUT), "fsck: timeout wins over exit 0 and never allows rw");
        memset(&r, 0, sizeof(r)); r.exit_code = -1; r.spawn_errno = ENOENT;
        CHECK(storage_fsck_classify(&r) == STORAGE_FSCK_NO_TOOL && !storage_fsck_allows_rw(STORAGE_FSCK_NO_TOOL), "fsck: tool missing -> no-tool, never rw");
        CHECK(storage_fsck_allows_rw(STORAGE_FSCK_SKIPPED), "fsck: skipped (PASS 0) allows rw");
        CHECK(storage_fsck_supported("ext2") && storage_fsck_supported("ext3") && storage_fsck_supported("ext4") && !storage_fsck_supported("vfat") && !storage_fsck_supported("xfs") && !storage_fsck_supported(NULL), "fsck: only ext2/3/4 have a checker");
        CHECK(strcmp(storage_fsck_verdict_name(STORAGE_FSCK_TIMEOUT), "timeout") == 0 && strcmp(storage_fsck_verdict_name(STORAGE_FSCK_OK), "clean") == 0, "fsck: verdict names");
    }

    /* ======================================================= fixtures for the pipeline */
    ext_image(P("/dev/vdb"), 70000); ext_image(P("/dev/vdc"), 70000);
    disk("vdb", "2097152\n"); disk("vdc", "2097152\n");
    wstr("/tools/e2fsck", "#!/bin/sh\n", 0755); wstr("/tools/sfdisk", "#!/bin/sh\n", 0755); wstr("/tools/mke2fs", "#!/bin/sh\n", 0755);
    wstr("/tools/mkswap", "#!/bin/sh\n", 0755); wstr("/tools/mkfs.fat", "#!/bin/sh\n", 0755);

    /* ============================================================ explicit mount with fsck */
    wstr("/etc/aether/fstab", "/dev/vdb /data ext4 defaults 0 2\n", 0644);
    reset(); state_clear();
    CHECK(call(st, &kRoot, "aipc1 mount /data") == AIPC_OK && n_mount == 1 && run_calls == 1 && strcmp(run_argv[1], "-p") == 0 && strstr(run_argv[2], "/dev/vdb"), "mount fstab target: e2fsck -p runs first, then the mount");
    CHECK(strstr(run_argv[0], "/tools/e2fsck") != NULL && run_argc == 3, "fsck argv: [tool, -p, device] and nothing else");
    CHECK(!(l_flags & MS_RDONLY) && (l_flags & MS_NOSUID) && (l_flags & MS_NODEV) && !l_data[0], "mount after clean fsck: read-write, nosuid,nodev, no extra data");
    CHECK(has("fsck ") && has("clean") && has("mounted /data"), "reply names the fsck result and the mount");
    {
        StorageStateEnt se[4];
        CHECK(storage_state_read(st, se, 4) == 1 && strcmp(se[0].target, "/data") == 0 && strcmp(se[0].state, "ok") == 0 && strcmp(se[0].fsck, "clean") == 0, "state: ok / clean recorded in /run/aether/storage-state");
    }
    reset(); state_clear(); set_mi("22 1 8:1 / / rw - rootfs rootfs rw\n");
    exit_vdb = 1;
    CHECK(call(st, &kRoot, "aipc1 mount /data") == AIPC_OK && !(l_flags & MS_RDONLY) && has("corrected"), "fsck exit 1 (corrected): mounted read-write");
    reset(); state_clear(); exit_vdb = 2;
    CHECK(call(st, &kRoot, "aipc1 mount /data") == AIPC_OK && !(l_flags & MS_RDONLY), "fsck exit 2 (reboot advised): still mounted read-write (not the root fs)");

    /* ---- failure policy: read-only fallback ---- */
    reset(); state_clear(); set_mi("22 1 8:1 / / rw - rootfs rootfs rw\n"); exit_vdb = 4; snprintf(run_output, sizeof(run_output), "UNEXPECTED INCONSISTENCY; RUN fsck MANUALLY.\n");
    CHECK(call(st, &kRoot, "aipc1 mount /data") == AIPC_OK && n_mount == 1, "fsck exit 4: the mount still happens (the system must come up)");
    CHECK((l_flags & MS_RDONLY) && strcmp(l_data, "noload") == 0, "fsck exit 4: mounted READ-ONLY, ext4 journal NOT replayed (noload)");
    CHECK(has("DEGRADED /data") && has("fsck failed"), "fsck exit 4: reply says DEGRADED and why");
    CHECK(has("RUN fsck MANUALLY"), "fsck exit 4: the tool's own last line is passed on");
    {
        StorageStateEnt se[4];
        CHECK(storage_state_read(st, se, 4) == 1 && strcmp(se[0].state, "degraded") == 0 && strcmp(se[0].fsck, "failed") == 0, "state: degraded / failed persisted");
    }
    set_mi("30 22 253:16 / /data ro,nosuid,nodev - ext4 /dev/vdb ro\n22 1 8:1 / / rw - rootfs rootfs rw\n");
    CHECK(call(st, &kUser, "aipc1 degraded") == AIPC_OK && has("storage state: degraded") && has("degraded /data") && has("fsck: failed"), "degraded method (any user): lists the degraded mount");
    CHECK(call(st, &kUser, "aipc1 status") == AIPC_OK && has("DEGRADED /data") && has("overall: degraded"), "status: DEGRADED line and 'overall: degraded'");
    set_mi("22 1 8:1 / / rw - rootfs rootfs rw\n");
    CHECK(call(st, &kUser, "aipc1 degraded") == AIPC_OK && has("storage state: ok"), "degraded: no longer reported once the filesystem is not mounted (the record must describe reality)");

    reset(); state_clear(); run_timeout_flag = 1; exit_vdb = 0;
    CHECK(call(st, &kRoot, "aipc1 mount /data") == AIPC_OK && (l_flags & MS_RDONLY) && has("fsck timeout") && has("DEGRADED"), "fsck timeout: read-only fallback, reported");
    reset(); state_clear(); unlink(P("/tools/e2fsck"));
    CHECK(call(st, &kRoot, "aipc1 mount /data") == AIPC_OK && (l_flags & MS_RDONLY) && has("no-tool") && has("not installed"), "e2fsck missing while PASS=2: read-only fallback, reported (cannot verify -> do not write)");
    CHECK(run_calls == 0, "e2fsck missing: nothing was executed");
    wstr("/tools/e2fsck", "#!/bin/sh\n", 0755);

    reset(); state_clear(); mount_errno_rw_only = EROFS;
    CHECK(call(st, &kRoot, "aipc1 mount /data") == AIPC_OK && n_mount == 2 && (l_flags & MS_RDONLY) && has("read-write mount failed") && has("DEGRADED"), "rw mount fails with EROFS: retried read-only, degraded");
    reset(); state_clear(); mount_errno_rw_only = EIO;
    CHECK(call(st, &kRoot, "aipc1 mount /data") == AIPC_OK && n_mount == 2, "rw mount fails with EIO: retried read-only");
    reset(); state_clear(); mount_errno_rw_only = EUCLEAN;
    CHECK(call(st, &kRoot, "aipc1 mount /data") == AIPC_OK && n_mount == 2, "rw mount fails with EUCLEAN: retried read-only");
    reset(); state_clear(); mount_errno_rw_only = EBUSY;
    CHECK(call(st, &kRoot, "aipc1 mount /data") == AIPC_E_FAILED && n_mount == 1, "rw mount fails with EBUSY: NOT retried (read-only would fail the same)");
    reset(); state_clear(); mount_errno = EIO;
    CHECK(call(st, &kRoot, "aipc1 mount /data") == AIPC_E_FAILED && n_mount == 2 && has("mount failed"), "ro fallback also fails: reported as a failure");
    {
        StorageStateEnt se[4];
        CHECK(storage_state_read(st, se, 4) == 1 && strcmp(se[0].state, "failed") == 0, "state: failed recorded when nothing could be mounted");
    }
    reset(); state_clear(); exit_vdb = 4; mount_errno = EIO;
    CHECK(call(st, &kRoot, "aipc1 mount /data") == AIPC_E_FAILED && n_mount == 1 && has("read-only fallback after a failed fsck did not work"), "fsck failed AND ro mount failed: one attempt only, honest message");

    /* ---- PASS handling ---- */
    wstr("/etc/aether/fstab", "/dev/vdb /data ext4 defaults 0 0\n", 0644);
    reset(); state_clear();
    CHECK(call(st, &kRoot, "aipc1 mount /data") == AIPC_OK && run_calls == 0 && !(l_flags & MS_RDONLY), "PASS 0: fsck never runs, mounted read-write");
    wstr("/etc/aether/fstab", "/dev/vdb /data ext4 ro 0 1\n", 0644);
    reset(); state_clear(); exit_vdb = 0;
    CHECK(call(st, &kRoot, "aipc1 mount /data") == AIPC_OK && run_calls == 1 && (l_flags & MS_RDONLY) && !has("DEGRADED"), "PASS 1 with 'ro': fsck runs, mounted ro as asked, NOT degraded");
    {
        unsigned char *b = calloc(1, 70000); b[510] = 0x55; b[511] = 0xAA; memcpy(b + 82, "FAT32   ", 8); wfile(P("/dev/vdc"), b, 70000, 0644); free(b);
        wstr("/etc/aether/fstab", "/dev/vdc /boot vfat defaults 0 2\n", 0644);
        reset(); state_clear();
        CHECK(call(st, &kRoot, "aipc1 mount /boot") == AIPC_OK && run_calls == 0 && has("PASS=2 ignored") && has("vfat"), "PASS 2 on vfat: no checker, noted, no fsck run");
        ext_image(P("/dev/vdc"), 70000);
    }
    /* definitions: PASS= */
    wstr("/etc/aether/fstab", "", 0644);
    wstr("/etc/aether/mounts.d/dd.mount", "SOURCE=/dev/vdb\nTARGET=/mnt/dd\nTYPE=ext4\nPASS=1\n", 0644);
    reset(); state_clear();
    CHECK(call(st, &kRoot, "aipc1 mount dd") == AIPC_OK && run_calls == 1 && strcmp(run_argv[1], "-p") == 0, "definition with PASS=1: fsck runs before the mount");
    wstr("/etc/aether/mounts.d/d0.mount", "SOURCE=/dev/vdb\nTARGET=/mnt/d0\nTYPE=ext4\n", 0644);
    reset(); state_clear();
    CHECK(call(st, &kRoot, "aipc1 mount d0") == AIPC_OK && run_calls == 0, "definition without PASS=: behaves as before (no fsck)");
    {
        StorageDef d;
        CHECK(storage_parse_def("x", "SOURCE=/dev/vdb\nTARGET=/mnt/x\nTYPE=ext4\nPASS=2\n", &d, err, sizeof(err)) == 0 && d.pass == 2, "definition: PASS=2 parsed");
        CHECK(storage_parse_def("x", "SOURCE=/dev/vdb\nTARGET=/mnt/x\nTYPE=ext4\nPASS=0\n", &d, err, sizeof(err)) == 0 && d.pass == 0, "definition: PASS=0 parsed");
        CHECK(storage_parse_def("x", "SOURCE=/dev/vdb\nTARGET=/mnt/x\nTYPE=ext4\nPASS=3\n", &d, err, sizeof(err)) != 0 && strstr(err, "PASS must be"), "definition: PASS=3 rejected");
        CHECK(storage_parse_def("x", "SOURCE=/dev/vdb\nTARGET=/mnt/x\nTYPE=ext4\nPASS=\n", &d, err, sizeof(err)) != 0, "definition: empty PASS rejected");
        CHECK(storage_parse_def("x", "SOURCE=/dev/vdb\nTARGET=/mnt/x\nTYPE=ext4\nPASS=1\nPASS=2\n", &d, err, sizeof(err)) != 0, "definition: duplicate PASS rejected");
        CHECK(storage_parse_def("x", "SOURCE=/dev/vdb\nTARGET=/mnt/x\nTYPE=ext4\nBOGUS=1\n", &d, err, sizeof(err)) != 0, "definition: unknown keys are still rejected");
        CHECK(storage_parse_def("x", "SOURCE=/dev/vdb\nTARGET=/mnt/x\nTYPE=ext4\n", &d, err, sizeof(err)) == 0 && d.pass == 0, "definition: PASS defaults to 0");
    }
    unlink(P("/etc/aether/mounts.d/dd.mount")); unlink(P("/etc/aether/mounts.d/d0.mount"));

    /* ===================================================================== boot pass */
    wstr("/etc/aether/fstab", "/dev/vdb /data ext4 defaults 0 2\n/dev/vdc /mnt/b ext4 defaults,nofail 0 1\n/dev/vdd /mnt/c ext4 defaults,nofail 0 2\n"
                              "/dev/vdb /mnt/skip ext4 noauto 0 2\n", 0644);
    mk("/mnt/b"); mk("/mnt/c");
    reset(); state_clear(); set_mi("22 1 8:1 / / rw - rootfs rootfs rw\n");
    {
        FILE *log = tmpfile(); char lb[4096]; size_t k;
        int n = storage_automount(st, log);
        rewind(log); k = fread(lb, 1, sizeof(lb) - 1, log); lb[k] = 0;
        CHECK(n == 2, "boot pass: two filesystems mounted (the absent nofail device and the noauto entry are not)");
        CHECK(strcmp(events, "fsck:/dev/vdc;fsck:/dev/vdb;mount:/data;mount:/mnt/b;") == 0, "boot pass order: ALL fsck by PASS (1 then 2) first, then mounts in fstab order");
        CHECK(strstr(lb, "/mnt/c absent (nofail)") != NULL && strstr(lb, "automount of /mnt/c failed") == NULL, "boot pass: a missing nofail device is logged as absent, not as a failure");
        CHECK(strstr(lb, "stored: d ") == NULL && strstr(lb, "aipc1") == NULL && strstr(lb, "fsck /dev/vdc: clean") != NULL, "boot pass log: lines carry no IPC framing prefix");
        {
            StorageStateEnt se[8]; int ns = storage_state_read(st, se, 8), absent = 0;
            for (int i = 0; i < ns; i++) if (strcmp(se[i].target, "/mnt/c") == 0 && strcmp(se[i].state, "absent") == 0) absent = 1;
            CHECK(absent, "state: missing nofail device recorded as 'absent'");
        }
        fclose(log);
    }
    CHECK(call(st, &kUser, "aipc1 degraded") == AIPC_OK && has("storage state: ok") && has("absent /mnt/c"), "an absent nofail device is listed but does not make storage 'degraded'");
    reset(); state_clear(); exit_vdb = 4; set_mi("22 1 8:1 / / rw - rootfs rootfs rw\n");
    {
        FILE *log = tmpfile(); char lb[4096]; size_t k;
        int n = storage_automount(st, log);
        rewind(log); k = fread(lb, 1, sizeof(lb) - 1, log); lb[k] = 0;
        CHECK(n == 2 && strcmp(events, "fsck:/dev/vdc;fsck:/dev/vdb;mount:/data(ro);mount:/mnt/b;") == 0, "boot pass: one entry failing fsck is mounted read-only and does NOT stop the next one");
        CHECK(strstr(lb, "DEGRADED /data") != NULL, "boot pass: the degradation is logged");
        fclose(log);
    }
    wstr("/etc/aether/fstab", "/dev/vdb /data ext4 defaults 0 2\n/dev/vdc /mnt/b ext4 defaults 0 2\n/dev/vdd /mnt/c ext4 defaults 0 0\n", 0644);
    reset(); state_clear(); set_mi("22 1 8:1 / / rw - rootfs rootfs rw\n");
    {
        FILE *log = tmpfile(); char lb[4096]; size_t k;
        int n = storage_automount(st, log);
        rewind(log); k = fread(lb, 1, sizeof(lb) - 1, log); lb[k] = 0;
        CHECK(n == 2 && strstr(lb, "automount of /mnt/c failed") != NULL, "boot pass: a missing REQUIRED device is logged as failed, others still mount");
        fclose(log);
    }
    CHECK(call(st, &kRoot, "aipc1 mount-all") == AIPC_OK && has("mount-all:") , "mount-all method works (root)");
    CHECK(call(st, &kUser, "aipc1 mount-all") == AIPC_E_DENIED, "mount-all: denied for a normal user");
    wstr("/etc/aether/fstab", "/dev/vdb /data ext4 defaults 0 2\nbogus line\n/dev/vdc /mnt/b reiserfs\n", 0644);
    reset(); state_clear(); set_mi("22 1 8:1 / / rw - rootfs rootfs rw\n");
    {
        FILE *log = tmpfile(); char lb[4096]; size_t k;
        int n = storage_automount(st, log);
        rewind(log); k = fread(lb, 1, sizeof(lb) - 1, log); lb[k] = 0;
        CHECK(n == 1 && strstr(lb, "skipping fstab line 2") && strstr(lb, "skipping fstab line 3"), "boot pass: invalid fstab lines are skipped and logged, valid ones still mount");
        fclose(log);
    }
    if (geteuid() == 0) {
        chmod(P("/etc/aether/fstab"), 0666);
        reset(); state_clear();
        {
            FILE *log = tmpfile(); char lb[4096]; size_t k;
            int n = storage_automount(st, log);
            rewind(log); k = fread(lb, 1, sizeof(lb) - 1, log); lb[k] = 0;
            CHECK(n == 0 && n_mount == 0 && strstr(lb, "fstab"), "a world-writable fstab is not trusted (nothing is mounted)");
            fclose(log);
        }
        chmod(P("/etc/aether/fstab"), 0644);
    } else {
        printf("SKIPPED: fstab mode check is only enforced as root\n");
    }

    /* ====================================================================== fstab method */
    wstr("/etc/aether/fstab", "tmpfs /tmp tmpfs nosuid 0 0\n/dev/vdb /data ext4 defaults 0 2\n/dev/vdc /mnt/b ext4 noauto,nofail 0 1\nbad\n", 0644);
    reset(); state_clear(); set_mi("30 22 253:16 / /data rw - ext4 /dev/vdb rw\n22 1 8:1 / / rw - rootfs rootfs rw\n");
    CHECK(call(st, &kUser, "aipc1 fstab") == AIPC_OK && has("4 entries (2 managed") && has("/tmp tmpfs tmpfs: init") && has("/data /dev/vdb ext4 pass=2: mounted read-write") &&
          has("/mnt/b /dev/vdc ext4 pass=1 noauto nofail: not mounted") && has("line 4: INVALID"), "fstab method: entries, owner (init vs stored), pass, flags, mount state, invalid lines");

    /* ====================================================================== shutdown */
    wstr("/etc/aether/fstab", "/dev/vdb /data ext4 defaults 0 2\n/dev/vdc /mnt/b ext4 defaults 0 2\n", 0644);
    set_mi("22 1 8:1 / / rw - rootfs rootfs rw\n40 22 253:16 / /data rw - ext4 /dev/vdb rw\n41 40 253:32 / /mnt/b rw - ext4 /dev/vdc rw\n42 22 0:30 / /tmp rw - tmpfs tmpfs rw\n");
    reset();
    CHECK(storage_shutdown(st, NULL) == 2 && strcmp(events, "umount:/mnt/b;umount:/data;") == 0, "shutdown: managed mounts unmounted in REVERSE mount order; the unrelated /tmp and / are left to init");
    reset(); strcpy(busy_target, "/mnt/b");
    {
        FILE *log = tmpfile(); char lb[2048]; size_t k; struct timespec a, b; double dt;
        clock_gettime(CLOCK_MONOTONIC, &a);
        int n = storage_shutdown(st, log);
        clock_gettime(CLOCK_MONOTONIC, &b);
        dt = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9;
        rewind(log); k = fread(lb, 1, sizeof(lb) - 1, log); lb[k] = 0;
        CHECK(n == 1 && strstr(events, "umount:/data;") && strstr(events, "remount-ro:/mnt/b;"), "shutdown: a busy filesystem is remounted READ-ONLY, the others still unmounted");
        CHECK(strstr(lb, "/mnt/b is busy; remounted read-only") != NULL, "shutdown: busy case logged");
        CHECK(dt < 5.0, "shutdown: busy retries are bounded (about a second), never a hang");
        fclose(log);
    }
    reset(); set_mi("22 1 8:1 / / rw - rootfs rootfs rw\n");
    CHECK(storage_shutdown(st, NULL) == 0 && n_umount == 0, "shutdown: nothing mounted -> nothing done");
    reset(); set_mi("40 22 253:16 / /data rw - ext4 /dev/vdb rw\n41 40 253:32 / /mnt/b rw - ext4 /dev/vdc rw\n");
    CHECK(call(st, &kRoot, "aipc1 umount-all") == AIPC_OK && has("unmounted /mnt/b") && has("umount-all: 2 unmounted"), "umount-all method (root) reports each unmount");
    CHECK(call(st, &kUser, "aipc1 umount-all") == AIPC_E_DENIED, "umount-all: denied for a normal user");
    reset();
    set_mi("40 22 253:16 / /data rw - ext4 /dev/vdb rw\n");
    CHECK(call(st, &kRoot, "aipc1 umount /data") == AIPC_OK && strcmp(events, "umount:/data;") == 0 && has("unmounted /data"), "umount by fstab target");
    CHECK(call(st, &kRoot, "aipc1 umount /nonexistent") == AIPC_E_NOT_FOUND, "umount of an unknown target -> not found");

    /* ======================================================================== fsck method */
    wstr("/etc/aether/fstab", "/dev/vdb /data ext4 defaults 0 2\n", 0644);
    set_mi("22 1 8:1 / / rw - rootfs rootfs rw\n");
    reset();
    CHECK(call(st, &kRoot, "aipc1 fsck /data") == AIPC_OK && run_calls == 1 && strcmp(run_argv[1], "-p") == 0 && has("clean"), "fsck method on a target: e2fsck -p");
    reset(); CHECK(call(st, &kRoot, "aipc1 fsck /data force") == AIPC_OK && strcmp(run_argv[1], "-p") == 0 && strcmp(run_argv[2], "-f") == 0, "fsck force -> -p -f");
    reset(); CHECK(call(st, &kRoot, "aipc1 fsck /data no-repair") == AIPC_OK && strcmp(run_argv[1], "-n") == 0 && run_argc == 3, "fsck no-repair -> -n (never -p)");
    reset(); CHECK(call(st, &kRoot, "aipc1 fsck /dev/vdb") == AIPC_OK && run_calls == 1, "fsck on an explicit /dev/NAME");
    reset(); CHECK(call(st, &kRoot, "aipc1 fsck /dev/vdz") == AIPC_E_NOT_FOUND && run_calls == 0, "fsck on an unknown device -> not found, nothing run");
    reset(); CHECK(call(st, &kRoot, "aipc1 fsck /dev/../etc/passwd") != AIPC_OK && run_calls == 0, "fsck: path traversal in the device name refused");
    reset(); CHECK(call(st, &kRoot, "aipc1 fsck /data timeout=0") == AIPC_E_INVALID_ARG && call(st, &kRoot, "aipc1 fsck /data timeout=99999") == AIPC_E_INVALID_ARG && run_calls == 0, "fsck: timeout must be 1..3600");
    reset(); CHECK(call(st, &kRoot, "aipc1 fsck /data --force") == AIPC_E_INVALID_ARG && call(st, &kRoot, "aipc1 fsck /data frobnicate") == AIPC_E_INVALID_ARG, "fsck: unknown options refused");
    reset(); CHECK(call(st, &kRoot, "aipc1 fsck /nothing") == AIPC_E_NOT_FOUND, "fsck: unknown target -> not found");
    reset(); exit_vdb = 4;
    CHECK(call(st, &kRoot, "aipc1 fsck /data") == AIPC_E_FAILED && has("failed"), "fsck that fails -> the method fails (scripts see a non-zero exit)");
    reset(); exit_vdb = 1;
    CHECK(call(st, &kRoot, "aipc1 fsck /data") == AIPC_OK && has("corrected"), "fsck that corrected errors -> success");
    set_mi("40 22 253:16 / /data rw - ext4 /dev/vdb rw\n"); reset();
    CHECK(call(st, &kRoot, "aipc1 fsck /data") == AIPC_E_BUSY && has("is mounted at /data") && run_calls == 0, "fsck of a MOUNTED read-write filesystem is refused, nothing run");
    CHECK(call(st, &kRoot, "aipc1 fsck /data no-repair") == AIPC_E_BUSY && run_calls == 0, "fsck no-repair of a read-WRITE mount is still refused");
    set_mi("40 22 253:16 / /data ro - ext4 /dev/vdb ro\n"); reset();
    CHECK(call(st, &kRoot, "aipc1 fsck /data no-repair") == AIPC_OK && strcmp(run_argv[1], "-n") == 0, "fsck no-repair of a read-ONLY mount is allowed");
    CHECK(call(st, &kRoot, "aipc1 fsck /data") == AIPC_E_BUSY, "fsck with repair of a read-only mount is refused");
    set_mi("22 1 8:1 / / rw - rootfs rootfs rw\n");
    {
        unsigned char *b = calloc(1, 70000); b[510] = 0x55; b[511] = 0xAA; memcpy(b + 82, "FAT32   ", 8); wfile(P("/dev/vdc"), b, 70000, 0644); free(b);
        reset(); CHECK(call(st, &kRoot, "aipc1 fsck /dev/vdc") == AIPC_E_INVALID_ARG && has("only ext2/ext3/ext4") && run_calls == 0, "fsck of a vfat device: refused (only ext2/3/4)");
        ext_image(P("/dev/vdc"), 70000);
    }
    CHECK(call(st, &kUser, "aipc1 fsck /data") == AIPC_E_DENIED, "fsck: denied for a normal user");
    reset(); unlink(P("/tools/e2fsck"));
    CHECK(call(st, &kRoot, "aipc1 fsck /data") == AIPC_E_FAILED && has("no-tool"), "fsck without e2fsck installed: fails clearly");
    wstr("/tools/e2fsck", "#!/bin/sh\n", 0755);

    /* ============================================================ partition / mkfs gates */
    /* A disk vda with partitions: vda1 holds the root filesystem, vda2 free; vdb/vdc plain disks; sdr read-only; tiny small; img files */
    disk("vda", "4194304\n"); part("vda", "vda1", "2097152\n"); part("vda", "vda2", "2000000\n");
    blank_image(P("/dev/vda"), 4096); blank_image(P("/dev/vda1"), 4096); blank_image(P("/dev/vda2"), 4096);
    blank_image(P("/dev/vdb"), 70000); blank_image(P("/dev/vdc"), 70000);
    disk("sdr", "2097152\n"); wstr("/sys/block/sdr/ro", "1\n", 0644); blank_image(P("/dev/sdr"), 4096);
    disk("tiny", "4000\n"); blank_image(P("/dev/tiny"), 4096);
    disk("vde", "2097152\n"); blank_image(P("/dev/vde"), 4096);          /* in sysfs, big enough */
    disk("vdf", "131072\n"); part("vdf", "vdf1", "65536\n"); blank_image(P("/dev/vdf1"), 4096);
    disk("vdg", "2097152\n");                                              /* in sysfs but NO device node */
    mk("/sys/block/vda/vda1/x");
    symlink("../../devices/pci0000:00/virtio0/block/vda/vda1", P("/sys/dev/block/253:1"));
    symlink("../../devices/pci0000:00/virtio0/block/vda", P("/sys/dev/block/253:0"));
    set_mi("22 1 253:1 / / rw - ext4 /dev/root rw\n");
    reset();
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vda esp=512M") == AIPC_E_DENIED && has("root filesystem") && run_calls == 0, "GATE root: the disk holding the root partition is refused ('/dev/root' resolved by major:minor)");
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vda1") == AIPC_E_DENIED && has("root filesystem"), "GATE root: the root partition itself is refused");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /dev/vda1 execute confirm=/dev/vda1 wipe-existing") == AIPC_E_DENIED && has("root filesystem") && run_calls == 0, "GATE root: mkfs on the root partition is refused even with every confirmation");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /dev/vda2") == AIPC_OK && has("DRY RUN"), "a different partition of the root disk is allowed (dry run)");
    set_mi("22 1 8:1 / / rw - ext4 /dev/vda1 rw\n");
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vda") == AIPC_E_DENIED && has("root filesystem"), "GATE root: source given as /dev/vda1 (no major:minor mapping) is refused too");
    set_mi("22 1 8:1 / / rw - rootfs rootfs rw\n40 22 253:2 / /data rw - ext4 /dev/vda2 rw\n");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /dev/vda2") == AIPC_E_DENIED && has("is mounted at /data"), "GATE mounted: a mounted partition is refused");
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vda esp=512M") == AIPC_E_DENIED && has("mounted at /data"), "GATE mounted: partitioning a disk with a mounted partition is refused");
    set_mi("22 1 8:1 / / rw - rootfs rootfs rw\n40 22 8:16 / /data rw - ext4 /dev/vdb rw\n");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /dev/vdb") == AIPC_E_DENIED && has("mounted"), "GATE mounted: a mounted whole disk is refused");
    set_mi("22 1 8:1 / / rw - rootfs rootfs rw\n");
    wstr("/proc/swaps", "Filename Type Size Used Priority\n/dev/vdc partition 1048572 0 -2\n", 0644);
    CHECK(call(st, &kRoot, "aipc1 mkfs swap /dev/vdc") == AIPC_E_DENIED && has("in use as swap"), "GATE swap: a device in use as swap is refused");
    wstr("/proc/swaps", "Filename Type Size Used Priority\n", 0644);
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /dev/sdr") == AIPC_E_DENIED && has("read-only"), "GATE read-only: a read-only device is refused");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /dev/tiny") == AIPC_E_DENIED && has("smaller than 4 MiB"), "GATE size: a device under 4 MiB is refused");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /dev/vdg") == AIPC_E_DENIED && has("no device node"), "GATE: a name in sysfs without a device node is refused");
    CHECK(call(st, &kRoot, "aipc1 partition /dev/nothere esp=512M") == AIPC_E_NOT_FOUND && has("not a known block device"), "GATE explicit: a device that does not exist is not found (nothing guessed)");
    CHECK(call(st, &kRoot, "aipc1 partition") == AIPC_E_INVALID_ARG, "GATE explicit: no device named -> usage error");
    CHECK(call(st, &kRoot, "aipc1 partition vdb") == AIPC_E_DENIED && has("absolute image-file path"), "GATE explicit: a bare name like 'vdb' is not a device");
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vd*") != AIPC_OK && call(st, &kRoot, "aipc1 partition /dev/") != AIPC_OK && call(st, &kRoot, "aipc1 partition /dev/../etc") != AIPC_OK, "GATE explicit: globs, the bare /dev/ and traversal are refused");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4") == AIPC_E_INVALID_ARG && call(st, &kRoot, "aipc1 mkfs reiserfs /dev/vdb") == AIPC_E_INVALID_ARG && run_calls == 0, "mkfs: needs a kind AND a device; unknown kinds refused");
    CHECK(call(st, &kUser, "aipc1 partition /dev/vdb") == AIPC_E_DENIED && call(st, &kUser, "aipc1 mkfs ext4 /dev/vdb") == AIPC_E_DENIED, "partition and mkfs: denied for a normal user, even for a dry run");

    /* ---- dry run is the default; execute needs execute + confirm ---- */
    reset();
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vdb esp=256M swap=128M") == AIPC_OK && run_calls == 0, "partition: DRY RUN by default - nothing executed");
    CHECK(has("DRY RUN: nothing was changed") && has("EFI system partition") && has("256 MiB") && has("Linux swap") && has("(the rest)") && has("To execute: repeat the command with execute confirm=/dev/vdb"), "partition dry run: shows the plan and how to execute");
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vdb esp=512M confirm=/dev/vdb") == AIPC_OK && run_calls == 0 && has("DRY RUN"), "confirm= without execute is still a dry run");
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vdb esp=512M execute") == AIPC_E_DENIED && has("confirm=/dev/vdb") && run_calls == 0, "execute without confirm= is refused");
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vdb esp=512M execute confirm=/dev/vdc") == AIPC_E_DENIED && run_calls == 0, "execute with the WRONG device in confirm= is refused");
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vdb esp=512M execute confirm=/dev/vdb1") == AIPC_E_DENIED && run_calls == 0, "confirm= must match exactly, not as a prefix");
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vdb esp=512M execute confirm=") == AIPC_E_DENIED && run_calls == 0, "empty confirm= refused");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /dev/vdb") == AIPC_OK && run_calls == 0 && has("DRY RUN"), "mkfs: DRY RUN by default");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /dev/vdb execute") == AIPC_E_DENIED && run_calls == 0, "mkfs: execute without confirm= refused");

    /* ---- sizes / options ---- */
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vdb esp=99M") == AIPC_E_INVALID_ARG && has("esp="), "esp below 100M refused");
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vdb esp=5G") == AIPC_E_INVALID_ARG, "esp above 4G refused");
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vdb esp=512") == AIPC_E_INVALID_ARG && call(st, &kRoot, "aipc1 partition /dev/vdb esp=512MB") == AIPC_E_INVALID_ARG &&
          call(st, &kRoot, "aipc1 partition /dev/vdb esp=-1M") == AIPC_E_INVALID_ARG && call(st, &kRoot, "aipc1 partition /dev/vdb esp=1e3M") == AIPC_E_INVALID_ARG, "sizes need a clean M/G suffix: '512', '512MB', '-1M', '1e3M' refused");
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vdb swap=63M") == AIPC_E_INVALID_ARG && call(st, &kRoot, "aipc1 partition /dev/vdb swap=0G") == AIPC_E_INVALID_ARG, "swap below 64M refused");
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vdb esp=512M swap=1G bogus") == AIPC_E_INVALID_ARG && has("unknown option"), "unknown option refused");
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vdb esp=900M swap=100G") == AIPC_E_INVALID_ARG && has("less than 64 MiB"), "layout larger than the device refused (needs 64 MiB left for root)");
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vdb") == AIPC_OK && has("1 partition") && has("(the rest)"), "no esp/swap: a single root partition covering the disk");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /dev/vdb label=bad%20label") != AIPC_OK, "mkfs: a label with a space/escape is refused");
    CHECK(call(st, &kRoot, "aipc1 mkfs esp /dev/vdb label=lowercase") == AIPC_E_INVALID_ARG && call(st, &kRoot, "aipc1 mkfs esp /dev/vdb label=ABCDEFGHIJKL") == AIPC_E_INVALID_ARG, "mkfs esp: label must be A-Z0-9-_ and at most 11 characters");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /dev/vdb label=ABCDEFGHIJKLMNOPQ") == AIPC_E_INVALID_ARG, "mkfs ext4: label over 16 characters refused");
    CHECK(call(st, &kRoot, "aipc1 mkfs swap /dev/vdb label=ABCDEFGHIJKLMNOP") == AIPC_E_INVALID_ARG, "mkfs swap: label over 15 characters refused");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /dev/vdb label=ok-1_2.3") == AIPC_OK, "mkfs: an ordinary label is accepted");

    /* ---- tool missing ---- */
    unlink(P("/tools/sfdisk"));
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vdb esp=512M") == AIPC_OK && has("sfdisk is not installed"), "dry run warns when sfdisk is missing");
    CHECK(call(st, &kRoot, "aipc1 partition /dev/vdb esp=512M execute confirm=/dev/vdb") == AIPC_E_FAILED && has("sfdisk is not installed") && run_calls == 0, "execute without sfdisk fails before touching anything");
    wstr("/tools/sfdisk", "#!/bin/sh\n", 0755);

    /* ---- execute: partition (fake sfdisk writes a real GPT so the verifier runs for real) ---- */
    reset();
    {
        sparse_image(P("/images/disk.img"), 400u << 20);
        CHECK(call(st, &kRoot, "aipc1 partition /images/disk.img esp=256M swap=64M") == AIPC_OK && has("image file") && has("DRY RUN"), "image mode: a regular file is accepted (dry run)");
    }
    reset();
    {
        const char *p = "/images/disk2.img";
        sparse_image(P(p), 200u << 20);
        /* sfdisk "succeeds" but writes nothing */
        CHECK(call(st, &kRoot, "aipc1 partition /images/disk2.img execute confirm=/images/disk2.img") == AIPC_E_FAILED && has("does not verify"), "partition: success exit but no table on disk -> REPORTED as a failure (verification is independent)");
        CHECK(run_calls == 1 && strstr(run_argv[0], "/tools/sfdisk") && strcmp(run_argv[1], "--quiet") == 0 && strcmp(run_argv[2], "--wipe") == 0 && strcmp(run_argv[3], "always") == 0 &&
              strcmp(run_argv[4], "--wipe-partitions") == 0 && strcmp(run_argv[5], "always") == 0 && strstr(run_argv[6], "/images/disk2.img") && run_argc == 7, "sfdisk argv: --quiet --wipe always --wipe-partitions always IMAGE, no shell");
        CHECK(strncmp(run_input, "label: gpt\n", 11) == 0 && strstr(run_input, "type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, name=\"aether-root\"\n") != NULL, "sfdisk script: 'label: gpt' first, the root partition (rest of the disk) last");
    }
    reset(); exit_default = 1; snprintf(run_output, sizeof(run_output), "sfdisk: cannot open device");
    CHECK(call(st, &kRoot, "aipc1 partition /images/disk2.img execute confirm=/images/disk2.img") == AIPC_E_FAILED && has("sfdisk failed (exit 1") && has("cannot open device"), "partition: sfdisk failing is reported with its output");

    /* ---- existing data gate ---- */
    reset();
    ext_image(P("/images/old.img"), 8 << 20);
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /images/old.img") == AIPC_OK && has("WARNING") && has("ext4 filesystem") && has("wipe-existing"), "dry run warns what would be destroyed (an ext4 filesystem)");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /images/old.img execute confirm=/images/old.img") == AIPC_E_DENIED && has("wipe-existing") && run_calls == 0, "existing filesystem: execute+confirm is NOT enough, wipe-existing is required");
    {
        GP one[] = { { STORAGE_GUID_LINUX, 2048, 8000, "x" } };
        make_gpt(P("/images/gpt.img"), 200u << 20, one, 1, 0, 0);
        CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /images/gpt.img") == AIPC_OK && has("GPT partition table with 1 partition"), "dry run recognises an existing GPT");
        CHECK(call(st, &kRoot, "aipc1 partition /images/gpt.img execute confirm=/images/gpt.img") == AIPC_E_DENIED && has("wipe-existing") && run_calls == 0, "existing GPT: wipe-existing required to repartition");
        make_gpt(P("/images/gptbad.img"), 8 << 20, one, 1, 1, 0);
        CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /images/gptbad.img") == AIPC_OK && has("damaged GPT"), "dry run recognises a DAMAGED GPT (still data worth a warning)");
    }
    {
        unsigned char damaged_header[1024] = { 0 };
        memcpy(damaged_header + 512, "EFI PART", 8);
        wfile(P("/dev/vdf1"), damaged_header, sizeof(damaged_header), 0644);
        CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /dev/vdf1") == AIPC_OK && !has("damaged GPT") && !has("WARNING"),
              "partition with a damaged GPT-like header is not mistaken for a disk partition table");
        ext_image(P("/dev/vdf1"), 8 << 20);
        CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /dev/vdf1") == AIPC_OK && has("ext4 filesystem") && has("wipe-existing"),
              "existing filesystem on a partition still requires wipe-existing");
    }
    {
        unsigned char *b = calloc(1, 8 << 20); b[510] = 0x55; b[511] = 0xAA; b[446 + 4] = 0x83; wfile(P("/images/mbr.img"), b, 8 << 20, 0644); free(b);
        CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /images/mbr.img") == AIPC_OK && has("MBR partition table"), "dry run recognises an MBR table");
        b = calloc(1, 8 << 20); b[510] = 0x55; b[511] = 0xAA; wfile(P("/images/mbr0.img"), b, 8 << 20, 0644); free(b);
        CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /images/mbr0.img") == AIPC_OK && !has("WARNING"), "a boot-signature with an empty partition table is not 'data'");
    }
    sparse_image(P("/images/blank.img"), 40u << 20);
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /images/blank.img") == AIPC_OK && !has("WARNING") && !has("wipe-existing"), "blank image: no destruction warning");

    /* ---- mkfs execution: exact argv, label, verification ---- */
    reset();
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /images/blank.img execute confirm=/images/blank.img") == AIPC_E_FAILED && has("does not identify as ext4"), "mkfs: success exit but nothing written -> failure reported (verified by reading the device back)");
    CHECK(run_calls == 1 && strstr(run_argv[0], "/tools/mke2fs") && strcmp(run_argv[1], "-t") == 0 && strcmp(run_argv[2], "ext4") == 0 && strcmp(run_argv[3], "-F") == 0 && strcmp(run_argv[4], "-q") == 0 &&
          strcmp(run_argv[5], "-L") == 0 && strcmp(run_argv[6], "aether") == 0 && strstr(run_argv[7], "/images/blank.img") && run_argc == 8, "mkfs ext4 argv: mke2fs -t ext4 -F -q -L aether IMAGE");
    reset();
    CHECK(call(st, &kRoot, "aipc1 mkfs esp /images/blank.img label=BOOT execute confirm=/images/blank.img") == AIPC_E_FAILED, "mkfs esp: nothing written -> failure");
    CHECK(strstr(run_argv[0], "/tools/mkfs.fat") && strcmp(run_argv[1], "-F") == 0 && strcmp(run_argv[2], "32") == 0 && strcmp(run_argv[3], "-n") == 0 && strcmp(run_argv[4], "BOOT") == 0 && run_argc == 6, "mkfs esp argv: mkfs.fat -F 32 -n BOOT IMAGE");
    reset();
    CHECK(call(st, &kRoot, "aipc1 mkfs swap /images/blank.img execute confirm=/images/blank.img") == AIPC_E_FAILED, "mkfs swap: nothing written -> failure");
    CHECK(strstr(run_argv[0], "/tools/mkswap") && strcmp(run_argv[1], "-L") == 0 && strcmp(run_argv[2], "aether-swap") == 0 && run_argc == 4, "mkfs swap argv: mkswap -L aether-swap IMAGE");
    blank_image(P("/images/small.img"), 8 << 20);
    CHECK(call(st, &kRoot, "aipc1 mkfs esp /images/small.img") == AIPC_E_INVALID_ARG && has("minimum 33 MiB"), "mkfs esp: under 33 MiB refused (FAT32 cannot exist there)");

    /* emulated formatters: the fake runner writes what the real tool would, so the verification path succeeds */
    {
        blank_image(P("/images/f.img"), 40 << 20);
        reset(); run_hook = hook_mkfs;
        CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /images/f.img execute confirm=/images/f.img") == AIPC_OK && has("formatted /images/f.img as ext4 and verified it"), "mkfs ext4 executed and VERIFIED");
        CHECK(call(st, &kRoot, "aipc1 mkfs esp /images/f.img execute confirm=/images/f.img wipe-existing") == AIPC_OK && has("verified"), "mkfs esp executed and verified (existing fs destroyed only with wipe-existing)");
        CHECK(call(st, &kRoot, "aipc1 mkfs swap /images/f.img execute confirm=/images/f.img wipe-existing") == AIPC_OK && has("verified"), "mkfs swap executed and verified");
        reset(); run_hook = hook_mkfs;
        CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /images/f.img execute confirm=/images/f.img") == AIPC_E_DENIED && run_calls == 0, "a second mkfs on the now-formatted image needs wipe-existing again");
    }
    {
        /* emulated sfdisk: honour the script exactly (sizes in MiB, 1 MiB alignment) by writing a GPT */
        reset(); sparse_image(P("/images/p.img"), 400u << 20); run_hook = hook_sfdisk;
        CHECK(call(st, &kRoot, "aipc1 partition /images/p.img esp=100M swap=64M execute confirm=/images/p.img") == AIPC_OK && has("GPT written and verified (3 partitions"), "partition executed: GPT written and VERIFIED by the independent reader (3 partitions)");
        CHECK(strstr(run_input, "label: gpt\nsize=100MiB, type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B, name=\"EFI System\"\nsize=64MiB, type=0657FD6D-A4AB-43C4-84E5-0933C84B4F4F, name=\"swap\"\ntype=0FC63DAF-8483-4772-8E79-3D69D8477DE4, name=\"aether-root\"\n") != NULL, "sfdisk script is exactly the planned layout with explicit type GUIDs");
        CHECK(has("attach it with a loop device"), "image mode: tells how to reach the partitions");
        reset(); sparse_image(P("/images/p2.img"), 400u << 20); run_hook = hook_sfdisk;
        CHECK(call(st, &kRoot, "aipc1 partition /images/p2.img execute confirm=/images/p2.img") == AIPC_OK && has("1 partition"), "partition with only the root partition");
        {
            static StorageGpt g;
            CHECK(storage_gpt_read(P("/images/p2.img"), &g, err, sizeof(err)) == 0 && g.nparts == 1 && strcmp(g.parts[0].type_guid, STORAGE_GUID_LINUX) == 0, "the table on disk is the planned one");
        }
        {
            /* an sfdisk that writes the WRONG layout (swap instead of the ESP) must be caught */
            reset(); sparse_image(P("/images/p3.img"), 400u << 20); run_hook = hook_sfdisk_wrong;
            CHECK(call(st, &kRoot, "aipc1 partition /images/p3.img esp=100M execute confirm=/images/p3.img") == AIPC_E_FAILED && has("does not match the plan"), "a table that differs from the plan (wrong type GUID) is reported as a failure");
        }
    }

    /* ---- image-file gates ---- */
    reset();
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /images/nonexistent.img") == AIPC_E_DENIED && has("nonexistent.img"), "image: a file that does not exist is refused (never created)");
    symlink(P("/images/blank.img"), P("/images/sym.img"));
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /images/sym.img") == AIPC_E_DENIED && has("not a regular file"), "image: a symbolic link is refused");
    mk("/images/adir");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /images/adir") == AIPC_E_DENIED && has("not a regular file"), "image: a directory is refused");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /proc/self/mountinfo") == AIPC_E_DENIED && has("not an image file"), "image: /proc paths refused");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /sys/block/vdb/size") == AIPC_E_DENIED && has("not an image file"), "image: /sys paths refused");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /dev/null") == AIPC_E_NOT_FOUND, "/dev/null is not a block device in sysfs: not found, refused");
    wfile(P("/images/tiny.img"), "x", 1, 0644);
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /images/tiny.img") == AIPC_E_DENIED && has("smaller than 4 MiB"), "image: under 4 MiB refused");
    /* a loop device backing the image is mounted -> the image counts as mounted */
    mk("/sys/block/loop3"); mk("/sys/block/loop3/loop"); wstr("/sys/block/loop3/size", "131072\n", 0644); wstr("/sys/block/loop3/ro", "0\n", 0644);
    wstr("/sys/block/loop3/loop/backing_file", P("/images/blank.img"), 0644);
    set_mi("22 1 8:1 / / rw - rootfs rootfs rw\n50 22 7:3 / /mnt/loop rw - ext4 /dev/loop3 rw\n");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /images/blank.img") == AIPC_E_DENIED && has("is mounted at /mnt/loop"), "image attached to a loop device that is MOUNTED is refused");
    set_mi("22 1 8:1 / / rw - rootfs rootfs rw\n");
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /images/blank.img") == AIPC_OK, "the same image is fine once the loop device is no longer mounted");
    wstr("/proc/swaps", "Filename Type Size Used Priority\n/dev/loop3 partition 1000 0 -2\n", 0644);
    CHECK(call(st, &kRoot, "aipc1 mkfs ext4 /images/blank.img") == AIPC_E_DENIED && has("swap"), "image attached to a loop device used as swap is refused");
    wstr("/proc/swaps", "Filename Type Size Used Priority\n", 0644);

    /* ---- the methods are registered with the right ACLs ---- */
    {
        const AipcService *sv = storage_service();
        struct { const char *m; AipcAcl a; } want[] = { { "fstab", AIPC_ACL_ANY }, { "degraded", AIPC_ACL_ANY }, { "mount-all", AIPC_ACL_ROOT }, { "umount-all", AIPC_ACL_ROOT },
            { "fsck", AIPC_ACL_ROOT }, { "partition", AIPC_ACL_ROOT }, { "mkfs", AIPC_ACL_ROOT }, { "status", AIPC_ACL_ANY }, { "mount", AIPC_ACL_ROOT } };
        for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
            int found = 0; char nm[80];
            for (size_t k = 0; k < sv->nmethods; k++) if (strcmp(sv->methods[k].name, want[i].m) == 0 && sv->methods[k].acl == want[i].a) found = 1;
            snprintf(nm, sizeof(nm), "ACL: %s is %s", want[i].m, want[i].a == AIPC_ACL_ANY ? "any" : "root");
            CHECK(found, nm);
        }
    }

    storage_free(st);
    printf("\nP1 STORAGE: %d checks, %d failure(s)\n", checks, failures);
    if (failures) { printf("%d FAILURE(S)\n", failures); return 1; }
    puts("ALL PASSED (0 failures)");
    return 0;
}
