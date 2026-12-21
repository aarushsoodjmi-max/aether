#ifndef AETHER_HW_H
#define AETHER_HW_H

/*
 * Aether hardware discovery (docs/device-discovery.md).
 *
 * A snapshot of what the running Linux kernel already knows, read from sysfs
 * (/sys) and procfs (/proc) only: no drivers, no probing, no polling, no
 * daemon. A device that disappears while it is being read is skipped; a missing
 * interface yields an empty class, never an error. Nothing is invented: a
 * property is present only if the kernel exposed it.
 *
 * `root` is a path prefix for /sys, /proc and /dev ("" = the real system) so
 * the unit tests can run against fixture trees.
 */

#include <stddef.h>

#define HW_MAX_DEVICES   192
#define HW_MAX_PROPS     18
#define HW_KEY_MAX       20
#define HW_VAL_MAX       96
#define HW_ID_MAX        40

/* Phase 3 (P3.11) added power, thermal, backlight, rfkill, sound, video and usb. */
typedef enum { HW_BLOCK = 0, HW_NET, HW_INPUT, HW_GRAPHICS, HW_PCI,
               HW_POWER, HW_THERMAL, HW_BACKLIGHT, HW_RFKILL, HW_SOUND, HW_VIDEO, HW_USB,
               HW_CLASS_COUNT } HwClass;

typedef struct { char key[HW_KEY_MAX]; char val[HW_VAL_MAX]; } HwProp;

typedef struct {
    HwClass cls;
    char    id[HW_ID_MAX];          /* sda, eth0, input3, card0, 0000:00:02.0 */
    int     nprops;
    HwProp  props[HW_MAX_PROPS];
} HwDevice;

typedef struct {
    char arch[24];                  /* uname machine */
    char vendor[48];
    char model[96];
    int  logical;                   /* logical CPUs, 0 = unknown */
} HwCpu;

typedef struct {
    long long total_kb, available_kb, swap_total_kb, swap_free_kb;   /* -1 = unknown */
} HwMemory;

typedef struct {
    char vendor[64], product[64], board[64];   /* DMI, empty when not exposed */
} HwSystem;

typedef struct {
    HwSystem system;
    HwCpu    cpu;
    HwMemory memory;
    int      ndevices;
    int      truncated;             /* more devices than HW_MAX_DEVICES */
    HwDevice devices[HW_MAX_DEVICES];
} HwInventory;

#define HW_SCAN_VIRTUAL 1u          /* include loop*, ram*, zram* block devices */

/* Fill inv (zeroed first). Always succeeds; returns the number of devices. */
int hw_scan(const char *root, unsigned flags, HwInventory *inv);

const char *hw_class_name(HwClass c);                 /* "block" ... */
int         hw_class_parse(const char *s, HwClass *c);
const char *hw_prop(const HwDevice *d, const char *key);   /* NULL if absent */

/* Find by id ("sda"), by "/dev/sda", or by an unambiguous class:id ("net:eth0"). */
const HwDevice *hw_find(const HwInventory *inv, const char *name);

/* Formatters. Return the length written, or -1 if the buffer is too small.
 * classes: bit mask of (1u << HwClass), 0 = all. */
int hw_format_text(const HwInventory *inv, unsigned classes, char *buf, size_t size);
int hw_format_json(const HwInventory *inv, unsigned classes, char *buf, size_t size);
int hw_format_device(const HwDevice *d, char *buf, size_t size);   /* "key: value" lines */

/* Driver status (P3.11): "bound" (a driver is attached), "unbound" (bus device without a driver) or "n/a". */
const char *hw_driver_status(const HwDevice *d);
/* Count devices of a class that are unbound (PCI/USB devices the kernel saw but no driver claimed). */
int hw_count_unbound(const HwInventory *inv, HwClass c);

/* Exposed for tests */
void hw_clean(char *s);             /* trim, replace control chars */

#endif
