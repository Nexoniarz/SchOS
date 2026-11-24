# udev

Alpine's `eudev` runs on SchOS as an ordinary process, started by `schinit`
(`packaging/base/root/etc/schinit/udevd.job`, with `udev-trigger.job` replaying devices already
present at startup). It supplies device information to clients such as libinput
and libseat.

The kernel's half is three pieces, all small, none of them specific to udev.

## The device table: `kernel/dev/kdev.c`

The devices the kernel implements itself — input event nodes, the memory
devices, terminals, the framebuffer, the disks — are listed once, with their
class, name, `/dev` name and parent. Everything below is generated from it.

The device numbers are the ones `stat()` reports for the node, not SchOS's
internal ones: `/dev/tty1` is `4:1` to a Linux program (`linux_tty_rdev` in
`kernel/sys/sys_fs.c`), and udev compares what it reads in `/sys` with what
`stat()` says about the node. `dev_stat_numbers()` is the one mapping both use.

## `/sys`: `kernel/fs/sysfs.c`

```
/sys/devices/pci0000:00/0000:00:1f.2/         vendor device class ... uevent  subsystem -> ../../../bus/pci  driver
/sys/devices/pci0000:00/0000:00:14.0/usb1/1-3 idVendor idProduct ... uevent  subsystem -> ../../../../../bus/usb
/sys/bus/pci/devices/0000:00:1f.2             -> ../../../devices/pci0000:00/0000:00:1f.2
/sys/bus/usb/devices/1-3                      -> ../../../devices/pci0000:00/0000:00:14.0/usb1/1-3
/sys/devices/virtual/input/input0/            name capabilities/{ev,key,rel,abs} properties
/sys/devices/virtual/input/input0/event0/     dev  uevent  subsystem -> ../../../../../class/input
/sys/class/input/event0                       -> ../../devices/virtual/input/input0/event0
/sys/dev/char/13:64 ...                       -> ../../devices/virtual/...
```

Symlinks are real (`T_SYMLINK` inodes whose target is generated). `uevent` is
readable (`DEVPATH=`, `SUBSYSTEM=`, `MAJOR=`, `MINOR=`, `DEVNAME=`) and
writable: `echo add > uevent` — which is what `udevadm trigger` does — makes the
kernel announce the device again. PCI and USB devices announce the same way:
`MODALIAS`, `PCI_ID`, `PCI_CLASS`, `PCI_SLOT_NAME` for a PCI device, `PRODUCT`,
`TYPE`, `BUSNUM`, `DEVNUM` for a USB one.

**PCI devices** are nested under the PCI-to-PCI bridge they sit behind: a
device's parent is the bridge whose secondary..subordinate bus range holds its
bus (the innermost if several do), read from the bridge's config space, so an
xHCI behind a root port is `pci0000:00/0000:00:04.0/0000:01:00.0`. **USB
devices** sit under the xHCI controller that carries their bus, below that
bus's root hub `usbN`; the controller tells the USB core its own PCI address
when it comes up, so the link is recorded, not guessed. A hub's children are
its siblings, not its children.

**USB interfaces** (`1-5:1.0`) are directories below their device, with
`bInterfaceClass`, `bInterfaceNumber`, a `driver` link when one is bound, and a
`uevent` carrying `DEVTYPE=usb_interface`, `INTERFACE=` and a `MODALIAS=usb:...`
that names the interface's class. They are announced after the drivers have
been offered the device, so the event says which interface was taken, and
removed before the device. Devices also carry what `lsusb -t` and libusb read:
`version`, `bMaxPacketSize0`, `bNumInterfaces`, `bmAttributes`, `bMaxPower`.

**Hot-plug is real**: the USB core announces `add` when a device is attached
and `remove` as it detaches, and `usbN` is announced when its controller comes
up. With `udevadm monitor`, plugging in a mouse prints the kernel event and
then the same event after udev's rules have run. PCI has no hot-plug here.

The input capability files are what `input_id` reads to decide
`ID_INPUT_KEYBOARD` or `ID_INPUT_MOUSE`. SchOS has two input devices whatever
the machine — every keyboard on `event0`, every mouse on `event1`
(`kernel/dev/input.c`) — so each has a fixed, plausible capability set.

## `/dev`: `kernel/fs/devfs.c`

devtmpfs is no longer read-only: udev creates `/dev/char/MAJ:MIN`, `/dev/fd`,
`/dev/input/by-*` and the like. A small in-memory overlay (192 entries) holds
directories and symlinks, listed after the kernel's own nodes in whichever
directory they are in. Device nodes themselves are still the kernel's: `mknod`
and regular files in `/dev` are refused.

## The sockets: `kernel/net/unix.c`

- **`AF_UNIX` `SOCK_DGRAM` and `SOCK_SEQPACKET`** keep message boundaries.
  udevd's control socket is `SEQPACKET`, and its manager and workers talk over
  a `DGRAM` socketpair. A message carries its sender's credentials with it
  (several workers share one end), a zero-length datagram is a datagram, and a
  datagram socket never reads end-of-stream.
- **`AF_NETLINK` / `NETLINK_KOBJECT_UEVENT`** sockets bind to multicast groups:
  group 1 is the kernel's events, group 2 is what udevd re-announces once its
  rules have run. A datagram can also be addressed to a port id — udevd hands
  an event to an idle worker that way, and the worker believes it only from the
  manager's port. The kernel's messages arrive as credentials with uid 0, pid 0.
  A queue that is full drops the message, as Linux does, and `udevadm trigger`
  is how a reader recovers.

## libinput and libseat

`libinput` (Alpine) reads the evdev nodes udev tagged. `libinput list-devices`
can list `SchOS keyboard` and `SchOS pointer` as an ordinary user. Xorg uses its
evdev driver with [the desktop's input configuration](desktop.md#the-files).

`seatd` (job `packaging/base/root/etc/schinit/seatd.job`, socket `/run/seatd.sock`, group `video`)
and `libseat` let a program that is not root take devices from the system. The
client asks seatd for `seat0`; seatd takes the VT (`VT_SETMODE`, `KDSETMODE`,
`KDSKBMODE`, all there already), opens the device as root and passes the
descriptor back over the socket with `SCM_RIGHTS`. Checked as `schos` against
`/dev/input/event0` and `event1` with a small program linked to libseat, reading
the device's name through the descriptor it was handed.

Getting there found two kernel bugs, both in descriptor passing:

- **A socket returned by `accept()` was not an `AF_UNIX` socket as far as
  `sendmsg` was concerned.** The end `connect()` queues for the listener was
  allocated with its domain left at zero, and `sendmsg` refuses `SCM_RIGHTS` on
  anything else. So a *server* could receive descriptors and never send one:
  seatd, and equally a Wayland compositor handing a client a buffer.
- **A control buffer longer than its messages was an error.** seatd passes a
  zeroed array with one descriptor at the front; Linux treats a following header
  too short to be one as the end. `sendmsg` now does too.

## usbfs and `lsusb`

`/dev/bus/usb/BBB/DDD` exists for every USB device and each bus's root hub (as
`001`), made by devfs the way devtmpfs makes them, with Linux's major 189 and
minor `(bus - 1) * 128 + (devnum - 1)`. Device numbers are Linux's too: the
root hub is 1 and devices count from 2 (they were the xHCI slot, so the first
device collided with the root hub and libusb dropped one). Each device's
`uevent` carries `MAJOR`, `MINOR` and `DEVNAME`, `/sys/dev/char/189:N` links to
it, and its directory has `dev`, `descriptors` (the raw device and
configuration descriptors) and, when the device has them, `manufacturer`,
`product` and `serial`, read once at attach.

What libusb needed, in the order it failed:

1. **`statfs("/sys")` must say `SYSFS_MAGIC`.** libusb checks the filesystem
   type before using sysfs; with SchOS's generic `f_type` it decided sysfs was
   not mounted and listed nothing. `/proc` and `/dev` now report Linux's
   magic numbers as well.
2. **`descriptors`** in each device's sysfs directory, which is what it lists
   devices from without opening them.
3. **URBs, not `USBDEVFS_CONTROL`.** Every libusb transfer is an URB:
   `SUBMITURB`, `poll()` for `POLLOUT`, `REAPURBNDELAY`.

`lsusb` names devices from udev's hardware database: Alpine's `eudev-hwids`
supplies the sources and its trigger compiles `/etc/udev/hwdb.bin` while the
image is built. A hub's `maxchild` is its port count, and a root hub's the
controller's.

### Driving a device from userspace

usbfs is Linux's, ioctl for ioctl (the list is in
[`include/dev/usbdev.h`](../../include/dev/usbdev.h)), so a libusb program that
drives a device itself -- a scanner, a flasher, a game controller, a
userspace mass-storage driver -- runs unchanged:

- **Claiming.** `CLAIMINTERFACE` fails with `EBUSY` while a kernel driver has
  the interface. `USBDEVFS_IOCTL`/`DISCONNECT` (libusb's
  `libusb_detach_kernel_driver`) takes it from the driver -- `usb-hid`,
  `usb-storage` and `usb-hub` all let go -- and `CONNECT` offers it to the
  drivers again, after clearing any halt the program left on its endpoints.
  `DISCONNECT_CLAIM` does both steps with Linux's driver-name conditions.
  Closing the file releases what it claimed.
- **Transfers.** Control, bulk and interrupt URBs. A control URB completes
  during `SUBMITURB`; bulk and interrupt URBs go to four kernel worker threads
  (`usbfs`), one URB per endpoint at a time in submission order, so
  `SUBMITURB` returns at once as libusb expects. Data is copied into a DMA
  buffer of the URB's own at submit and out of it at reap, in the owning
  process. URBs are at most 16 KB; libusb splits bulk transfers to that size
  because `GET_CAPABILITIES` does not offer more.
- **Ending a transfer.** `DISCARDURB` stops one: still queued, it completes as
  cancelled at once; on the wire, the controller is sent Stop Endpoint and Set
  TR Dequeue. A stall completes the URB with `-EPIPE` and leaves the endpoint
  halted until `CLEAR_HALT`, as on Linux. Closing the file cancels what it
  still had in flight.
- **Unplug.** URBs in flight complete with `-ENODEV`, `poll()` reports
  `POLLERR | POLLHUP`, and they can still be reaped -- how libusb learns a
  device it has open is gone. The device is not freed until the workers have
  let go of it.
- **Host-to-device control** follows Linux's claim rules: a request to an
  interface or endpoint claims it for the caller if it is free. Raw
  `SET_ADDRESS`, `SET_CONFIGURATION` and `SET_INTERFACE` are refused; the
  last goes through `SETINTERFACE`, which reconfigures the endpoints of the new
  alternate setting on the controller.
- **Isochronous URBs** (USB audio, webcams): up to 128 packets and 192 KB per
  URB, one xHCI TD per packet started as soon as possible, and a result per
  packet -- length and status, `-EXDEV` for a missed service interval -- as
  Linux reports them. A packet that crosses a 64 KB boundary in the buffer is
  a TD of two chained TRBs. SuperSpeed endpoints are configured from their
  companion descriptor (burst, mult, bytes per interval).
- **`SETCONFIGURATION`**: every configuration is read at attach (and is in
  sysfs `descriptors`, where libusb looks for one that is not active).
  Switching needs every interface released and free of kernel drivers, as on
  Linux; the old endpoints are dropped, the device told, and the new
  configuration's interfaces offered to the kernel drivers.
- **`RESET`**: what is in flight ends with `-ENOENT`; kernel drivers let go and
  are offered their interfaces again afterwards; the port is reset (a root
  port through `PORTSC`, a hub's through the hub), the slot taken through Reset
  Device and Address Device, the same device checked for, every open endpoint
  configured again on an empty ring, and the configuration and usbfs's
  alternate settings put back. Claims survive. A hub is refused (`EBUSY`).

The xHCI driver grew what this needed: endpoints a caller drives (interrupt
ones as well as bulk, interrupt OUT included), Stop Endpoint and Set TR
Dequeue for cancelling, Reset Endpoint for halts, dropping an endpoint for an
alternate setting, thirty endpoints per device where it had four, and -- found
on the way -- recovery of a bulk endpoint after a stall, which used to leave
the next transfer asleep for ever. Two more were found by the tests: the
configuration set at attach was taken from a scratch buffer the string reads
had already overwritten, so devices were sent a string's byte (usually 0,
"unconfigured") -- QEMU did not mind, real hardware would; and a hub's driver
letting go left the devices behind it attached, so binding it again addressed
them twice. Unbinding a hub now detaches what is behind it, as on Linux.

`usbtest` (`cmd/usbtest`) checks all of it against QEMU's devices:

| | QEMU device | what it does |
|---|---|---|
| `storage` | `usb-storage` | takes the stick from `usb-storage`, SCSI INQUIRY and a 16 KB READ(10) in bulk URBs, a stall and its recovery, gives it back |
| `hid` | `usb-kbd` | takes the keyboard from `usb-hid`, waits for a key on the interrupt endpoint (send one with the monitor's `sendkey`), cancels, closes with an URB pending |
| `unplug` | `usb-kbd` | waits on an URB while the device is pulled (`device_del`) |
| `iso` | `usb-audio` | selects the streaming setting and streams 30 isochronous URBs of 16 packets, every packet checked; cancels one |
| `config` | `usb-net` | switches between its two configurations, with `GET_CONFIGURATION` to confirm |
| `reset` | `usb-storage` | resets with the driver bound and while claimed; INQUIRY after each |
| `hub` | `usb-hub` | reset refused; driver let go and bound again, its devices found again |

## Power supply changes

The AC and battery devices expose their current values under
`/sys/class/power_supply`. The kernel sends a `change` uevent when the
observed state changes, so monitors can update after the initial scan.
AC and battery changes have been checked in QEMU.

## What is not there

- Resetting a hub through usbfs.
- A USB keyboard works because every keyboard is `event0`; udev knows the
  interface arrived but the input device does not hang below it.
- Block device partitions, `by-id` / `by-uuid` links, and a `/sys/block`.
- A compositor. libinput and libseat are in place, DRM is not; see [../plan/roadmap.md](../plan/roadmap.md).

## Testing

Boot the ISO and run `udevd --debug &`, then `udevadm trigger; udevadm settle`.
`/run/udev/data/c7:0` should contain
`ID_INPUT_KEYBOARD=1`, and `udevadm info /dev/input/event0` should print the
device. Xorg opens the persistent keyboard and pointer nodes through its own
configuration ([desktop.md](desktop.md#the-files)).
