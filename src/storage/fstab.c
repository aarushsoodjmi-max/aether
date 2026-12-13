/* fstab.c - parser/validator for /etc/aether/fstab. Pure: no filesystem access, unit-tested on strings.
 * Format: SOURCE TARGET TYPE [OPTIONS [DUMP [PASS]]]. Block-backed entries are managed by aether-stored; the rest
 * (tmpfs, devpts, ...) are init's and only parsed here. */
#define _GNU_SOURCE
#include "storage_priv.h"
#include "../ipc/aperm.h"

#include <stdlib.h>
#include <string.h>

int storage_fstab_is_block_source(const char *s)
{
    return s && (strncmp(s, "/dev/", 5) == 0 || strncmp(s, "UUID=", 5) == 0 || strncmp(s, "LABEL=", 6) == 0 ||
                 strncmp(s, "PARTUUID=", 9) == 0);
}

static int parse_digit_field(const char *s, int max, int *out)
{
    if (!s[0] || s[1] || s[0] < '0' || s[0] > '0' + max)
        return -1;
    *out = s[0] - '0';
    return 0;
}

static int target_forbidden(const char *t)
{
    static const char *const bad[] = { "/proc", "/sys", "/dev", "/run", NULL };

    for (int i = 0; bad[i]; i++) {
        size_t l = strlen(bad[i]);

        if (strncmp(t, bad[i], l) == 0 && (t[l] == '\0' || t[l] == '/'))
            return 1;
    }
    return 0;
}

/* fstab-only option words that are not part of the shared allow-list; they are stripped before validating the rest. */
static int fstab_only_opt(const char *p, size_t n)
{
    static const char *const w[] = { "defaults", "noauto", "nosuid", "nodev", NULL };

    for (int i = 0; w[i]; i++)
        if (strlen(w[i]) == n && strncmp(w[i], p, n) == 0)
            return 1;
    return 0;
}

static void validate_managed(StorageFstabEnt *e)
{
    char filtered[128] = "";
    int ro, rw, ex, nex;
    size_t fl = 0;

    e->valid = 0;
    if (strncmp(e->source, "PARTUUID=", 9) == 0) {
        stp_errf(e->err, sizeof(e->err), "PARTUUID= is not supported; use UUID=, LABEL= or /dev/NAME");
        return;
    }
    if (stp_validate_source(e->source, e->err, sizeof(e->err)) < 0)
        return;
    if (!aperm_valid_abs_path(e->target, 255)) {
        stp_errf(e->err, sizeof(e->err), "TARGET: not a valid absolute path");
        return;
    }
    if (target_forbidden(e->target)) {
        stp_errf(e->err, sizeof(e->err), "TARGET %.60s is a system pseudo-filesystem location", e->target);
        return;
    }
    for (const char *p = e->options; *p;) {
        const char *c = strchr(p, ',');
        size_t n = c ? (size_t)(c - p) : strlen(p);

        if (n > 0 && !fstab_only_opt(p, n)) {
            if (fl + n + 2 >= sizeof(filtered)) {
                stp_errf(e->err, sizeof(e->err), "OPTIONS too long");
                return;
            }
            if (fl) filtered[fl++] = ',';
            memcpy(filtered + fl, p, n);
            fl += n;
            filtered[fl] = '\0';
        } else if (n == 0) {
            stp_errf(e->err, sizeof(e->err), "OPTIONS: empty option");
            return;
        }
        if (!c)
            break;
        p = c + 1;
    }
    if (stp_validate_type_opts(e->type, filtered, &ro, &rw, &ex, &nex, e->err, sizeof(e->err)) < 0)
        return;
    if ((ro && rw) || (ex && nex)) {
        stp_errf(e->err, sizeof(e->err), "OPTIONS: contradictory options");
        return;
    }
    e->valid = 1;
}

int storage_parse_fstab(const char *text, StorageFstabEnt *out, int max)
{
    char *copy, *save = NULL, *line;
    int n = 0, lineno = 0;

    if (!text || max <= 0)
        return 0;
    copy = strdup(text);
    if (!copy)
        return 0;
    /* manual split so blank lines keep the numbering */
    for (line = copy; line && n < max;) {
        char *nl = strchr(line, '\n'), *hash, *tok[10], *ts = NULL, *t;
        int nt = 0;
        StorageFstabEnt *e = &out[n];

        if (nl) *nl = '\0';
        lineno++;
        hash = strchr(line, '#');
        if (hash) *hash = '\0';
        for (t = strtok_r(line, " \t\r", &ts); t && nt < 10; t = strtok_r(NULL, " \t\r", &ts))
            tok[nt++] = t;
        if (nt > 0) {
            memset(e, 0, sizeof(*e));
            e->line = lineno;
            if (nt < 3 || nt > 6) {
                stp_errf(e->err, sizeof(e->err), "expected SOURCE TARGET TYPE [OPTIONS [DUMP [PASS]]], got %d fields", nt);
                n++;
            } else if (strlen(tok[0]) >= sizeof(e->source) || strlen(tok[1]) >= sizeof(e->target) ||
                       strlen(tok[2]) >= sizeof(e->type) || (nt > 3 && strlen(tok[3]) >= sizeof(e->options))) {
                stp_errf(e->err, sizeof(e->err), "a field is too long");
                n++;
            } else {
                stp_scpy(e->source, sizeof(e->source), tok[0]);
                stp_scpy(e->target, sizeof(e->target), tok[1]);
                stp_scpy(e->type, sizeof(e->type), tok[2]);
                stp_scpy(e->options, sizeof(e->options), nt > 3 ? tok[3] : "defaults");
                e->managed = storage_fstab_is_block_source(e->source) && strcmp(e->target, "/") != 0 && strcmp(e->type, "swap") != 0;
                if (!e->managed) {
                    e->valid = 1;      /* swap (aether swap, not mounted), init's business (pseudo filesystem), or the root entry that init/initramfs owns */
                } else if ((nt > 4 && parse_digit_field(tok[4], 1, &e->dump) < 0) ||
                           (nt > 5 && parse_digit_field(tok[5], 2, &e->pass) < 0)) {
                    stp_errf(e->err, sizeof(e->err), "DUMP must be 0 or 1 and PASS 0, 1 or 2");
                } else {
                    validate_managed(e);
                }
                n++;
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    (void)save;
    free(copy);
    return n;
}
