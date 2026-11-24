#pragma once

// usbfs: /dev/bus/usb/BBB/DDD, one character device per USB device, the way
// Linux's devtmpfs makes them. What libusb opens to talk to a device.
//
//   read     the device's descriptors, the same bytes as /sys/.../descriptors
//   ioctl    Linux's USBDEVFS_* set:
//            CONTROL, and control, bulk, interrupt and isochronous URBs
//            (SUBMITURB, REAPURB[NDELAY], DISCARDURB), asynchronous as libusb
//            expects, isochronous ones with a result per packet;
//            CLAIMINTERFACE, RELEASEINTERFACE, DISCONNECT_CLAIM, and
//            DISCONNECT / CONNECT through USBDEVFS_IOCTL, to take an
//            interface from its kernel driver and give it back; GETDRIVER;
//            SETINTERFACE; SETCONFIGURATION; RESET; CLEAR_HALT;
//            CONNECTINFO, GET_CAPABILITIES, GET_SPEED.
//   poll     POLLOUT when a finished URB can be reaped, POLLERR | POLLHUP
//            once the device has been unplugged (URBs can still be reaped)
//
// Linux's rules for what needs a claim: a bulk or interrupt URB, or a
// host-to-device control request aimed at an interface or endpoint, claims the
// interface for the caller if nobody holds it, and fails if a kernel driver
// does. SET_ADDRESS, SET_CONFIGURATION and SET_INTERFACE as raw control
// requests are refused; the kernel manages those. Anything that changes the
// device needs write permission on the node.
//
// SETCONFIGURATION follows Linux: every interface released and free of kernel
// drivers first, or EBUSY. RESET works on anything but a hub (EBUSY): the
// devices behind one would have to be found again.
//
// The major is a devsw[] index; stat reports Linux's 189, and the minor is
// Linux's: (bus - 1) * 128 + (devnum - 1).

#define USBDEV_MAJOR        16
#define USBDEV_LINUX_MAJOR  189

#define USBDEV_MINOR(bus, devnum)  (((bus) - 1) * 128 + ((devnum) - 1))
#define USBDEV_BUS(minor)          ((minor) / 128 + 1)
#define USBDEV_DEVNUM(minor)       ((minor) % 128 + 1)

struct inode;
int usbdev_read(struct inode *ip, uint64 off, char *dst, int n);
int usbdev_write(struct inode *ip, uint64 off, char *src, int n);
int usbdev_ioctl(struct inode *ip, uint64 request, addr_t argp);
void usbdev_close(struct inode *ip);
// For poll(): POLLOUT when a finished URB is waiting, POLLERR | POLLHUP when
// the device has gone.
int usbdev_poll(int minor, int events);

// Whether /dev/bus/usb/BBB/DDD exists: an addressed device, or a bus's root
// hub (devnum 1).
int usbdev_present(int bus, int devnum);
