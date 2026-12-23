# Bootloader, boot entries and recovery (Phase 1: P1.5, P1.6)

Status: **implemented, written tests not yet executed** (see `STATUS.md`). Nothing here has booted on hardware.

## What it is
Aether does not write a bootloader. It builds **pinned upstream GRUB 2.12** from source (`make grub`, `tools/build-grub.sh`) into
`build/grub/prefix` (platforms `i386-pc` and `x86_64-efi`) and drives GRUB's own `grub-install`. What Aether adds is a small, deterministic
configuration layer: `aether boot ...` edits `/etc/aether/bootloader.conf` and renders `/boot/grub/grub.cfg` from it.

GRUB is located via `$AETHER_GRUB_PREFIX`, or `<dir of the aether binary>/../grub/prefix` (so `build/bin/aether` finds `build/grub/prefix`).
Without a built GRUB, `aether boot install` fails closed with a message; everything that only edits configuration still works.

## Configuration: `/etc/aether/bootloader.conf`
`KEY=VALUE`, strict (unknown keys and bad values are errors, nothing is guessed): `ROOT` (`UUID=...`, `LABEL=...` or `/dev/...`), `CMDLINE`
(base parameters), `TIMEOUT`, `DEFAULT` (entry id), `SERIAL` (`ttyS0,115200`), `KERNEL`/`INITRAMFS` (file names under `/boot/aether`),
`PREVIOUS_KERNEL`/`PREVIOUS_INITRAMFS`. `/etc/aether/boot.conf` is a different (core) file and is untouched.
Parameters that Aether owns (`root=`, `aether.entry=`, `aether.target=`, and the `rootflags=ro`/`ro` of the read-only entry) are rejected in `CMDLINE`.

## Entries (P1.5, P1.6)
| id | menu title | cmdline |
|---|---|---|
| `aether` | Aether | `root=<ROOT> <CMDLINE> aether.entry=aether` |
| `aether-previous` | Aether (previous kernel) | same, with the previous kernel/initramfs; only present when one is retained |
| `aether-rescue` | Aether (rescue shell) | adds `aether.target=rescue` |
| `aether-readonly` | Aether (read-only root) | adds `rootflags=ro` (init mounts `/` read-only) |

Every entry prints `Aether: entry <id>` before loading the kernel and ends its command line with `aether.entry=<id>`; tests use both as evidence.
`set default="<id>"` is **rendered into grub.cfg** (no `grubenv`, no keystrokes): choosing the default entry is a config change
(`aether boot default aether-rescue`), which is how the tests select entries offline. `set fallback="1"` (the numeric index of the previous entry; GRUB 2.12 does not accept entry IDs here) is rendered only when
the default is `aether` and a previous kernel exists: if the newest kernel cannot be loaded GRUB tries the previous one.
A kernel that loads but panics is **not** handled by this; that needs a boot counter (not implemented).

## Kernel retention (N-1)
`aether boot update-kernel KERNEL INITRD` copies the pair to `/boot/aether/vmlinuz-<sha12>` and `initramfs-<sha12>.img` (content addressed),
makes the old pair `PREVIOUS_*`, and deletes managed files that are no longer referenced (only exactly-named managed files; never anything else).

## Safe writes
`grub.cfg` and `bootloader.conf` are written to a temp file, `fsync`ed and `rename`d; the old file is kept as `.bak` (hard link). The new
config is rendered and validated in memory first (and with `grub-script-check` when GRUB is built); a change that cannot be rendered
(unknown default, missing root, no kernel) is **refused and not saved**.

## Commands
`aether boot status | entries | cmdline [show|set|add|remove] | default [ID] | timeout [N] | root [SPEC] | serial [SPEC|off] | update-kernel K I | regenerate | install`
(exit 0 ok, 1 failed/refused, 2 usage). `--root DIR` operates on an offline tree (a mounted image). `aether boot install` runs
`grub-install` (BIOS: `--target=i386-pc` onto a disk whose `bios_grub` partition exists; UEFI: `--target=x86_64-efi --removable --no-nvram`
onto the mounted ESP, so the host's firmware variables are never touched), dry run by default, `--execute --confirm TARGET` to act, then
checks the result itself (MBR signature and boot code, non-empty `bios_grub`, `normal.mod`, `BOOTX64.EFI` is a PE file).

## Not verified / known risks
* The `grub-install` options in loop/image contexts, and the post-install checks, are written from the GRUB 2.12 documentation and the build output, not from a run.
* GRUB 2.12's UEFI `linux` loader versus the kernel's EFI handover: Linux 7.2 drops `EFI_HANDOVER_PROTOCOL`; GRUB 2.12 may need the kernel's PE entry (it normally uses it, the older handover path is a fallback). `CONFIG_EFI`/`EFI_STUB` are in the fragment, but a UEFI boot has not been seen. `qemu-install-test.sh` step `uefi` exists to find this out.
* The GRUB tarball's upstream GPG signature is not checked; the pin is the SHA-256 in `checksums/sources.sha256`, taken from the Ubuntu `grub2_2.12.orig.tar.xz` that matches Ubuntu's archive index.
* Secure Boot is not supported (no shim, unsigned GRUB). Boot-time rollback after a kernel that loads but fails is not implemented.
* No graphical menu, no `os-prober`, no chainloading of other systems.
