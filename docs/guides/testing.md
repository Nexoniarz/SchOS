# Testing

> **Booting to a prompt proves nothing.** A filesystem can mount and still fail
> the first real command, and that has happened here.

So the harnesses drive the system and assert on what comes back, rather than
reporting that it started.

---

## The three levels

| | What it runs | What it proves |
|---|---|---|
| `make schfs-check`, `make kmem-test` | Host-native unit suites run on the build machine | The filesystem's logic and the slab allocator's bookkeeping, in about a second |
| `tools/windows/bootcheck.ps1` | A real boot, driven over the serial console | That the system answers correctly |
| `make crashqr` | A boot, then pixel assertions from the host | That the *screen* is right |

The levels exist because each catches what the one below cannot. A unit test
cannot tell you the kernel fails to boot; a boot test cannot tell you the screen
is blank.

---

## `make schfs-check` — the fast one

Run this first and run it often. It is host-native, so a test takes a second
instead of a boot.

```sh
make schfs-check          # all four suites below
make schfs-test           # the B-tree alone
make schfs-objtest        # the object layer, snapshots and scrub
make schfs-image-test     # build an image with mkschfs, check it with fsck
make schfs-repair-test    # break an image eleven ways, repair it, check it
make schfs-fuzz           # damaged images fed to the mount (FUZZ_ITER=5000 for more)
```

`schfs-fuzz` damages an image's metadata and re-seals every checksum above the
damage, so what meets it is the structure checks rather than the first
checksum. Each image is mounted, walked, read, written, committed and mounted
again in a child under ASan and UBSan with a 20-second alarm, and every fourth
goes through `schfs_fsck --check` and `--repair`; a repair that reports success
must leave an image `--check` passes. A failure prints its seed and keeps the
image in `build/fuzz-failures/`.

SchFS on Linux has its own harness, `projects/schfs-linux/test/vm.nix`: a NixOS
VM running semantics tests, `fsx`, `fsstress` and xfstests' `generic/quick` on
SchFS through FUSE beside ext4, btrfs and XFS (`ONLY=schfs` for SchFS alone).

This works because **the kernel and the host tools compile the same SchFS
source**. `mkschfs` cannot disagree with the kernel about the on-disk format,
because there is only one implementation — so format bugs are findable on the
host, where the loop is fast.

## Graphics, USB and driver checks

Boot the live build in QEMU and run `startx`. From a terminal in X, run
`glxinfo -B` to check llvmpipe and `vkcube` to check Vulkan presentation
through lavapipe. Run `vulkaninfo --summary` to inspect the Vulkan device.

After `make iso`, `make xprism-check` runs the framebuffer and evdev ABI
probe, exercises virtual-terminal switches, compares the framebuffer before
sleep and after RTC wake, and opens an xterm in the opt-in SchWM session
using Alt+Enter. It writes captures and a serial log to `build/xprism-check/`.

Use `make usb` to build the FAT32 image and attach `build/schos-usb.img`
as a raw disk under OVMF. The host harness's `-Iso` switch exercises the
optical image instead.

Use `make iso-layout-check` after `make iso` to verify that El Torito and
GPT share the same EFI image. QEMU boots the optical image, the raw USB
image, and a FAT volume containing just the extracted ISO file tree to
exercise the chainloader fallback.

`make boot-display-check` uses QEMU's VGA adapter to check the explicit
firmware display claim, inherited framebuffer mappings and the retired
framebuffer and DRM interfaces. It uses the repo's own test program.

`make -C ports/lkl` builds LKL, Linux as a library, and its boot self-test,
`build/ports/lkl/obj/tests/boot`. Copied to SchOS and run there, all 35 of its
checks pass ([../plan/gpu.md](../plan/gpu.md)).

`make lkl-pci-check` boots the ISO in QEMU with an e1000e and runs
`lkl-pci` on it. Linux's e1000e, in LKL, over `/dev/pci`, has to bring the
link up and answer five pings through QEMU's user network. Linux's
`request_firmware()` also has to load two files from SchOS's
`/lib/firmware`: a plain one and a `.zst` one.

`make lkl-auto-check` needs an ISO built after `make -C ports/lkl`, and
Internet access from QEMU. Its only network cards are two `igb`s (the second
behind a PCIe root port, on 10.0.3.0/24), which SchOS has no driver for. It
checks:
- the `lkl-drivers` boot job starts one Linux of 96 MB for both cards by
  itself;
- SchOS gets a DHCP lease on each and pings the gateway;
- `/proc/<pid>/exe` of a program run as `./busybox` is `/bin/busybox`;
- `schdrv add r8169` downloads `linux-firmware-rtl_nic` from Alpine with apk,
  `schdrv del r8169` removes it, and the job rescans after each;
- `modprobe.d` `options` and `blacklist` lines change what `lkl-pci -a`
  decides.

`make gpu-bundle` is not a test but the hardware probe: `build/gpu-bundle/`
holds `lkl-pci`, `gpu-probe` and the Radeon 680M's firmware. Copied to a USB
stick and run on the laptop as `su -c /Volumes/<stick>/gpu-bundle/gpu-probe`,
it starts amdgpu on the GPU and logs everything to `gpu-bundle/logs/` on the
stick.

## `bootcheck` — the boot suite

```sh
tools/windows/bootcheck.ps1                 # the default run
tools/windows/bootcheck.ps1 -Tty -Ps -Net   # switches compose
```

It boots SchOS under QEMU, types commands at the serial console, and greps the
transcript for the answers they should produce.

**It is PowerShell because `pwsh` runs on every supported host** — Linux, macOS
and the BSDs as well as Windows. `brew install powershell`, or your
distribution's package. It finds QEMU on `PATH`.

### The switches, and why each exists

Each of these turns on something the default run cannot reach. That is the point:
a subsystem nothing exercises looks identical whether it works or not.

| Switch | Why it is not in the default run |
|---|---|
| `-Tty` | Pipes, `isatty`, `SIGPIPE`, Ctrl-C. **None can be checked from a screenshot**, and all were once broken in ways that looked like broken *commands*. |
| `-Usb` | Attaches an xHCI controller with a keyboard, mouse and mass-storage device. Nothing on the default machine has a USB port, so without it a broken driver looks exactly like a working one. |
| `-Sock` | Unix sockets. A socket layer that accepted every call and dropped every byte would look identical from outside. `socktest` has one process write and another read — including the `SCM_RIGHTS` checks, where the descriptor passed is always a pipe end, because a pipe announces its own lifetime and that is what makes "was the kernel's reference released" a value rather than a belief. |
| `-Evdev` | Raw input. Needs the QEMU monitor, because a key has to be *pressed* — characters typed at the serial port never touch the keyboard controller. |
| `-Ps` | Process enumeration. `/proc`'s whole reason for existing is one directory per process, and nothing else in the suite touches it. |
| `-Net` | TCP/IP. A listener runs **on the host** and the guest connects out. |
| `-Iso` | Boots `schos.iso` from an emulated optical drive with **no hard disk attached**, which is the only way to prove the ISO is self-contained. Needs `make iso` first. |
| `-Fb` | Framebuffer checks. |

`-Net` deserves its own note, because it is the shape every integration test
should copy: **both ends are asserted.** The guest reports what it received and
the listener reports what arrived. A stack that completed a handshake and then
dropped every byte would pass any check made from one side alone.

Under QEMU's user-mode networking the host is `10.0.2.2` seen from inside, and
SLIRP connects to the host's loopback — so the listener binds there.

## `make sip-check` — installation packages

Part of `make schfs-check`. It packages a tree with every kind of entry (hard
link, symlink, setuid file, empty file, identical files, FIFO), then:

- verifies the package;
- extracts it with `sip` and diffs the result against the tree;
- builds a SchFS volume from it with `mkschfs --sip`, checks the volume, and
  diffs its contents against the tree;
- damages a copy, and expects `sip verify` and `mkschfs` both to refuse it
  (`tools/posix/sip_test.sh`).

## `make install-check` — the installer, end to end

```sh
make iso && make install-check
```

`make sip-install-check` repeats the install using the standalone SIP from a
separate virtual disk. It checks that an explicit missing package stops Setup
and that the selected package gets installed and boots.

Boots `schos.iso` with a blank 8 GB SATA disk, picks Shell on the welcome
screen, installs with `schinst --auto` from the ISO's read-only live image,
and checks the selected source over the serial line. It then boots the
disk alone -- no ISO -- logs in as the account the install made, and checks the
host name, that `/` is the installed partition, that the account has its own
group and is in `wheel`, and that `su` takes root's password. About three
minutes with KVM (`tools/python/install_check.py`).

The interactive screens are not in it. They were walked by keystroke when they
were written, with screenshots (docs/guides/installing.md has the pages);
`--auto` runs the same install code underneath.

## Test programs that run on SchOS

Several first-party programs in `cmd/` exist to be run **on** the system and print which of their checks
failed, because only the system can say whether its own interfaces behave. `bootcheck` runs the ones it
can; the rest are run by hand or by a script:

| | Checks |
|---|---|
| `socktest`, `nettest`, `netecho` | Unix and INET sockets, `SCM_RIGHTS` and credentials, `setsockopt`'s refusals |
| `shmtest`, `memfdtest` | System V shared memory; `memfd` mapped by two processes, and one sent over a socket |
| `abitest` | Linux calls through musl as programs reach them: `preadv`/`pwritev` at their offsets, `fallocate`, `shmctl`, `clock_settime` and the boot-time clocks, `uname`/`sethostname`, and `mprotect` — each forbidden access in a forked child that must die of `SIGSEGV`, a thread overrunning its stack into the guard page among them. Run as root. |
| `pcitest` | `/dev/pci`: claim, map, DMA, interrupts, release |
| `evtest`, `locktest`, `sigtest` | the event descriptors; `flock` and record locks; signals |
| `dynhello` | dynamic linking: TLS, the heap, a forked child that still has its libraries |
| `xready` | evdev queries, framebuffer ioctls, console calls and `/sys` files used by the framebuffer desktop |

## Pixel assertions

```sh
make crashshot && make crashqr   # crash the kernel, decode the QR out of the framebuffer
```

`tools/windows/splashshot.ps1` counts colours. **That exists because a log-only
harness once passed on a blank screen.**

Other capture tools, all in `tools/windows/`: `dispshot`, `fbshot`,
`splashshot`, `textshot`, `ttyshot`.

---

## Two lessons worth keeping

**Read the transcript, not the verdict.** A change to the input grab once passed
every assertion green while not having been applied at all — a scripted string
replacement had silently failed to match, and the `grep` that should have caught
it returned three hits (a comment, a `#define`, and the *release* call) that were
read as confirmation without counting what they were. What caught it was four
bare `#` prompts in the transcript, which is precisely the symptom the change was
meant to remove.

**A test that stops finding bugs has a standing cost.** A ported 1993 shooter
served as the full-stack acceptance test for a while and was a genuinely harsh
one, because it was not written against our bugs — it found three real defects
(`O_NONBLOCK` being a documented no-op, evdev replaying its backlog, and no
`EVIOCGRAB`). It was removed once it stopped finding anything, because carrying
it meant 33 MB of non-redistributable data staged into `sysroot/`, which is
linked into the kernel binary for a `ramroot` build.

> **The shape of that test is worth copying even though the program is gone:**
> something large that we did not write, driven to a real pixel-level assertion
> rather than a log line.

---

## The suite is green

`make schfs-check` passes with no sanitizer output at all. It was not, until
recently, and both failures are worth knowing about because neither was in the
filesystem's logic:

**A leak with no API to fix it.** The test leaked 518 pages because the
allocation map had no release path *at all* — which meant the kernel leaked the
same map on every unmount. **A suite that leaks cannot detect a leak**: the
filesystem's own allocations would have arrived as noise inside the harness's.
`schfs_objtest` now asserts that every page it handed out came back.

**31 misaligned reads.** Records are read by casting a pointer into a tree leaf,
where they sit at arbitrary offsets. That works on x86 and is undefined in C, so
it had never shown as a bug and would have arrived as apparent filesystem
corruption at some future optimisation level.

The shared lesson is the one this directory keeps relearning: **a sanitizer that
is reliably noisy is a sanitizer nobody reads.** Both were dismissible as "known
and harmless" for as long as they were there, and one of them was a real kernel
leak.

## What is not tested

- **No automated test runs on real hardware.** Everything above is QEMU.
- **SMP is exercised but not stressed** — boots on 1, 2 and 4 processors are
  checked; nothing hunts for races.
- **X11 client connection and cookies.** `make smoke-check` starts XPrism
  through `startx`, queries the modifier map with the session cookie, and
  checks that a client without the cookie is refused. `make xprism-check`
  covers VT, suspend and SchWM display output in QEMU.
- **Only SchFS is fuzzed.** Nothing else in the tree -- the ELF loader, the
  network stack, the syscall layer -- has a fuzzer.
- **The SchFS round-trip test needs symlinks and hard links**, so it skips on a
  Git Bash host and only runs on Unix.
- **`make ports` does not work on Windows.** musl, toybox, mksh and the rest must be built
  once on a Unix host and staged.
