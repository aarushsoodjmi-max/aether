/* netd - Aether network manager daemon (an ASS service). See docs/networking.md. */
#define _GNU_SOURCE
#include "netmgr.h"
#include "../ipc/aipc_daemon.h"

#include <stdio.h>
#include <string.h>

static void tick(void *ctx)
{
    netmgr_tick(ctx);                   /* throttled to once per second */
}

int main(int argc, char **argv)
{
    const char *root = "", *ipc_dir = NULL;
    NetMgr *nm;
    AipcDaemon d;
    int rc;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc)
            root = argv[++i];
        else if (strcmp(argv[i], "--ipc-dir") == 0 && i + 1 < argc)
            ipc_dir = argv[++i];
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("usage: aether-netd [--root DIR] [--ipc-dir DIR]\n"
                   "Aether network manager. Serves the \"netd\" IPC service (docs/networking.md).\n");
            return 0;
        } else {
            fprintf(stderr, "aether-netd: unknown argument '%s' (try --help)\n", argv[i]);
            return 2;
        }
    }
    nm = netmgr_new(root);
    if (!nm) {
        fprintf(stderr, "aether-netd: cannot initialise (bad --root?)\n");
        return 1;
    }
    {
        const AetherEnvironment *env = netmgr_environment(nm);
        fprintf(stderr, "aether-netd: environment=%s selection=%s evidence=%s\n",
                aether_environment_name(env->kind), env->overridden ? "override" : "auto", env->evidence);
    }
    netmgr_publish_environment(nm);
    memset(&d, 0, sizeof(d));
    d.name = "netd";
    d.svc = netmgr_service();
    d.ctx = nm;
    d.sock_mode = 0666;                 /* read methods are public; the ACL gates the rest */
    d.tick_ms = 2000;
    d.tick = tick;
    rc = aipc_daemon_run(&d, ipc_dir);
    netmgr_free(nm);
    return rc;
}
