/*
 * aipc - Aether IPC v1 (docs/ipc.md).
 *
 * One request, one reply, one UNIX stream connection per call. The text
 * protocol is deliberately tiny:
 *
 *   request:  aipc1 METHOD [ARG...]\n          (single spaces, ARGs percent-escaped)
 *   reply:    aipc1 ok\n    d LINE\n ... .\n   success, zero or more data lines
 *             aipc1 err CODE MESSAGE\n .\n     failure (MESSAGE percent-escaped)
 *
 * The server identifies the caller with SO_PEERCRED (kernel-provided, not
 * claimable by the client) and authorises every method against an ACL level.
 * Nothing here parses or executes shell input; nothing allocates unbounded memory.
 *
 * Services are discovered by name: /run/aether/ipc/NAME.sock
 * (override the directory with $AETHER_IPC_DIR).
 */
#ifndef AETHER_AIPC_H
#define AETHER_AIPC_H

#include <stddef.h>
#include <sys/types.h>

#define AIPC_PROTO          "aipc1"
#define AIPC_REQ_MAX        4096          /* whole request line, without '\n' */
#define AIPC_REPLY_MAX      65536         /* whole reply */
#define AIPC_MAX_ARGS       16
#define AIPC_METHOD_MAX     32
#define AIPC_MSG_MAX        200
#define AIPC_SERVICE_MAX    32
#define AIPC_DEFAULT_DIR    "/run/aether/ipc"
#define AIPC_DEFAULT_TIMEOUT_MS 5000      /* client, whole call */
#define AIPC_SERVER_TIMEOUT_MS  500       /* server, per connection: a stalled client cannot wedge a daemon */

/* Result codes: the server sends the first group; the client library adds the
 * transport group (never sent on the wire by a server). */
typedef enum {
    AIPC_OK = 0,
    AIPC_E_BAD_REQUEST,      /* malformed request line */
    AIPC_E_UNKNOWN_METHOD,
    AIPC_E_DENIED,           /* caller not allowed to use this method */
    AIPC_E_INVALID_ARG,      /* wrong argument count or a value failed validation */
    AIPC_E_NOT_FOUND,        /* the named object does not exist */
    AIPC_E_BUSY,
    AIPC_E_FAILED,           /* the operation was attempted and failed */
    AIPC_E_TOO_LARGE,        /* request or reply over the limit */
    AIPC_E_UNAVAILABLE,      /* transport: service not running / socket not reachable */
    AIPC_E_TIMEOUT,          /* transport: no complete reply in time */
    AIPC_E_PROTOCOL,         /* transport: reply is not valid aipc1 */
    AIPC_E_COUNT
} AipcCode;

const char *aipc_code_name(AipcCode c);           /* "ok", "denied", ... */
int         aipc_code_parse(const char *name);    /* -> AipcCode or -1 */
/* Map to `aether` CLI exit codes: ok 0; unavailable/timeout 3 (component unreachable);
 * bad request/invalid arg 2 (usage); everything else 1. */
int         aipc_exit_status(AipcCode c);

/* ------------------------------------------------------------------ escaping */

/* Percent-escape `in` into out. Bytes outside [A-Za-z0-9._/:@=+,-] become %XX.
 * Returns the length written (without NUL) or -1 if out is too small. An empty
 * string is not representable as an argument (see aipc_request_parse). */
int aipc_escape(const char *in, char *out, size_t outsz);
/* Decode %XX in place. Returns the new length, or -1 for a bad escape, an escape
 * that decodes to NUL or a control character (< 0x20, 0x7f). */
int aipc_unescape(char *s);

/* ------------------------------------------------------------------- request */

typedef struct {
    char  method[AIPC_METHOD_MAX + 1];
    int   argc;
    char *argv[AIPC_MAX_ARGS];       /* decoded; point into buf */
    char  buf[AIPC_REQ_MAX + 1];
} AipcRequest;

/* Parse one request line (no trailing newline). 0, or AIPC_E_BAD_REQUEST /
 * AIPC_E_TOO_LARGE with a reason in err. Rejects non-printable bytes, empty tokens,
 * a missing/other protocol tag, bad method names and more than AIPC_MAX_ARGS arguments. */
int aipc_request_parse(const char *line, AipcRequest *rq, char *err, size_t errsz);
/* Build "aipc1 METHOD ARG...\n". Returns length or -1 (too long, bad method, empty/too many args). */
int aipc_request_format(char *out, size_t outsz, const char *method,
                        const char *const *args, int nargs);

/* --------------------------------------------------------------------- server */

typedef struct { uid_t uid; gid_t gid; pid_t pid; } AipcCaller;

typedef enum {
    AIPC_ACL_ANY = 0,        /* any local user */
    AIPC_ACL_GROUP,          /* root, or a caller whose primary gid is the service's group (see docs/security.md) */
    AIPC_ACL_ROOT            /* uid 0 only */
} AipcAcl;

const char *aipc_acl_name(AipcAcl a);
/* Pure policy decision, unit-tested. `group` is only used for AIPC_ACL_GROUP. */
int aipc_authorize(AipcAcl acl, gid_t group, const AipcCaller *who);

/* Reply builder passed to handlers. Data lines are single lines of text; control
 * characters are replaced by '?' so a handler cannot break the framing. */
typedef struct {
    char  *buf;  size_t sz, used;
    int    overflow;
    char   msg[AIPC_MSG_MAX + 1];    /* error text when the handler returns non-zero */
} AipcReply;

void aipc_reply_line(AipcReply *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* Set the error message and return `code` (convenience: `return aipc_fail(r, AIPC_E_NOT_FOUND, "...")`). */
int  aipc_fail(AipcReply *r, AipcCode code, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

typedef int (*AipcHandler)(void *ctx, const AipcCaller *who, int argc, char **argv, AipcReply *r);

typedef struct {
    const char *name;        /* [a-z0-9._-]{1,32} */
    AipcAcl     acl;
    int         min_args, max_args;
    AipcHandler fn;
    const char *help;        /* shown by the built-in `methods` */
} AipcMethod;

typedef struct {
    const char       *name;       /* service name, for messages */
    const AipcMethod *methods;
    size_t            nmethods;
    gid_t             group;      /* for AIPC_ACL_GROUP methods */
} AipcService;

/* Transport-independent request execution (unit-tested directly). Writes the
 * complete wire reply into out (NUL-terminated) and returns the code it carries.
 * Built-in methods, ACL ANY: `ping` -> "pong", `methods` -> "NAME ACL [HELP]" lines. */
AipcCode aipc_handle_request(const AipcService *svc, void *ctx, const AipcCaller *who,
                             const char *line, char *out, size_t outsz);

/* Create a listening socket at path: stale socket files are replaced only if nothing
 * answers on them; a path that exists and is not a socket is never touched. Binds under
 * umask 0777 and then sets `mode`. Returns the fd, or -1 with err set. */
int  aipc_listen(const char *path, mode_t mode, char *err, size_t errsz);
/* Accept one connection from lfd (non-blocking listener), read one request with the
 * per-connection deadline, dispatch, reply, close. Never blocks longer than timeout_ms
 * (0 = AIPC_SERVER_TIMEOUT_MS). Safe to call from a poll loop whenever lfd is readable. */
void aipc_serve_one(int lfd, const AipcService *svc, void *ctx, int timeout_ms);

/* ---------------------------------------------------------------------- client */

typedef struct {
    AipcCode code;                   /* AIPC_OK or the reason */
    char     message[AIPC_MSG_MAX + 1];
} AipcResult;

/* Call `method` on the service listening at sockpath. Data lines of a success reply are
 * written to out ("text\n" each, NUL-terminated; out may be NULL if outsz == 0).
 * timeout_ms bounds the whole call (0 = AIPC_DEFAULT_TIMEOUT_MS). Never blocks forever,
 * never exits, never writes past outsz. */
AipcCode aipc_call(const char *sockpath, const char *method, const char *const *args, int nargs,
                   int timeout_ms, char *out, size_t outsz, AipcResult *res);

/* Discovery. `dir` NULL => $AETHER_IPC_DIR or AIPC_DEFAULT_DIR. */
int aipc_valid_service(const char *name);
int aipc_socket_path(char *buf, size_t sz, const char *dir, const char *service);   /* 0 or -1 */
/* Names of the sockets present in dir (sorted, at most max). Returns the count, or -1 if
 * the directory cannot be read. Presence is not liveness: use `ping`. */
int aipc_discover(const char *dir, char names[][AIPC_SERVICE_MAX + 1], int max);

#endif
