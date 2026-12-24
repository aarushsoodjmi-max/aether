#define _GNU_SOURCE
#include "environment.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

static int read_text(const char *root, const char *rel, char *out, size_t cap)
{
    char path[1024];
    FILE *f;
    size_t n;
    int k;

    if (!out || cap < 2)
        return 0;
    k = snprintf(path, sizeof(path), "%s%s%s",
                 root && *root ? root : "", root && *root ? "/" : "", rel);
    if (k < 0 || (size_t)k >= sizeof(path) || !(f = fopen(path, "r")))
        return 0;
    n = fread(out, 1, cap - 1, f);
    if (ferror(f)) {
        fclose(f);
        out[0] = '\0';
        return 0;
    }
    fclose(f);
    out[n] = '\0';
    while (n && isspace((unsigned char)out[n - 1]))
        out[--n] = '\0';
    return n != 0;
}

static int contains_ci(const char *s, const char *needle)
{
    size_t n = strlen(needle);

    for (; *s; s++)
        if (strncasecmp(s, needle, n) == 0)
            return 1;
    return 0;
}

static int contains_token_ci(const char *s, const char *needle)
{
    size_t n = strlen(needle);
    const char *start = s;

    for (; *s; s++) {
        if (strncasecmp(s, needle, n) == 0 &&
            (s == start || !isalnum((unsigned char)s[-1])) &&
            !isalnum((unsigned char)s[n]))
            return 1;
    }
    return 0;
}

/* DMI strings are vendor/product identifiers, not arbitrary CPU model text.
 * Only QEMU/KVM signatures classify as qemu. Other hypervisors are deliberately
 * unknown because AETHER_ENV has no VMware/VirtualBox/Xen backend selector. */
static int dmi_is_qemu(const char *root)
{
    static const char *const files[] = {
        "sys/class/dmi/id/sys_vendor",
        "sys/class/dmi/id/product_name"
    };
    char b[256];

    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        if (read_text(root, files[i], b, sizeof(b)) &&
            (contains_token_ci(b, "qemu") || contains_token_ci(b, "kvm")))
            return 1;
    }
    return 0;
}

static int dmi_is_other_vm(const char *root)
{
    static const char *const files[] = {
        "sys/class/dmi/id/sys_vendor",
        "sys/class/dmi/id/product_name",
        "sys/class/dmi/id/board_vendor",
        "sys/class/dmi/id/product_version"
    };
    static const char *const signatures[] = {
        "virtualbox", "vmware", "virtual machine",
        "parallels", "bhyve", "openstack"
    };
    char b[256];

    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        if (!read_text(root, files[i], b, sizeof(b)))
            continue;
        for (size_t j = 0; j < sizeof(signatures) / sizeof(signatures[0]); j++)
            if (contains_ci(b, signatures[j]))
                return 1;
        if (contains_token_ci(b, "xen"))
            return 1;
    }
    return 0;
}

static int has_virtio(const char *root)
{
    char path[1024];
    DIR *d;
    struct dirent *e;
    int n = snprintf(path, sizeof(path), "%s%s%s",
                     root && *root ? root : "", root && *root ? "/" : "",
                     "sys/bus/virtio/devices");

    if (n >= 0 && (size_t)n < sizeof(path) && (d = opendir(path)) != NULL) {
        while ((e = readdir(d)) != NULL) {
            if (strncmp(e->d_name, "virtio", 6) == 0) {
                closedir(d);
                return 1;
            }
        }
        closedir(d);
    }

    /* PCI vendor 1af4 is the standard virtio PCI vendor. Check it as a
     * fallback when the virtio bus driver has not yet bound the device. */
    n = snprintf(path, sizeof(path), "%s%s%s",
                 root && *root ? root : "", root && *root ? "/" : "",
                 "sys/bus/pci/devices");
    if (n < 0 || (size_t)n >= sizeof(path) || !(d = opendir(path)))
        return 0;
    while ((e = readdir(d)) != NULL) {
        char rel[512], vendor[32];
        if (e->d_name[0] == '.')
            continue;
        n = snprintf(rel, sizeof(rel), "sys/bus/pci/devices/%s/vendor",
                     e->d_name);
        if (n < 0 || (size_t)n >= sizeof(rel))
            continue;
        if (read_text(root, rel, vendor, sizeof(vendor)) &&
            strcasecmp(vendor, "0x1af4") == 0) {
            closedir(d);
            return 1;
        }
    }
    closedir(d);
    return 0;
}

/* /proc/cpuinfo exposes the CPUID hypervisor bit in the flags/features field.
 * Parse tokens on those lines instead of searching the whole file for a word. */
static int has_hypervisor(const char *root)
{
    char b[16384];
    char *line;
    char *save = NULL;

    if (!read_text(root, "proc/cpuinfo", b, sizeof(b)))
        return 0;
    for (line = strtok_r(b, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        char *colon = strchr(line, ':');
        char *key_end;
        char *value;
        char *tok_save = NULL;

        if (!colon)
            continue;
        key_end = colon;
        while (key_end > line && isspace((unsigned char)key_end[-1]))
            key_end--;
        if (!((size_t)(key_end - line) == 5 &&
              strncasecmp(line, "flags", 5) == 0) &&
            !((size_t)(key_end - line) == 8 &&
              strncasecmp(line, "features", 8) == 0))
            continue;
        value = colon + 1;
        for (char *tok = strtok_r(value, " \t", &tok_save); tok;
             tok = strtok_r(NULL, " \t", &tok_save))
            if (strcmp(tok, "hypervisor") == 0)
                return 1;
    }
    return 0;
}

static int dmi_is_physical(const char *root, char *vendor, size_t vendor_cap,
                           char *product, size_t product_cap)
{
    int have_vendor = read_text(root, "sys/class/dmi/id/sys_vendor",
                                vendor, vendor_cap);
    int have_product = read_text(root, "sys/class/dmi/id/product_name",
                                 product, product_cap);

    if (!have_vendor || !have_product)
        return 0;
    /* Firmware/emulator placeholders are not evidence of a physical host. */
    if (contains_ci(vendor, "seabios") || contains_ci(vendor, "bochs") ||
        contains_ci(vendor, "default string") ||
        contains_ci(vendor, "to be filled") ||
        contains_ci(product, "standard pc") ||
        contains_ci(product, "virtual machine"))
        return 0;
    return 1;
}

const char *aether_environment_name(AetherEnvironmentKind kind)
{
    return kind == AETHER_ENV_QEMU ? "qemu" :
           kind == AETHER_ENV_HARDWARE ? "hardware" : "unknown";
}

int aether_environment_detect(const char *root, const char *override_value,
                              AetherEnvironment *out)
{
    const char *v = override_value && *override_value ? override_value : "auto";
    char vendor[128] = "unavailable";
    char product[128] = "unavailable";
    int qemu_dmi;
    int other_vm_dmi;
    int physical_dmi;

    if (!out)
        return -1;
    memset(out, 0, sizeof(*out));
    if (strcmp(v, "auto") != 0 && strcmp(v, "qemu") != 0 &&
        strcmp(v, "hardware") != 0)
        return -1;

    out->hypervisor = has_hypervisor(root);
    out->virtio_device = has_virtio(root);
    qemu_dmi = dmi_is_qemu(root);
    other_vm_dmi = dmi_is_other_vm(root);
    physical_dmi = dmi_is_physical(root, vendor, sizeof(vendor),
                                   product, sizeof(product));
    out->virtual_dmi = qemu_dmi || other_vm_dmi;

    if (strcmp(v, "auto") != 0) {
        /* Strong contradictory evidence is not overridable. An explicit
         * selector can resolve missing evidence, but cannot relabel a known
         * physical host as QEMU or a known VM as physical hardware. */
        if ((strcmp(v, "qemu") == 0 &&
             (other_vm_dmi || (physical_dmi && !qemu_dmi))) ||
            (strcmp(v, "hardware") == 0 &&
             (qemu_dmi || other_vm_dmi || out->hypervisor)))
            return -1;
        out->overridden = 1;
        out->kind = strcmp(v, "qemu") == 0 ?
                    AETHER_ENV_QEMU : AETHER_ENV_HARDWARE;
        snprintf(out->evidence, sizeof(out->evidence),
                 "explicit override; dmi=%s/%s qemu_dmi=%d other_vm_dmi=%d "
                 "cpuid_hypervisor=%d virtio=%d",
                 vendor, product, qemu_dmi, other_vm_dmi,
                 out->hypervisor, out->virtio_device);
        return 0;
    }

    if ((qemu_dmi && !other_vm_dmi) ||
        (!qemu_dmi && out->hypervisor && out->virtio_device &&
         !other_vm_dmi && !physical_dmi)) {
        out->kind = AETHER_ENV_QEMU;
        snprintf(out->evidence, sizeof(out->evidence),
                 "qemu-compatible virtualization evidence; dmi=%s/%s "
                 "qemu_dmi=%d other_vm_dmi=%d cpuid_hypervisor=%d virtio=%d",
                 vendor, product, qemu_dmi, other_vm_dmi,
                 out->hypervisor, out->virtio_device);
    } else if (other_vm_dmi || out->hypervisor) {
        out->kind = AETHER_ENV_UNKNOWN;
        snprintf(out->evidence, sizeof(out->evidence),
                 "non-QEMU or incomplete virtualization evidence; dmi=%s/%s "
                 "qemu_dmi=%d other_vm_dmi=%d cpuid_hypervisor=%d virtio=%d",
                 vendor, product, qemu_dmi, other_vm_dmi,
                 out->hypervisor, out->virtio_device);
    } else if (physical_dmi) {
        out->kind = AETHER_ENV_HARDWARE;
        snprintf(out->evidence, sizeof(out->evidence),
                 "physical DMI identity; dmi=%s/%s cpuid_hypervisor=0 virtio=%d",
                 vendor, product, out->virtio_device);
    } else {
        out->kind = AETHER_ENV_UNKNOWN;
        snprintf(out->evidence, sizeof(out->evidence),
                 "inconclusive; dmi=%s/%s cpuid_hypervisor=%d virtio=%d",
                 vendor, product, out->hypervisor, out->virtio_device);
    }
    return 0;
}

int aether_environment_save(const char *path, const AetherEnvironment *env)
{
    char tmp[1500];
    FILE *f;

    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp) || !(f = fopen(tmp, "w")))
        return -1;
    fprintf(f, "kind=%s\noverridden=%d\nevidence=%s\n", aether_environment_name(env->kind),
            env->overridden, env->evidence);
    if (fclose(f) != 0 || rename(tmp, path) != 0) {
        (void)remove(tmp);
        return -1;
    }
    return 0;
}

int aether_environment_load(const char *path, AetherEnvironment *env)
{
    char line[600];
    int have_kind = 0;
    FILE *f = fopen(path, "r");

    if (!f)
        return -1;
    memset(env, 0, sizeof(*env));
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\n")] = '\0';
        if (!strncmp(line, "kind=", 5)) {
            const char *v = line + 5;

            if (!strcmp(v, "qemu"))
                env->kind = AETHER_ENV_QEMU;
            else if (!strcmp(v, "hardware"))
                env->kind = AETHER_ENV_HARDWARE;
            else if (strcmp(v, "unknown"))
                break;
            have_kind = 1;
        } else if (!strncmp(line, "overridden=", 11)) {
            env->overridden = strcmp(line + 11, "1") == 0;
        } else if (!strncmp(line, "evidence=", 9)) {
            snprintf(env->evidence, sizeof(env->evidence), "%.500s", line + 9);
        }
    }
    fclose(f);
    return have_kind ? 0 : -1;
}
