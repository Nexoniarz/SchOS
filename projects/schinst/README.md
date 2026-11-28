# schinst — the installer, the installation environment, and `.sip`

Getting SchOS from an ISO onto a disk.

Three separate things live here:

1. **The installation environment.** The live ISO boots the SCFF root and
   offers Setup, a shell, or the live login.
2. **SIP tooling.** `sip create` captures a tree into a portable, compressed
   package. The apply path installs it into a SchFS volume.
3. **The installer.** Setup partitions the disk, creates SchFS, installs from
   the live image or a supplied SIP, and installs the UEFI loader.

## Status

**Done: the installer and `.sip`.** `cmd/schinst` installs SchOS onto a disk
as files, not as the live root's blocks:

1. writes a GPT, and has the kernel reread it (`BLKRRPART`);
2. formats a new ESP with `mkfs.vfat`;
3. builds the SchFS partition with `mkschfs`. The default source is
   `/dev/liveimg`. Setup can also install the running system or a SIP package;
4. configures the result in a chroot;
5. puts the loader and the disk kernel on the ESP.

How to use it is in [docs/guides/installing.md](../../docs/guides/installing.md).

### How it is put together

- **Screens.**
  - **Look:** a blue header over a dark backdrop, light panels with shadows
    (bsdinstall's dialogs), the steps down the left with what is done ticked,
    and a key bar with the key names in yellow.
  - **Pages:** welcome (memory, disks, what will be installed), licence (F8),
    keyboard, installation source, disk, computer name and root password,
    account, summary, progress, and finish with a 15-second restart.
    - The disk page has a proportional map of the selected disk, with a legend
      and the selection's sectors; C creates a partition and D deletes one,
      with XP's "press L" / "press E" confirmations.
    - The summary says exactly what will be erased.
    - The progress page lists the stages, ticks them off, and shows MB done,
      speed and time left.
  - **Keys:** F1 is help on every page, ESC goes back a page, and F3 asks
    before quitting.
- **The live system's first screen.** On tty1 of a live boot,
  `etc/schos-getty` runs `schinst --welcome` once: Install, Shell (root, via
  `login -f`) or Live System (the login prompt). It does nothing on an
  installed system, which it tells by `/proc/mounts` naming the root
  `/dev/ram0`.
- **Unattended.** `schinst --auto --disk sata0 --root-password ... --yes`
  erases the disk and installs with no screens; `schinst --list` prints the
  disks. The tests drive this over the serial line.
- **The disk kernel.** The ISO's kernel has the live root inside it as its
  ramdisk, so installing it would boot the live system again. `make iso` builds
  the ordinary kernel first (`build/kernel-disk/kernel`) and stages it with the
  loader in `/usr/lib/schinst`, where the installer copies it from.
- **An existing ESP is shared.** A new one is formatted; an existing one gets
  `\schos\kernel`, and the loader goes to `\EFI\BOOT\BOOTX64.EFI` only if that
  is empty or already SchOS's. Another system's (Windows puts its own there) is
  left alone, ours goes to `\EFI\SchOS\`, and the last page says how to boot it.
- **What is not copied.** `--one-file-system` leaves /proc, /dev, /sys and the
  other mounts as empty directories; /tmp, /var/tmp, /var/log, /run and /mnt
  are recreated empty with their modes. Owners are kept (`--keep-owners`).
- **The log** is /tmp/schinst.log during the install and /var/log/schinst.log
  on the installed system.

### Found on the way

Each of these was found by the installer, and each was a bug for everything
else too:

- `fsync` on a raw disk did nothing; `pread`/`pwrite` on one failed (ESPIPE);
  there were no `BLKGETSIZE64`, `BLKSSZGET` or `BLKRRPART`.
- `mkschfs` read every block back from the disk about ten times -- the page
  cache answers that on the build machine, and nothing did on SchOS. A
  write-back block cache took an install from six minutes to under one.
- Its deduplication hard-linked identical files. /etc/group and /etc/group-
  are identical when an image is made; afterwards they must not be one file.
  It shares blocks (a reflink) now, and each file keeps its own metadata.
- toybox's `update_password()` opened the file it rewrites with `fopen("w+")`
  and emptied /etc/group; its pending account tools, which shadowed busybox's
  in /bin, are no longer built (ports/toybox/Makefile).
- `O_APPEND` only set the offset at open, so two processes appending to one
  log wrote over each other.
- Nothing read /etc/hostname at boot (etc/schinit/hostname.job), and the zsh
  prompt said "schos" whatever the name was.
- An AHCI cache flush could take longer than the ten seconds every command was
  given; a flush now has a minute, as Linux gives it.

## `.sip` — SchOS Installation Package

**Specified and built**: [docs/architecture/sip.md](../../docs/architecture/sip.md)
is the format, with the decisions on the three questions that were open here:

- zstd, one frame per file;
- several images per package in the format, with one shipped;
- no direct mounting in version 1.

`sip` creates, inspects, verifies and extracts packages. Build a standalone
package with `make sip`, then provide its path to Setup with
`schinst --sip FILE`. The default ISO reuses its SCFF root for installation.
