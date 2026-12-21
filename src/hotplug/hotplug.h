/*
 * hotplug - kernel uevent parsing and the hotplug policy (Phase 3, P3.10 automount/display hotplug, P3.11 device events).
 * docs/hotplug.md. Pure functions: the daemon (hotplugd.c) owns the socket, the tests feed fixtures.
 */
#ifndef AETHER_HOTPLUG_H
#define AETHER_HOTPLUG_H

#include <stddef.h>

#define HP_MAX_KV 24

typedef struct {
    char action[16];                 /* add, remove, change, bind, unbind, move, online, offline */
    char devpath[160];               /* from the "ACTION@DEVPATH" header or DEVPATH= */
    char subsystem[24];              /* block, drm, usb, input, sound, power_supply, net, ... */
    char devtype[24];                /* disk, partition, usb_device, ... */
    char devname[48];                /* sda1 (the kernel name, no /dev/) */
    int  nkv;
    char key[HP_MAX_KV][24];
    char val[HP_MAX_KV][96];
} HotplugEvent;

/* Parse one datagram as the kernel sends it: "add@/devices/...\0ACTION=add\0DEVPATH=...\0SUBSYSTEM=block\0...".
 * Datagrams that are not from the kernel format (libudev's "libudev\0" header) or are malformed are rejected. 0 ok, -1 reject. */
int hotplug_parse(const unsigned char *buf, size_t len, HotplugEvent *ev);
const char *hotplug_get(const HotplugEvent *ev, const char *key);     /* NULL when absent */

typedef enum {
    HP_IGNORE = 0,
    HP_MOUNT,            /* a block partition/disk that may be removable media: try usb-mount after a short settle delay */
    HP_UNMOUNT,          /* a block device left: unmount what is still mounted from it */
    HP_DISPLAY,          /* a drm connector changed: tell the compositor (it listens on its own socket) and record it */
    HP_LOG               /* interesting for the event log only (usb, input, sound, net add/remove) */
} HotplugVerb;

/* Pure policy. `automount` is the hotplug.conf switch. A loop/ram/dm/zram/md device and a whole disk that has partitions are never mounted. */
HotplugVerb hotplug_classify(const HotplugEvent *ev, int automount);
/* Is a block device name something that can hold removable media at all (sd*, mmcblk*, nvme* excluded by the caller via sysfs, sr*)? */
int hotplug_block_candidate(const char *name);

#endif
