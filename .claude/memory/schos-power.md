---
name: schos-power
description: SchOS power management — s2idle freezer, /sys/power, power button + lid evdev (event2/3), powerd with logind.conf keys, zzz/shutdown; hibernate falls back to poweroff
metadata:
  type: project
---

Built 2026-11-23 at the user's request ("laptop should sleep, after 4 hours hibernate; use Unix/Linux/BSD standards, configurable").

- Kernel: kernel/core/power.c. Freeze point at user return (trap.c, syscall.c). Wake sources: power/sleep button, lid open, key/mouse, RTC wakealarm.
- /sys/power/{state,mem_sleep,disk,last_wake} and /sys/class/rtc/rtc0/wakealarm.
- Input devices: event2 is the buttons (KEY_POWER/KEY_SLEEP), event3 is the lid (SW_LID). The kernel powers off by itself only when nobody has event2 open.
- Input reads are per open file now (the position is f->off), so powerd and libinput both see every event.
- Userland: cmd/shutdown, cmd/zzz (-z, -Z, -T delay), cmd/powerd (logind.conf + sleep.conf, drop-ins, SIGHUP reload, `powerd -p`).
- Laptop defaults: lid → suspend-then-hibernate, HibernateDelaySec=4h.
- Hibernation implemented 2026-11-23, at the user's request ("implement swap so hibernation isn't broken like on Linux laptops"):
  - swap areas: kernel/core/swap.c, Linux format, syscalls 167/168.
  - writer: kernel/core/hibernate.c + hibasm.S.
  - loader resume: boot/uefi/resume.inc; the format is include/arch/hibimage.h.
  - safeguards: build-ID and firmware-map checks; the image is marked used before the jump.
  - the boot CPU's stack had to move into .bss: it was at 0x10000, outside the image.
  - driver resume hooks: ahci, nvme, xhci (re-enumerates), e1000, vga.
  - the installer makes a swap partition sized to RAM; /etc/swapon-all turns swap on at boot.
- Without a swap area, zzz -Z falls back to a clean poweroff.
- `make power-check` and `make hibernate-check` pass, and so did a hibernate on an installed system. The lid is untested (QEMU has none).
- 2026-11-24: image format v2 -- runs of <=16 frames, LZ4 block (include/core/lz4.h, `make lz4-check`, verified against python lz4), one 64 KB transfer each; blkdev_ops.maxxfer (AHCI one PRD, NVMe PRP list + MDTS). Resume hooks added for HDA, AC'97, RTL8139, virtio-gpu. zzz runs systemd-sleep hooks (/usr/lib/systemd/system-sleep, /etc/systemd/system-sleep); hook `ldls` signals ldlsd (SIGUSR1 pre -> dev_pm_ops .freeze/.suspend, SIGUSR2 post -> .restore/.resume; answers in /run/ldlsd-PID.frozen|.resumed); falls back to restart via /run/ldls-*.pid + /lib/modules/ldls-*.sh. `make ldls-pm-check` proves it with host 8139too.ko on QEMU rtl8139.
- Not done: paging out to swap -- owner chose to defer it 2026-11-24; design in docs/plan/swap-paging.md (needs page pinning in copyin/copyout first). Real hardware: checklist in power.md "On real hardware", owner runs it.

**Why:** the user asked for laptop sleep and hibernate behaviour configurable the standard way.
**How to apply:** next are paging out to swap and per-device low-power states in s2idle. hibernate_check.py now also needs intel-hda, AC97, rtl8139 and virtio-gpu to say "resumed". Keep logind's key names. See [[schos-wayland-kms]].
