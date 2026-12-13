/* boot_cli.c - `aether boot ...`: inspect and change the bootloader configuration, regenerate grub.cfg, install GRUB. */
#define _GNU_SOURCE
#include "boot.h"

#include <stdlib.h>
#include <string.h>

enum { RC_OK = 0, RC_FAIL = 1, RC_USAGE = 2 };

void aether_boot_usage(FILE *o)
{
    fputs("  boot status                              configuration, entries, grub.cfg state\n"
          "  boot entries                             the menu entries and their command lines\n"
          "  boot cmdline [show]                      the common kernel command line\n"
          "  boot cmdline set \"PARAMS\"                replace it (reserved: root rootflags ro rw aether.target aether.entry)\n"
          "  boot cmdline add PARAM | remove PARAM    edit one parameter (KEY=VALUE replaces KEY=)\n"
          "  boot default [ID]                        show or set the default entry (aether, aether-previous, aether-rescue, aether-readonly)\n"
          "  boot timeout [SECONDS]                   show or set the menu timeout (0-60)\n"
          "  boot root [UUID=..|LABEL=..]             show or set the root device spec\n"
          "  boot serial [ttyS0,115200|off]           GRUB menu on a serial port\n"
          "  boot update-kernel KERNEL INITRD         install a new pair; the old one becomes aether-previous\n"
          "  boot regenerate                          re-render /boot/grub/grub.cfg from the configuration\n"
          "  boot install --firmware bios|uefi [--disk /dev/X] [--execute [--confirm /dev/X]]   (dry run by default)\n", o);
}

/* A missing file is the default configuration (the file is created on the first change). */
static int load(const Boot *b, BootConf *c, char *err, size_t n)
{
    int rc = boot_conf_load(b, c, err, n);

    if (rc == -2) {
        boot_conf_defaults(c);
        return 0;
    }
    return rc;
}

static int fail(const char *err)
{
    fprintf(stderr, "aether boot: %s\n", err);
    return RC_FAIL;
}

/* Save the configuration, and re-render grub.cfg when the system can boot (there is a root and a kernel). */
static int commit(const Boot *b, const BootConf *c, char *err, size_t n)
{
    int changed = 0, bootable = c->root_spec[0] && c->kernel[0];
    char cfg[BOOT_CFG_MAX];

    if (boot_conf_validate(c, err, n) != 0)
        return -1;
    if (bootable && boot_render_cfg(c, cfg, sizeof(cfg), err, n) < 0)
        return -1;                                  /* a change that cannot be rendered is never saved */
    if (boot_conf_save(b, c, err, n) != 0)
        return -1;
    if (bootable) {
        if (boot_regenerate(b, c, &changed, err, n) != 0)
            return -1;
        printf("grub.cfg %s\n", changed ? "regenerated" : "unchanged");
    } else {
        printf("configuration saved (grub.cfg is written once a root device and a kernel are set)\n");
    }
    return 0;
}

static int cmd_entries(const Boot *b, const BootConf *c)
{
    BootEntry e[BOOT_MAX_ENTRIES];
    char err[160];
    int n = boot_entries(c, e, err, sizeof(err));

    (void)b;
    if (n < 0)
        return fail(err);
    if (n == 0) {
        printf("no entries yet (no kernel installed)\n");
        return RC_OK;
    }
    for (int i = 0; i < n; i++)
        printf("%s%-16s %s\n    linux %s %s\n    initrd %s\n", strcmp(e[i].id, c->default_id) == 0 ? "* " : "  ", e[i].id, e[i].title,
               e[i].kernel, e[i].args, e[i].initrd);
    return RC_OK;
}

static int cmd_cmdline(const Boot *b, BootConf *c, int argc, char **argv)
{
    char err[200], tmp[BOOT_CMDLINE_MAX + 1];
    const char *sub = argc > 0 ? argv[0] : "show";

    if (strcmp(sub, "show") == 0 && argc <= 1) {
        printf("%s\n", c->cmdline);
        return RC_OK;
    }
    if (strcmp(sub, "set") == 0 && argc == 2) {
        if (boot_cmdline_normalize(argv[1], tmp, sizeof(tmp), err, sizeof(err)) != 0)
            return fail(err);
        boot_scpy(c->cmdline, sizeof(c->cmdline), tmp);
    } else if (strcmp(sub, "add") == 0 && argc == 2) {
        if (boot_cmdline_add(c->cmdline, sizeof(c->cmdline), argv[1], err, sizeof(err)) != 0)
            return fail(err);
    } else if (strcmp(sub, "remove") == 0 && argc == 2) {
        if (boot_cmdline_remove(c->cmdline, argv[1]) == 0) {
            printf("%s is not in the command line; nothing to do\n", argv[1]);
            return RC_OK;
        }
    } else {
        return RC_USAGE;
    }
    if (commit(b, c, err, sizeof(err)) != 0)
        return fail(err);
    printf("cmdline: %s\n", c->cmdline);
    return RC_OK;
}

static int cmd_scalar(const Boot *b, BootConf *c, const char *what, int argc, char **argv)
{
    char err[200];
    char *end;
    long v;

    if (argc > 1)
        return RC_USAGE;
    if (strcmp(what, "default") == 0) {
        if (argc == 0) { printf("%s\n", c->default_id); return RC_OK; }
        if (!boot_valid_id(argv[0])) return fail("not a valid entry id");
        boot_scpy(c->default_id, sizeof(c->default_id), argv[0]);
    } else if (strcmp(what, "timeout") == 0) {
        if (argc == 0) { printf("%d\n", c->timeout); return RC_OK; }
        v = strtol(argv[0], &end, 10);
        if (*argv[0] == '\0' || *end != '\0' || v < 0 || v > 60) return fail("timeout must be 0-60 seconds");
        c->timeout = (int)v;
    } else if (strcmp(what, "root") == 0) {
        if (argc == 0) { printf("%s\n", c->root_spec); return RC_OK; }
        if (!boot_valid_root_spec(argv[0])) return fail("root must be UUID=<uuid> or LABEL=<label>");
        boot_scpy(c->root_spec, sizeof(c->root_spec), argv[0]);
    } else {
        if (argc == 0) { printf("%s\n", c->serial[0] ? c->serial : "off"); return RC_OK; }
        if (strcmp(argv[0], "off") == 0) c->serial[0] = '\0';
        else if (!boot_valid_serial(argv[0])) return fail("serial must be ttyS<0-3>,<speed> or off");
        else boot_scpy(c->serial, sizeof(c->serial), argv[0]);
    }
    if (commit(b, c, err, sizeof(err)) != 0)
        return fail(err);
    return RC_OK;
}

static int cmd_install(const Boot *b, int argc, char **argv)
{
    BootInstallOpts o;
    char err[512];

    memset(&o, 0, sizeof(o));
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--firmware") == 0 && i + 1 < argc) {
            i++;
            if (strcmp(argv[i], "bios") == 0) o.fw = BOOT_FW_BIOS;
            else if (strcmp(argv[i], "uefi") == 0) o.fw = BOOT_FW_UEFI;
            else return RC_USAGE;
        } else if (strcmp(argv[i], "--disk") == 0 && i + 1 < argc) {
            boot_scpy(o.disk, sizeof(o.disk), argv[++i]);
        } else if (strcmp(argv[i], "--confirm") == 0 && i + 1 < argc) {
            boot_scpy(o.confirm, sizeof(o.confirm), argv[++i]);
        } else if (strcmp(argv[i], "--execute") == 0) {
            o.execute = 1;
        } else {
            return RC_USAGE;
        }
    }
    if (o.fw == 0)
        return RC_USAGE;
    if (boot_install(b, &o, stdout, err, sizeof(err)) != 0)
        return fail(err);
    return RC_OK;
}

static int cmd_update(const Boot *b, int argc, char **argv)
{
    char msg[256], err[300];

    if (argc != 2)
        return RC_USAGE;
    if (boot_update_kernel(b, argv[0], argv[1], msg, sizeof(msg), err, sizeof(err)) != 0)
        return fail(err);
    printf("%s\n", msg);
    return RC_OK;
}

static int cmd_regenerate(const Boot *b, const BootConf *c)
{
    char err[300];
    int changed = 0;

    if (boot_regenerate(b, c, &changed, err, sizeof(err)) != 0)
        return fail(err);
    printf("grub.cfg %s\n", changed ? "regenerated" : "unchanged");
    return RC_OK;
}

static int dispatch(const Boot *b, const char *sub, int argc, char **argv)
{
    BootConf c;
    char err[300];

    if (strcmp(sub, "install") == 0)
        return cmd_install(b, argc, argv);
    if (strcmp(sub, "update-kernel") == 0)
        return cmd_update(b, argc, argv);
    if (strcmp(sub, "status") == 0)
        return boot_status(b, stdout) == 0 ? RC_OK : RC_FAIL;
    if (load(b, &c, err, sizeof(err)) != 0)
        return fail(err);
    if (strcmp(sub, "entries") == 0)
        return cmd_entries(b, &c);
    if (strcmp(sub, "cmdline") == 0)
        return cmd_cmdline(b, &c, argc, argv);
    if (strcmp(sub, "regenerate") == 0 && argc == 0)
        return cmd_regenerate(b, &c);
    if (strcmp(sub, "default") == 0 || strcmp(sub, "timeout") == 0 || strcmp(sub, "root") == 0 || strcmp(sub, "serial") == 0)
        return cmd_scalar(b, &c, sub, argc, argv);
    return RC_USAGE;
}

int aether_boot_command(const char *root, const char *cmd, int argc, char **argv)
{
    Boot b;
    int rc;

    if (strcmp(cmd, "boot") != 0)
        return -1;
    if (argc < 1) {
        aether_boot_usage(stderr);
        return RC_USAGE;
    }
    if (boot_init(&b, root, NULL) != 0) {
        fprintf(stderr, "aether boot: root path too long\n");
        return RC_FAIL;
    }
    rc = dispatch(&b, argv[0], argc - 1, argv + 1);
    if (rc == RC_USAGE)
        aether_boot_usage(stderr);
    return rc;
}
