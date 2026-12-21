/*
 * hwd_common - helpers shared by the Phase 3 hardware daemons and their libraries (power, audio, hotplug).
 *
 * Every function takes a `root` prefix ("" = the real system) so the unit tests can run against fixture trees,
 * exactly like src/hw. Nothing here spawns a program or goes through a shell.
 */
#ifndef AETHER_HWD_COMMON_H
#define AETHER_HWD_COMMON_H

#include <stddef.h>
#include <sys/types.h>

/* Join root + printf-style tail into out. 0 or -1 (too long). */
int hwd_path(char *out, size_t sz, const char *root, const char *fmt, ...) __attribute__((format(printf, 4, 5)));

/* First line of a small file, trimmed. 0 ok, -1 absent/unreadable/empty. */
int hwd_read_str(const char *path, char *out, size_t sz);
/* Whole text file, read until EOF (procfs/sysfs report st_size 0, so aperm_read_file cannot be used on them). malloc'd, NUL-terminated,
 * truncated at `max` bytes; NULL when unreadable. */
char *hwd_read_text(const char *path, size_t max);
/* A whole base-10 integer on the first line. 0 ok, -1 absent or not a number. */
int hwd_read_ll(const char *path, long long *v);
/* Write a short string (no newline added unless nl). 0 ok, -1 with errno set. */
int hwd_write_str(const char *path, const char *s);
int hwd_write_ll(const char *path, long long v);

/* Is `name` a safe single path component of a sysfs class directory (no slash, no dots-only, bounded)? */
int hwd_valid_component(const char *name);

/* Sorted names in a directory (hidden entries skipped). Returns count, 0 when the directory is absent. */
int hwd_list(const char *dir, char (*names)[48], int max);

/* May `uid` change hardware settings on behalf of the user at the keyboard? Root always; otherwise only the owner
 * of the ACTIVE session of seat0 (read from the session records under <root>/run/aether/sessions: UID= and ACTIVE=1). Not locked-out:
 * a locked session still owns the seat, so volume/brightness keys keep working at the lock screen. */
int hwd_uid_is_active_user(const char *root, uid_t uid);

/* The active session of seat0: its uid/gid (0 found, -1 none). Used to run per-user actions (the screen lock before sleep). */
int hwd_active_session(const char *root, uid_t *uid, gid_t *gid);

/* key=value state file helpers (atomic replace, 0644, root-owned). Keys: [a-z0-9_.-]{1,40}; values: printable, <= 120. */
int hwd_state_get(const char *path, const char *key, char *out, size_t sz);   /* 0 found, -1 absent */
int hwd_state_set(const char *path, const char *key, const char *val);          /* 0 or -1 */

/* Parse "key = value" config text (comments with #). Calls fn(key, value, ctx) per line. Returns lines accepted. */
int hwd_parse_conf(const char *text, void (*fn)(const char *key, const char *val, void *ctx), void *ctx);

#endif
