/* aether-stored - storage management daemon (ASS service "stored"). See docs/storage.md. */
#define _GNU_SOURCE
#include "storage.h"
#include "../ipc/aipc_daemon.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

static Storage *g_st;
static int g_automount = 1;

static void started(void *ctx)
{
    (void)ctx;
    if (g_automount) {
        int n = storage_automount(g_st, stderr);

        fprintf(stderr, "stored: %d filesystem(s) mounted at boot (fstab and definitions)\n", n);
    }
}

static void tick(void *ctx)
{
    static time_t last;
    time_t now = time(NULL);

    (void)ctx;
    if (now - last >= 3600) {                 /* hourly check; the job itself runs at most weekly */
        last = now;
        storage_trim_if_due(g_st, stderr);
    }
}

/* ASS stops services in reverse dependency order, so everything that REQUIRES=stored is already gone when SIGTERM arrives
 * here: this is the "ordered through ASS" part of the orderly unmount (docs/storage.md). */
static void stopping(void *ctx)
{
    int n;

    (void)ctx;
    n = storage_removable_shutdown(g_st, stderr);
    fprintf(stderr, "stored: %d removable filesystem(s) unmounted at shutdown\n", n);
    n = storage_shutdown(g_st, stderr);
    fprintf(stderr, "stored: %d filesystem(s) unmounted at shutdown\n", n);
}

static void usage(void)
{
    puts("usage: aether-stored [--root DIR] [--ipc-dir DIR] [--no-automount]\n"
         "  Serves storage queries, fstab/definition mounts (fsck by PASS, read-only fallback) and partition/format wrappers\n"
         "  on <ipc-dir>/stored.sock. On SIGTERM it unmounts what it mounted, in reverse order.");
}

int main(int argc, char **argv)
{
    const char *root = "", *ipc = NULL;
    AipcDaemon d;
    int rc;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) root = argv[++i];
        else if (strcmp(argv[i], "--ipc-dir") == 0 && i + 1 < argc) ipc = argv[++i];
        else if (strcmp(argv[i], "--no-automount") == 0) g_automount = 0;
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) { usage(); return 0; }
        else { fprintf(stderr, "aether-stored: unknown option '%s'\n", argv[i]); usage(); return 2; }
    }
    g_st = storage_new(root, NULL);
    if (!g_st) {
        fprintf(stderr, "aether-stored: cannot initialise\n");
        return 1;
    }
    memset(&d, 0, sizeof(d));
    d.name = "stored";
    d.svc = storage_service();
    d.ctx = g_st;
    d.sock_mode = 0666;
    d.tick_ms = 60000;
    d.tick = tick;
    d.started = started;
    d.stopping = stopping;
    rc = aipc_daemon_run(&d, ipc);
    storage_free(g_st);
    return rc;
}
