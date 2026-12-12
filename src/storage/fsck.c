/* fsck.c - fsck policy. e2fsck (upstream e2fsprogs) does the checking; this file decides what its result MEANS:
 *
 *   exit 0                 filesystem clean                         -> mount read-write
 *   exit 1                 errors found and corrected               -> mount read-write
 *   exit 2 (bit)           corrected, "reboot" advised              -> mount read-write (only the ROOT fs needs the reboot; stored never owns it)
 *   exit with 4/8/16/32/128 left uncorrected / operational / usage / cancelled / library error
 *   killed by a signal, or not finished within the timeout          -> NOT mounted read-write (caller falls back to read-only)
 *   e2fsck not installed (pass > 0 requested)                       -> NOT mounted read-write (caller falls back to read-only)
 *
 * Preen mode (-p) is used for repair: it fixes only what is provably safe and exits 4 on anything that needs a human,
 * so an unattended boot never "repairs" a filesystem into something worse. */
#define _GNU_SOURCE
#include "storage_priv.h"

#include <string.h>

const char *storage_fsck_verdict_name(StorageFsckVerdict v)
{
    switch (v) {
    case STORAGE_FSCK_SKIPPED:           return "skipped";
    case STORAGE_FSCK_OK:                return "clean";
    case STORAGE_FSCK_CORRECTED:         return "corrected";
    case STORAGE_FSCK_CORRECTED_REBOOT:  return "corrected-reboot";
    case STORAGE_FSCK_FAILED:            return "failed";
    case STORAGE_FSCK_TIMEOUT:           return "timeout";
    case STORAGE_FSCK_NO_TOOL:           return "no-tool";
    }
    return "unknown";
}

int storage_fsck_allows_rw(StorageFsckVerdict v)
{
    return v == STORAGE_FSCK_SKIPPED || v == STORAGE_FSCK_OK || v == STORAGE_FSCK_CORRECTED ||
           v == STORAGE_FSCK_CORRECTED_REBOOT;
}

int storage_fsck_supported(const char *t)
{
    return t && (strcmp(t, "ext2") == 0 || strcmp(t, "ext3") == 0 || strcmp(t, "ext4") == 0);
}

StorageFsckVerdict storage_fsck_classify(const StorageRunResult *r)
{
    if (r->spawn_errno)
        return STORAGE_FSCK_NO_TOOL;
    if (r->timed_out)
        return STORAGE_FSCK_TIMEOUT;
    if (r->term_signal || r->exit_code < 0)
        return STORAGE_FSCK_FAILED;
    if (r->exit_code & (4 | 8 | 16 | 32 | 128))
        return STORAGE_FSCK_FAILED;
    if (r->exit_code & 2)
        return STORAGE_FSCK_CORRECTED_REBOOT;
    if (r->exit_code & 1)
        return STORAGE_FSCK_CORRECTED;
    return STORAGE_FSCK_OK;
}

static void last_line(const char *out, char *dst, size_t n)
{
    const char *end = out + strlen(out), *start;

    while (end > out && (end[-1] == '\n' || end[-1] == ' ')) end--;
    start = end;
    while (start > out && start[-1] != '\n') start--;
    if ((size_t)(end - start) >= n) start = end - (n - 1);
    memcpy(dst, start, (size_t)(end - start));
    dst[end - start] = '\0';
}

void stp_fsck_run(Storage *st, const char *node, int flags, int timeout_s, StorageFsckResult *out)
{
    char tool[PATH_MAX], lastl[120];
    const char *argv[6];
    StorageRunResult rr;
    int n = 0;

    memset(out, 0, sizeof(*out));
    out->exit_code = -1;
    if (stp_find_tool(st, "e2fsck", tool, sizeof(tool)) < 0) {
        out->verdict = STORAGE_FSCK_NO_TOOL;
        stp_errf(out->note, sizeof(out->note), "e2fsck is not installed");
        return;
    }
    if (timeout_s < 1) timeout_s = STORAGE_FSCK_DEFAULT_TIMEOUT_S;
    if (timeout_s > 3600) timeout_s = 3600;
    argv[n++] = tool;
    argv[n++] = (flags & 2) ? "-n" : "-p";
    if (flags & 1) argv[n++] = "-f";
    argv[n++] = node;
    argv[n] = NULL;
    (void)stp_run(st, argv, NULL, timeout_s * 1000, &rr);
    out->exit_code = rr.exit_code;
    out->verdict = storage_fsck_classify(&rr);
    last_line(rr.output, lastl, sizeof(lastl));
    switch (out->verdict) {
    case STORAGE_FSCK_TIMEOUT:
        stp_errf(out->note, sizeof(out->note), "e2fsck did not finish within %d s and was killed", timeout_s);
        break;
    case STORAGE_FSCK_NO_TOOL:
        stp_errf(out->note, sizeof(out->note), "e2fsck could not be started: %s", strerror(rr.spawn_errno));
        break;
    case STORAGE_FSCK_FAILED:
        if (rr.term_signal)
            stp_errf(out->note, sizeof(out->note), "e2fsck was killed by signal %d", rr.term_signal);
        else
            stp_errf(out->note, sizeof(out->note), "e2fsck exit %d%s%s", rr.exit_code, lastl[0] ? ": " : "", lastl);
        break;
    default:
        stp_errf(out->note, sizeof(out->note), "e2fsck exit %d%s%s", rr.exit_code, lastl[0] ? ": " : "", lastl);
        break;
    }
}
