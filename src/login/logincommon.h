/* logincommon - small helpers shared by aether-getty, aether-login and aether-priv: account lookup without NSS (the images are
 * static), terminal handling, and the sessiond client. Nothing here authenticates: that is src/auth only. */
#ifndef AETHER_LOGINCOMMON_H
#define AETHER_LOGINCOMMON_H

#include <stddef.h>
#include <sys/types.h>

typedef struct {
    char name[33], home[256], shell[256], gecos[81];
    unsigned uid, gid;
} PwEnt;

/* /etc/passwd lookups, root = path prefix ("" = real). 0 found, -1 not found / unreadable. */
int pw_by_name(const char *root, const char *name, PwEnt *out);
int pw_by_uid(const char *root, unsigned uid, PwEnt *out);
/* gid + supplementary groups of `user` from /etc/group; returns the count written to out (primary first), at most max. */
int pw_groups(const char *root, const char *user, unsigned primary, gid_t *out, int max);
/* Does `user` belong to group `group` (primary gid or member list)? */
int pw_in_group(const char *root, const PwEnt *u, const char *group);

/* Read one line from fd 0 with echo off (secret) or on. Returns length, -1 on EOF/timeout/error. The buffer is NUL-terminated. */
int tty_read_line(const char *prompt, int echo, char *buf, size_t sz, int timeout_s);
/* Make `path` (e.g. /dev/tty1) the controlling terminal of the calling process and fds 0..2. Requires session leadership. */
int tty_acquire(const char *path, int hangup_first, char *err, size_t errsz);

/* sessiond over aipc. Returns the aipc code (0 ok); the id/message line is copied into out. */
int sessiond_call(const char *method, const char *const *args, int nargs, char *out, size_t outsz);

#endif
