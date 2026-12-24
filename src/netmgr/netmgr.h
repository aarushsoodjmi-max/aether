/*
 * netmgr - Aether network management layer (docs/networking.md).
 *
 * Observes the kernel's network state (sysfs, /proc/net/route, getifaddrs, resolv.conf), tracks
 * interface state changes, reads/writes connection profiles in the existing aether-net format,
 * reports the central environment/capability snapshot, and runs diagnostics. The root-only apply
 * method delegates to the fixed /bin/aether-net entry point; it does not implement a second
 * network configuration engine.
 *
 * The same method table serves the netd daemon (over aipc) and the `aether` CLI (locally, for
 * ACL-any read methods, when netd is not running). Handler ctx is the NetMgr*.
 */
#ifndef AETHER_NETMGR_H
#define AETHER_NETMGR_H

#include "../ipc/aipc.h"
#include "environment.h"

typedef struct NetMgr NetMgr;

/* root: path prefix for /sys, /proc, /etc and /run ("" or NULL = the real system). Returns NULL
 * on allocation failure or an over-long root. Takes a baseline snapshot (no events are recorded
 * for what already exists). */
NetMgr *netmgr_new(const char *root);
void    netmgr_free(NetMgr *nm);
const AetherEnvironment *netmgr_environment(const NetMgr *nm);
/* netd detects once and publishes to /run/aether/environment; other processes adopt that record. */
void netmgr_publish_environment(const NetMgr *nm);
void netmgr_adopt_environment(NetMgr *nm);

/* Re-read the system and record changes. Unthrottled: handlers use it before answering. */
void    netmgr_refresh(NetMgr *nm);
/* Periodic hook for the daemon loop: refreshes at most once per second. */
void    netmgr_tick(NetMgr *nm);

/* Method table: environment/capabilities/status/interfaces/show/events/profiles/profile/
 * diagnose (ACL any); profile-set/profile-remove/probe/apply (ACL root). */
const AipcService *netmgr_service(void);

#endif
