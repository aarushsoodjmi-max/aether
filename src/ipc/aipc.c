/* aipc - Aether IPC v1. Specification: docs/ipc.md. */
#define _GNU_SOURCE
#include "aipc.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------- codes */

static const char *const kCodeName[AIPC_E_COUNT] = {
    "ok", "bad-request", "unknown-method", "denied", "invalid-arg", "not-found", "busy",
    "failed", "too-large", "unavailable", "timeout", "protocol"
};

const char *aipc_code_name(AipcCode c)
{
    return (c >= 0 && c < AIPC_E_COUNT) ? kCodeName[c] : "failed";
}

int aipc_code_parse(const char *name)
{
    if (!name)
        return -1;
    for (int i = 0; i < AIPC_E_COUNT; i++)
        if (strcmp(name, kCodeName[i]) == 0)
            return i;
    return -1;
}

int aipc_exit_status(AipcCode c)
{
    switch (c) {
    case AIPC_OK: return 0;
    case AIPC_E_UNAVAILABLE:
    case AIPC_E_TIMEOUT: return 3;
    case AIPC_E_BAD_REQUEST:
    case AIPC_E_INVALID_ARG: return 2;
    default: return 1;
    }
}

const char *aipc_acl_name(AipcAcl a)
{
    return a == AIPC_ACL_ROOT ? "root" : a == AIPC_ACL_GROUP ? "group" : "any";
}

int aipc_authorize(AipcAcl acl, gid_t group, const AipcCaller *who)
{
    if (!who)
        return 0;
    if (who->uid == 0)
        return 1;                       /* root may do everything */
    switch (acl) {
    case AIPC_ACL_ANY:   return 1;
    case AIPC_ACL_GROUP: return who->gid == group;
    default:             return 0;
    }
}

/* ---------------------------------------------------------------- escaping */

static int plain_byte(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '.' || c == '_' || c == '/' || c == ':' || c == '@' || c == '=' ||
           c == '+' || c == ',' || c == '-';
}

int aipc_escape(const char *in, char *out, size_t outsz)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;

    if (!in || !out || outsz == 0)
        return -1;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        if (plain_byte(*p)) {
            if (o + 1 >= outsz)
                return -1;
            out[o++] = (char)*p;
        } else {
            if (o + 3 >= outsz)
                return -1;
            out[o++] = '%';
            out[o++] = hex[*p >> 4];
            out[o++] = hex[*p & 15];
        }
    }
    out[o] = '\0';
    return (int)o;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int aipc_unescape(char *s)
{
    size_t o = 0;

    if (!s)
        return -1;
    for (size_t i = 0; s[i]; i++) {
        if (s[i] == '%') {
            int h = hexval(s[i + 1]), l = h < 0 ? -1 : hexval(s[i + 2]);
            int v;

            if (h < 0 || l < 0)
                return -1;
            v = h * 16 + l;
            if (v < 0x20 || v == 0x7f)
                return -1;
            s[o++] = (char)v;
            i += 2;
        } else {
            s[o++] = s[i];
        }
    }
    s[o] = '\0';
    return (int)o;
}

/* ----------------------------------------------------------------- request */

static void set_err(char *err, size_t sz, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void set_err(char *err, size_t sz, const char *fmt, ...)
{
    va_list ap;

    if (!err || sz == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(err, sz, fmt, ap);
    va_end(ap);
}

static int valid_method(const char *m)
{
    size_t n = m ? strlen(m) : 0;

    if (n == 0 || n > AIPC_METHOD_MAX)
        return 0;
    for (size_t i = 0; i < n; i++) {
        char c = m[i];

        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

int aipc_request_parse(const char *line, AipcRequest *rq, char *err, size_t errsz)
{
    size_t n;
    char *tok, *save = NULL;
    int ntok = 0;

    memset(rq, 0, sizeof(*rq));
    if (!line) {
        set_err(err, errsz, "empty request");
        return AIPC_E_BAD_REQUEST;
    }
    n = strlen(line);
    if (n > AIPC_REQ_MAX) {
        set_err(err, errsz, "request longer than %d bytes", AIPC_REQ_MAX);
        return AIPC_E_TOO_LARGE;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)line[i];

        if (c < 0x20 || c > 0x7e) {
            set_err(err, errsz, "request contains a non-printable byte");
            return AIPC_E_BAD_REQUEST;
        }
    }
    if (n == 0 || line[0] == ' ' || line[n - 1] == ' ' || strstr(line, "  ")) {
        set_err(err, errsz, "empty token (use single spaces)");
        return AIPC_E_BAD_REQUEST;
    }
    memcpy(rq->buf, line, n + 1);
    for (tok = strtok_r(rq->buf, " ", &save); tok; tok = strtok_r(NULL, " ", &save), ntok++) {
        if (ntok == 0) {
            if (strcmp(tok, AIPC_PROTO) != 0) {
                set_err(err, errsz, "unsupported protocol (expected %s)", AIPC_PROTO);
                return AIPC_E_BAD_REQUEST;
            }
        } else if (ntok == 1) {
            if (!valid_method(tok)) {
                set_err(err, errsz, "invalid method name");
                return AIPC_E_BAD_REQUEST;
            }
            snprintf(rq->method, sizeof(rq->method), "%s", tok);
        } else {
            if (rq->argc >= AIPC_MAX_ARGS) {
                set_err(err, errsz, "more than %d arguments", AIPC_MAX_ARGS);
                return AIPC_E_BAD_REQUEST;
            }
            if (aipc_unescape(tok) < 0) {
                set_err(err, errsz, "bad escape in argument %d", rq->argc + 1);
                return AIPC_E_BAD_REQUEST;
            }
            rq->argv[rq->argc++] = tok;
        }
    }
    if (ntok < 2) {
        set_err(err, errsz, "missing method");
        return AIPC_E_BAD_REQUEST;
    }
    return 0;
}

int aipc_request_format(char *out, size_t outsz, const char *method,
                        const char *const *args, int nargs)
{
    size_t o;
    int n;

    if (!out || !valid_method(method) || nargs < 0 || nargs > AIPC_MAX_ARGS)
        return -1;
    n = snprintf(out, outsz, "%s %s", AIPC_PROTO, method);
    if (n < 0 || (size_t)n >= outsz)
        return -1;
    o = (size_t)n;
    for (int i = 0; i < nargs; i++) {
        int e;

        if (!args[i] || !*args[i] || o + 2 >= outsz)
            return -1;
        out[o++] = ' ';
        e = aipc_escape(args[i], out + o, outsz - o);
        if (e < 0)
            return -1;
        o += (size_t)e;
    }
    if (o > AIPC_REQ_MAX || o + 2 > outsz)
        return -1;
    out[o++] = '\n';
    out[o] = '\0';
    return (int)o;
}

/* ------------------------------------------------------------ reply builder */

static void reply_append(AipcReply *r, const char *s, size_t n)
{
    if (r->overflow || r->used + n >= r->sz) {
        r->overflow = 1;
        return;
    }
    memcpy(r->buf + r->used, s, n);
    r->used += n;
    r->buf[r->used] = '\0';
}

void aipc_reply_line(AipcReply *r, const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof(line))
        n = (int)sizeof(line) - 1;
    for (int i = 0; i < n; i++)
        if ((unsigned char)line[i] < 0x20 || line[i] == 0x7f)
            line[i] = '?';
    reply_append(r, "d ", 2);
    reply_append(r, line, (size_t)n);
    reply_append(r, "\n", 1);
}

int aipc_fail(AipcReply *r, AipcCode code, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(r->msg, sizeof(r->msg), fmt, ap);
    va_end(ap);
    for (char *p = r->msg; *p; p++)
        if ((unsigned char)*p < 0x20 || *p == 0x7f)
            *p = '?';
    return (int)code;
}

/* ----------------------------------------------------------------- dispatch */

static AipcCode wire_error(char *out, size_t outsz, AipcCode code, const char *msg)
{
    char esc[AIPC_MSG_MAX * 3 + 1];

    if (aipc_escape(msg && *msg ? msg : aipc_code_name(code), esc, sizeof(esc)) < 0)
        snprintf(esc, sizeof(esc), "%s", aipc_code_name(code));
    snprintf(out, outsz, "%s err %s %s\n.\n", AIPC_PROTO, aipc_code_name(code), esc);
    return code;
}

static int builtin_ping(AipcReply *r)
{
    aipc_reply_line(r, "pong");
    return 0;
}

static int builtin_methods(const AipcService *svc, AipcReply *r)
{
    aipc_reply_line(r, "ping any built-in liveness check");
    aipc_reply_line(r, "methods any built-in list of methods");
    for (size_t i = 0; i < svc->nmethods; i++)
        aipc_reply_line(r, "%s %s %s", svc->methods[i].name, aipc_acl_name(svc->methods[i].acl),
                        svc->methods[i].help ? svc->methods[i].help : "");
    return 0;
}

AipcCode aipc_handle_request(const AipcService *svc, void *ctx, const AipcCaller *who,
                             const char *line, char *out, size_t outsz)
{
    AipcRequest *rq;
    AipcReply r;
    char err[AIPC_MSG_MAX + 1], *body;
    const AipcMethod *m = NULL;
    int rc, perr;

    if (!out || outsz < 64)
        return AIPC_E_FAILED;
    out[0] = '\0';
    rq = malloc(sizeof(*rq));
    body = malloc(outsz);
    if (!rq || !body) {
        free(rq);
        free(body);
        return wire_error(out, outsz, AIPC_E_FAILED, "out of memory");
    }
    perr = aipc_request_parse(line, rq, err, sizeof(err));
    if (perr) {
        free(rq);
        free(body);
        return wire_error(out, outsz, (AipcCode)perr, err);
    }
    memset(&r, 0, sizeof(r));
    r.buf = body;
    r.sz = outsz - 32;                      /* room for the header and the terminator */
    body[0] = '\0';

    if (strcmp(rq->method, "ping") == 0 || strcmp(rq->method, "methods") == 0) {
        if (rq->argc != 0)
            rc = aipc_fail(&r, AIPC_E_INVALID_ARG, "%s takes no arguments", rq->method);
        else
            rc = rq->method[0] == 'p' ? builtin_ping(&r) : builtin_methods(svc, &r);
    } else {
        for (size_t i = 0; i < svc->nmethods; i++)
            if (strcmp(svc->methods[i].name, rq->method) == 0) {
                m = &svc->methods[i];
                break;
            }
        if (!m)
            rc = aipc_fail(&r, AIPC_E_UNKNOWN_METHOD, "unknown method: %s", rq->method);
        else if (!aipc_authorize(m->acl, svc->group, who))
            rc = aipc_fail(&r, AIPC_E_DENIED, "permission denied: %s requires %s", m->name,
                           aipc_acl_name(m->acl));
        else if (rq->argc < m->min_args || rq->argc > m->max_args)
            rc = aipc_fail(&r, AIPC_E_INVALID_ARG, "%s expects %d..%d arguments", m->name,
                           m->min_args, m->max_args);
        else
            rc = m->fn(ctx, who, rq->argc, rq->argv, &r);
    }
    if (rc == 0 && r.overflow)
        rc = aipc_fail(&r, AIPC_E_TOO_LARGE, "reply exceeds %zu bytes", r.sz);
    if (rc < 0 || rc >= AIPC_E_COUNT)
        rc = aipc_fail(&r, AIPC_E_FAILED, "internal error");
    if (rc != 0) {
        AipcCode c = wire_error(out, outsz, (AipcCode)rc, r.msg);

        free(rq);
        free(body);
        return c;
    }
    snprintf(out, outsz, "%s ok\n%s.\n", AIPC_PROTO, body);
    free(rq);
    free(body);
    return AIPC_OK;
}

/* --------------------------------------------------------------- transport */

static long long now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int remaining(long long deadline)
{
    long long left = deadline - now_ms();

    return left < 0 ? 0 : left > 1000000 ? 1000000 : (int)left;
}

static int fill_addr(struct sockaddr_un *sa, const char *path, char *err, size_t errsz)
{
    memset(sa, 0, sizeof(*sa));
    sa->sun_family = AF_UNIX;
    if (!path || !*path || strlen(path) >= sizeof(sa->sun_path)) {
        set_err(err, errsz, "socket path empty or too long");
        return -1;
    }
    strcpy(sa->sun_path, path);
    return 0;
}

int aipc_listen(const char *path, mode_t mode, char *err, size_t errsz)
{
    struct sockaddr_un sa;
    struct stat st;
    int fd, rc, e;
    mode_t old;

    if (fill_addr(&sa, path, err, errsz) < 0)
        return -1;
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            set_err(err, errsz, "%s exists and is not a socket", path);
            return -1;
        }
        fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd >= 0) {
            rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
            e = errno;
            close(fd);
            if (rc == 0) {
                set_err(err, errsz, "%s is already served by another process", path);
                return -1;
            }
            if (e != ECONNREFUSED && e != ENOENT) {
                set_err(err, errsz, "%s: %s", path, strerror(e));
                return -1;
            }
        }
        unlink(path);                      /* stale: nothing answers */
    }
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        set_err(err, errsz, "socket: %s", strerror(errno));
        return -1;
    }
    old = umask(0777);                     /* never briefly accessible with the wrong mode */
    rc = bind(fd, (struct sockaddr *)&sa, sizeof(sa));
    e = errno;
    umask(old);
    if (rc < 0 || chmod(path, mode) < 0 || listen(fd, 16) < 0) {
        set_err(err, errsz, "%s: %s", path, strerror(rc < 0 ? e : errno));
        close(fd);
        if (rc == 0)
            unlink(path);
        return -1;
    }
    return fd;
}

/* Read one line (without '\n') until the deadline. Returns its length, or a negative AipcCode. */
static int read_line(int fd, char *buf, size_t max, long long deadline)
{
    size_t got = 0;

    for (;;) {
        struct pollfd pf = { fd, POLLIN, 0 };
        ssize_t n;
        char *nl;
        int pr = poll(&pf, 1, remaining(deadline));

        if (pr < 0 && errno == EINTR)
            continue;
        if (pr <= 0)
            return -(int)AIPC_E_TIMEOUT;
        n = recv(fd, buf + got, max + 1 - got, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (n <= 0)
            return -(int)AIPC_E_BAD_REQUEST;      /* closed before a full line */
        got += (size_t)n;
        buf[got] = '\0';
        nl = memchr(buf, '\n', got);
        if (nl) {
            *nl = '\0';
            return (int)(nl - buf);
        }
        if (got > max)
            return -(int)AIPC_E_TOO_LARGE;
    }
}

static int send_all(int fd, const char *s, size_t len, long long deadline)
{
    size_t off = 0;

    while (off < len) {
        struct pollfd pf = { fd, POLLOUT, 0 };
        ssize_t w;
        int pr = poll(&pf, 1, remaining(deadline));

        if (pr < 0 && errno == EINTR)
            continue;
        if (pr <= 0)
            return -1;
        w = send(fd, s + off, len - off, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (w < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (w <= 0)
            return -1;
        off += (size_t)w;
    }
    return 0;
}

void aipc_serve_one(int lfd, const AipcService *svc, void *ctx, int timeout_ms)
{
    struct ucred cred;
    socklen_t cl = sizeof(cred);
    AipcCaller who;
    char line[AIPC_REQ_MAX + 2], *out;
    long long deadline;
    int fd, n;

    line[0] = '\0';
    fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0)
        return;
    deadline = now_ms() + (timeout_ms > 0 ? timeout_ms : AIPC_SERVER_TIMEOUT_MS);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &cl) < 0) {
        close(fd);                          /* cannot identify the caller: refuse silently */
        return;
    }
    who.uid = cred.uid;
    who.gid = cred.gid;
    who.pid = cred.pid;
    out = malloc(AIPC_REPLY_MAX);
    if (!out) {
        close(fd);
        return;
    }
    n = read_line(fd, line, AIPC_REQ_MAX, deadline);
    if (n < 0) {
        AipcCode c = (AipcCode)(-n);

        if (c != AIPC_E_BAD_REQUEST || line[0])      /* a bare close gets no reply */
            wire_error(out, AIPC_REPLY_MAX, c, c == AIPC_E_TIMEOUT ? "request timed out" :
                       c == AIPC_E_TOO_LARGE ? "request too large" : "incomplete request");
        else
            out[0] = '\0';
    } else {
        aipc_handle_request(svc, ctx, &who, line, out, AIPC_REPLY_MAX);
    }
    if (out[0])
        (void)send_all(fd, out, strlen(out), now_ms() + (timeout_ms > 0 ? timeout_ms : AIPC_SERVER_TIMEOUT_MS));
    free(out);
    close(fd);
}

/* ------------------------------------------------------------------ client */

static AipcCode finish(AipcResult *res, AipcCode c, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static AipcCode finish(AipcResult *res, AipcCode c, const char *fmt, ...)
{
    va_list ap;

    if (res) {
        res->code = c;
        res->message[0] = '\0';
        if (fmt) {
            va_start(ap, fmt);
            vsnprintf(res->message, sizeof(res->message), fmt, ap);
            va_end(ap);
        }
    }
    return c;
}

AipcCode aipc_call(const char *sockpath, const char *method, const char *const *args, int nargs,
                   int timeout_ms, char *out, size_t outsz, AipcResult *res)
{
    struct sockaddr_un sa;
    char req[AIPC_REQ_MAX + 4], e[128], *raw, *line, *save = NULL;
    size_t got = 0, cap, used = 0;
    long long deadline;
    int fd, n, seen_head = 0, seen_end = 0;
    AipcCode code = AIPC_OK;
    char msg[AIPC_MSG_MAX + 1] = "";

    if (out && outsz)
        out[0] = '\0';
    (void)finish(res, AIPC_OK, NULL);
    if (fill_addr(&sa, sockpath, e, sizeof(e)) < 0)
        return finish(res, AIPC_E_INVALID_ARG, "%s", e);
    n = aipc_request_format(req, sizeof(req), method, args, nargs);
    if (n < 0)
        return finish(res, AIPC_E_INVALID_ARG, "invalid method or arguments");
    deadline = now_ms() + (timeout_ms > 0 ? timeout_ms : AIPC_DEFAULT_TIMEOUT_MS);

    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return finish(res, AIPC_E_FAILED, "socket: %s", strerror(errno));
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        int ce = errno;

        close(fd);
        if (ce == EAGAIN)
            return finish(res, AIPC_E_BUSY, "service backlog is full");
        if (ce == EACCES || ce == EPERM)
            return finish(res, AIPC_E_DENIED, "cannot connect to %s: permission denied", sockpath);
        return finish(res, AIPC_E_UNAVAILABLE, "service not running (%s: %s)", sockpath, strerror(ce));
    }
    if (send_all(fd, req, (size_t)n, deadline) < 0) {
        close(fd);
        return finish(res, AIPC_E_TIMEOUT, "could not send the request in time");
    }
    shutdown(fd, SHUT_WR);

    cap = AIPC_REPLY_MAX + 256;
    raw = malloc(cap + 1);
    if (!raw) {
        close(fd);
        return finish(res, AIPC_E_FAILED, "out of memory");
    }
    for (;;) {
        struct pollfd pf = { fd, POLLIN, 0 };
        ssize_t r;
        int pr = poll(&pf, 1, remaining(deadline));

        if (pr < 0 && errno == EINTR)
            continue;
        if (pr <= 0) {
            free(raw);
            close(fd);
            return finish(res, AIPC_E_TIMEOUT, "no complete reply within the timeout");
        }
        r = recv(fd, raw + got, cap - got, 0);
        if (r < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (r < 0) {
            free(raw);
            close(fd);
            return finish(res, AIPC_E_UNAVAILABLE, "connection error: %s", strerror(errno));
        }
        if (r == 0)
            break;
        got += (size_t)r;
        if (got >= cap) {
            free(raw);
            close(fd);
            return finish(res, AIPC_E_TOO_LARGE, "reply exceeds %d bytes", AIPC_REPLY_MAX);
        }
    }
    close(fd);
    raw[got] = '\0';
    if (got == 0) {
        free(raw);
        return finish(res, AIPC_E_PROTOCOL, "service closed the connection without a reply");
    }
    if (memchr(raw, '\0', got) != NULL) {
        free(raw);
        return finish(res, AIPC_E_PROTOCOL, "reply contains a NUL byte");
    }

    for (line = strtok_r(raw, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (seen_end) {
            code = AIPC_E_PROTOCOL;
            snprintf(msg, sizeof(msg), "data after the end marker");
            break;
        }
        if (!seen_head) {
            char *w1, *w2, *w3 = NULL, *s2 = NULL;

            if (strncmp(line, AIPC_PROTO " ", strlen(AIPC_PROTO) + 1) != 0) {
                code = AIPC_E_PROTOCOL;
                snprintf(msg, sizeof(msg), "not an aipc1 reply");
                break;
            }
            strtok_r(line, " ", &s2);
            w1 = strtok_r(NULL, " ", &s2);
            if (w1 && strcmp(w1, "ok") == 0) {
                seen_head = 1;
                continue;
            }
            if (w1 && strcmp(w1, "err") == 0) {
                int pc;

                w2 = strtok_r(NULL, " ", &s2);
                w3 = strtok_r(NULL, "", &s2);
                pc = aipc_code_parse(w2);
                if (pc <= 0 || pc >= AIPC_E_UNAVAILABLE) {
                    code = AIPC_E_PROTOCOL;
                    snprintf(msg, sizeof(msg), "bad error code from service");
                    break;
                }
                code = (AipcCode)pc;
                if (w3) {
                    char tmp[AIPC_MSG_MAX * 3 + 1];

                    snprintf(tmp, sizeof(tmp), "%s", w3);
                    if (aipc_unescape(tmp) < 0)
                        snprintf(tmp, sizeof(tmp), "%s", aipc_code_name(code));
                    snprintf(msg, sizeof(msg), "%.*s", AIPC_MSG_MAX, tmp);
                }
                seen_head = 2;
                continue;
            }
            code = AIPC_E_PROTOCOL;
            snprintf(msg, sizeof(msg), "bad reply header");
            break;
        }
        if (strcmp(line, ".") == 0) {
            seen_end = 1;
            continue;
        }
        if (seen_head == 1 && strncmp(line, "d ", 2) == 0) {
            size_t l = strlen(line + 2);

            if (out && outsz) {
                if (used + l + 1 >= outsz) {
                    code = AIPC_E_TOO_LARGE;
                    snprintf(msg, sizeof(msg), "reply does not fit the caller's buffer");
                    break;
                }
                memcpy(out + used, line + 2, l);
                used += l;
                out[used++] = '\n';
                out[used] = '\0';
            }
            continue;
        }
        code = AIPC_E_PROTOCOL;
        snprintf(msg, sizeof(msg), "unexpected line in reply");
        break;
    }
    if (code == AIPC_OK && !seen_end) {
        code = AIPC_E_PROTOCOL;
        snprintf(msg, sizeof(msg), "truncated reply (no end marker)");
    }
    if (code != AIPC_OK && out && outsz && code != AIPC_E_TOO_LARGE)
        out[0] = '\0';
    free(raw);
    return finish(res, code, "%s", msg);
}

/* --------------------------------------------------------------- discovery */

int aipc_valid_service(const char *name)
{
    size_t n = name ? strlen(name) : 0;

    if (n == 0 || n > AIPC_SERVICE_MAX)
        return 0;
    for (size_t i = 0; i < n; i++) {
        char c = name[i];

        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return 0;
    }
    return 1;
}

static const char *ipc_dir(const char *dir)
{
    const char *e;

    if (dir)
        return dir;
    e = getenv("AETHER_IPC_DIR");
    return e && *e ? e : AIPC_DEFAULT_DIR;
}

int aipc_socket_path(char *buf, size_t sz, const char *dir, const char *service)
{
    int n;

    if (!aipc_valid_service(service))
        return -1;
    n = snprintf(buf, sz, "%s/%s.sock", ipc_dir(dir), service);
    return (n < 0 || (size_t)n >= sz) ? -1 : 0;
}

static int cmp_names(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

int aipc_discover(const char *dir, char names[][AIPC_SERVICE_MAX + 1], int max)
{
    DIR *d = opendir(ipc_dir(dir));
    struct dirent *de;
    int n = 0;

    if (!d)
        return -1;
    while ((de = readdir(d)) != NULL && n < max) {
        size_t l = strlen(de->d_name);
        char full[4200];
        struct stat st;

        if (l < 6 || strcmp(de->d_name + l - 5, ".sock") != 0)
            continue;
        if (l - 5 > AIPC_SERVICE_MAX)
            continue;
        memcpy(names[n], de->d_name, l - 5);
        names[n][l - 5] = '\0';
        if (!aipc_valid_service(names[n]))
            continue;
        snprintf(full, sizeof(full), "%s/%s", ipc_dir(dir), de->d_name);
        if (lstat(full, &st) != 0 || !S_ISSOCK(st.st_mode))
            continue;
        n++;
    }
    closedir(d);
    qsort(names, (size_t)n, AIPC_SERVICE_MAX + 1, cmp_names);
    return n;
}
