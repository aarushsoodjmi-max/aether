#define _GNU_SOURCE
#include "../src/netmgr/environment.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
#define CHECK(c, n) do { if (c) printf("PASS: %s\n", n); else { printf("FAIL: %s\n", n); failures++; } } while (0)

static void put(const char *root, const char *rel, const char *value)
{
    char p[512], d[512];
    int fd;

    snprintf(p, sizeof(p), "%s/%s", root, rel);
    snprintf(d, sizeof(d), "%s", p);
    for (char *q = d + 1; *q; q++) {
        if (*q == '/') {
            *q = '\0';
            (void)mkdir(d, 0755);
            *q = '/';
        }
    }
    fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd >= 0) {
        (void)write(fd, value, strlen(value));
        close(fd);
    }
}

static void remove_tree(const char *path)
{
    DIR *d = opendir(path);
    struct dirent *e;

    if (!d) {
        (void)unlink(path);
        return;
    }
    while ((e = readdir(d)) != NULL) {
        char child[768];
        struct stat st;

        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode))
            remove_tree(child);
        else
            (void)unlink(child);
    }
    closedir(d);
    (void)rmdir(path);
}

int main(void)
{
    char tmp[] = "/tmp/aether-env-XXXXXX";
    char tmp_qemu[] = "/tmp/aether-env-qemu-XXXXXX";
    char tmp_unknown[] = "/tmp/aether-env-unknown-XXXXXX";
    char *r = mkdtemp(tmp);
    AetherEnvironment e;

    if (!r)
        return 2;

    put(r, "sys/class/dmi/id/sys_vendor", "QEMU");
    put(r, "sys/class/dmi/id/product_name", "Standard PC (Q35)");
    CHECK(aether_environment_detect(r, "auto", &e) == 0 &&
          e.kind == AETHER_ENV_QEMU && !e.overridden && e.virtual_dmi,
          "auto detects QEMU from DMI/SMBIOS identity");

    put(r, "sys/class/dmi/id/sys_vendor", "HP");
    put(r, "sys/class/dmi/id/product_name", "HP EliteBook Folio 1040 G3");
    put(r, "proc/cpuinfo", "processor : 0\nflags : fpu sse sse2\n");
    put(r, "sys/bus/virtio/devices/virtio0/modalias", "virtio:d00000001v00001AF4\n");
    CHECK(aether_environment_detect(r, "auto", &e) == 0 &&
          e.kind == AETHER_ENV_HARDWARE && !e.hypervisor && e.virtio_device,
          "physical laptop remains hardware even if a virtio device is present");

    put(r, "proc/cpuinfo", "processor : 0\nflags : fpu hypervisor sse2\n");
    CHECK(aether_environment_detect(r, "auto", &e) == 0 &&
          e.kind == AETHER_ENV_UNKNOWN,
          "physical DMI identity plus conflicting hypervisor evidence remains inconclusive");

    remove_tree(r);
    r = mkdtemp(tmp_qemu);
    if (!r)
        return 2;
    put(r, "proc/cpuinfo", "processor : 0\nflags : fpu hypervisor sse2\n");
    put(r, "sys/bus/virtio/devices/virtio0/modalias", "virtio:d00000001v00001AF4\n");
    CHECK(aether_environment_detect(r, "auto", &e) == 0 &&
          e.kind == AETHER_ENV_QEMU,
          "CPUID hypervisor flag plus virtio corroborates QEMU-compatible virtualization");
    {
        char virtio_dir[512];
        snprintf(virtio_dir, sizeof(virtio_dir), "%s/sys/bus/virtio", r);
        remove_tree(virtio_dir);
    }
    put(r, "sys/bus/pci/devices/0000:00:03.0/vendor", "0x1af4\n");
    CHECK(aether_environment_detect(r, "auto", &e) == 0 &&
          e.kind == AETHER_ENV_QEMU,
          "PCI virtio vendor signature is detected before a virtio driver binds");
    put(r, "sys/class/dmi/id/sys_vendor", "SeaBIOS");
    put(r, "sys/class/dmi/id/product_name", "Standard PC (Q35)");
    CHECK(aether_environment_detect(r, "auto", &e) == 0 &&
          e.kind == AETHER_ENV_QEMU,
          "generic QEMU firmware DMI does not masquerade as a physical host");

    put(r, "sys/class/dmi/id/sys_vendor", "VMware, Inc.");
    put(r, "sys/class/dmi/id/product_name", "VMware Virtual Platform");
    CHECK(aether_environment_detect(r, "auto", &e) == 0 &&
          e.kind == AETHER_ENV_UNKNOWN,
          "known non-QEMU hypervisor is not mislabeled as QEMU or physical hardware");

    put(r, "sys/class/dmi/id/sys_vendor", "HP");
    put(r, "sys/class/dmi/id/product_name", "HP EliteBook Folio 1040 G3");
    put(r, "proc/cpuinfo", "processor : 0\nflags : fpu not_hypervisor sse2\n");
    CHECK(aether_environment_detect(r, "auto", &e) == 0 &&
          e.kind == AETHER_ENV_HARDWARE && !e.hypervisor,
          "hypervisor token matching does not match similarly named CPU flags");

    remove_tree(r);
    r = mkdtemp(tmp_unknown);
    if (!r)
        return 2;
    CHECK(aether_environment_detect(r, "auto", &e) == 0 &&
          e.kind == AETHER_ENV_UNKNOWN,
          "missing DMI and CPU evidence remains inconclusive");

    CHECK(aether_environment_detect(r, "qemu", &e) == 0 &&
          e.kind == AETHER_ENV_QEMU && e.overridden && !e.virtio_device,
          "explicit QEMU override resolves inconclusive detection without fabricating devices");
    CHECK(aether_environment_detect(r, "hardware", &e) == 0 &&
          e.kind == AETHER_ENV_HARDWARE && e.overridden && !e.virtio_device,
          "explicit hardware override resolves inconclusive detection without fabricating devices");
    CHECK(aether_environment_detect(r, "bogus", &e) < 0,
          "invalid override is rejected");

    put(r, "sys/class/dmi/id/sys_vendor", "HP");
    put(r, "sys/class/dmi/id/product_name", "HP EliteBook Folio 1040 G3");
    CHECK(aether_environment_detect(r, "qemu", &e) < 0,
          "QEMU override cannot relabel a strongly identified physical laptop");
    put(r, "sys/class/dmi/id/sys_vendor", "QEMU");
    put(r, "sys/class/dmi/id/product_name", "Standard PC");
    CHECK(aether_environment_detect(r, "hardware", &e) < 0,
          "hardware override cannot relabel a strongly identified QEMU guest");

    {
        char path[512];
        AetherEnvironment back;

        snprintf(path, sizeof(path), "%s/record", r);
        CHECK(aether_environment_detect(r, "auto", &e) == 0 && aether_environment_save(path, &e) == 0 &&
              aether_environment_load(path, &back) == 0 && back.kind == e.kind && back.overridden == e.overridden &&
              strcmp(back.evidence, e.evidence) == 0, "published record round-trips");
        put(r, "record", "kind=banana\n");
        CHECK(aether_environment_load(path, &back) < 0, "malformed published record is refused");
    }

    remove_tree(r);
    return failures ? 1 : 0;
}
