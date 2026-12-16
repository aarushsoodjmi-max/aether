/* Unit tests, Phase 1 (P1.5 + P1.6): bootloader configuration, command-line editing, entries, deterministic grub.cfg rendering
 * (golden files under tests/golden/boot), validation, atomic regeneration with backup, kernel retention (N-1) with content-addressed
 * names, and the `grub-install` command lines. Everything runs on strings or in a temporary directory tree with a fake runner:
 * no GRUB, no device, no root. Built with ASan+UBSan and -Werror; run from the repository root (make unit). */
#define _GNU_SOURCE
#include "../src/boot/boot.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(c, n) do { checks++; if (c) printf("PASS: %s\n", n); else { printf("FAIL: %s\n", n); failures++; } } while (0)

#define UUID "0a1b2c3d-1111-2222-3333-444455556666"
static char root[] = "/tmp/aether-boot-XXXXXX";
static int g_run_exit, g_run_calls;
static char g_run_argv0[256];

static char *P(const char *rel) { static char b[8][512]; static int i; i = (i + 1) % 8; snprintf(b[i], 512, "%s%s", root, rel); return b[i]; }
static void wfile(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd < 0 || write(fd, s, strlen(s)) != (ssize_t)strlen(s)) { perror(path); exit(2); }
    close(fd);
}
static void mkp(const char *rel) { char cmd[600]; snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", P(rel)); if (system(cmd) != 0) exit(2); }
static char *slurp(const char *path)
{
    static char buf[65536];
    FILE *f = fopen(path, "r");
    size_t n;
    if (!f) return NULL;
    n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = '\0';
    fclose(f);
    return buf;
}
static int exists(const char *rel) { struct stat st; return stat(P(rel), &st) == 0; }
static int fake_run(const char *const *argv, const char *input, int timeout_ms, StorageRunResult *res)
{
    (void)input; (void)timeout_ms;
    memset(res, 0, sizeof(*res));
    res->exit_code = g_run_exit;
    snprintf(res->output, sizeof(res->output), "fake output");
    snprintf(g_run_argv0, sizeof(g_run_argv0), "%s", argv[0]);
    g_run_calls++;
    return 0;
}

static void full_conf(BootConf *c)
{
    boot_conf_defaults(c);
    c->timeout = 5;
    snprintf(c->serial, sizeof(c->serial), "ttyS0,115200");
    snprintf(c->root_spec, sizeof(c->root_spec), "UUID=" UUID);
    snprintf(c->cmdline, sizeof(c->cmdline), "quiet loglevel=3");
    snprintf(c->kernel, sizeof(c->kernel), "/boot/aether/vmlinuz-111111111111");
    snprintf(c->initrd, sizeof(c->initrd), "/boot/aether/initramfs-222222222222.img");
    snprintf(c->prev_kernel, sizeof(c->prev_kernel), "/boot/aether/vmlinuz-333333333333");
    snprintf(c->prev_initrd, sizeof(c->prev_initrd), "/boot/aether/initramfs-444444444444.img");
}

static void minimal_conf(BootConf *c)
{
    boot_conf_defaults(c);
    c->timeout = 0;
    snprintf(c->default_id, sizeof(c->default_id), "aether-rescue");
    snprintf(c->root_spec, sizeof(c->root_spec), "LABEL=aether-root");
    snprintf(c->kernel, sizeof(c->kernel), "/boot/aether/vmlinuz-aaaaaaaaaaaa");
    snprintf(c->initrd, sizeof(c->initrd), "/boot/aether/initramfs-bbbbbbbbbbbb.img");
}

static void test_validators(void)
{
    CHECK(boot_valid_root_spec("UUID=" UUID) && boot_valid_root_spec("LABEL=aether-root"), "validators: UUID= and LABEL= root specs");
    CHECK(!boot_valid_root_spec("/dev/sda1") && !boot_valid_root_spec("UUID=") && !boot_valid_root_spec("UUID=a b") && !boot_valid_root_spec("PARTUUID=1"),
          "validators: device paths, empty, spaces and PARTUUID are not root specs");
    CHECK(!boot_valid_root_spec("UUID=a\"b") && !boot_valid_root_spec("LABEL=a;b") && !boot_valid_root_spec("LABEL=0123456789abcdefX"),
          "validators: quotes, shell metacharacters and an over-long LABEL are refused");
    CHECK(boot_valid_serial("") && boot_valid_serial("ttyS0,115200") && boot_valid_serial("ttyS3,9600"), "validators: serial specs");
    CHECK(!boot_valid_serial("ttyS4,115200") && !boot_valid_serial("ttyS0,12345") && !boot_valid_serial("ttyS0") && !boot_valid_serial("tty0,9600"),
          "validators: bad serial port or speed refused");
    CHECK(boot_valid_boot_path("/boot/aether/vmlinuz-abc") && !boot_valid_boot_path("/etc/passwd") && !boot_valid_boot_path("/boot/../etc/x") &&
          !boot_valid_boot_path("/boot/a b") && !boot_valid_boot_path("/boot/"), "validators: kernel paths must stay under /boot");
    CHECK(boot_valid_id("aether-rescue") && !boot_valid_id("") && !boot_valid_id("Aether") && !boot_valid_id("a b") && !boot_valid_id("a\"b"), "validators: entry ids");
    CHECK(boot_valid_param("quiet") && boot_valid_param("console=ttyS0,115200") && !boot_valid_param("a;b") && !boot_valid_param("a\"b") &&
          !boot_valid_param("$x") && !boot_valid_param("-x") && !boot_valid_param("a b") && !boot_valid_param("a{b}"), "validators: kernel parameter characters");
    CHECK(boot_param_reserved("root=/dev/sda1") && boot_param_reserved("ro") && boot_param_reserved("rootflags=ro") && boot_param_reserved("aether.target=rescue") &&
          boot_param_reserved("aether.entry=x") && !boot_param_reserved("quiet") && !boot_param_reserved("rootwait") && !boot_param_reserved("root_x=1"),
          "validators: exactly the keys Aether manages are reserved");
}

static void test_cmdline(void)
{
    char c[BOOT_CMDLINE_MAX + 1] = "", err[200];

    CHECK(boot_cmdline_normalize("  quiet   loglevel=3 ", c, sizeof(c), err, sizeof(err)) == 0 && strcmp(c, "quiet loglevel=3") == 0, "cmdline: normalize collapses whitespace");
    CHECK(boot_cmdline_normalize("quiet root=/dev/sda1", c, sizeof(c), err, sizeof(err)) != 0 && strstr(err, "root") != NULL, "cmdline: a reserved key is refused and named");
    CHECK(boot_cmdline_normalize("quiet a;b", c, sizeof(c), err, sizeof(err)) != 0, "cmdline: a bad character is refused");
    CHECK(boot_cmdline_normalize("", c, sizeof(c), err, sizeof(err)) == 0 && c[0] == '\0', "cmdline: empty is fine");
    snprintf(c, sizeof(c), "quiet");
    CHECK(boot_cmdline_add(c, sizeof(c), "loglevel=3", err, sizeof(err)) == 0 && strcmp(c, "quiet loglevel=3") == 0, "cmdline: add appends");
    CHECK(boot_cmdline_add(c, sizeof(c), "loglevel=7", err, sizeof(err)) == 0 && strcmp(c, "quiet loglevel=7") == 0, "cmdline: KEY=VALUE replaces the earlier KEY=");
    CHECK(boot_cmdline_add(c, sizeof(c), "quiet", err, sizeof(err)) == 0 && strcmp(c, "quiet loglevel=7") == 0, "cmdline: a duplicate flag is added once");
    CHECK(boot_cmdline_add(c, sizeof(c), "console=tty0", err, sizeof(err)) == 0 && boot_cmdline_add(c, sizeof(c), "console=ttyS0,115200", err, sizeof(err)) == 0 &&
          strcmp(c, "quiet loglevel=7 console=tty0 console=ttyS0,115200") == 0, "cmdline: console= may repeat");
    CHECK(boot_cmdline_add(c, sizeof(c), "ro", err, sizeof(err)) != 0 && boot_cmdline_add(c, sizeof(c), "aether.entry=x", err, sizeof(err)) != 0,
          "cmdline: add refuses reserved parameters");
    CHECK(boot_cmdline_remove(c, "quiet") == 1 && strcmp(c, "loglevel=7 console=tty0 console=ttyS0,115200") == 0, "cmdline: remove an exact token");
    CHECK(boot_cmdline_remove(c, "console") == 2 && strcmp(c, "loglevel=7") == 0, "cmdline: remove a bare key removes every KEY=... token");
    CHECK(boot_cmdline_remove(c, "absent") == 0 && strcmp(c, "loglevel=7") == 0, "cmdline: removing what is not there is not an error");
    {   /* length limit */
        char big[BOOT_CMDLINE_MAX + 1], p[64];
        int ok = 1;

        big[0] = '\0';
        for (int i = 0; i < 40 && ok; i++) {
            snprintf(p, sizeof(p), "param%02d=aaaaaaaaaa", i);
            ok = boot_cmdline_add(big, sizeof(big), p, err, sizeof(err)) == 0;
        }
        CHECK(!ok && strlen(big) <= BOOT_CMDLINE_MAX, "cmdline: growth stops at the limit and never overruns");
    }
}

static void test_conf(void)
{
    BootConf c, d;
    char text[4096], err[200], *golden = slurp("tests/golden/boot/bootloader-full.conf");
    int n;

    CHECK(golden != NULL, "conf: golden file is readable (run from the repository root)");
    if (!golden)
        return;
    full_conf(&c);
    n = boot_conf_format(&c, text, sizeof(text));
    CHECK(n > 0 && strcmp(text, golden) == 0, "conf: formatting matches the golden file byte for byte");
    CHECK(boot_conf_parse(golden, &d, err, sizeof(err)) == 0 && memcmp(&c, &d, sizeof(c)) == 0, "conf: parse(golden) reproduces the structure");
    {
        char again[4096];

        boot_conf_format(&d, again, sizeof(again));
        CHECK(strcmp(again, text) == 0, "conf: format is deterministic (parse then format is the identity)");
    }
    CHECK(boot_conf_parse("TIMEOUT=3\nTIMEOUT=4\n", &d, err, sizeof(err)) != 0 && strstr(err, "TIMEOUT") != NULL, "conf: a duplicate key is rejected");
    CHECK(boot_conf_parse("BOGUS=1\n", &d, err, sizeof(err)) != 0 && strstr(err, "BOGUS") != NULL, "conf: an unknown key is rejected");
    CHECK(boot_conf_parse("TIMEOUT=99\n", &d, err, sizeof(err)) != 0, "conf: TIMEOUT above 60 is rejected");
    CHECK(boot_conf_parse("TIMEOUT=-1\n", &d, err, sizeof(err)) != 0, "conf: a negative TIMEOUT is rejected");
    CHECK(boot_conf_parse("ROOT=/dev/sda1\n", &d, err, sizeof(err)) != 0, "conf: a device path as ROOT is rejected");
    CHECK(boot_conf_parse("CMDLINE=quiet\x01\n", &d, err, sizeof(err)) != 0, "conf: a control character is rejected");
    CHECK(boot_conf_parse("CMDLINE=root=/dev/sda1\n", &d, err, sizeof(err)) != 0, "conf: a reserved key in CMDLINE is rejected");
    CHECK(boot_conf_parse("KERNEL=/etc/shadow\n", &d, err, sizeof(err)) != 0, "conf: a kernel path outside /boot is rejected");
    CHECK(boot_conf_parse("no equals sign\n", &d, err, sizeof(err)) != 0, "conf: a line without = is rejected");
    CHECK(boot_conf_parse("", &d, err, sizeof(err)) == 0 && d.timeout == 3 && strcmp(d.default_id, "aether") == 0, "conf: an empty file is the defaults");
    CHECK(boot_conf_parse("# comment\n\nTIMEOUT=7\n", &d, err, sizeof(err)) == 0 && d.timeout == 7, "conf: comments and blank lines are skipped");
    full_conf(&c);
    snprintf(c.default_id, sizeof(c.default_id), "Bad Id");
    CHECK(boot_conf_validate(&c, err, sizeof(err)) != 0, "conf: validate rejects a bad DEFAULT");
}

static void test_entries_and_render(void)
{
    BootConf c;
    BootEntry e[BOOT_MAX_ENTRIES];
    char cfg[BOOT_CFG_MAX], err[200], *golden;
    int n;

    full_conf(&c);
    n = boot_entries(&c, e, err, sizeof(err));
    CHECK(n == 4 && strcmp(e[0].id, "aether") == 0 && strcmp(e[1].id, "aether-previous") == 0 && strcmp(e[2].id, "aether-rescue") == 0 &&
          strcmp(e[3].id, "aether-readonly") == 0, "entries: normal, previous, rescue, read-only in that order");
    CHECK(strstr(e[2].args, "aether.target=rescue") != NULL && strstr(e[0].args, "aether.target") == NULL, "entries: only the rescue entry selects the rescue target");
    CHECK(strstr(e[3].args, "rootflags=ro ro") != NULL && strstr(e[0].args, "rootflags") == NULL, "entries: only the read-only entry mounts root read-only");
    CHECK(strcmp(e[1].kernel, "/boot/aether/vmlinuz-333333333333") == 0 && strcmp(e[2].kernel, c.kernel) == 0, "entries: previous uses the N-1 pair, rescue the current one");
    CHECK(strstr(e[0].args, "aether.entry=aether") != NULL && strstr(e[1].args, "aether.entry=aether-previous") != NULL, "entries: every entry names itself for evidence");
    c.prev_kernel[0] = c.prev_initrd[0] = '\0';
    CHECK(boot_entries(&c, e, err, sizeof(err)) == 3, "entries: no previous pair means no previous entry");
    c.kernel[0] = '\0';
    CHECK(boot_entries(&c, e, err, sizeof(err)) == 0, "entries: no kernel means no entries");
    full_conf(&c);
    c.root_spec[0] = '\0';
    CHECK(boot_entries(&c, e, err, sizeof(err)) == -1 && strstr(err, "root") != NULL, "entries: a kernel without a root device is an error");

    full_conf(&c);
    golden = slurp("tests/golden/boot/grub-full.cfg");
    n = boot_render_cfg(&c, cfg, sizeof(cfg), err, sizeof(err));
    CHECK(golden && n > 0 && strcmp(cfg, golden) == 0, "render: full configuration (serial, fallback, previous) matches the golden grub.cfg");
    CHECK(boot_cfg_validate(cfg, &c, err, sizeof(err)) == 0, "render: the rendered configuration passes structural validation");
    {
        char again[BOOT_CFG_MAX];

        boot_render_cfg(&c, again, sizeof(again), err, sizeof(err));
        CHECK(strcmp(again, cfg) == 0, "render: rendering twice gives identical bytes");
    }
    minimal_conf(&c);
    golden = slurp("tests/golden/boot/grub-minimal.cfg");
    n = boot_render_cfg(&c, cfg, sizeof(cfg), err, sizeof(err));
    CHECK(golden && n > 0 && strcmp(cfg, golden) == 0, "render: minimal configuration (LABEL root, rescue default, no previous) matches the golden grub.cfg");
    CHECK(strstr(cfg, "fallback") == NULL, "render: no fallback unless the default is the normal entry with a previous kernel");

    full_conf(&c);
    snprintf(c.default_id, sizeof(c.default_id), "aether-readonly");
    n = boot_render_cfg(&c, cfg, sizeof(cfg), err, sizeof(err));
    CHECK(n > 0 && strstr(cfg, "set default=\"aether-readonly\"") != NULL && strstr(cfg, "fallback") == NULL, "render: DEFAULT selects any entry (pre-set default, no keystrokes)");
    snprintf(c.default_id, sizeof(c.default_id), "aether-previous");
    CHECK(boot_render_cfg(&c, cfg, sizeof(cfg), err, sizeof(err)) > 0 && strstr(cfg, "set default=\"aether-previous\"") != NULL, "render: the previous-kernel entry can be the default");
    c.prev_kernel[0] = c.prev_initrd[0] = '\0';
    CHECK(boot_render_cfg(&c, cfg, sizeof(cfg), err, sizeof(err)) < 0 && strstr(err, "aether-previous") != NULL, "render: a DEFAULT that names no entry is an error");
    full_conf(&c);
    CHECK(boot_render_cfg(&c, cfg, 200, err, sizeof(err)) < 0, "render: a too-small output buffer is an error, not a truncation");

    full_conf(&c);
    boot_render_cfg(&c, cfg, sizeof(cfg), err, sizeof(err));
    {
        char bad[BOOT_CFG_MAX + 64];
        char *p;

        snprintf(bad, sizeof(bad), "%s", cfg);
        p = strstr(bad, "}\n");
        if (p) *p = ' ';
        CHECK(boot_cfg_validate(bad, &c, err, sizeof(err)) != 0, "validate: an unbalanced brace is detected");
        snprintf(bad, sizeof(bad), "%s", cfg);
        p = strstr(bad, "set default=\"aether\"");
        if (p) p[13] = 'X';
        CHECK(boot_cfg_validate(bad, &c, err, sizeof(err)) != 0, "validate: a changed default line is detected");
        snprintf(bad, sizeof(bad), "%s\nchainloader +1\n", cfg);
        CHECK(boot_cfg_validate(bad, &c, err, sizeof(err)) != 0, "validate: an unexpected trailing command is detected");
    }
}

static void test_files(void)
{
    Boot b;
    BootConf c, loaded;
    BootOps ops = { fake_run };
    char err[300], msg[300], *cfg;
    int changed = -1;

    CHECK(boot_init(&b, root, &ops) == 0, "files: boot_init on a temporary root");
    mkp("/etc/aether"); mkp("/boot/aether"); mkp("/boot/grub");
    CHECK(boot_conf_load(&b, &c, err, sizeof(err)) == -2, "files: a missing bootloader.conf is reported as not configured (-2)");
    full_conf(&c);
    wfile(P("/boot/aether/vmlinuz-111111111111"), "k1"); wfile(P("/boot/aether/initramfs-222222222222.img"), "i1");
    wfile(P("/boot/aether/vmlinuz-333333333333"), "k0"); wfile(P("/boot/aether/initramfs-444444444444.img"), "i0");
    CHECK(boot_conf_save(&b, &c, err, sizeof(err)) == 0 && boot_conf_load(&b, &loaded, err, sizeof(err)) == 0 && memcmp(&c, &loaded, sizeof(c)) == 0,
          "files: save then load round-trips");
    c.timeout = 9;
    CHECK(boot_conf_save(&b, &c, err, sizeof(err)) == 0 && exists("/etc/aether/bootloader.conf.bak"), "files: saving over an existing file keeps a .bak");
    {
        BootConf old;
        char *t = slurp(P("/etc/aether/bootloader.conf.bak"));

        CHECK(t && boot_conf_parse(t, &old, err, sizeof(err)) == 0 && old.timeout == 5, "files: the backup holds the previous configuration");
    }

    c.timeout = 5;
    CHECK(boot_regenerate(&b, &c, &changed, err, sizeof(err)) == 0 && changed == 1 && exists("/boot/grub/grub.cfg"), "regenerate: writes grub.cfg");
    cfg = slurp(P("/boot/grub/grub.cfg"));
    CHECK(cfg && strcmp(cfg, slurp("tests/golden/boot/grub-full.cfg")) == 0, "regenerate: the file on disk is the golden grub.cfg");
    CHECK(!exists("/boot/grub/grub.cfg.new"), "regenerate: no staging file is left behind");
    CHECK(boot_regenerate(&b, &c, &changed, err, sizeof(err)) == 0 && changed == 0, "regenerate: identical input changes nothing");
    CHECK(!exists("/boot/grub/grub.cfg.bak"), "regenerate: no backup is made when nothing changes");
    snprintf(c.cmdline, sizeof(c.cmdline), "quiet");
    CHECK(boot_regenerate(&b, &c, &changed, err, sizeof(err)) == 0 && changed == 1 && exists("/boot/grub/grub.cfg.bak"), "regenerate: a change keeps the previous grub.cfg as .bak");
    CHECK(slurp(P("/boot/grub/grub.cfg.bak")) && strstr(slurp(P("/boot/grub/grub.cfg.bak")), "loglevel=3") != NULL, "regenerate: the backup is the previous content");

    {   /* failure leaves the working file alone */
        char before[BOOT_CFG_MAX];
        BootConf bad = c;

        snprintf(before, sizeof(before), "%s", slurp(P("/boot/grub/grub.cfg")));
        snprintf(bad.default_id, sizeof(bad.default_id), "nonexistent");
        CHECK(boot_regenerate(&b, &bad, &changed, err, sizeof(err)) != 0, "regenerate: an invalid configuration is refused");
        CHECK(strcmp(slurp(P("/boot/grub/grub.cfg")), before) == 0 && !exists("/boot/grub/grub.cfg.new"), "regenerate: the previous grub.cfg is untouched after a refusal");
        snprintf(bad.default_id, sizeof(bad.default_id), "aether");
        snprintf(bad.kernel, sizeof(bad.kernel), "/boot/aether/vmlinuz-999999999999");
        CHECK(boot_regenerate(&b, &bad, &changed, err, sizeof(err)) != 0 && strstr(err, "does not exist") != NULL, "regenerate: a missing kernel file is refused");
    }
    {   /* GRUB's own parser, when present, has the last word */
        char before[BOOT_CFG_MAX];

        snprintf(before, sizeof(before), "%s", slurp(P("/boot/grub/grub.cfg")));
        mkp("/grub/sbin"); mkp("/grub/bin");
        wfile(P("/grub/sbin/grub-install"), "#!/bin/sh\n"); wfile(P("/grub/bin/grub-script-check"), "#!/bin/sh\n");
        snprintf(b.grub_prefix, sizeof(b.grub_prefix), "%s", P("/grub"));
        g_run_exit = 1; g_run_calls = 0;
        snprintf(c.cmdline, sizeof(c.cmdline), "quiet debug");
        CHECK(boot_regenerate(&b, &c, &changed, err, sizeof(err)) != 0 && strstr(err, "grub-script-check") != NULL && g_run_calls == 1, "regenerate: grub-script-check rejecting the file refuses the update");
        CHECK(strcmp(slurp(P("/boot/grub/grub.cfg")), before) == 0 && !exists("/boot/grub/grub.cfg.new"), "regenerate: grub.cfg is unchanged after grub-script-check fails");
        g_run_exit = 0; g_run_calls = 0;
        CHECK(boot_regenerate(&b, &c, &changed, err, sizeof(err)) == 0 && changed == 1 && g_run_calls == 1 && strstr(g_run_argv0, "grub-script-check") != NULL,
              "regenerate: grub-script-check accepting the file lets it through");
        b.grub_prefix[0] = '\0';
    }

    (void)msg;
}

static void test_update_kernel(void)
{
    Boot b;
    BootOps ops = { fake_run };
    BootConf c;
    char err[300], msg[300];
    char r2[] = "/tmp/aether-boot2-XXXXXX";

    CHECK(mkdtemp(r2) != NULL, "update-kernel: second temporary root");
    boot_init(&b, r2, &ops);
    {
        char cmd[600], k1[700], i1[700], k2[700], i2[700], k3[700];

        snprintf(cmd, sizeof(cmd), "mkdir -p '%s/etc/aether' '%s/src'", r2, r2);
        if (system(cmd) != 0) exit(2);
        snprintf(k1, sizeof(k1), "%s/src/k1", r2); snprintf(i1, sizeof(i1), "%s/src/i1", r2);
        snprintf(k2, sizeof(k2), "%s/src/k2", r2); snprintf(i2, sizeof(i2), "%s/src/i2", r2);
        snprintf(k3, sizeof(k3), "%s/src/k3", r2);
        wfile(k1, "kernel one"); wfile(i1, "initramfs one"); wfile(k2, "kernel two"); wfile(i2, "initramfs two"); wfile(k3, "kernel three");

        CHECK(boot_update_kernel(&b, k1, i1, msg, sizeof(msg), err, sizeof(err)) == 0, "update-kernel: the first kernel installs even with no bootloader.conf yet");
        boot_conf_load(&b, &c, err, sizeof(err));
        CHECK(strncmp(c.kernel, "/boot/aether/vmlinuz-", 21) == 0 && strlen(c.kernel) == 33 && c.prev_kernel[0] == '\0', "update-kernel: content-addressed name, no previous yet");
        CHECK(strstr(msg, "no root set yet") != NULL, "update-kernel: without a root device grub.cfg is not written and the message says so");
        {
            char first_k[BOOT_PATH_MAX], path[700];

            snprintf(first_k, sizeof(first_k), "%s", c.kernel);
            snprintf(c.root_spec, sizeof(c.root_spec), "UUID=" UUID);
            boot_conf_save(&b, &c, err, sizeof(err));
            CHECK(boot_update_kernel(&b, k1, i1, msg, sizeof(msg), err, sizeof(err)) == 0 && strstr(msg, "already current") != NULL, "update-kernel: the same pair again is a no-op");
            CHECK(boot_update_kernel(&b, k2, i2, msg, sizeof(msg), err, sizeof(err)) == 0, "update-kernel: a second kernel installs");
            boot_conf_load(&b, &c, err, sizeof(err));
            CHECK(strcmp(c.prev_kernel, first_k) == 0 && strcmp(c.kernel, first_k) != 0, "update-kernel: the old current kernel became N-1");
            snprintf(path, sizeof(path), "%s/boot/grub/grub.cfg", r2);
            CHECK(slurp(path) && strstr(slurp(path), "aether-previous") != NULL && strstr(slurp(path), first_k) != NULL, "update-kernel: grub.cfg now offers the previous kernel");
            CHECK(strstr(slurp(path), "set fallback=\"aether-previous\"") != NULL, "update-kernel: with a previous kernel the normal entry falls back to it");
            CHECK(boot_update_kernel(&b, k3, i2, msg, sizeof(msg), err, sizeof(err)) == 0, "update-kernel: a third kernel installs");
            snprintf(path, sizeof(path), "%s%s", r2, first_k);
            CHECK(access(path, F_OK) != 0, "update-kernel: the N-2 kernel file was removed (exactly N and N-1 are kept)");
            boot_conf_load(&b, &c, err, sizeof(err));
            snprintf(path, sizeof(path), "%s%s", r2, c.prev_kernel);
            CHECK(access(path, F_OK) == 0, "update-kernel: the N-1 kernel file is still there");
            snprintf(path, sizeof(path), "%s/boot/aether/initramfs-%s", r2, "unmanaged.img");
            wfile(path, "x");
            snprintf(path, sizeof(path), "%s/boot/aether/vmlinuz-custom", r2);
            wfile(path, "x");
            CHECK(boot_update_kernel(&b, k1, i1, msg, sizeof(msg), err, sizeof(err)) == 0, "update-kernel: rolling back to an older pair works");
            CHECK(access(path, F_OK) == 0, "update-kernel: files that do not carry the managed name pattern are never deleted");
        }
    }
    CHECK(boot_update_kernel(&b, "/nonexistent/kernel", "/nonexistent/initrd", msg, sizeof(msg), err, sizeof(err)) != 0, "update-kernel: a missing source file is an error");
}

static void test_install_argv(void)
{
    Boot b;
    BootInstallOpts o;
    char buf[2048], err[200], argv0[300];
    const char *argv[16];
    int n;

    boot_init(&b, "/mnt/target", NULL);
    memset(&o, 0, sizeof(o));
    o.fw = BOOT_FW_BIOS;
    snprintf(o.disk, sizeof(o.disk), "/dev/loop7");
    CHECK(boot_install_argv(&b, "/opt/grub", &o, buf, sizeof(buf), argv, err, sizeof(err)) == 0, "grub-install argv: BIOS builds");
    n = 0; while (argv[n]) n++;
    snprintf(argv0, sizeof(argv0), "%s", argv[0]);
    CHECK(strcmp(argv0, "/opt/grub/sbin/grub-install") == 0 && strcmp(argv[1], "--target=i386-pc") == 0 && strcmp(argv[2], "--directory=/opt/grub/lib/grub/i386-pc") == 0 &&
          strcmp(argv[3], "--boot-directory=/mnt/target/boot") == 0 && strcmp(argv[n - 1], "/dev/loop7") == 0 && n == 6,
          "grub-install argv: BIOS i386-pc, own module directory, boot directory in the target, disk last");
    {
        int has_modules = 0;

        for (int i = 0; i < n; i++) if (strcmp(argv[i], "--modules=part_gpt ext2") == 0) has_modules = 1;
        CHECK(has_modules, "grub-install argv: part_gpt and ext2 are preloaded (GPT + ext4 root)");
    }
    o.fw = BOOT_FW_UEFI;
    CHECK(boot_install_argv(&b, "/opt/grub", &o, buf, sizeof(buf), argv, err, sizeof(err)) == 0, "grub-install argv: UEFI builds");
    n = 0; while (argv[n]) n++;
    {
        int removable = 0, nonvram = 0, efidir = 0;

        for (int i = 0; i < n; i++) {
            if (strcmp(argv[i], "--removable") == 0) removable = 1;
            if (strcmp(argv[i], "--no-nvram") == 0) nonvram = 1;
            if (strcmp(argv[i], "--efi-directory=/mnt/target/boot/efi") == 0) efidir = 1;
        }
        CHECK(strcmp(argv[1], "--target=x86_64-efi") == 0 && removable && nonvram && efidir, "grub-install argv: UEFI x86_64-efi, --removable --no-nvram, ESP at /boot/efi of the target");
        CHECK(strcmp(argv[2], "--directory=/opt/grub/lib/grub/x86_64-efi") == 0, "grub-install argv: UEFI uses the pinned build's module directory");
    }
    o.fw = (BootFirmware)0;
    CHECK(boot_install_argv(&b, "/opt/grub", &o, buf, sizeof(buf), argv, err, sizeof(err)) != 0, "grub-install argv: no firmware is refused");
    o.fw = BOOT_FW_BIOS; o.disk[0] = '\0';
    CHECK(boot_install_argv(&b, "/opt/grub", &o, buf, sizeof(buf), argv, err, sizeof(err)) != 0, "grub-install argv: BIOS without --disk is refused");
    snprintf(o.disk, sizeof(o.disk), "/dev/loop7");
    CHECK(boot_install_argv(&b, "/opt/grub", &o, buf, 40, argv, err, sizeof(err)) != 0, "grub-install argv: a too-small buffer is an error");
}

static void test_install_gates(void)
{
    Boot b;
    BootInstallOpts o;
    BootOps ops = { fake_run };
    char err[300];
    FILE *devnull = fopen("/dev/null", "w");

    boot_init(&b, root, &ops);
    mkp("/grubi/sbin");
    wfile(P("/grubi/sbin/grub-install"), "#!/bin/sh\n");
    snprintf(b.grub_prefix, sizeof(b.grub_prefix), "%s", P("/grubi"));
    memset(&o, 0, sizeof(o));
    o.fw = BOOT_FW_UEFI;
    g_run_calls = 0;
    CHECK(boot_install(&b, &o, devnull, err, sizeof(err)) != 0 && strstr(err, "/boot/efi") != NULL && g_run_calls == 0, "install: UEFI without a mounted ESP directory is refused before anything runs");
    mkp("/boot/efi");
    CHECK(boot_install(&b, &o, devnull, err, sizeof(err)) == 0 && g_run_calls == 0, "install: dry run succeeds and runs nothing");
    o.execute = 1;
    g_run_exit = 1;
    CHECK(boot_install(&b, &o, devnull, err, sizeof(err)) != 0 && g_run_calls == 1 && strstr(err, "grub-install failed") != NULL, "install: a failing grub-install is reported");
    g_run_exit = 0; g_run_calls = 0;
    CHECK(boot_install(&b, &o, devnull, err, sizeof(err)) != 0 && strstr(err, "BOOTX64.EFI") != NULL, "install: success without BOOTX64.EFI on the ESP is NOT accepted (independent witness)");
    mkp("/boot/efi/EFI/BOOT");
    {
        unsigned char pe[70000];
        FILE *f;

        memset(pe, 0, sizeof(pe));
        pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x80; memcpy(pe + 0x80, "PE\0\0", 4);
        f = fopen(P("/boot/efi/EFI/BOOT/BOOTX64.EFI"), "w");
        fwrite(pe, 1, sizeof(pe), f);
        fclose(f);
    }
    CHECK(boot_verify_uefi(&b, err, sizeof(err)) == 0, "verify-uefi: a PE image of plausible size is accepted");
    {
        FILE *f = fopen(P("/boot/efi/EFI/BOOT/BOOTX64.EFI"), "w");

        fwrite("MZ", 1, 2, f);
        fclose(f);
        CHECK(boot_verify_uefi(&b, err, sizeof(err)) != 0, "verify-uefi: a tiny file is rejected");
        f = fopen(P("/boot/efi/EFI/BOOT/BOOTX64.EFI"), "w");
        for (int i = 0; i < 70000; i++) fputc('x', f);
        fclose(f);
        CHECK(boot_verify_uefi(&b, err, sizeof(err)) != 0, "verify-uefi: a big file without a PE header is rejected");
    }
    o.fw = BOOT_FW_BIOS;
    snprintf(o.disk, sizeof(o.disk), "%s", P("/not-a-block-device"));
    wfile(P("/not-a-block-device"), "x");
    o.execute = 0;
    CHECK(boot_install(&b, &o, devnull, err, sizeof(err)) != 0 && strstr(err, "not a block device") != NULL, "install: BIOS refuses a target that is not a block device");
    b.grub_prefix[0] = '\0';
    {
        Boot nb;

        boot_init(&nb, root, &ops);
        snprintf(nb.grub_prefix, sizeof(nb.grub_prefix), "%s", P("/nowhere"));
        o.fw = BOOT_FW_UEFI;
        CHECK(boot_install(&nb, &o, devnull, err, sizeof(err)) != 0 && strstr(err, "grub-install") != NULL, "install: a missing GRUB prefix fails closed with a message");
    }
    fclose(devnull);
}

static void test_cli(void)
{
    char *argv[6];
    int rc;
    FILE *old_out;

    (void)old_out;
    rc = aether_boot_command(root, "notboot", 0, argv);
    CHECK(rc == -1, "cli: another command is not boot's business (-1)");
    argv[0] = (char *)"bogus";
    CHECK(aether_boot_command(root, "boot", 1, argv) == 2, "cli: an unknown subcommand is a usage error (2)");
    argv[0] = (char *)"cmdline"; argv[1] = (char *)"add"; argv[2] = (char *)"root=/dev/sda1";
    CHECK(aether_boot_command(root, "boot", 3, argv) == 1, "cli: adding a reserved parameter fails (1)");
    argv[0] = (char *)"cmdline"; argv[1] = (char *)"add"; argv[2] = (char *)"quiet";
    CHECK(aether_boot_command(root, "boot", 3, argv) == 0, "cli: adding a parameter before any kernel only saves the configuration (0)");
    {
        BootConf c;
        Boot b;
        char err[200];

        boot_init(&b, root, NULL);
        CHECK(boot_conf_load(&b, &c, err, sizeof(err)) == 0 && strstr(c.cmdline, "quiet") != NULL, "cli: the parameter is in bootloader.conf");
    }
    argv[0] = (char *)"default"; argv[1] = (char *)"Bad Id";
    CHECK(aether_boot_command(root, "boot", 2, argv) == 1, "cli: an invalid default id is refused (1)");
    argv[0] = (char *)"timeout"; argv[1] = (char *)"61";
    CHECK(aether_boot_command(root, "boot", 2, argv) == 1, "cli: a timeout above 60 is refused (1)");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);   /* keep the output of a crashing check visible */
    if (!mkdtemp(root)) { perror("mkdtemp"); return 2; }
    test_validators();
    test_cmdline();
    test_conf();
    test_entries_and_render();
    test_files();
    test_update_kernel();
    test_install_argv();
    test_install_gates();
    test_cli();
    {
        char cmd[600];

        snprintf(cmd, sizeof(cmd), "rm -rf -- '%s' /tmp/aether-boot2-*", root);
        if (system(cmd) != 0) fprintf(stderr, "cleanup failed\n");
    }
    printf("\nBOOT: %d checks, %d failure(s)\n", checks, failures);
    if (failures) { printf("%d FAILURE(S)\n", failures); return 1; }
    puts("ALL PASSED (0 failures)");
    return 0;
}
