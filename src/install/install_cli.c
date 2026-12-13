/* install_cli.c - `aether install`. Dry run by default; see install.h. */
#define _GNU_SOURCE
#include "install.h"

#include <ctype.h>
#include <errno.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

void aether_install_usage(FILE *o)
{
    fputs("  install TARGET --firmware bios|uefi|both --rootfs DIR --kernel FILE --initramfs FILE\n"
          "          [--swap SIZE|0] [--esp SIZE] [--home SIZE] [--serial ttyS0,115200] [--cmdline \"PARAMS\"]\n"
          "          [--create-size SIZE]            make a new sparse image file of that size when TARGET does not exist\n"
          "          [--execute --confirm TARGET]    really install (TARGET = an image file or /dev/NAME, exactly as named)\n"
          "          [--wipe-existing]               allow destroying an existing partition table or filesystem\n", o);
}

/* "512M", "2G" -> MiB. 0 on error. */
static unsigned long long size_mib(const char *s)
{
    char *end;
    unsigned long long v;

    if (!isdigit((unsigned char)s[0]) || strlen(s) > 12)
        return 0;
    errno = 0;
    v = strtoull(s, &end, 10);
    if (errno || v == 0 || v > 1048576)
        return 0;
    if (strcmp(end, "M") == 0 || strcmp(end, "MiB") == 0) return v;
    if (strcmp(end, "G") == 0 || strcmp(end, "GiB") == 0) return v * 1024;
    return 0;
}

static int parse(int argc, char **argv, InstallOpts *o)
{
    int have_target = 0;

    install_opts_defaults(o);
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        int more = i + 1 < argc;

        if (strcmp(a, "--firmware") == 0 && more) {
            const char *v = argv[++i];

            if (strcmp(v, "bios") == 0) o->want_bios = 1;
            else if (strcmp(v, "uefi") == 0) o->want_uefi = 1;
            else if (strcmp(v, "both") == 0) o->want_bios = o->want_uefi = 1;
            else return -1;
        } else if (strcmp(a, "--rootfs") == 0 && more) snprintf(o->rootfs, sizeof(o->rootfs), "%s", argv[++i]);
        else if (strcmp(a, "--kernel") == 0 && more) snprintf(o->kernel, sizeof(o->kernel), "%s", argv[++i]);
        else if (strcmp(a, "--initramfs") == 0 && more) snprintf(o->initramfs, sizeof(o->initramfs), "%s", argv[++i]);
        else if (strcmp(a, "--serial") == 0 && more) snprintf(o->serial, sizeof(o->serial), "%s", argv[++i]);
        else if (strcmp(a, "--cmdline") == 0 && more) snprintf(o->cmdline, sizeof(o->cmdline), "%s", argv[++i]);
        else if (strcmp(a, "--confirm") == 0 && more) snprintf(o->confirm, sizeof(o->confirm), "%s", argv[++i]);
        else if (strcmp(a, "--swap") == 0 && more) {
            const char *v = argv[++i];

            o->swap_set = 1;
            if (strcmp(v, "0") != 0 && (o->swap_mib = size_mib(v)) == 0) return -1;
        } else if (strcmp(a, "--esp") == 0 && more) { if ((o->esp_mib = size_mib(argv[++i])) == 0) return -1; }
        else if (strcmp(a, "--home") == 0 && more) { if ((o->home_mib = size_mib(argv[++i])) == 0) return -1; }
        else if (strcmp(a, "--create-size") == 0 && more) { if ((o->create_mib = size_mib(argv[++i])) == 0) return -1; }
        else if (strcmp(a, "--execute") == 0) o->execute = 1;
        else if (strcmp(a, "--wipe-existing") == 0) o->wipe = 1;
        else if (a[0] != '-' && !have_target) { snprintf(o->target, sizeof(o->target), "%s", a); have_target = 1; }
        else return -1;
    }
    return 0;
}

int aether_install_command(const char *root, const char *cmd, int argc, char **argv)
{
    InstallOpts o;
    InstallOps ops;
    char err[600];

    if (strcmp(cmd, "install") != 0)
        return -1;
    if (root && root[0]) {
        fprintf(stderr, "aether install: --root is not supported; it installs to the target you name\n");
        return 1;
    }
    if (parse(argc, argv, &o) != 0) {
        aether_install_usage(stderr);
        return 2;
    }
    if (o.execute) {
        if (geteuid() != 0) { fprintf(stderr, "aether install: --execute needs root\n"); return 1; }
        /* Private mount namespace: the scratch mounts never appear on the host and vanish with the process. */
        if (unshare(CLONE_NEWNS) != 0 || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
            fprintf(stderr, "aether install: cannot create a private mount namespace: %s\n", strerror(errno));
            return 1;
        }
    }
    install_real_ops(&ops);
    if (install_run(&ops, &o, stdout, err, sizeof(err)) != 0) {
        fprintf(stderr, "aether install: %s\n", err);
        return 1;
    }
    return 0;
}
