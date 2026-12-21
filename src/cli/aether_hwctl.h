/* aether CLI: Phase 3 hardware commands (hw, power, thermal, display, audio, rfkill, usb, hotplug). docs/hardware.md.
 * Returns -1 when the command is not one of theirs, else the aether exit code. */
#ifndef AETHER_CLI_HWCTL_H
#define AETHER_CLI_HWCTL_H

#include <stdio.h>

int  aether_hwctl_command(const char *root, const char *cmd, int argc, char **argv);
void aether_hwctl_usage(FILE *o);

/* Pure helpers (unit-tested). */
/* "+5" / "-5" / "50" -> relative flag and value. 0 ok, -1 invalid or out of 0..100. */
int  hwctl_parse_level(const char *s, int *value, int *relative);
/* Firmware-failure lines of a kernel log buffer: appends unique firmware file names to out ("a.bin\nb.bin\n"). Returns the count. */
int  hwctl_firmware_failures(const char *kmsg, char *out, size_t outsz);

#endif
