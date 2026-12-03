/* aether-sessiond: user, group and session service. See docs/users-sessions.md. */
#include "users.h"
#include "../ipc/aipc_daemon.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void tick(void *ctx) { users_tick(ctx); }

int main(int argc, char **argv)
{
    const char *root = "", *ipc = NULL;
    Users *u;
    AipcDaemon d;
    int rc;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
            root = argv[++i];
        } else if (strcmp(argv[i], "--ipc-dir") == 0 && i + 1 < argc) {
            ipc = argv[++i];
        } else {
            fprintf(stderr, "usage: aether-sessiond [--root DIR] [--ipc-dir DIR]\n");
            return strcmp(argv[i], "--help") == 0 ? 0 : 2;
        }
    }
    u = users_new(root);
    if (!u) {
        fprintf(stderr, "sessiond: out of memory or root path too long\n");
        return 1;
    }
    memset(&d, 0, sizeof(d));
    d.name = "sessiond";
    d.svc = users_service();
    d.ctx = u;
    d.sock_mode = 0666;                 /* read methods are public; the ACL protects the rest */
    d.tick_ms = 5000;
    d.tick = tick;
    rc = aipc_daemon_run(&d, ipc);
    users_free(u);
    return rc;
}
