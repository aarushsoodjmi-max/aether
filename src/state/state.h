/* state.h - persistent state on a disk-booted system (Phase 1, P1.8): `aether state init | status | rotate-logs`.
 *
 * What persists: /etc (configuration), /var (state, logs), /home, /root: they live on the installed root (or /home partition), so they
 * survive reboots by construction. This module makes that safe:
 *   - ensure the directories exist with the documented modes;
 *   - first boot: copy the defaults shipped in /usr/share/aether/defaults/ into place WITHOUT ever overwriting an existing file
 *     (open(O_CREAT|O_EXCL)), so local changes survive upgrades and re-runs;
 *   - record whether the previous shutdown was clean (init writes /var/lib/aether/state/clean-shutdown after stopping every service and
 *     unmounting, just before the read-only remount; `init` consumes it: a missing marker after the first boot means a crash or power loss);
 *   - rotate the logs under /var/log/aether with alog_rotate, before the services that write them start.
 * Shutdown ordering is ASS's: dependents stop first in reverse order, then aether-stored unmounts, then init remounts root read-only. */
#ifndef AETHER_STATE_H
#define AETHER_STATE_H

#include <limits.h>
#include <stdio.h>

#define STATE_DIR        "/var/lib/aether/state"
#define STATE_FIRSTBOOT  "/var/lib/aether/state/first-boot-done"
#define STATE_CLEAN      "/var/lib/aether/state/clean-shutdown"
#define STATE_LASTBOOT   "/var/lib/aether/state/last-boot"
#define STATE_DEFAULTS   "/usr/share/aether/defaults"
#define STATE_LOGDIR     "/var/log/aether"

typedef struct { char root[PATH_MAX]; } State;

typedef enum { STATE_PREV_FIRST = 0, STATE_PREV_CLEAN, STATE_PREV_UNCLEAN } StatePrev;

int  state_init(State *s, const char *root);
/* Create the persistent directories (modes fixed, not umask dependent). 0 or -1 with err. */
int  state_ensure_dirs(const State *s, char *err, size_t errsz);
/* Copy every regular file below /usr/share/aether/defaults to the same relative path under root unless it already exists.
 * Symbolic links and other file types are skipped. Returns the number copied, or -1 with err. *skipped counts the existing ones. */
int  state_populate(const State *s, int *skipped, char *err, size_t errsz);
/* Decide and record how the previous boot ended, consuming the clean marker. */
StatePrev state_boot_check(const State *s, char *err, size_t errsz);
const char *state_prev_name(StatePrev p);
/* Rotate every *.log in /var/log/aether (alog_rotate). Returns how many were rotated. */
int  state_rotate_logs(const State *s, long long max_bytes, int keep);
int  state_status(const State *s, FILE *o);

int  aether_state_command(const char *root, const char *cmd, int argc, char **argv);
void aether_state_usage(FILE *o);

#endif
