#ifndef AETHER_BOOTSTATE_H
#define AETHER_BOOTSTATE_H

/*
 * Boot-lifecycle support owned by Aether init (docs/boot-lifecycle.md):
 *   - runtime directories and their permissions,
 *   - boot-target selection (kernel command line > boot.conf > default),
 *   - the boot-state files in /run/aether that other components read:
 *       boot-target   one word: rescue | multi-user | graphical
 *       boot-status   key=value report of the stages passed so far
 * Nothing here needs PID 1; everything takes an optional root prefix so the
 * unit tests run on a scratch directory.
 */

#include <stddef.h>
#include <sys/types.h>

#define AETHER_RUN_DIR      "/run/aether"
#define AETHER_BOOT_TARGET  "/run/aether/boot-target"
#define AETHER_BOOT_STATUS  "/run/aether/boot-status"

typedef struct { const char *path; mode_t mode; } AetherRuntimeDir;
extern const AetherRuntimeDir aether_runtime_dirs[];
extern const int aether_runtime_dir_count;

/* Create every runtime directory below root ("" = real root) with its mode
 * (mkdir -p; the mode is also enforced on a directory that already exists, but
 * ownership is never changed and a non-directory is reported, not removed).
 * Returns the number of failures; the first failing path goes to bad (optional). */
int aether_runtime_dirs_ensure(const char *root, char *bad, size_t badsz);

typedef enum { AETHER_TSRC_DEFAULT = 0, AETHER_TSRC_CONFIG, AETHER_TSRC_CMDLINE } AetherTargetSource;
const char *aether_target_source_name(AetherTargetSource s);

/* Find "aether.target=VALUE" (a whole word) in a kernel command line.
 * Returns 0 found and valid (copied to out), 1 found but invalid (value copied,
 * truncated, for the message), -1 absent. The last occurrence wins. */
int aether_cmdline_target(const char *cmdline, char *out, size_t outsz);

/* Decide the boot target. cmdline may be NULL; configured is boot.target from
 * the loaded configuration (NULL = default). An invalid command-line value is
 * ignored (and reported through *cmdline_bad when non-NULL) rather than
 * trusted. Always yields a valid target in out. */
void aether_select_target(const char *cmdline, const char *configured,
                          char *out, size_t outsz, AetherTargetSource *src,
                          int *cmdline_bad);

#define AETHER_BOOT_STAGES_MAX 12

typedef struct {
    char name[24];
    int  ok;
    long long at_ms;               /* since kernel boot (CLOCK_BOOTTIME) */
} AetherStage;

typedef struct {
    char target[16];
    AetherTargetSource source;
    AetherStage stages[AETHER_BOOT_STAGES_MAX];
    int nstages;
    int problems;                  /* non-fatal failures so far */
    char first_problem[120];
} AetherBootState;

void aether_boot_state_init(AetherBootState *bs, const char *target, AetherTargetSource src);
/* Record a stage (ok = 0 marks the boot degraded and counts a problem; why is
 * kept for the first problem). at_ms comes from the caller (testable). */
void aether_boot_stage(AetherBootState *bs, const char *name, int ok, long long at_ms, const char *why);
/* Atomically (re)write the two state files below root. 0 ok, -1 error. */
int  aether_boot_state_write(const AetherBootState *bs, const char *root);

#endif
