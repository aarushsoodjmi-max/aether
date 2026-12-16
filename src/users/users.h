/*
 * users - Aether user, group and session management (docs/users-sessions.md).
 *
 * Identity lives in the standard Linux files /etc/passwd, /etc/group and /etc/shadow, so every
 * existing tool and a future PAM/login stack agree with Aether. Aether never stores or handles a
 * password: accounts it creates are locked ("!" in /etc/shadow). Session records live in
 * /run/aether/sessions (tmpfs: gone at reboot, by design).
 *
 * The same method table serves the sessiond daemon (over aipc) and the `aether` CLI (locally,
 * for ACL-any read methods, when sessiond is not running). Handler ctx is the Users*.
 */
#ifndef AETHER_USERS_H
#define AETHER_USERS_H

#include <stddef.h>
#include "../ipc/aipc.h"

#define USERS_UID_MIN 1000u      /* first regular user; below is a system account */
#define USERS_UID_MAX 59999u
#define USERS_MAX_SESSIONS 64

typedef struct Users Users;

/* A session as the seat and the CLI see it. */
typedef struct {
    char id[16], user[33], type[12], tty[16], seat[12];
    unsigned uid, gid;
    long leader;
    int vt, locked, active;
} UsersSessInfo;

/* sessiond tells the seat when sessions appear and disappear (a leader that exits triggers `removed` too). */
typedef struct {
    void *ud;
    void (*session_added)(void *ud, const UsersSessInfo *s);
    void (*session_removed)(void *ud, const UsersSessInfo *s);
    void (*session_changed)(void *ud, const UsersSessInfo *s);     /* lock state changed */
    int  (*session_activate)(void *ud, const char *id, char *err, size_t errsz);   /* `session-activate`; 0 or -1 */
} UsersHooks;

typedef struct { char name[33]; unsigned uid, gid; char gecos[81], home[256], shell[256]; } UserEnt;
typedef struct { char name[33]; unsigned gid; char members[1024]; } GroupEnt;

/* root: path prefix for /etc, /home, /run, /proc ("" or NULL = the real system). */
Users *users_new(const char *root);
void   users_free(Users *u);
/* Daemon tick: forgets sessions whose leader process has gone (throttled to every 5 s). */
void   users_tick(Users *u);
const AipcService *users_service(void);
void   users_set_hooks(Users *u, const UsersHooks *h);
/* The seat's view of the world. users_session_of_pid: the session whose leader is `pid` or an ancestor of it
 * (walks /proc ppid links; 0 found, -1 none). users_mark_active makes `id` the one active session of its seat. */
int    users_session_list(Users *u, UsersSessInfo *out, int max);
int    users_session_of_pid(Users *u, long pid, UsersSessInfo *out);
int    users_mark_active(Users *u, const char *id);   /* id NULL: nobody is active */

/* Pure parsers, exposed for unit tests. 0 on success, -1 for a malformed line. */
int users_parse_passwd_line(const char *line, UserEnt *out);
int users_parse_group_line(const char *line, GroupEnt *out);

#endif
