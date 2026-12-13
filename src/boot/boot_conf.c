/* boot_conf.c - the Aether bootloader configuration: strict parse, deterministic format, validation, command-line editing. */
#define _GNU_SOURCE
#include "boot.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#define LINE_MAX_BYTES 1024
#define MAX_TOKENS 64

void boot_conf_defaults(BootConf *c)
{
    memset(c, 0, sizeof(*c));
    c->timeout = 3;
    boot_scpy(c->default_id, sizeof(c->default_id), BOOT_ID_NORMAL);
}

/* ---------------------------------------------------------------------------------------------- validators */

static int is_alnum(char ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
}

static int all_chars(const char *s, const char *extra)
{
    for (; *s; s++)
        if (!is_alnum(*s) && !strchr(extra, *s))
            return 0;
    return 1;
}

int boot_valid_id(const char *s)
{
    size_t n = s ? strlen(s) : 0;

    if (n == 0 || n > BOOT_ID_MAX)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '-'))
            return 0;
    return 1;
}

int boot_valid_root_spec(const char *s)
{
    const char *v;
    size_t n;

    if (!s)
        return 0;
    if (strncmp(s, "UUID=", 5) == 0) {
        v = s + 5;
        n = strlen(v);
        return n >= 1 && n <= 40 && all_chars(v, "-");
    }
    if (strncmp(s, "LABEL=", 6) == 0) {
        v = s + 6;
        n = strlen(v);
        return n >= 1 && n <= 16 && all_chars(v, "._-");
    }
    return 0;
}

int boot_valid_serial(const char *s)
{
    static const char *const speeds[] = { "9600", "19200", "38400", "57600", "115200" };

    if (!s)
        return 0;
    if (s[0] == '\0')
        return 1;
    if (strncmp(s, "ttyS", 4) != 0 || s[4] < '0' || s[4] > '3' || s[5] != ',')
        return 0;
    for (size_t i = 0; i < sizeof(speeds) / sizeof(speeds[0]); i++)
        if (strcmp(s + 6, speeds[i]) == 0)
            return 1;
    return 0;
}

int boot_valid_boot_path(const char *s)
{
    size_t n = s ? strlen(s) : 0;

    if (n < 7 || n >= BOOT_PATH_MAX || strncmp(s, "/boot/", 6) != 0 || s[n - 1] == '/')
        return 0;
    if (!all_chars(s, "./_-") || strstr(s, "..") || strstr(s, "//"))
        return 0;
    return 1;
}

int boot_valid_param(const char *p)
{
    size_t n = p ? strlen(p) : 0;

    if (n == 0 || n > BOOT_PARAM_MAX || !is_alnum(p[0]))
        return 0;
    return all_chars(p, "._:,/=+@%-");
}

int boot_param_reserved(const char *p)
{
    static const char *const keys[] = { "root", "rootflags", "ro", "rw", "aether.target", "aether.entry" };
    size_t klen = strcspn(p, "=");

    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
        if (strlen(keys[i]) == klen && strncmp(p, keys[i], klen) == 0)
            return 1;
    return 0;
}

/* ------------------------------------------------------------------------------------------ command line */

/* Split a writable copy into tokens (separators: space, tab). Returns the count, or -1 when there are too many. */
static int tokenize(char *copy, char *tok[MAX_TOKENS])
{
    int n = 0;
    char *save = NULL, *t;

    for (t = strtok_r(copy, " \t", &save); t; t = strtok_r(NULL, " \t", &save)) {
        if (n == MAX_TOKENS)
            return -1;
        tok[n++] = t;
    }
    return n;
}

/* Join tokens (skipping NULL entries) with single spaces. 0, or -1 when it does not fit. */
static int join_tokens(char *out, size_t outsz, char *const *tok, int n)
{
    size_t len = 0;

    out[0] = '\0';
    for (int i = 0; i < n; i++) {
        size_t tl;

        if (!tok[i])
            continue;
        tl = strlen(tok[i]);
        if (len + tl + (len ? 1 : 0) + 1 > outsz)
            return -1;
        if (len)
            out[len++] = ' ';
        memcpy(out + len, tok[i], tl);
        len += tl;
        out[len] = '\0';
    }
    return 0;
}

int boot_cmdline_normalize(const char *in, char *out, size_t outsz, char *err, size_t errsz)
{
    char copy[BOOT_CMDLINE_MAX * 2 + 2], *tok[MAX_TOKENS];
    int n;

    if (!in || strlen(in) >= sizeof(copy)) {
        boot_errf(err, errsz, "command line too long (limit %d bytes)", BOOT_CMDLINE_MAX);
        return -1;
    }
    boot_scpy(copy, sizeof(copy), in);
    n = tokenize(copy, tok);
    if (n < 0) {
        boot_errf(err, errsz, "too many parameters (limit %d)", MAX_TOKENS);
        return -1;
    }
    for (int i = 0; i < n; i++) {
        if (!boot_valid_param(tok[i])) {
            boot_errf(err, errsz, "invalid parameter '%.60s' (allowed: letters, digits and . _ : , / = + @ %% -)", tok[i]);
            return -1;
        }
        if (boot_param_reserved(tok[i])) {
            boot_errf(err, errsz, "parameter '%.60s' is managed by aether boot (root, rootflags, ro, rw, aether.target, aether.entry)", tok[i]);
            return -1;
        }
    }
    if (join_tokens(out, outsz, tok, n) != 0 || strlen(out) > BOOT_CMDLINE_MAX) {
        boot_errf(err, errsz, "command line too long (limit %d bytes)", BOOT_CMDLINE_MAX);
        return -1;
    }
    return 0;
}

static int same_key(const char *tok, const char *key, size_t klen)
{
    return strncmp(tok, key, klen) == 0 && (tok[klen] == '=' || tok[klen] == '\0');
}

int boot_cmdline_add(char *cmdline, size_t sz, const char *param, char *err, size_t errsz)
{
    char copy[BOOT_CMDLINE_MAX * 2 + 2], *tok[MAX_TOKENS + 1], out[BOOT_CMDLINE_MAX * 2 + 2];
    size_t klen;
    int n, replaced = 0, exact = 0;

    if (!boot_valid_param(param)) {
        boot_errf(err, errsz, "invalid parameter '%.60s' (allowed: letters, digits and . _ : , / = + @ %% -)", param ? param : "");
        return -1;
    }
    if (boot_param_reserved(param)) {
        boot_errf(err, errsz, "parameter '%.60s' is managed by aether boot (root, rootflags, ro, rw, aether.target, aether.entry)", param);
        return -1;
    }
    if (strlen(cmdline) >= sizeof(copy)) {
        boot_errf(err, errsz, "command line too long");
        return -1;
    }
    boot_scpy(copy, sizeof(copy), cmdline);
    n = tokenize(copy, tok);
    if (n < 0) {
        boot_errf(err, errsz, "too many parameters (limit %d)", MAX_TOKENS);
        return -1;
    }
    klen = strcspn(param, "=");
    for (int i = 0; i < n; i++)
        if (strcmp(tok[i], param) == 0)
            exact = 1;
    if (!exact) {
        /* KEY=VALUE replaces earlier KEY=... tokens (console= may repeat); a bare flag only ever appends. */
        int repl = strchr(param, '=') != NULL && strncmp(param, "console=", 8) != 0;

        for (int i = 0; i < n; i++) {
            if (repl && same_key(tok[i], param, klen)) {
                if (replaced)
                    tok[i] = NULL;
                else {
                    tok[i] = (char *)param;
                    replaced = 1;
                }
            }
        }
        if (!replaced)
            tok[n++] = (char *)param;
    }
    if (join_tokens(out, sizeof(out), tok, n) != 0 || strlen(out) > BOOT_CMDLINE_MAX || strlen(out) >= sz) {
        boot_errf(err, errsz, "command line too long (limit %d bytes)", BOOT_CMDLINE_MAX);
        return -1;
    }
    boot_scpy(cmdline, sz, out);
    return 0;
}

int boot_cmdline_remove(char *cmdline, const char *param)
{
    char copy[BOOT_CMDLINE_MAX * 2 + 2], *tok[MAX_TOKENS], out[BOOT_CMDLINE_MAX * 2 + 2];
    size_t plen;
    int n, removed = 0, has_eq;

    if (!param || !param[0] || strlen(cmdline) >= sizeof(copy))
        return 0;
    boot_scpy(copy, sizeof(copy), cmdline);
    n = tokenize(copy, tok);
    if (n < 0)
        return 0;
    plen = strlen(param);
    has_eq = strchr(param, '=') != NULL;
    for (int i = 0; i < n; i++) {
        int hit = has_eq ? strcmp(tok[i], param) == 0 : same_key(tok[i], param, plen);

        if (hit) {
            tok[i] = NULL;
            removed++;
        }
    }
    if (removed && join_tokens(out, sizeof(out), tok, n) == 0)
        boot_scpy(cmdline, BOOT_CMDLINE_MAX + 1, out);
    else
        removed = 0;
    return removed;
}

/* ------------------------------------------------------------------------------------------ parse / format */

static int parse_timeout(const char *v, int *out)
{
    char *end;
    long t;

    if (!v[0] || strlen(v) > 3)
        return -1;
    t = strtol(v, &end, 10);
    if (*end || t < 0 || t > 60)
        return -1;
    *out = (int)t;
    return 0;
}

/* KEY index: 0..8 in the order of boot_conf_format. -1 when unknown. */
static int key_index(const char *key)
{
    static const char *const keys[] = { "TIMEOUT", "DEFAULT", "SERIAL", "ROOT", "CMDLINE", "KERNEL", "INITRD", "PREV_KERNEL", "PREV_INITRD" };

    for (int i = 0; i < 9; i++)
        if (strcmp(key, keys[i]) == 0)
            return i;
    return -1;
}

static int set_value(BootConf *c, int idx, const char *v, char *err, size_t errsz)
{
    switch (idx) {
    case 0:
        if (parse_timeout(v, &c->timeout) != 0) {
            boot_errf(err, errsz, "TIMEOUT must be 0..60");
            return -1;
        }
        return 0;
    case 1:
        if (!boot_valid_id(v)) {
            boot_errf(err, errsz, "DEFAULT is not a valid entry id");
            return -1;
        }
        boot_scpy(c->default_id, sizeof(c->default_id), v);
        return 0;
    case 2:
        if (!boot_valid_serial(v)) {
            boot_errf(err, errsz, "SERIAL must be empty or ttyS0..3,SPEED (9600..115200)");
            return -1;
        }
        boot_scpy(c->serial, sizeof(c->serial), v);
        return 0;
    case 3:
        if (v[0] && !boot_valid_root_spec(v)) {
            boot_errf(err, errsz, "ROOT must be UUID=... or LABEL=...");
            return -1;
        }
        boot_scpy(c->root_spec, sizeof(c->root_spec), v);
        return 0;
    case 4:
        return boot_cmdline_normalize(v, c->cmdline, sizeof(c->cmdline), err, errsz);
    default: {
        char *dst = idx == 5 ? c->kernel : idx == 6 ? c->initrd : idx == 7 ? c->prev_kernel : c->prev_initrd;

        if (v[0] && !boot_valid_boot_path(v)) {
            boot_errf(err, errsz, "kernel and initramfs paths must be below /boot (letters, digits and . _ - /)");
            return -1;
        }
        boot_scpy(dst, BOOT_PATH_MAX, v);
        return 0;
    }
    }
}

int boot_conf_validate(const BootConf *c, char *err, size_t errsz)
{
    char norm[BOOT_CMDLINE_MAX + 1];

    if (c->timeout < 0 || c->timeout > 60) {
        boot_errf(err, errsz, "TIMEOUT must be 0..60");
        return -1;
    }
    if (!boot_valid_id(c->default_id)) {
        boot_errf(err, errsz, "DEFAULT is not a valid entry id");
        return -1;
    }
    if (!boot_valid_serial(c->serial)) {
        boot_errf(err, errsz, "SERIAL is invalid");
        return -1;
    }
    if (c->root_spec[0] && !boot_valid_root_spec(c->root_spec)) {
        boot_errf(err, errsz, "ROOT must be UUID=... or LABEL=...");
        return -1;
    }
    if (boot_cmdline_normalize(c->cmdline, norm, sizeof(norm), err, errsz) != 0)
        return -1;
    if (!c->kernel[0] != !c->initrd[0] || !c->prev_kernel[0] != !c->prev_initrd[0]) {
        boot_errf(err, errsz, "KERNEL/INITRD and PREV_KERNEL/PREV_INITRD must be set in pairs");
        return -1;
    }
    if (c->prev_kernel[0] && !c->kernel[0]) {
        boot_errf(err, errsz, "a previous kernel needs a current one");
        return -1;
    }
    const char *paths[4] = { c->kernel, c->initrd, c->prev_kernel, c->prev_initrd };

    for (int i = 0; i < 4; i++)
        if (paths[i][0] && !boot_valid_boot_path(paths[i])) {
            boot_errf(err, errsz, "kernel and initramfs paths must be below /boot (letters, digits and . _ - /)");
            return -1;
        }
    return 0;
}

int boot_conf_parse(const char *text, BootConf *c, char *err, size_t errsz)
{
    unsigned seen = 0;
    int lineno = 0;
    const char *p = text;
    char msg[160];

    boot_conf_defaults(c);
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char line[LINE_MAX_BYTES + 1], *eq;
        int idx;

        lineno++;
        if (len > LINE_MAX_BYTES) {
            boot_errf(err, errsz, "line %d: too long", lineno);
            return -1;
        }
        memcpy(line, p, len);
        line[len] = '\0';
        p += len + (nl ? 1 : 0);
        for (size_t i = 0; i < len; i++)
            if ((unsigned char)line[i] < 0x20 || (unsigned char)line[i] > 0x7e) {
                boot_errf(err, errsz, "line %d: control or non-ASCII character", lineno);
                return -1;
            }
        if (line[0] == '#' || line[0] == '\0')
            continue;
        eq = strchr(line, '=');
        if (!eq) {
            boot_errf(err, errsz, "line %d: expected KEY=VALUE", lineno);
            return -1;
        }
        *eq = '\0';
        idx = key_index(line);
        if (idx < 0) {
            boot_errf(err, errsz, "line %d: unknown key '%.30s'", lineno, line);
            return -1;
        }
        if (seen & (1u << idx)) {
            boot_errf(err, errsz, "line %d: duplicate key '%s'", lineno, line);
            return -1;
        }
        seen |= 1u << idx;
        msg[0] = '\0';
        if (set_value(c, idx, eq + 1, msg, sizeof(msg)) != 0) {
            boot_errf(err, errsz, "line %d: %s", lineno, msg);
            return -1;
        }
    }
    return boot_conf_validate(c, err, errsz);
}

int boot_conf_format(const BootConf *c, char *out, size_t outsz)
{
    int n = snprintf(out, outsz,
        "# Aether bootloader configuration. Change it with `aether boot ...`; /boot/grub/grub.cfg is generated from this file.\n"
        "TIMEOUT=%d\n"
        "DEFAULT=%s\n"
        "SERIAL=%s\n"
        "ROOT=%s\n"
        "CMDLINE=%s\n"
        "KERNEL=%s\n"
        "INITRD=%s\n"
        "PREV_KERNEL=%s\n"
        "PREV_INITRD=%s\n",
        c->timeout, c->default_id, c->serial, c->root_spec, c->cmdline,
        c->kernel, c->initrd, c->prev_kernel, c->prev_initrd);

    return (n < 0 || (size_t)n >= outsz) ? -1 : n;
}
