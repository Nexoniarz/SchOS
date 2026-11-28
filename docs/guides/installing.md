# Installing SchOS

Boot the live ISO on a USB stick or in a VM. If you have `schos.iso.zst`,
run `zstd -d schos.iso.zst` to obtain the bootable file. The first terminal
offers three choices.

| | |
|---|---|
| **Install** | Setup, below |
| **Shell** | a root shell; type `schinst` to start Setup from it, `exit` for the login prompt |
| **Live System** | the login prompt: `root`, no password |

Setup is a text-mode installer. It needs a UEFI machine and a SATA (AHCI),
NVMe or USB disk of at least 1.3 GB. IDE disks are not offered: they are not in
the kernel's block-device registry, so they have no partitions.

## The pages

The steps are listed down the left, with the ones done ticked, and the keys
for each page are on the bar at the bottom. **F1** is help on every page,
**ESC** goes back a page, and **F3** asks before quitting. Nothing is written to
a disk until you press ENTER on the Summary page; the one exception is
creating or deleting a partition with C or D.

| page | what it does |
|---|---|
| Welcome | shows the machine's memory and disks, and what will be installed |
| Licence | the GPL; **F8** agrees, PAGE DOWN reads on |
| Keyboard | the layout applies at once, for the rest of Setup |
| Source | the original live image, an available SIP package, or the running system |
| Disk | the disks, their partitions and free space, with a map of the selected disk |
| Computer name | the host name and root's password, typed twice |
| Your account | optional: leave the name empty for none |
| Summary | everything that will happen, and what will be erased; ENTER installs |
| Installing | the stages ticked off, MB done, speed and time left |
| Finished | where SchOS is, who can log in, and a 15-second restart |

On the disk page:

- **A whole disk**, selected and ENTER: erases it (confirm with **E**) and makes
  a GPT with a 260 MB EFI system partition and the rest SchFS.
- **Unpartitioned space**: SchOS goes there, with an EFI system partition first
  if the disk has none.
- **An existing partition**: formatted as SchFS (confirm with **F**). The disk
  must already have an EFI system partition.
- **C** makes a partition in unpartitioned space (SchFS or EFI system),
  **D** deletes one (confirm with **L**). Both write the table at once, as XP's
  setup does.

Disks with an MBR partition table are shown but not edited; selecting the disk
itself erases it and gives it a GPT.

An EFI system partition that is already there is shared, not formatted. If it
already holds another system's boot loader as the default
(`\EFI\BOOT\BOOTX64.EFI`, which Windows uses), that is left alone and SchOS's
loader goes to `\EFI\SchOS\BOOTX64.EFI`; the last page says so, and the
firmware's boot menu or setup is where to choose it.

Installing from the package takes about half a minute in a VM. When it is done, remove the ISO or stick
and restart: the installed system's login prompt shows the name you chose.

## Without the screens

```
schinst --list
schinst --auto --disk sata0 --yes --root-password PW \
        [--hostname NAME] [--user NAME [--full-name F] [--user-password PW]] [--keymap pl] \
        [--source image|package|live] [--sip FILE]
```

`--auto` erases the whole disk. It installs SchOS as built, from `/dev/liveimg`
(`--source live` selects the running system), prints one line per stage, and
exits 0 when the system is installed. To install a package from another
volume, mount it and pass `--source package`: Setup finds a `.sip` at the top
of any mounted volume. `--sip FILE` names one exactly, and then only that file
is used -- a missing one is an error. The interactive form is
`schinst --sip FILE`, or plain `schinst` with the volume mounted.

## What is installed

**SchOS as built** (the default): `/dev/liveimg`, the live image exactly as it
is on the medium, which the kernel keeps and serves read-only. Setup mounts it
and `mkschfs` makes the SchFS volume from it, file by file, at the partition's
size. Nothing changed in the live session is copied.

**From the running system**: `mkschfs` makes the volume from `/`, file by file.
Mount points (`/proc`, `/dev`, `/sys`, and anything mounted) arrive empty, as do
`/tmp`, `/var/tmp`, `/var/log`, `/run` and `/mnt`. Changes made in the live
session before installing are copied with the rest.

**From an installation package**, when Setup finds one at
`/usr/lib/schinst/schos.sip` or at the top of a mounted volume (a USB stick,
another disk), or is given `--sip FILE`: `mkschfs --sip` checks
every file against its SHA-256, and a damaged package stops the installation
and names the file ([sip.md](../architecture/sip.md)). The ISO does not carry
one any more; `make iso ISO_SIP=1` puts one in.

Then, on the new system: `/etc/hostname` and `/etc/hosts`, `KEYMAP` in
`/etc/vconsole.conf`, root's password (SHA-512), and the account with its own
group, in `wheel` so it can `su`. The kernel on the ESP is the disk kernel,
which finds its root by probing (`docs/architecture/boot.md`), not the ISO's,
which would boot the live system again.

The log is `/var/log/schinst.log` on the installed system, or `/tmp/schinst.log`
on the live one if Setup stopped.
