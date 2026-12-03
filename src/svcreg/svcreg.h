/*
 * svcreg - package/service integration (docs/package-services.md).
 *
 * A package declares a service by shipping its ASS definition at
 *     usr/lib/aether/services/NAME.service
 * (an ordinary file in the package manifest: no package-format change, no maintainer scripts).
 * Installing the package does NOT make it a service. Registration is an explicit, separate step:
 *     aether service register NAME
 * which validates the shipped definition, checks that an installed package owns it and that it
 * is unmodified, copies it to /etc/aether/ass/services (where ASS reads definitions), records the
 * owning package under /var/lib/aether/ass/registry and marks the service DISABLED, so it never
 * starts at boot until an administrator runs `aether service enable NAME`.
 * Removing a package leaves the registration behind (the package manager has no hooks); `check`
 * reports it and `sync` removes it, and `aether-svcd-start` runs `sync` before every ASS start.
 *
 * All functions take a path prefix `root` ("" = the real system) and never use a shell.
 */
#ifndef AETHER_SVCREG_H
#define AETHER_SVCREG_H

#include <stddef.h>

typedef struct {
    char name[64];
    char package[64];       /* owning package ("" if none) */
    char version[48];
    int  registered;        /* 1 if a registration record exists */
} SvcAvail;

typedef enum {
    SVCREG_OK = 0,
    SVCREG_ORPHAN,          /* the owning package is gone or no longer ships the definition */
    SVCREG_MODIFIED,        /* the registered definition no longer matches what was registered */
    SVCREG_MISSING,         /* the record exists but the definition file is gone */
    SVCREG_STALE_SOURCE     /* package updated its definition: registered copy is outdated */
} SvcStatus;

typedef struct {
    char      name[64];
    char      package[64];
    SvcStatus status;
    char      text[200];
} SvcFinding;

/* Definitions shipped by packages under usr/lib/aether/services. Returns the count, -1 on error. */
int svcreg_available(const char *root, SvcAvail *out, int max, char *err, size_t errsz);
/* 0 on success (msg = what happened); -1 refused (msg = why). Idempotent for an unchanged definition. */
int svcreg_register(const char *root, const char *name, char *msg, size_t msgsz);
/* Removes definition, record and enable-state. Does not stop a running service (the CLI does that first). */
int svcreg_unregister(const char *root, const char *name, char *msg, size_t msgsz);
/* Verdict for every registration. Returns the number of findings (>= 0), -1 on error. */
int svcreg_check(const char *root, SvcFinding *out, int max, char *err, size_t errsz);
/* Unregister every ORPHAN/MISSING registration. Returns how many were removed. names (optional) gets them. */
int svcreg_sync(const char *root, char names[][64], int max, char *err, size_t errsz);

#endif
