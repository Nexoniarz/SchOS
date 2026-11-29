# Power: shutting down, sleeping, the power keys and the lid

SchOS uses Linux's interfaces and logind's settings for all of this, so the
tools, manual pages and habits from Linux and the BSDs apply.

| | |
|---|---|
| commands | `poweroff`, `reboot`, `halt` (busybox), `shutdown` (`cmd/shutdown`), `zzz` (`cmd/zzz`) |
| policy daemon | `powerd` (`cmd/powerd`), job `/etc/schinit/powerd.job`, log `/var/log/powerd.log` |
| settings | `/etc/systemd/logind.conf`, `/etc/systemd/sleep.conf`, and their `*.conf.d/` drop-ins |
| kernel | `kernel/core/power.c` (sleep), `kernel/core/hibernate.c` + `kernel/arch/x86_64/hibasm.S` (hibernation), `kernel/core/swap.c` (swap areas), `kernel/acpi/aml.c` (buttons, lid), `kernel/dev/input.c` |
| loader | `boot/uefi/resume.inc` (finding and resuming an image), `include/arch/hibimage.h` (its format) |
| tests | `make iso && make power-check && make hibernate-check` |

## Shutting down

`poweroff`, `halt` and `reboot` signal process 1, which writes every volume
back and asks the kernel: SIGUSR2 or SIGUSR1 to power off, SIGTERM to restart.

`shutdown [-h|-P|-r|-k] [now|+MIN|HH:MM] [message]` does the same now or
later. It warns every terminal at 10, 5 and 1 minute(s), and `shutdown -c`
cancels. The pending shutdown is a waiting process whose pid is in
`/run/shutdown.pid`.

## Sleeping

`zzz` suspends; it returns when the machine wakes and says what woke it.
`zzz -T 4h` suspends, then hibernates if still asleep after four hours.
`zzz -Z` (or `ZZZ`) hibernates. Writing `mem` or `freeze` to
`/sys/power/state` is the same as `zzz`.

Sleep is **suspend-to-idle**: `/sys/power/mem_sleep` is `[s2idle]`, the only
sleep many current laptops have. The kernel:

1. writes the filesystems back;
2. freezes every program the next time it is on its way back to user mode
   (holding no lock — Linux's freezer uses the same safe point);
3. blanks the screen;
4. idles until a wake source fires: the power button, the sleep button, the
   lid opening, a key or the mouse, or the RTC wake alarm;
5. restores the framebuffer or redraws the active terminal, presents the
   compositor's last frame when using KMS, and thaws the programs.
   `/sys/power/last_wake` says what woke it.

On the firmware framebuffer, the kernel saves the graphics VT's pixels
before blanking it. If memory is too tight for the snapshot, the display
stays visible during sleep. The text console can redraw from its cell grid.

`/sys/class/rtc/rtc0/wakealarm` takes seconds since the epoch, `+N`, or `0`,
as `rtcwake` writes it.

What is not done yet:

- **Devices stay powered.** Individual devices are not put into low-power
  states, so sleep saves less than Linux's s2idle does.
- **Hibernation needs a swap area** (below). Without one, `/sys/power/disk`
  is `[disabled]`, and `zzz -Z` and the hibernate half of
  suspend-then-hibernate shut the system down cleanly instead: the battery is
  saved, but open programs are closed.

## The power keys and the lid

ACPI's buttons and lid are evdev devices, as Linux's `button` driver makes them:

- **`/dev/input/event2`** ("Power Button"): `KEY_POWER` and `KEY_SLEEP`. These
  come from the fixed power-button event, or from `PNP0C0C` and `PNP0C0E`
  devices.
- **`/dev/input/event3`** ("Lid Switch"): `SW_LID`, 1 when closed, from
  `PNP0C0D` and `_LID`. `EVIOCGSW` gives the current state.

libinput, acpid or a desktop can read them like on Linux. Each open descriptor
on an input device reads the stream from its own position, so powerd and a
compositor both see every event.

**If nothing has event2 open,** the kernel powers off on the power button
itself, as before. A machine with no session still turns off when you press
the button.

## The battery and the charger

`/sys/class/power_supply/BAT0` and `AC` are ACPI's battery (`_BIX`/`_BIF`,
`_BST`) and adapter (`_PSR`), read every time a file is read
(`kernel/acpi/aml.c`, `kernel/fs/sysfs.c`). On a laptop the battery data is
held by the Embedded Controller. The firmware reports "full, on AC" until
`_REG(EmbeddedControl, 1)` tells it the EC can be read. The EC handler is
installed at the namespace root, as Linux has done since 6.10, so `_REG` runs
for every EC region, including ones kept outside the EC device. The EC's
events (its GPE, then QR_EC and `_Qxx`) are handled. A `Notify` on the
battery or adapter is sent out as a power_supply `change` uevent.
`dmesg | grep 'acpi: EC'` shows the EC ports and the GPE it uses for events.

## What they do: powerd

powerd reads logind's keys (see `logind.conf(5)` and `systemd-sleep.conf(5)`).
`powerd -p` prints the values in effect and whether the machine counts as a
laptop: it has a battery, or its SMBIOS chassis type is a portable one.
`SIGHUP` makes it re-read the files.

| key | default |
|---|---|
| `HandlePowerKey` | `poweroff` |
| `HandleSuspendKey` | `suspend` |
| `HandleHibernateKey` | `hibernate` |
| `HandleLidSwitch` | laptop: `suspend-then-hibernate`; otherwise `suspend` |
| `HandleLidSwitchExternalPower` | same as `HandleLidSwitch` |
| `HandleLidSwitchDocked` | `ignore` |
| `IdleAction` / `IdleActionSec` | `ignore` / `30min` |
| `HibernateDelaySec` (sleep.conf) | `4h` |

So a closed laptop sleeps, and if it is still closed four hours later it
hibernates (or, with no swap area on, shuts down cleanly).

Example: make the power button sleep instead of powering off.

```sh
mkdir -p /etc/systemd/logind.conf.d
printf '[Login]\nHandlePowerKey=suspend\n' > /etc/systemd/logind.conf.d/power-key.conf
pkill -HUP powerd
```

## Swap areas

Linux's format and system calls: `mkswap`, `swapon`, `swapoff`,
`/proc/swaps`, and the swap lines of `free` and `/proc/meminfo` all work as on
Linux. Partitions only; a swap file needs the filesystem to promise its blocks
stay put, which SchFS does not yet.

The installer makes a swap partition at the end of the disk when it lays one
out (the whole disk, or free space): as large as the machine's memory, rounded
up to a gigabyte, unless the disk is too small for that to be sensible.
`/etc/schinit/swap.job` turns on, at boot, every partition whose swap signature
(`SWAPSPACE2` at byte 4086) is there.

Active swap areas also back private anonymous pages. When free memory falls
below its low watermark, `kswapd` reclaims pages and reads them back on demand.
`MADV_PAGEOUT` requests eviction of a range, and `/proc/vmstat` reports
`pswpin` and `pswpout` in pages. Before taking a hibernation image, the kernel
waits for outstanding evictions. The image preserves the swap map and leaves
the slots of already swapped pages on disk. Run `make swap-check` to test
paging, memory pressure, swapoff, and a cold resume with swapped pages.

## Hibernation

`zzz -Z`, `echo disk > /sys/power/state`, or the hibernate half of
suspend-then-hibernate (a laptop's lid, by default) write memory to a swap
area and turn the machine off. The next start puts it all back.

It is designed around the ways hibernation fails on Linux laptops:

| what goes wrong on Linux | here |
|---|---|
| `resume=` missing or wrong, an initramfs that does not know the swap partition | Nothing to configure. The boot loader looks on every disk for an image, through the firmware's own disk drivers. |
| an early kernel that has to drive the disk before resuming | The loader reads the image with the firmware's drivers: whatever the machine can boot from, it can resume from. |
| a kernel update between hibernating and resuming | The image records the kernel's build ID, and the loader resumes it only into the same kernel. |
| a firmware update, or a changed setup screen | The image records a checksum of the firmware's own memory (runtime services, ACPI, MMIO); a different one is not resumed. |
| a resume that crashes, then is tried again on every boot | The loader marks the image used before it jumps into it. |
| a disk that returns something other than what was written | Every run of pages has a checksum, checked as it is read. |
| "not enough swap" or "image too big" | Only pages in use are written, programs' pages directly, the kernel's copied, and all of it compressed. |

In each case where an image is not resumed, the loader says why and the
machine boots normally. Filesystems are written back before the image is
taken, so nothing on disk is lost, only the session.

### How

1. **Freeze and write back.** Programs are frozen, filesystems written back,
   the page cache trimmed, and every PCI device's configuration saved.
2. **Write program pages.** Pages that programs have mapped are written while
   everything else still runs. A program that runs during this step (one
   finishing a system call) has its pages taken again in step 4.
3. **Raise the I/O barrier.** The block layer stops every transfer except
   hibernation's own, and waits until nothing is in flight. The image and the
   disks therefore agree.
4. **Snapshot.** The other processors stop. With interrupts off, the processor
   state is saved (`hib_save`) and every other page in use is copied at once
   into memory reserved beforehand. If more changed than was reserved, it
   reserves more and tries again, up to three times.
5. **Write the image.** The copies are written, then the table of runs, then
   the header. Until the header is written the swap area is still an ordinary
   swap area.

Pages are written in runs of up to 16 consecutive frames. Each run is
compressed with LZ4 (`include/core/lz4.h`, its block format) and written in one
64 KB transfer. A run that would not save at least a 4 KB slot is written
uncompressed. Each run's checksum covers the uncompressed pages, so a match on
resume also proves the decompression was right. In the QEMU test, 109,000
pages of memory take 70,000 slots; the test boots the live ISO, whose
root is held in memory zstd-compressed and does not shrink again.
6. **Off.** The machine powers off, or restarts with
   `echo reboot > /sys/power/disk`.

If anything fails before the power goes off, the system just carries on and
the write to `/sys/power/state` returns the error. `zzz` then goes back to
sleep rather than shutting down.

**Resume.** The loader:

- reads each run and decompresses it, then puts the pages whose home is free
  memory straight there;
- stages pages whose home is the firmware's boot-time memory, and copies them
  home from its trampoline after ExitBootServices;
- jumps to `hib_resume_entry`, which returns from `hib_save` a second time.

The kernel then reloads the processor's tables and MSRs and sets the TSC back
(so `CLOCK_MONOTONIC` leaves out the time spent off). It reprograms the local
APIC and IOAPIC, restores PCI configuration, and turns ACPI mode and its
events back on. It resumes each driver, restarts the other processors, and
re-reads the wall clock from the RTC.

### Drivers

| driver | resume |
|---|---|
| AHCI, NVMe | in place: the disks and everything mounted carry on |
| xHCI | every USB device is let go and enumerated again, as Linux's "reset-resume": a keyboard comes back; what was mounted from a USB disk does not |
| e1000, RTL8139 | reset and started again: the interface carries on, frames in flight are lost |
| HD audio | the controller reset, the codec's paths, pins and amplifiers set again; a stream that was playing carries on from silence |
| AC'97 | reset, the rate set again; the next write starts it |
| virtio-gpu | the device's resources made again over the same framebuffer, and the screen presented |
| VGA / firmware framebuffer | the loader sets the same mode again |
| Linux drivers in LKL | not yet: LKL has Linux's own PM core, and a `system-sleep` hook will ask it to freeze before and restore after, once a driver runs there ([../plan/gpu.md](../plan/gpu.md)) |

A driver with no resume hook says so in the log, and its device stays off
until a reboot.

### Hooks

`zzz` runs the hooks Linux packages install for systemd-sleep: every
executable in `/usr/lib/systemd/system-sleep` and `/etc/systemd/system-sleep`,
in name order, with `pre` or `post` and `suspend`, `hibernate` or
`suspend-then-hibernate`. For `post`, `SYSTEMD_SLEEP_ACTION` says what
happened (`suspend`, `hibernate`, `suspend-after-failed-hibernate`). Writing to
`/sys/power/state` directly runs no hooks, as on Linux.

### Not yet

- Paging to swap when memory runs low: the memory manager's, planned in
  [swap-paging.md](../plan/swap-paging.md).
- Real hardware (below). In QEMU, `make hibernate-check` covers NVMe, AHCI,
  xHCI, e1000, RTL8139, HD audio, AC'97 and virtio-gpu, and `make lz4-check`
  the compression.

### On real hardware

What QEMU cannot show: real firmware, a real disk's timing, a codec with
amplifiers on GPIOs, and `r8169`. On the laptop, from a console as root:

1. `cat /proc/swaps` lists the swap partition the installer made, and
   `cat /sys/power/disk` does not say `[disabled]`. If there is no swap:
   `mkswap /dev/<partition> && swapon /dev/<partition>`.
2. Leave something running to check by: `top` on one console, music playing,
   a `ping` to the router on another.
3. `zzz -Z`. The screen says the image is written and the machine turns off.
   Note how long that took.
4. Turn it on. The loader shows "Resuming SchOS" with a progress bar, then
   the session is back. Note how long that took, too.
5. Check, and note what fails:
   - `dmesg | grep -E "resumed|does not support|did not come back"`: each
     driver says it resumed; nothing says it did not.
   - The keyboard and the touchpad work; the music plays on (from silence,
     where the ring restarted); the ping carries on.
   - `date` is right, and `uptime` left out the time spent off.
6. Then the lid: close it with the default settings, wait a minute, open it.
   That is suspend, not hibernation. For suspend-then-hibernate in a test,
   `mkdir -p /etc/systemd/sleep.conf.d; printf '[Sleep]\nHibernateDelaySec=2min\n' > /etc/systemd/sleep.conf.d/test.conf`,
   `pkill -HUP powerd`, close the lid, wait three minutes, open it: the
   machine should come back from hibernation, not from suspend.

If a resume fails, the loader says why on screen and the machine boots
normally. `hwreport` ([hardware-report.md](../guides/hardware-report.md))
then captures the rest; add a photo of the loader's message.
