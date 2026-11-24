---
name: schos-installer
description: cmd/schinst + .sip; since 2026-11-23 (2nd round) installs from /dev/liveimg, ISO carries no .sip; VMware keyboard + reboot fixes; how to drive VMware headless
metadata:
  type: project
---

Built 2026-11-23 on the owner's request ("CLI installer like FreeBSD / old Linux / pre-Vista Windows", see
[[schos-next-order]]). Uncommitted.

- `cmd/schinst/main.c` (musl, MUSL_CMDS): writes GPT itself, BLKRRPART, mkfs.vfat new ESP, `mkschfs DEV --sysroot /
  --keep-owners --one-file-system --progress`, configures in chroot (hostname, vconsole KEYMAP, shadow via crypt $6$,
  addgroup USER then adduser -G USER, addgroup USER wheel), copies `/usr/lib/schinst/{kernel,BOOTX64.EFI}` to ESP.
  Existing foreign `\EFI\BOOT\BOOTX64.EFI` is left alone (ours → `\EFI\SchOS\`).
- Live detection: `/proc/mounts` root line now names the real device (`/dev/ram0` live). `etc/schos-getty` runs
  `schinst --welcome` once on tty1 (Install / Shell = `login -f root` / Live).
- `make iso` builds the non-RAMROOT kernel first into `build/kernel-disk/kernel` (DISK_KERNEL), staged by
  `schinst-install` in packaging/install.mk.
- **Test:** `make iso && make install-check` (tools/python/install_check.py, ~3 min). Scratch drivers for the TUI
  walk were vm.py + t_tui.py in the session scratchpad (not kept).
- Bugs it exposed, all fixed: pread/pwrite on disks were ESPIPE; fsync on raw disk didn't flush; mkschfs reread every
  block ~10x (write-back cache, 6 min → <1 min); mkschfs content dedup made hard links (now reflinks — /etc/group
  and group- were one file); toybox 0.8.12 update_password `fopen("w+")` emptied /etc/group, toybox pending
  USERADD/GROUPADD/... dropped (they shadowed busybox in /bin); O_APPEND only applied at open; /etc/hostname never
  read at boot (hostname.job; image default now "schos"); zsh prompt hard-coded "schos"; AHCI flush timeout 10 s → 60 s;
  /etc/skel had no .zshrc (zsh-newuser-install wizard).
- Gotcha: QEMU serial tests — compute markers (`echo X-$((40+2))`) or expect() matches the echoed command line;
  dmesg ring wraps, so /proc/strace counts on long runs are incomplete; `pkill -f` matches its own shell (exit 144).

**.sip + new look (2026-11-23, same day, uncommitted):** spec docs/architecture/sip.md (decided: zstd per file, multi-image
in format/one shipped, no direct mount v1, SHA-256 everywhere, reproducible UUID/time). include/schos/sip.h, lib/sip
(reader; SIP_NO_ZSTD for schinst), tools/sip.c (create/info/list/verify/extract; host + /bin/sip), mkschfs `--sip FILE
[--image]` and `--add HOST:PATH`. `make sip` → build/schos.sip (135 MB from 430 MB); fs-ram.img gets it at
/usr/lib/schinst/schos.sip (ISO 907 MB, live kernel ~300 MB; `make iso ISO_SIP=0` leaves it out). Setup v2 look:
dark backdrop, blue header, grey panels with shadows, step sidebar, yellow-key bar, F1 help, disk map, stage
checklist with MB/s+ETA. Install from package ~30 s in QEMU. Tests: `make sip-check` (in schfs-check),
`make install-check` (asserts package source). Serial-test gotcha: wrapped text loses spaces in the transcript —
pick markers that don't wrap ("Live System").

**Second round (2026-11-23, uncommitted):** owner asked why the system was stored twice. Now:
- **`/dev/liveimg`** (kernel/dev/ramdisk.c): the SCFF blob served again as a read-only blkdev
  (`blkdev_set_readonly`; write(2) → EROFS; SchFS mounts it ro). Setup mounts it at
  /mnt/schinst-src and runs `mkschfs --sysroot` from it. Source enum SRC_IMAGE/SRC_PKG/SRC_LIVE;
  `--source image|package|live`. `ISO_SIP ?= 0`: kernel 300→160 MB, ISO 907→481 MB.
- **VMware: no key worked.** kernel never enabled the 8042 keyboard port; VMware's EFI leaves it
  off (OVMF leaves it on). mouseinit() now sends 0xAE, sets config bits 0|1|6, clears 4|5, sends
  0xF4 to the keyboard.
- **reboot never worked:** Linux reboot(2) (169) was missing (added as `linux_reboot`), and
  schinit had no handler so SIGTERM/USR1/USR2 from toybox/busybox reboot/halt/poweroff were dropped
  (kernel drops unhandled signals to init, like Linux). Setup calls reboot(RB_AUTOBOOT) itself.
- Console font em = height/60 (min 13, max 32), was /45. Box drawing (U+2500 light/heavy/double,
  rounded) and blocks/shades drawn per cell in gfx.c draw_special(), no more gaps. Setup panels
  in a centred ≤112×36 frame; the old 140×50 cap on W/H is gone.
- **VMware test harness** (scratchpad, not kept): a copy of the VM's vmx with `serial0.fileType=file`
  and `RemoteDisplay.vnc.enabled/port`, `vmrun -T ws start X.vmx nogui`, then a ~100-line RFB client
  for keys + PNG screenshots. VNC mangles `|` — avoid pipes in typed commands. After install
  VMware boots the CD again (it is first); detach it to boot the disk.
