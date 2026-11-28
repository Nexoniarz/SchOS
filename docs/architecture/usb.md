# USB

Four host controller drivers (xHCI, EHCI, and the USB 1.1 pair UHCI and OHCI),
a device-independent core, and three class drivers. Written from the
specifications.

---

## Why not ported from BSD

"Take the USB stack from BSD" is the obvious plan and it does not survive contact
with the code.

FreeBSD's `sys/dev/usb` is roughly 100k lines welded to newbus, devclass,
`bus_dma`, callouts, taskqueues and FreeBSD's locking primitives, none of which
exist here. **Porting it means porting FreeBSD's device framework first and then
discovering the USB stack underneath.** NetBSD's is more portable and the same
argument applies with a smaller multiplier.

The specification is public and the controller is not complicated.

> BSD is much more valuable as the reference you check yourself against than as
> the code you paste.

Licensing does not decide it: the BSD stacks are BSD-2/3-clause and compatible, and
since SchOS became GPL-2.0-or-later Linux's GPL-2.0-only drivers are compatible too
— see [../licensing.md](../licensing.md). The argument against porting is the
framework underneath, not the licence.

## What the spec gives you for free

Everything in [`include/dev/usb.h`](../../include/dev/usb.h) comes from USB 2.0
chapter 9, which every device implements regardless of speed, class or vendor.

**That is what makes enumeration possible at all:** before you know anything
about a device you can still ask it what it is, because the question is
standardised.

## The controller

`kernel/drivers/bus/xhci/`. The full bring-up path:

```
  reset → DCBAA → command ring → event ring → scratchpad
  → port enumeration → Enable Slot → Address Device → control transfers
  → configuration and interface descriptors → SET_CONFIGURATION
  → interrupt and bulk endpoints
```

Rings are producer rings: the driver writes TRBs and the controller reads them,
with a Link TRB as the last entry pointing back at the start — which is how a
fixed-size buffer becomes an endless queue. 64 TRBs per ring, 16 device slots.

### Enumeration polls; data uses interrupts

**And that is not laziness.** `pci_bind_all()` runs from `kmain()` with
interrupts disabled and no scheduler, so a driver that waited for an interrupt
during probe would wait forever.

Interrupts are registered afterwards, for when a device is actually delivering
data. From then on the interrupt handler is the event ring's only reader:
command completions and endpoint-0 completions are filed per slot, and whoever
issued them is woken to collect them. That is what lets enumeration happen
again later, from a thread, while keyboards are interrupting.

Before reset the driver takes the controller from the firmware (USB Legacy
Support: OS Owned, wait for BIOS Owned to clear, SMIs off), and on Intel 7/8/9
series chipsets switches the ports over from the EHCI controllers, which is
where the firmware leaves them.

## The USB 2.0 controller (EHCI)

`kernel/drivers/bus/ehci/`. Probed after xHCI, so on Intel 7/8/9 series chipsets
the ports xHCI can take are already switched over and EHCI drives what is left:
the rear ports of many boards, and every port of a machine from before USB 3.

There are no rings and no commands. The controller walks two schedules in memory
by itself: the **asynchronous** schedule, a circular list of queue heads (one per
control or bulk endpoint), and the **periodic** schedule, a 1024-entry frame list
it visits every millisecond, for interrupt endpoints. A transfer is a chain of
qTDs hung off the endpoint's queue head; the driver waits until the controller
has marked them done. A queue head taken out of the async list is only changed
or freed after the Interrupt on Async Advance doorbell is answered.

- **High-speed devices on root ports.** A full- or low-speed device plugged
  straight into an EHCI root port belongs to its UHCI/OHCI companion: the port
  is handed over (PORT_OWNER) and the companion driver below enumerates it.
- **Full- and low-speed devices behind a high-speed hub**, through split
  transactions to the hub's transaction translator. Intel boards from the 5
  series on have no companions: each EHCI has a built-in rate-matching hub on
  its root port, so every device, the keyboard included, sits behind a hub.
- Control, bulk and interrupt transfers, usbfs (`claim_ep`, `xfer`, `cancel`,
  `reset_ep`, `drop_ep`), hot-plug and resume after hibernation. Not
  isochronous.
- Interrupts at a one-microframe threshold. Without an interrupt it polls every
  tick. `echo u > /proc/sysrq` dumps both controllers.

## The USB 1.1 controllers (UHCI, OHCI)

`kernel/drivers/bus/uhci/` (Intel, VIA) and `kernel/drivers/bus/ohci/` (AMD,
NVIDIA, SiS, ALi, Apple). On a machine with EHCI they are its companions: the
keyboard and mouse in a USB 2 port of a pre-2010 board end up on one. They are
probed after EHCI, which has routed every port to itself and handed the slow
devices back by then.

- **UHCI** is one TD per packet, linked depth first under a QH per endpoint,
  every frame: interrupt QHs, then control and bulk. The data toggle is kept per
  endpoint in software. The firmware's legacy keyboard emulation (config word
  0xC0) is switched off before the reset.
- **OHCI** is an ED per endpoint with TDs of up to 4 KB here, on the control,
  bulk and interrupt (HCCA) lists; the toggle carries in the ED. Buffer rounding
  only on a transfer's last TD, so a short packet halts the ED; an ED leaves a
  control or bulk list with that list out of service; the root-hub interrupt is
  held off until the ports have been looked at. Ownership is taken from SMM
  with an ownership change request.
- Both: control, bulk and interrupt, hubs (full speed), usbfs, hot-plug,
  resume after hibernation. Not isochronous.

The three non-xHCI drivers hook into the hot-plug thread through
`usb_tick_register()` in the core, as the card poll below does.

### Hot-plug

The `usbhotplug` kernel thread owns every enumeration after boot, on both
controllers. It looks at
the root ports whenever the controller reports a port change and every quarter
second regardless, and at hubs whenever their status-change endpoint reports
one. A device that arrives is debounced for 100 ms and enumerated exactly as at
boot; one that leaves has its endpoints closed (failing any transfer in flight),
its drivers' `disconnect` called, its slot disabled and its memory freed, and
the same for everything behind it if it was a hub. A device that will not
enumerate is left alone until it is unplugged, not retried for ever.

The thread also drives key repeat for USB keyboards, which do not repeat by
themselves: 500 ms, then about 33 a second, as the PS/2 keyboard's firmware
does.

## Class drivers

| | |
|---|---|
| **HID** (`usb/hid/`) | Keyboards and pointers prefer report protocol. Boot-capable devices fall back to their fixed reports if needed. Lock LEDs use the declared output report. USB and I²C HID feed the same input paths as PS/2. |
| **Mass storage** (`usb/storage/`) | Bulk-only transport and SCSI (and UFI/SFF-8070i, with 12-byte commands). Every LUN with a medium is a disk -- card readers, and U3 sticks whose disk is LUN 1. Sectors of 512 to 4096 bytes; READ CAPACITY(16) and READ/WRITE(16) past 2^32 sectors. Up to eight disks, `usb0`..`usb7`, each registered with the block layer with its partitions; 64 KB per command. Pulling one out unregisters it. A removable LUN with no medium (an empty card slot) is kept and asked every two seconds: a card put in becomes a disk, one taken out or swapped stops being one. |
| **Hub** (`usb/hub/`) | Route strings, hub slot contexts, per-port reset and power, and the status-change endpoint for hot-plug behind the hub. |

Class drivers are offered **every interface** of a device, each as its own
`usb_dev`, once the configuration has been read, from the list in
`kernel/drivers/registry.c` — a wireless receiver's keyboard and mouse are
interfaces 0 and 1 and get a driver each. Whichever claims it
publishes a `struct device` in the bus-agnostic list, **with the class the driver
chose rather than the one the descriptor claimed** — the descriptor says what the
device says it is, and the driver knows what it made of it.

### What proves the hub works

A mouse behind a hub enumerating a tier deep. Hubs are the part of USB where
route strings and slot contexts stop being theoretical, and a hub driver that
handles only directly-attached devices looks identical to a working one until
something is plugged into it.

### The USB HID grab detail

The HID path updates its `prev[]` key state **before returning** even when the
device is grabbed — otherwise the next report looks like every held key had just
been pressed again. See [graphics.md](graphics.md#input) for the grab itself.

### Mass-storage recovery

When a mass-storage bulk endpoint stalls, the transport completes
Bulk-Only Transport recovery and clears the endpoint stalls before
retrying. A removable reader with no medium can enumerate without
exposing a usable block device.

### Sticks mount themselves

The kernel announces every block device and partition to udev when it
appears and when it goes (`kernel/dev/blkdev.c`). `91-automount.rules` runs
`/usr/libexec/schos/automount` for the USB ones. That script mounts a FAT volume at
`/Volumes/<label>`, which is also `/media/<label>`. A stick with no label is
mounted under its volume serial, as Linux names it (`BB82-9199`). When the stick
is pulled out, the volume is unmounted. Sticks already in at boot are mounted
by `/etc/udev-trigger`. exFAT and NTFS are recognised and logged to
`/var/log/automount.log`, but they are not mounted. Pulling a FAT stick out is
safe. Pulling out a mounted SchFS disk still panics the kernel.

## Testing

`bootcheck -Usb` attaches an xHCI controller with a keyboard, a mouse and a
mass-storage device.

**Nothing on the default machine has a USB port**, so without that switch the
driver is never asked to do anything and a broken one looks exactly like a
working one.

`echo u > /proc/sysrq` and `echo s > /proc/sysrq` drive the storage path.

---

## What it does not do

- **Pulling out a stick a filesystem is mounted from panics** on that
  filesystem's next read, by the rule in `blkdev_rw()`: a filesystem that went on
  with missing blocks would be guessing.
- **HID is keyboards and pointers.** Consumer-control interfaces (volume keys),
  game pads and the rest are declined. Caps, Num and Scroll Lock light their LEDs
  on USB and PS/2 keyboards, one state shared between keyboards.
- **USB 3 hubs** are not driven: the hub driver speaks the USB 2 hub protocol.
- **Isochronous transfers reach programs only**, through usbfs (libusb): there is no
  kernel USB audio or video class driver, so a USB headset or webcam needs a program
  that drives it ([udev.md](udev.md)).
- **No USB 3 SuperSpeed-specific features** beyond what enumeration needs — the
  USB2 and USB3 descriptor paths both work, the rest of the difference is unused.
- **No UAS or CBI transport**: a device offering only those is passed over with
  a message. Almost every UAS device also offers bulk-only.
- **Card slots are polled**, every two seconds, not reported: a card shows up
  as a disk up to two seconds after it goes in.
- **16 device slots** on xHCI, 31 addresses on each EHCI, compile-time.
- **One xHCI controller.** A second xHCI card would bind and then contend for state
  the driver keeps per-driver rather than per-instance.
