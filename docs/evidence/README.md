# Hardware evidence records

`STATUS.md` reports **hardware-tested** only for items that have a record here. A record is a file
`docs/evidence/<YYYY-MM-DD>-<machine>-<what>.md` produced by:

```
tools/record-hw-evidence.sh <what> -- <exact command...>
# e.g.  tools/record-hw-evidence.sh make-test -- make test
#       tools/record-hw-evidence.sh make-kernel -- make kernel
```
The tool runs the command and writes the facts it can observe itself: UTC date, exact command line and exit status,
duration, `uname -srvm` of the machine, CPU/DMI model, repository state (git commit and dirty flag, or a tree hash), the
SHA-256 of the pinned inputs used, a SHA-256 of the full log, and the PASS/FAIL line counts and the last lines of output.
Nothing in a record is typed by hand except an optional `--note`.

## Backfill status (Phase 0, P0.5)
The project owner reports that the full test suite and `make kernel` were run on the HP EliteBook (Intel HD 520).
**The repository holds no log, kernel version, date or command line for those runs**, and an assistant working from the
repository cannot invent them. They are therefore recorded in `STATUS.md` as *owner-reported, unrecorded* (the hardware
column stays "no" for the affected rows) until the records exist. To close this item, on the EliteBook:

1. `tools/record-hw-evidence.sh make-test -- make test`
2. `tools/record-hw-evidence.sh make-kernel -- make kernel`      (re-run if you no longer have the original build)
3. commit the two files from `docs/evidence/`, then change the matching `STATUS.md` rows from *owner-reported* to *hardware-tested (record)*.

If you still have the original terminal output, add it with `--note "original run, log kept at ..."` rather than re-running;
the date, kernel version and exact commands must then be copied from that output, not from memory.
