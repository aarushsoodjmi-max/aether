# Package-provided services (v0.3)

Implemented in `src/svcreg/` (`svcreg.c`); wired into `aether service`. Tests: `tests/test_svcreg.c` (47 checks), `tests/integration-sys.sh`.

## Design: no package-format change

The package metadata format (`format 1`) is **unchanged** and there is **no format v2**, no maintainer scripts and no hooks in `aether-pm`. A package declares a service by shipping an ordinary file:

```
usr/lib/aether/services/NAME.service        (an ASS definition, see service-manager.md)
```

Installing such a package does **not** make a service, start anything or enable anything. Making it a service is an explicit step by the administrator.

## Registration

`aether service register NAME` (root):

1. the shipped file must exist, be a regular non-symlink file owned by root and not group/world writable;
2. an **installed package must own it**: `/var/lib/aether/pm/db/*.meta` must list that exact path, and the file's sha256 must equal the manifest's, so a hand-edited or planted file is refused;
3. it must parse as a valid ASS definition (`ass_def_load_file`) with `NAME` equal to the file name;
4. an existing definition of the same name that Aether did not register is **never replaced**;
5. it is copied (0644, atomically) to `/etc/aether/ass/services/NAME.service`, a record is written to `/var/lib/aether/ass/registry/NAME.reg` (package, version, source path, sha256), and `/var/lib/aether/ass/NAME.state` is set to `disabled`.

The service is therefore known to ASS but **not enabled and not started**. `aether service enable NAME` then `start NAME` are separate, deliberate steps. Registering again is idempotent; re-registering after a package upgrade refreshes the copy.

## Lifecycle

* `service available`: definitions shipped by packages and their registration state (owner package and version come from the package database).
* `service check`: `ok`, `STALE` (package ships a newer definition), `MODIFIED` (registered copy was edited), `MISSING`, `ORPHAN` (owner package removed or no longer ships it). Exit 1 if anything is not ok.
* `service sync` (root): removes ORPHAN and MISSING registrations (definition, enable-state and record). MODIFIED and STALE ones are left for the administrator.
* `service unregister NAME` (root): stops the service (best effort) and removes definition, state and record. Refuses a definition that has no registration record.
* Removing a package leaves the registration behind (the package manager has no hooks). `config/aether-svcd-start`, the wrapper init now runs instead of `aether-svcd` directly, runs `aether service sync` before ASS starts, so an orphan never starts at boot. If `sync` fails, ASS still starts.

## Limitations

Registration is manual (no auto-register on install); no dependency/conflict resolution between services; ordering relies on the definition's own `REQUIRES`. `aether-pm` could not be built in this environment, so end-to-end "install a real signed package, then register" was **not tested**; tests use hand-written `.meta` files in the real format.
