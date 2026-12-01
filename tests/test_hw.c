/* Unit tests: hardware discovery against fixture sysfs/procfs trees. */
#define _GNU_SOURCE
#include "../src/hw/hw.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
#define CHECK(c, n) do { if (c) printf("PASS: %s\n", n); else { printf("FAIL: %s\n", n); failures++; } } while (0)
static char root[] = "/tmp/aether-hw-XXXXXX";

static void mkp(const char *rel)
{
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s/%s'", root, rel);
    if (system(cmd) != 0) exit(2);
}
static void wr(const char *rel, const char *content)
{
    char p[600], d[600], *s;
    snprintf(p, sizeof(p), "%s/%s", root, rel);
    snprintf(d, sizeof(d), "%s", rel);
    s = strrchr(d, '/');
    if (s) { *s = 0; mkp(d); }
    FILE *f = fopen(p, "w"); if (!f) exit(2); fputs(content, f); fclose(f);
}
static void ln(const char *target, const char *rel)
{
    char p[600];
    snprintf(p, sizeof(p), "%s/%s", root, rel);
    if (symlink(target, p) != 0) exit(2);
}

int main(void)
{
    static HwInventory inv;
    static char buf[16384];
    const HwDevice *d;

    if (!mkdtemp(root)) return 2;

    /* block: a disk with 2 partitions, a loop device (hidden by default), a vanishing one */
    wr("sys/block/sda/dev", "8:0\n");
    wr("sys/block/sda/size", "2097152\n");
    wr("sys/block/sda/removable", "0\n");
    wr("sys/block/sda/ro", "0\n");
    wr("sys/block/sda/queue/rotational", "0\n");
    wr("sys/block/sda/device/model", "QEMU HARDDISK   \n");
    wr("sys/block/sda/sda1/dev", "8:1\n");
    wr("sys/block/sda/sda2/dev", "8:2\n");
    wr("dev/sda", "");
    wr("sys/block/loop0/dev", "7:0\n");
    wr("sys/block/loop0/size", "0\n");
    mkp("sys/block/ghost");                    /* listed, but its attributes are gone */
    /* net */
    wr("sys/class/net/eth0/type", "1\n");
    wr("sys/class/net/eth0/operstate", "up\n");
    wr("sys/class/net/eth0/address", "52:54:00:12:34:56\n");
    wr("sys/class/net/eth0/mtu", "1500\n");
    mkp("sys/class/net/eth0/device");
    mkp("sys/bus/virtio/drivers/virtio_net");
    ln("../../../bus/virtio/drivers/virtio_net", "sys/class/net/eth0/device/driver");
    wr("sys/class/net/lo/type", "772\n");
    /* input: inputN is a device, eventN its child, mouse0 must be ignored */
    wr("sys/class/input/input3/name", "AT Translated Set 2 keyboard\n");
    wr("sys/class/input/input3/id/vendor", "0001\n");
    mkp("sys/class/input/input3/event3");
    wr("sys/class/input/mouse0/name", "x\n");
    /* drm: card + connectors, plus a framebuffer */
    mkp("sys/class/drm/card0/device");
    mkp("sys/bus/pci/drivers/bochs-drm");
    ln("../../../../bus/pci/drivers/bochs-drm", "sys/class/drm/card0/device/driver");
    wr("sys/class/drm/card0-Virtual-1/status", "connected\n");
    wr("sys/class/drm/card0-VGA-1/status", "disconnected\n");
    wr("dev/dri/card0", "");
    wr("sys/class/graphics/fb0/name", "bochs-drmdrmfb\n");
    wr("sys/class/graphics/fb0/virtual_size", "1280,800\n");
    /* pci */
    wr("sys/bus/pci/devices/0000:00:02.0/vendor", "0x1234\n");
    wr("sys/bus/pci/devices/0000:00:02.0/device", "0x1111\n");
    wr("sys/bus/pci/devices/0000:00:02.0/class", "0x030000\n");
    /* cpu / memory / dmi */
    wr("proc/cpuinfo", "processor\t: 0\nvendor_id\t: GenuineIntel\nmodel name\t: Test CPU @ 1GHz\n\nprocessor\t: 1\nmodel name\t: Test CPU @ 1GHz\n");
    wr("proc/meminfo", "MemTotal:        2048000 kB\nMemFree:         100 kB\nMemAvailable:    1024000 kB\nSwapTotal:             0 kB\nSwapFree:              0 kB\n");
    wr("sys/class/dmi/id/sys_vendor", "ACME\n");
    wr("sys/class/dmi/id/product_name", "Box \"One\"\n");

    CHECK(hw_scan(root, 0, &inv) > 0, "scan finds devices");
    CHECK(inv.cpu.logical == 2 && strcmp(inv.cpu.model, "Test CPU @ 1GHz") == 0 && strcmp(inv.cpu.vendor, "GenuineIntel") == 0, "cpu: model, vendor, logical count");
    CHECK(inv.memory.total_kb == 2048000 && inv.memory.available_kb == 1024000 && inv.memory.swap_total_kb == 0, "memory from meminfo");
    CHECK(strcmp(inv.system.vendor, "ACME") == 0 && strcmp(inv.system.board, "") == 0, "dmi: present fields read, absent left empty (not invented)");

    d = hw_find(&inv, "sda");
    CHECK(d && d->cls == HW_BLOCK && strcmp(hw_prop(d, "size_bytes"), "1073741824") == 0, "block: size from sectors * 512");
    CHECK(d && strcmp(hw_prop(d, "model"), "QEMU HARDDISK") == 0 && strcmp(hw_prop(d, "partitions"), "2") == 0 && strcmp(hw_prop(d, "node"), "/dev/sda") == 0, "block: model trimmed, 2 partitions, node present");
    CHECK(d && hw_prop(d, "vendor") == NULL, "block: attribute the kernel did not expose is absent");
    CHECK(hw_find(&inv, "loop0") == NULL, "block: loop devices hidden by default");
    CHECK(hw_find(&inv, "ghost") == NULL, "block: device that vanished between listing and reading is skipped");
    hw_scan(root, HW_SCAN_VIRTUAL, &inv);
    CHECK(hw_find(&inv, "loop0") != NULL, "block: loop devices shown with HW_SCAN_VIRTUAL");
    hw_scan(root, 0, &inv);

    d = hw_find(&inv, "net:eth0");
    CHECK(d && strcmp(hw_prop(d, "state"), "up") == 0 && strcmp(hw_prop(d, "mac"), "52:54:00:12:34:56") == 0 && strcmp(hw_prop(d, "driver"), "virtio_net") == 0, "net: state, mac, driver via symlink");
    d = hw_find(&inv, "lo");
    CHECK(d && strcmp(hw_prop(d, "type"), "loopback") == 0, "net: loopback identified");

    d = hw_find(&inv, "input3");
    CHECK(d && strcmp(hw_prop(d, "name"), "AT Translated Set 2 keyboard") == 0 && strcmp(hw_prop(d, "event"), "/dev/input/event3") == 0, "input: name and event node");
    CHECK(hw_find(&inv, "mouse0") == NULL && hw_find(&inv, "event3") == NULL, "input: child nodes are not separate devices");

    d = hw_find(&inv, "graphics:card0");
    CHECK(d && strcmp(hw_prop(d, "driver"), "bochs-drm") == 0 && strstr(hw_prop(d, "connectors"), "Virtual-1:connected") && strstr(hw_prop(d, "connectors"), "VGA-1:disconnected"), "graphics: drm driver and connector status");
    CHECK(d && strcmp(hw_prop(d, "node"), "/dev/dri/card0") == 0 && hw_find(&inv, "card0-VGA-1") == NULL, "graphics: /dev/dri node, connectors not listed as devices");
    d = hw_find(&inv, "fb0");
    CHECK(d && strcmp(hw_prop(d, "name"), "bochs-drmdrmfb") == 0 && strcmp(hw_prop(d, "resolution"), "1280,800") == 0, "graphics: framebuffer");
    d = hw_find(&inv, "0000:00:02.0");
    CHECK(d && d->cls == HW_PCI && strcmp(hw_prop(d, "class"), "0x030000") == 0, "pci device");
    CHECK(hw_find(&inv, "/dev/sda") == hw_find(&inv, "sda"), "lookup by /dev path");
    CHECK(hw_find(&inv, "nonexistent") == NULL && hw_find(&inv, "net:sda") == NULL && hw_find(&inv, "") == NULL, "lookup: misses return NULL");

    {
        int n = hw_format_text(&inv, 0, buf, sizeof(buf));
        CHECK(n > 0 && strstr(buf, "block sda dev=8:0 size_bytes=1073741824") && strstr(buf, "model=\"QEMU HARDDISK\"") && strstr(buf, "memory total_kb=2048000"), "text format: one line per device, quoted values");
        n = hw_format_text(&inv, 1u << HW_NET, buf, sizeof(buf));
        CHECK(n > 0 && strstr(buf, "net eth0") && !strstr(buf, "block ") && !strstr(buf, "cpu "), "text format: class filter");
        n = hw_format_json(&inv, 0, buf, sizeof(buf));
        CHECK(n > 0 && strstr(buf, "\"product\": \"Box \\\"One\\\"\"") && strstr(buf, "\"class\": \"block\", \"id\": \"sda\""), "json: escaping and structure");
        CHECK(hw_format_text(&inv, 0, buf, 50) == -1 && hw_format_json(&inv, 0, buf, 50) == -1, "formatters report a too-small buffer instead of overflowing");
    }
    {   /* an empty / missing tree: no error, no invented data */
        static HwInventory empty;
        char nowhere[] = "/tmp/aether-hw-missing-XXXXXX";
        CHECK(hw_scan(nowhere, 0, &empty) == 0 && empty.cpu.logical == 0 && empty.memory.total_kb == -1, "missing sysfs/procfs: empty inventory, unknown memory");
        CHECK(hw_format_json(&empty, 0, buf, sizeof(buf)) > 0 && strstr(buf, "\"devices\": []"), "empty inventory still formats");
    }
    {   /* hostile sysfs content is sanitised */
        char v[64] = "  a\x01" "b\n ";
        hw_clean(v);
        CHECK(strcmp(v, "a?b") == 0, "hw_clean trims and replaces control characters");
    }
    printf(failures ? "FAILED (%d)\n" : "ALL PASSED (%d failures)\n", failures);
    return failures ? 1 : 0;
}
