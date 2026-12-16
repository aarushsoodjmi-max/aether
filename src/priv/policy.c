#include "policy.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

static int name_ok(const char *s)
{
    size_t n = strlen(s);
    if (n == 0 || n > 32) return 0;
    for (; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || *s == '_' || *s == '-' || *s == '.'))
            return 0;
    return 1;
}

static void perr(char *err, size_t sz, int line, const char *why)
{
    if (err && sz) snprintf(err, sz, "line %d: %s", line, why);
}

int policy_parse(const char *text, Policy *p, char *err, size_t errsz)
{
    int cap = 0, lineno = 0;
    char *dup = strdup(text ? text : ""), *nextln = dup;
    p->r = NULL; p->n = 0;
    if (!dup) { perr(err, errsz, 0, "out of memory"); return -1; }
    while (nextln) {
        char *ln = nextln, *nl = strchr(nextln, '\n');
        if (nl) { *nl = 0; nextln = nl + 1; } else nextln = NULL;
        char *tok[40], *sv2 = NULL;
        int nt = 0;
        lineno++;
        char *hash = strchr(ln, '#');
        if (hash) *hash = 0;
        for (char *t = strtok_r(ln, " \t\r", &sv2); t; t = strtok_r(NULL, " \t\r", &sv2)) {
            if (nt >= 39) { perr(err, errsz, lineno, "too many words"); goto bad; }
            tok[nt++] = t;
        }
        if (nt == 0) continue;
        PolicyRule R;
        memset(&R, 0, sizeof(R));
        int i = 0;
        if (strcmp(tok[i], "permit") == 0) R.permit = 1;
        else if (strcmp(tok[i], "deny") == 0) R.permit = 0;
        else { perr(err, errsz, lineno, "rule must start with permit or deny"); goto bad; }
        i++;
        if (i < nt && strcmp(tok[i], "nopass") == 0) {
            if (!R.permit) { perr(err, errsz, lineno, "nopass makes no sense on deny"); goto bad; }
            R.nopass = 1; i++;
        }
        if (i >= nt) { perr(err, errsz, lineno, "missing user or :group"); goto bad; }
        if (tok[i][0] == ':') { R.is_group = 1; if (!name_ok(tok[i] + 1)) { perr(err, errsz, lineno, "bad group name"); goto bad; } snprintf(R.who, sizeof(R.who), "%s", tok[i] + 1); }
        else { if (!name_ok(tok[i])) { perr(err, errsz, lineno, "bad user name"); goto bad; } snprintf(R.who, sizeof(R.who), "%s", tok[i]); }
        i++;
        while (i < nt) {
            if (strcmp(tok[i], "as") == 0) {
                if (R.as[0] || i + 1 >= nt || !name_ok(tok[i + 1])) { perr(err, errsz, lineno, "bad 'as'"); goto bad; }
                snprintf(R.as, sizeof(R.as), "%s", tok[i + 1]); i += 2;
            } else if (strcmp(tok[i], "cmd") == 0) {
                if (R.cmd[0] || i + 1 >= nt || tok[i + 1][0] != '/' || strstr(tok[i + 1], "..") || strlen(tok[i + 1]) >= sizeof(R.cmd)) {
                    perr(err, errsz, lineno, "cmd needs an absolute path without '..'"); goto bad;
                }
                snprintf(R.cmd, sizeof(R.cmd), "%s", tok[i + 1]); i += 2;
            } else if (strcmp(tok[i], "args") == 0) {
                if (!R.cmd[0] || R.has_args) { perr(err, errsz, lineno, "'args' must follow 'cmd'"); goto bad; }
                R.has_args = 1; i++;
                while (i < nt) {
                    if (R.nargs >= POLICY_MAX_ARGS || strlen(tok[i]) >= sizeof(R.args[0])) { perr(err, errsz, lineno, "too many or too long args"); goto bad; }
                    snprintf(R.args[R.nargs++], sizeof(R.args[0]), "%s", tok[i]); i++;
                }
            } else { perr(err, errsz, lineno, "unknown keyword"); goto bad; }
        }
        R.line = lineno;
        if (p->n == cap) {
            cap = cap ? cap * 2 : 8;
            PolicyRule *nr = realloc(p->r, (size_t)cap * sizeof(*nr));
            if (!nr) { perr(err, errsz, lineno, "out of memory"); goto bad; }
            p->r = nr;
        }
        p->r[p->n++] = R;
    }
    free(dup);
    return 0;
bad:
    free(dup);
    policy_free(p);
    return -1;
}

void policy_free(Policy *p) { free(p->r); p->r = NULL; p->n = 0; }

int policy_decide(const Policy *p, const PolicyWho *who, const char *target, const char *cmd,
                  const char *const *args, int nargs, int *nopass, int *rule)
{
    int res = 0, np = 0, ln = 0;
    for (int i = 0; i < p->n; i++) {
        const PolicyRule *R = &p->r[i];
        if (R->is_group ? !(who->in_group && who->in_group(who->ctx, R->who)) : strcmp(R->who, who->user) != 0) continue;
        if (strcmp(R->as[0] ? R->as : "root", target) != 0) continue;
        if (R->cmd[0]) {
            if (!cmd || strcmp(R->cmd, cmd) != 0) continue;
            if (R->has_args) {
                if (R->nargs != nargs) continue;
                int ok = 1;
                for (int k = 0; k < nargs; k++) if (strcmp(R->args[k], args[k]) != 0) { ok = 0; break; }
                if (!ok) continue;
            }
        }
        res = R->permit; np = R->permit && R->nopass; ln = R->line;
    }
    if (nopass) *nopass = res ? np : 0;
    if (rule) *rule = ln;
    return res;
}

int policy_load(const char *root, Policy *p, char *err, size_t errsz)
{
    char path[400];
    struct stat st;
    snprintf(path, sizeof(path), "%s/etc/aether/priv.conf", root ? root : "");
    FILE *f = fopen(path, "r");
    if (!f) { snprintf(err, errsz, "cannot read %s", path); return -1; }
    if (fstat(fileno(f), &st) < 0 || !S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 022)) {
        fclose(f);
        snprintf(err, errsz, "%s must be a regular file owned by root and not writable by group or others", path);
        return -1;
    }
    char *buf = malloc(65537);
    if (!buf) { fclose(f); snprintf(err, errsz, "out of memory"); return -1; }
    size_t n = fread(buf, 1, 65536, f);
    int big = fgetc(f) != EOF;
    fclose(f);
    buf[n] = 0;
    if (big) { free(buf); snprintf(err, errsz, "%s is too large", path); return -1; }
    int rc = policy_parse(buf, p, err, errsz);
    free(buf);
    return rc;
}
