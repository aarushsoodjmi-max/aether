# Retirement of the legacy `aether-pkg` (Phase 0, P0.8)

`DEV_STAGES.md` P0.8: *retire the legacy `aether-pkg` once `aether-pm` covers its tests.* This document is the
evidence that it does. It was written **before** the legacy code and its test were removed.

## Rule applied
`tests/test_pkg.sh` had 34 checks. A check may only be dropped if an `aether-pm` test exercises the same behaviour.
Where the existing PM suites did not, a test was added **first** (`tests/test_pm_legacy_parity.sh`, in `make pm-test`),
then the legacy binary, its source (`src/pkg/aether-pkg.c`) and its test were removed. `src/pkg/sha256.{c,h}` stay: the
service registry uses them. The `"aether-pkg-v1"` string in `src/pm/verify.h` is the signature domain-separation constant of
the `.aether` format, unrelated to the legacy tool, and must not change.

Because the ground rules forbid deleting tests, the removal of `tests/test_pkg.sh` is the one deliberate exception, justified
only by this table. The legacy source and test remain in version control history; tag the last commit that still has them
(`git tag legacy-aether-pkg-final <commit-before-this-change>`) before merging if you want a permanent reference.

## Mapping (L01-L34 = order of checks in the retired `tests/test_pkg.sh`)
| Legacy check | Covered by |
|---|---|
| L01 build package | `test_pm.sh` fixtures (`mk`), `test_pm_unit` "pkg: build", parity L01 |
| L02 build is deterministic | `test_pm_unit` "pkg: build is deterministic (byte-identical)", parity L02 |
| L03 manifest checksum equals `sha256sum` | **new** parity L03 (reads the plain-text manifest out of the package) |
| L04 install | `test_pm.sh` "install: ...", **new** parity L04 (local file, no repository) |
| L05 files, mode, symlink installed | `test_pm.sh` "install: files placed with modes"; symlink **new** parity L05 |
| L06 list | `test_pm.sh` "list", parity L06 |
| L07 files | **new** parity L07 |
| L08 verify clean | `test_pm.sh` "check: installed files verify", parity L08 |
| L09 no temp files left | `test_pm.sh` "no .aether-new/.aether-old leftovers", parity L09 |
| L10 detects modified file | `test_pm.sh` "check: detects modified file", parity L10 |
| L11 detects missing file | **new** parity L11 |
| L12 upgrade removes stale files | `test_pm.sh` "upgrade: files dropped by new version removed", parity L12 |
| L13 file owned by another package refused | `test_pm.sh` "collision", **new** parity L13 (against an already-installed owner) |
| L14 untracked file not overwritten | `test_pm.sh` "overwrite: unowned existing file is never replaced", parity L14 |
| L15 traversal (`../`) | `test_pm_unit` "meta: '..' path rejected", **new** parity L15 (end to end through `install`) |
| L16 absolute path | `test_pm_unit` "meta: absolute path rejected", parity L16 |
| L17 `a/../../x` | `test_pm_unit` ('..' component), parity L17 |
| L18 manifest checksum does not match content | `test_pm_unit` "payload byte flip detected", `test_pm.sh` tamper tests, parity L18 |
| L19 unlisted file in archive | `test_pm_unit` "trailing data detected" (exact-size rule), parity L19 |
| L20 listed file missing | `test_pm_unit` "truncation detected", parity L20 |
| L21 duplicate entry | `test_pm_unit` "meta: duplicate path rejected", parity L21 |
| L22 bad package name | `test_pm_unit` (name/atom validation), parity L22 |
| L23 device node | the `.aether` format has no device entry type; unknown manifest keys are rejected (`test_pm_unit` "unknown key rejected", parity L23) |
| L24 truncated archive | `test_pm_unit` "truncation detected", parity L24 |
| L25 garbage | `test_pm_unit` "garbage rejected", parity L25 |
| L26 empty file | **new** parity L26 |
| L27 nothing written outside the root | **new** parity L27 (+ `test_pm.sh` "symlink: nothing written outside the root") |
| L28 missing package file | **new** parity L28 |
| L29 package containing a symlink installs | **new** parity L29 |
| L30 write through a symlinked directory refused | `test_pm.sh` "symlink: refuses to write through a symlinked directory", **new** parity L30 (symlink installed by a package) |
| L31 remove deletes files, empty dirs, db entry | `test_pm.sh` "remove: files and empty dirs gone" / "database updated", parity L31 |
| L32 remove unknown package fails | **new** parity L32 |
| L33 remove rejects malformed name | **new** parity L33 |
| L34 usage error exits 2 | **new** parity L34 |

Beyond the legacy suite `aether-pm` adds signatures, dependency resolution, repositories and crash-safe transactions;
none of that is claimed for the legacy tool.

## Defect found by the parity suite
Installing a local `.aether` file aborted with `internal: local package not found` unless a configured repository also
offered the same name and version (`open_step_package` compared pointers that can never be equal). The existing PM tests
never noticed because a repository always supplied the package in them. Fixed in `src/pm/main.c`; regression check `REG` in
`tests/test_pm_legacy_parity.sh`. The legacy tool could install a local file, so this gap would have been a functional
regression of the retirement.

## What was removed / changed
- Removed: `src/pkg/aether-pkg.c`, `tests/test_pkg.sh`, the `aether-pkg` Makefile rule and `BINS` entry, its install/precondition lines in `tools/build-rootfs.sh`.
- Images no longer contain `/bin/aether-pkg`. Nothing in `config/`, the services or the QEMU tests invoked it.
- Changed docs: `packages-and-network.md`, `aether-package-manager.md`.
