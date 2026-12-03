/*
 * aperm - Aether permission and input-validation conventions (docs/security.md).
 *
 * Small, pure-ish helpers every Aether daemon uses instead of ad-hoc checks:
 *   - validators for names, paths and device identifiers (allow-lists, not deny-lists)
 *   - ownership/mode checks for configuration and state files
 *   - creation of state directories with an explicit mode and owner, never through a symlink
 * Nothing here runs a shell or starts a program.
 */
#ifndef AETHER_APERM_H
#define AETHER_APERM_H

#include <stddef.h>
#include <sys/types.h>

/* Conventional modes (docs/security.md). */
#define APERM_MODE_CONFIG   0644   /* /etc/aether NAME.conf: world-readable, root-writable */
#define APERM_MODE_SECRET   0600   /* shadow-style and credential-bearing files */
#define APERM_MODE_STATEDIR 0755   /* /var/lib/aether/NAME */
#define APERM_MODE_PRIVDIR  0700   /* directories only root may enter */
#define APERM_MODE_RUNDIR   0755   /* /run/aether subdirectories: readable, root-writable */

/* user/group names: [a-z_][a-z0-9_-]{0,31}, not "." or "..". */
int aperm_valid_username(const char *s);
/* Absolute path: starts with '/', at most max bytes, printable ASCII, no empty, "." or ".."
 * component, no trailing slash (except "/" itself). */
int aperm_valid_abs_path(const char *s, size_t max);
/* Kernel block device name as seen in /sys/block: [a-z][a-z0-9_-]{0,31} optionally
 * followed by partition digits / 'p' digits. No slashes. */
int aperm_valid_devname(const char *s);
/* Filesystem type name accepted for mounts: [a-z0-9]{1,16}. */
int aperm_valid_fstype(const char *s);
/* Network interface name as the kernel accepts it: 1..15 bytes, no '/', ':', space or control. */
int aperm_valid_ifname(const char *s);

/* lstat `path` and require: a regular file (not a symlink), owned by uid 0 or `owner`
 * (pass (uid_t)-1 for root only), and no mode bit in `forbid` (e.g. 022 = not group/other
 * writable). 0 if acceptable; -1 with a reason in err. */
int aperm_check_file(const char *path, uid_t owner, mode_t forbid, char *err, size_t errsz);
/* Same for a directory. */
int aperm_check_dir(const char *path, uid_t owner, mode_t forbid, char *err, size_t errsz);

/* Ensure `path` is a directory with exactly `mode`, owned by uid:gid. A missing last component
 * is created; the parent must already exist. A symlink or non-directory in the way is an error.
 * Uses O_NOFOLLOW|O_DIRECTORY and fchmod/fchown on the descriptor (no path races). 0 or -1. */
int aperm_ensure_dir(const char *path, mode_t mode, uid_t uid, gid_t gid, char *err, size_t errsz);

/* Read a whole regular file (O_NOFOLLOW, at most max bytes) into a malloc'd, NUL-terminated buffer.
 * Returns NULL with err set on failure (missing, not regular, too large, I/O error). *len may be NULL. */
char *aperm_read_file(const char *path, size_t max, size_t *len, char *err, size_t errsz);

/* Replace `path` atomically with `data`: temp file in the same directory (O_EXCL|O_NOFOLLOW, created 0600),
 * fchmod to `mode`, fchown to uid:gid (pass (uid_t)-1/(gid_t)-1 to keep the process's own), fsync, rename,
 * fsync of the directory. The old file stays intact on any failure. 0 or -1. */
int aperm_write_file_atomic(const char *path, const void *data, size_t len, mode_t mode,
                            uid_t uid, gid_t gid, char *err, size_t errsz);

#endif
