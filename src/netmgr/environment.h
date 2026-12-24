#ifndef AETHER_ENVIRONMENT_H
#define AETHER_ENVIRONMENT_H
#include <stddef.h>
typedef enum { AETHER_ENV_UNKNOWN = 0, AETHER_ENV_QEMU, AETHER_ENV_HARDWARE } AetherEnvironmentKind;
typedef struct {
    AetherEnvironmentKind kind;
    int overridden;
    int hypervisor;
    int virtual_dmi;
    int virtio_device;
    char evidence[512];
} AetherEnvironment;
/* root is a fixture/sysroot prefix (empty for the running system); override_value
 * is NULL/empty for auto, otherwise auto|qemu|hardware. */
int aether_environment_detect(const char *root, const char *override_value, AetherEnvironment *out);
const char *aether_environment_name(AetherEnvironmentKind kind);
/* Atomic key=value record of one detection result. 0 ok, -1 on error or malformed file. */
int aether_environment_save(const char *path, const AetherEnvironment *env);
int aether_environment_load(const char *path, AetherEnvironment *env);
#endif
