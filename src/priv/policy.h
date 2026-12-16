/* Elevation policy for aether-priv (sudo/su/doas-class). doas-like grammar, one rule per line:
 *
 *   permit|deny [nopass] (USER | :GROUP) [as TARGET] [cmd PATH [args ARG...]]
 *
 * '#' starts a comment. The LAST rule that matches decides; no match = deny. TARGET defaults to root. `cmd` absent =
 * any command; `cmd PATH` without `args` = that program with any arguments; with `args` the arguments must match
 * exactly (`args` with nothing after it = no arguments). Anything the parser does not understand is an error and
 * the whole file is refused (fail closed): a typo must never widen access. */
#ifndef AETHER_PRIV_POLICY_H
#define AETHER_PRIV_POLICY_H

#include <stddef.h>

#define POLICY_MAX_ARGS 16
#define POLICY_ERR_MAX 160

typedef struct {
    int  permit, nopass, is_group;
    char who[40];
    char as[40];                    /* "" = root */
    char cmd[256];                  /* "" = any */
    int  has_args, nargs;
    char args[POLICY_MAX_ARGS][128];
    int  line;
} PolicyRule;

typedef struct {
    PolicyRule *r;
    int n;
} Policy;

typedef struct {
    const char *user;
    int  (*in_group)(void *ctx, const char *group);
    void *ctx;
} PolicyWho;

/* Parse text. 0 ok; -1 on the first error (err gets "line N: reason"). */
int  policy_parse(const char *text, Policy *p, char *err, size_t errsz);
void policy_free(Policy *p);
/* 1 permit, 0 deny. *nopass and *rule (line number, 0 = no match) are filled when non-NULL. cmd is the RESOLVED absolute
 * path; argv[0] is not part of args. */
int  policy_decide(const Policy *p, const PolicyWho *who, const char *target, const char *cmd,
                   const char *const *args, int nargs, int *nopass, int *rule);
/* Load <root>/etc/aether/priv.conf, refusing a file that is not a regular file owned by root and writable by root
 * only. -1 with err set. */
int  policy_load(const char *root, Policy *p, char *err, size_t errsz);

#endif
