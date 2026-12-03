/* svcreg - package/service integration. See svcreg.h and docs/package-services.md. */
#define _GNU_SOURCE
#include "svcreg.h"
#include "../ipc/aperm.h"
#include "../pkg/sha256.h"
#include "../svc/ass.h"

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SHIPPED_DIR "/usr/lib/aether/services"
#define ASS_DEFS    "/etc/aether/ass/services"
#define ASS_STATE   "/var/lib/aether/ass"
#define REG_DIR     "/var/lib/aether/ass/registry"
#define PM_DB       "/var/lib/aether/pm/db"

static void msgf(char *m, size_t sz, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void msgf(char *m, size_t sz, const char *fmt, ...)
{
    va_list ap;

    if (!m || !sz)
        return;
    va_start(ap, fmt);
    vsnprintf(m, sz, fmt, ap);
    va_end(ap);
}

static int valid_svc(const char *n)
{
    size_t l = n ? strlen(n) : 0;

    if (l == 0 || l > ASS_NAME_MAX)
        return 0;
    for (size_t i = 0; i < l; i++)
        if (!((n[i] >= 'a' && n[i] <= 'z') || (n[i] >= '0' && n[i] <= '9') || n[i] == '-' || n[i] == '_'))
            return 0;
    return 1;
}

static int path_join(char *out, size_t sz, const char *root, const char *a, const char *b, const char *c)
{
    int n = snprintf(out, sz, "%s%s%s%s", root, a, b ? b : "", c ? c : "");

    return (n < 0 || (size_t)n >= sz) ? -1 : 0;
}

static int hash_file(const char *path, char hex[65])
{
    char *txt;
    size_t len;

    txt = aperm_read_file(path, ASS_FILE_MAX, &len, NULL, 0);
    if (!txt)
        return -1;
    sha256_hex(txt, len, hex);
    free(txt);
    return 0;
}

/* ------------------------------------------------------ package ownership */

typedef struct { char pkg[64], ver[48], sha[65]; } Owner;

/* Which installed package ships `rel` (no leading slash)? 1 found, 0 none, -1 database unreadable. */
static int pm_owner(const char *root, const char *rel, Owner *o)
{
    char dir[600];
    DIR *d;
    struct dirent *de;
    int found = 0;

    if (path_join(dir, sizeof(dir), root, PM_DB, NULL, NULL) < 0)
        return -1;
    d = opendir(dir);
    if (!d)
        return errno == ENOENT ? 0 : -1;
    while ((de = readdir(d)) != NULL && !found) {
        size_t l = strlen(de->d_name);
        char p[900], *txt, *save = NULL, *ln, pkg[64] = "", ver[48] = "";

        if (l < 6 || strcmp(de->d_name + l - 5, ".meta") != 0 || de->d_name[0] == '.')
            continue;
        if (snprintf(p, sizeof(p), "%s/%s", dir, de->d_name) >= (int)sizeof(p))
            continue;
        txt = aperm_read_file(p, 4 * 1024 * 1024, NULL, NULL, 0);
        if (!txt)
            continue;
        for (ln = strtok_r(txt, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
            if (strncmp(ln, "name ", 5) == 0) {
                snprintf(pkg, sizeof(pkg), "%s", ln + 5);
            } else if (strncmp(ln, "version ", 8) == 0) {
                snprintf(ver, sizeof(ver), "%s", ln + 8);
            } else if (strncmp(ln, "file ", 5) == 0) {
                char mode[8], size[24], sha[80], path[400];

                if (sscanf(ln + 5, "%7s %23s %79s %399s", mode, size, sha, path) == 4) {
                    const char *pp = path[0] == '/' ? path + 1 : path;

                    if (strcmp(pp, rel) == 0 && strlen(sha) == 64) {
                        snprintf(o->pkg, sizeof(o->pkg), "%s", pkg);
                        snprintf(o->ver, sizeof(o->ver), "%s", ver);
                        snprintf(o->sha, sizeof(o->sha), "%s", sha);
                        found = 1;
                        break;
                    }
                }
            }
        }
        free(txt);
    }
    closedir(d);
    return found;
}

/* ------------------------------------------------------------ registry */

typedef struct { char pkg[64], ver[48], src[200], sha[65]; } Rec;

static int rec_read(const char *root, const char *name, Rec *r)
{
    char p[700], *txt, *save = NULL, *ln;
    int have = 0;

    if (path_join(p, sizeof(p), root, REG_DIR "/", name, ".reg") < 0)
        return -1;
    txt = aperm_read_file(p, 4096, NULL, NULL, 0);
    if (!txt)
        return -1;
    memset(r, 0, sizeof(*r));
    for (ln = strtok_r(txt, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
        if (strncmp(ln, "PACKAGE=", 8) == 0) { snprintf(r->pkg, sizeof(r->pkg), "%s", ln + 8); have |= 1; }
        else if (strncmp(ln, "VERSION=", 8) == 0) snprintf(r->ver, sizeof(r->ver), "%s", ln + 8);
        else if (strncmp(ln, "SOURCE=", 7) == 0) { snprintf(r->src, sizeof(r->src), "%s", ln + 7); have |= 2; }
        else if (strncmp(ln, "SHA256=", 7) == 0) { snprintf(r->sha, sizeof(r->sha), "%s", ln + 7); have |= 4; }
    }
    free(txt);
    return have == 7 && strlen(r->sha) == 64 ? 0 : -1;
}

static int rec_write(const char *root, const char *name, const Rec *r, char *err, size_t errsz)
{
    char dir1[600], dir2[600], p[700], txt[600];

    if (path_join(dir1, sizeof(dir1), root, ASS_STATE, NULL, NULL) < 0 ||
        path_join(dir2, sizeof(dir2), root, REG_DIR, NULL, NULL) < 0 ||
        path_join(p, sizeof(p), root, REG_DIR "/", name, ".reg") < 0) {
        msgf(err, errsz, "path too long");
        return -1;
    }
    if (aperm_ensure_dir(dir1, 0755, geteuid(), getegid(), err, errsz) < 0 ||
        aperm_ensure_dir(dir2, 0755, geteuid(), getegid(), err, errsz) < 0)
        return -1;
    snprintf(txt, sizeof(txt), "PACKAGE=%s\nVERSION=%s\nSOURCE=%s\nSHA256=%s\n", r->pkg, r->ver, r->src, r->sha);
    return aperm_write_file_atomic(p, txt, strlen(txt), 0644, (uid_t)-1, (gid_t)-1, err, errsz);
}

/* -------------------------------------------------------------- public API */

int svcreg_available(const char *root, SvcAvail *out, int max, char *err, size_t errsz)
{
    char dir[600];
    DIR *d;
    struct dirent *de;
    int n = 0;

    root = root ? root : "";
    if (path_join(dir, sizeof(dir), root, SHIPPED_DIR, NULL, NULL) < 0) {
        msgf(err, errsz, "path too long");
        return -1;
    }
    d = opendir(dir);
    if (!d)
        return errno == ENOENT ? 0 : (msgf(err, errsz, "%s: %s", dir, strerror(errno)), -1);
    while ((de = readdir(d)) != NULL && n < max) {
        size_t l = strlen(de->d_name);
        char nm[64], rel[300], p[700];
        Owner o;
        Rec rec;
        struct stat st;

        if (l < 9 || l - 8 >= sizeof(nm) || strcmp(de->d_name + l - 8, ".service") != 0)
            continue;
        memcpy(nm, de->d_name, l - 8);
        nm[l - 8] = '\0';
        if (!valid_svc(nm) || snprintf(p, sizeof(p), "%s/%s", dir, de->d_name) >= (int)sizeof(p) ||
            lstat(p, &st) != 0 || !S_ISREG(st.st_mode))
            continue;
        memset(&out[n], 0, sizeof(out[n]));
        snprintf(out[n].name, sizeof(out[n].name), "%s", nm);
        snprintf(rel, sizeof(rel), "usr/lib/aether/services/%s.service", nm);
        if (pm_owner(root, rel, &o) == 1) {
            snprintf(out[n].package, sizeof(out[n].package), "%s", o.pkg);
            snprintf(out[n].version, sizeof(out[n].version), "%s", o.ver);
        }
        out[n].registered = rec_read(root, nm, &rec) == 0;
        n++;
    }
    closedir(d);
    return n;
}

int svcreg_register(const char *root, const char *name, char *msg, size_t msgsz)
{
    char src[700], dst[700], rel[300], hex[65], err[300], *content, state[700];
    Owner o;
    AssDef def;
    Rec old, rec;
    size_t clen;
    int have_old, ow;

    root = root ? root : "";
    if (!valid_svc(name)) {
        msgf(msg, msgsz, "invalid service name");
        return -1;
    }
    if (path_join(src, sizeof(src), root, SHIPPED_DIR "/", name, ".service") < 0 ||
        path_join(dst, sizeof(dst), root, ASS_DEFS "/", name, ".service") < 0) {
        msgf(msg, msgsz, "path too long");
        return -1;
    }
    if (access(src, R_OK) != 0) {
        msgf(msg, msgsz, "no packaged definition %s.service in %s", name, SHIPPED_DIR);
        return -1;
    }
    if (aperm_check_file(src, (uid_t)-1, 022, err, sizeof(err)) < 0 && !(geteuid() != 0 && root[0])) {
        msgf(msg, msgsz, "packaged definition rejected: %s", err);
        return -1;
    }
    snprintf(rel, sizeof(rel), "usr/lib/aether/services/%s.service", name);
    ow = pm_owner(root, rel, &o);
    if (ow < 0) {
        msgf(msg, msgsz, "the package database cannot be read; refusing to register");
        return -1;
    }
    if (ow == 0) {
        msgf(msg, msgsz, "no installed package owns %s; only package-provided definitions can be registered", rel);
        return -1;
    }
    content = aperm_read_file(src, ASS_FILE_MAX, &clen, err, sizeof(err));
    if (!content) {
        msgf(msg, msgsz, "cannot read %s: %s", src, err);
        return -1;
    }
    sha256_hex(content, clen, hex);
    if (strcmp(hex, o.sha) != 0) {
        free(content);
        msgf(msg, msgsz, "%s does not match package %s: modified after installation; refusing to register", rel, o.pkg);
        return -1;
    }
    memset(&def, 0, sizeof(def));
    if (ass_def_load_file(src, &def, err, sizeof(err)) != 0) {
        free(content);
        msgf(msg, msgsz, "invalid service definition: %s", err);
        return -1;
    }
    have_old = rec_read(root, name, &old) == 0;
    if (access(dst, F_OK) == 0) {
        char dh[65];

        if (!have_old) {
            free(content);
            msgf(msg, msgsz, "an unmanaged definition %s.service already exists in %s; refusing to replace it", name, ASS_DEFS);
            return -1;
        }
        if (strcmp(old.pkg, o.pkg) != 0) {
            free(content);
            msgf(msg, msgsz, "%s is registered by package %s; unregister it first", name, old.pkg);
            return -1;
        }
        if (hash_file(dst, dh) == 0 && strcmp(dh, hex) == 0 && strcmp(old.sha, hex) == 0) {
            free(content);
            msgf(msg, msgsz, "%s is already registered (package %s %s); nothing to do", name, o.pkg, o.ver);
            return 0;
        }
    }
    {
        char dir[700];

        if (path_join(dir, sizeof(dir), root, ASS_DEFS, NULL, NULL) < 0 ||
            aperm_ensure_dir(dir, 0755, geteuid(), getegid(), err, sizeof(err)) < 0) {
            free(content);
            msgf(msg, msgsz, "cannot prepare %s: %s", ASS_DEFS, err);
            return -1;
        }
    }
    /* disabled first: a crash between the steps can only leave a registered-but-not-enabled service */
    {
        char sdir[700];

        if (path_join(sdir, sizeof(sdir), root, ASS_STATE, NULL, NULL) < 0 ||
            aperm_ensure_dir(sdir, 0755, geteuid(), getegid(), err, sizeof(err)) < 0 ||
            path_join(state, sizeof(state), root, ASS_STATE "/", name, ".state") < 0 ||
            aperm_write_file_atomic(state, "disabled\n", 9, 0644, (uid_t)-1, (gid_t)-1, err, sizeof(err)) < 0) {
            free(content);
            msgf(msg, msgsz, "cannot mark the service disabled: %s", err);
            return -1;
        }
    }
    memset(&rec, 0, sizeof(rec));
    snprintf(rec.pkg, sizeof(rec.pkg), "%s", o.pkg);
    snprintf(rec.ver, sizeof(rec.ver), "%s", o.ver);
    snprintf(rec.src, sizeof(rec.src), "%.*s", (int)sizeof(rec.src) - 1, rel);
    snprintf(rec.sha, sizeof(rec.sha), "%s", hex);
    if (rec_write(root, name, &rec, err, sizeof(err)) < 0 ||
        aperm_write_file_atomic(dst, content, clen, 0644, (uid_t)-1, (gid_t)-1, err, sizeof(err)) < 0) {
        free(content);
        msgf(msg, msgsz, "cannot register: %s", err);
        return -1;
    }
    free(content);
    msgf(msg, msgsz, "registered %s from package %s %s: disabled; not started. Enable with `aether service enable %s`, "
                     "then restart Aether System Services to load it", name, o.pkg, o.ver, name);
    return 0;
}

int svcreg_unregister(const char *root, const char *name, char *msg, size_t msgsz)
{
    char dst[700], reg[700], state[700];
    Rec rec;

    root = root ? root : "";
    if (!valid_svc(name)) {
        msgf(msg, msgsz, "invalid service name");
        return -1;
    }
    if (path_join(dst, sizeof(dst), root, ASS_DEFS "/", name, ".service") < 0 ||
        path_join(reg, sizeof(reg), root, REG_DIR "/", name, ".reg") < 0 ||
        path_join(state, sizeof(state), root, ASS_STATE "/", name, ".state") < 0) {
        msgf(msg, msgsz, "path too long");
        return -1;
    }
    if (rec_read(root, name, &rec) != 0) {
        msgf(msg, msgsz, "%s is not a package-registered service (no registration record); refusing to remove an unmanaged definition", name);
        return -1;
    }
    if (unlink(dst) < 0 && errno != ENOENT) {
        msgf(msg, msgsz, "cannot remove %s: %s", dst, strerror(errno));
        return -1;
    }
    unlink(state);
    if (unlink(reg) < 0 && errno != ENOENT) {
        msgf(msg, msgsz, "cannot remove the registration record: %s", strerror(errno));
        return -1;
    }
    msgf(msg, msgsz, "unregistered %s (package %s)", name, rec.pkg);
    return 0;
}

static SvcStatus judge(const char *root, const char *name, const Rec *rec, char *text, size_t tsz)
{
    char dst[700], hex[65];
    Owner o;
    int ow;

    if (path_join(dst, sizeof(dst), root, ASS_DEFS "/", name, ".service") < 0 || access(dst, F_OK) != 0) {
        msgf(text, tsz, "registered, but %s.service is missing from %s", name, ASS_DEFS);
        return SVCREG_MISSING;
    }
    ow = pm_owner(root, rec->src, &o);
    if (ow != 1 || strcmp(o.pkg, rec->pkg) != 0) {
        msgf(text, tsz, "package %s no longer provides %s (removed or changed)", rec->pkg, rec->src);
        return SVCREG_ORPHAN;
    }
    if (hash_file(dst, hex) != 0 || strcmp(hex, rec->sha) != 0) {
        msgf(text, tsz, "the definition in %s was modified after registration", ASS_DEFS);
        return SVCREG_MODIFIED;
    }
    if (strcmp(o.sha, rec->sha) != 0) {
        msgf(text, tsz, "package %s %s ships a newer definition; run `aether service register %s` to update", o.pkg, o.ver, name);
        return SVCREG_STALE_SOURCE;
    }
    msgf(text, tsz, "ok (package %s %s)", o.pkg, o.ver);
    return SVCREG_OK;
}

int svcreg_check(const char *root, SvcFinding *out, int max, char *err, size_t errsz)
{
    char dir[600];
    DIR *d;
    struct dirent *de;
    int n = 0;

    root = root ? root : "";
    if (path_join(dir, sizeof(dir), root, REG_DIR, NULL, NULL) < 0) {
        msgf(err, errsz, "path too long");
        return -1;
    }
    d = opendir(dir);
    if (!d)
        return errno == ENOENT ? 0 : (msgf(err, errsz, "%s: %s", dir, strerror(errno)), -1);
    while ((de = readdir(d)) != NULL && n < max) {
        size_t l = strlen(de->d_name);
        char nm[64];
        Rec rec;

        if (l < 5 || l - 4 >= sizeof(nm) || strcmp(de->d_name + l - 4, ".reg") != 0)
            continue;
        memcpy(nm, de->d_name, l - 4);
        nm[l - 4] = '\0';
        if (!valid_svc(nm))
            continue;
        memset(&out[n], 0, sizeof(out[n]));
        snprintf(out[n].name, sizeof(out[n].name), "%s", nm);
        if (rec_read(root, nm, &rec) != 0) {
            out[n].status = SVCREG_ORPHAN;
            msgf(out[n].text, sizeof(out[n].text), "unreadable registration record");
        } else {
            snprintf(out[n].package, sizeof(out[n].package), "%s", rec.pkg);
            out[n].status = judge(root, nm, &rec, out[n].text, sizeof(out[n].text));
        }
        n++;
    }
    closedir(d);
    /* stable order */
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && strcmp(out[j - 1].name, out[j].name) > 0; j--) {
            SvcFinding t = out[j];

            out[j] = out[j - 1];
            out[j - 1] = t;
        }
    return n;
}

int svcreg_sync(const char *root, char names[][64], int max, char *err, size_t errsz)
{
    SvcFinding f[128];
    int n = svcreg_check(root, f, 128, err, errsz), removed = 0;

    if (n < 0)
        return -1;
    for (int i = 0; i < n; i++) {
        char m[200];

        /* orphans and missing definitions are cleaned up; a modified or outdated definition is left for the admin */
        if (f[i].status != SVCREG_ORPHAN && f[i].status != SVCREG_MISSING)
            continue;
        if (f[i].status == SVCREG_MISSING) {
            char reg[700], st[700];

            root = root ? root : "";
            if (path_join(reg, sizeof(reg), root, REG_DIR "/", f[i].name, ".reg") == 0)
                unlink(reg);
            if (path_join(st, sizeof(st), root, ASS_STATE "/", f[i].name, ".state") == 0)
                unlink(st);
        } else if (svcreg_unregister(root, f[i].name, m, sizeof(m)) != 0) {
            char reg[700];

            /* unreadable record: remove the record and the definition it names, nothing else */
            if (path_join(reg, sizeof(reg), root ? root : "", REG_DIR "/", f[i].name, ".reg") == 0)
                unlink(reg);
        }
        if (removed < max && names)
            snprintf(names[removed], 64, "%.63s", f[i].name);
        removed++;
    }
    return removed;
}
