// SPDX-License-Identifier: GPL-2.0-or-later
//
// usbtest -- drive a USB device through usbfs the way libusb does.
//
//   usbtest storage /dev/bus/usb/BBB/DDD    a bulk-only mass-storage device
//   usbtest hid /dev/bus/usb/BBB/DDD        a HID keyboard: press a key
//   usbtest unplug /dev/bus/usb/BBB/DDD     a HID keyboard: pull it out
//   usbtest config /dev/bus/usb/BBB/DDD     a device with two configurations
//   usbtest reset /dev/bus/usb/BBB/DDD      a mass-storage device, reset
//   usbtest iso /dev/bus/usb/BBB/DDD        a USB speaker: stream to it
//   usbtest hub /dev/bus/usb/BBB/DDD        a hub: its driver let go and back
//
// Each takes the device from its kernel driver, talks to it with nothing but
// usbfs ioctls -- claim, URBs submitted and reaped after poll(), a control
// transfer, a halt cleared, a transfer cancelled -- and hands it back. The
// storage test sends SCSI INQUIRY and READ(10) through bulk URBs, which is the
// whole of what a userspace mass-storage or scanner driver does; the HID test
// waits on an interrupt IN URB for a key. See include/dev/usbdev.h.
//
// Prints one line per step and "usbtest: N failed" at the end.

#include "core/types.h"
#include "uapi/user.h"
#include "uapi/fcntl.h"
#include "uapi/posix.h"

static int failures;

static void
puts_(const char *s)
{
    int n = 0;
    while (s[n]) n++;
    write(1, (void *)s, n);
}

static void
putd(long v)
{
    char b[24];
    int n = 0;
    if (v < 0) { puts_("-"); v = -v; }
    do { b[n++] = '0' + v % 10; v /= 10; } while (v);
    while (n) { char c[2] = { b[--n], 0 }; puts_(c); }
}

static void
check(const char *what, long got, long want)
{
    puts_(got == want ? "  ok    " : "  FAIL  ");
    puts_(what);
    puts_(": ");
    putd(got);
    if (got != want) { puts_(" (wanted "); putd(want); puts_(")"); failures++; }
    puts_("\n");
}

// --- Linux's usbfs ABI, as libusb uses it --------------------------------

struct urb {
    unsigned char type, endpoint;
    int status;
    unsigned int flags;
    void *buffer;
    int buffer_length, actual_length, start_frame, number_of_packets;
    int error_count;
    unsigned int signr;
    void *usercontext;
};
struct ctrl { unsigned char rt, req; unsigned short val, idx, len; unsigned int timeout; void *data; };
struct uioctl { int ifno, code; void *data; };
struct getdrv { unsigned int ifno; char name[256]; };

#define SUBMITURB        0x8038550AUL
#define DISCARDURB       0x0000550BUL
#define REAPURBNDELAY    0x4008550DUL
#define CLAIMINTERFACE   0x8004550FUL
#define RELEASEINTERFACE 0x80045510UL
#define USBIOCTL         0xC0105512UL
#define CLEAR_HALT       0x80045515UL
#define DISCONNECT       0x00005516UL
#define CONNECT          0x00005517UL
#define GETDRIVER        0x41045508UL
#define SETINTERFACE     0x80085504UL
#define DISCONNECT_CLAIM 0x8108551BUL

struct setif { unsigned int ifno, alt; };
struct dclaim { unsigned int ifno, flags; char name[256]; };
#define CONTROL          0xC0185500UL
#define SETCONFIGURATION 0x80045505UL
#define RESET            0x00005514UL

// An isochronous URB: the URB, then one {length, actual, status} per packet.
struct isourb {
    struct urb u;
    struct { unsigned int length, actual, status; } pk[16];
};

static int fd;

static long
driver_is(int ifno, const char *want)
{
    struct getdrv g;
    g.ifno = ifno;
    if (ioctl(fd, GETDRIVER, &g) < 0)
        return 0;
    for (int i = 0; want[i] || g.name[i]; i++)
        if (want[i] != g.name[i])
            return 0;
    return 1;
}

static long
ifioctl(int ifno, int code)
{
    struct uioctl io = { ifno, code, 0 };
    return ioctl(fd, USBIOCTL, &io);
}

static long
submit(struct urb *u, int type, int ep, void *buf, int len)
{
    for (int i = 0; i < (int)sizeof *u; i++) ((char *)u)[i] = 0;
    u->type = type;
    u->endpoint = ep;
    u->buffer = buf;
    u->buffer_length = len;
    return ioctl(fd, SUBMITURB, u);
}

// Wait for an URB the way libusb does -- poll for POLLOUT, then reap. 0 and the
// URB, or -1 on timeout (in tenths of a second).
static long
reap(struct urb **out, int tenths)
{
    struct pollfd p;
    for (int t = 0; t < tenths; t++) {
        p.fd = fd; p.events = POLLOUT; p.revents = 0;
        if (poll(&p, 1, 100) > 0 && (p.revents & POLLOUT)) {
            if (ioctl(fd, REAPURBNDELAY, out) == 0)
                return 0;
        }
    }
    return -1;
}

// One bulk transfer, waited for. Its actual length, or its status if < 0.
static long
bulk(int ep, void *buf, int len)
{
    struct urb u, *got = 0;
    long r = submit(&u, 3, ep, buf, len);
    if (r < 0)
        return r;
    if (reap(&got, 50) < 0 || got != &u)
        return -1000;
    return u.status < 0 ? u.status : u.actual_length;
}

// --- bulk-only transport ------------------------------------------------

static unsigned char cbw[31], csw[13], data[16384];

static long
scsi(const unsigned char *cdb, int cdblen, int datalen, int tag)
{
    for (int i = 0; i < 31; i++) cbw[i] = 0;
    cbw[0] = 'U'; cbw[1] = 'S'; cbw[2] = 'B'; cbw[3] = 'C';
    cbw[4] = tag;
    cbw[8] = datalen; cbw[9] = datalen >> 8; cbw[10] = datalen >> 16;
    cbw[12] = 0x80;                           // data IN
    cbw[14] = cdblen;
    for (int i = 0; i < cdblen; i++) cbw[15 + i] = cdb[i];
    long r = bulk(0x02, cbw, 31);
    if (r != 31)
        return r;
    long got = bulk(0x81, data, datalen);
    if (got < 0)
        return got;
    r = bulk(0x81, csw, 13);
    if (r != 13 || csw[0] != 'U' || csw[3] != 'S' || csw[12] != 0)
        return -2000;
    return got;
}

static void
storage(void)
{
    static const unsigned char inquiry[6] = { 0x12, 0, 0, 0, 36, 0 };
    static const unsigned char read10[10] = { 0x28, 0, 0, 0, 0, 0, 0, 0, 32, 0 };

    check("bound to usb-storage", driver_is(0, "usb-storage"), 1);
    check("claim while bound is refused (EBUSY)", ioctl(fd, CLAIMINTERFACE, &(unsigned){0}), -16);
    check("disconnect the kernel driver", ifioctl(0, DISCONNECT), 0);
    check("no driver now", driver_is(0, "usb-storage"), 0);
    check("claim interface 0", ioctl(fd, CLAIMINTERFACE, &(unsigned){0}), 0);

    long n = scsi(inquiry, 6, 36, 1);
    check("INQUIRY over bulk URBs: bytes", n, 36);
    check("INQUIRY vendor is QEMU", data[8] == 'Q' && data[9] == 'E' && data[10] == 'M' && data[11] == 'U', 1);
    check("READ(10) 32 sectors in one 16 KB URB", scsi(read10, 10, 16384, 2), 16384);

    // Host-to-device control: Bulk-Only Mass Storage Reset, class, interface.
    struct ctrl c = { 0x21, 0xFF, 0, 0, 0, 1000, 0 };
    check("control OUT (BOMS reset)", ioctl(fd, CONTROL, &c), 0);
    unsigned ep = 0x81;
    check("clear halt on 0x81", ioctl(fd, CLEAR_HALT, &ep), 0);

    // An IN with no command before it: bulk-only transport stalls it. The
    // URB completes with -EPIPE, the endpoint stays halted until cleared, and
    // after that the device takes commands again. (Cancelling a transfer that
    // is genuinely waiting is in the HID test: an interrupt IN waits for a key.)
    check("bulk IN with no command stalls (EPIPE)", bulk(0x81, csw, 13), -32);
    check("clear the halt", ioctl(fd, CLEAR_HALT, &ep), 0);
    check("the device answers again", scsi(inquiry, 6, 36, 3), 36);

    check("release interface 0", ioctl(fd, RELEASEINTERFACE, &(unsigned){0}), 0);
    check("connect the kernel driver again", ifioctl(0, CONNECT), 0);
    check("bound to usb-storage again", driver_is(0, "usb-storage"), 1);
}

static char *hid_path;

static void
hid(void)
{
    static unsigned char report[8];
    struct urb u, *got = 0;

    check("bound to usb-hid", driver_is(0, "usb-hid"), 1);

    // DISCONNECT_CLAIM, only if the driver is a different one: refused.
    struct dclaim dc = { 0, 2 /* EXCEPT_DRIVER */, "usb-hid" };
    check("disconnect-claim except usb-hid is refused", ioctl(fd, DISCONNECT_CLAIM, &dc), -16);
    // ...and only if it is usb-hid: takes it and claims in one step.
    dc.flags = 1;                             // IF_DRIVER
    check("disconnect-claim if usb-hid", ioctl(fd, DISCONNECT_CLAIM, &dc), 0);
    check("no driver now", driver_is(0, "usb-hid"), 0);

    struct setif si = { 0, 0 };
    check("set interface 0 to alternate setting 0", ioctl(fd, SETINTERFACE, &si), 0);
    si.alt = 1;
    check("an alternate setting it does not have (EINVAL)", ioctl(fd, SETINTERFACE, &si), -22);

    // Press a key now: the report arrives on the interrupt endpoint.
    puts_("  ...   waiting 15 s for a key on the interrupt endpoint\n");
    check("submit interrupt IN", submit(&u, 1, 0x81, report, 8), 0);
    long r = reap(&got, 150);
    check("a report arrived", r == 0 && got == &u ? u.status : -1, 0);
    check("8 bytes", u.actual_length, 8);
    puts_("  ...   report:");
    for (int i = 0; i < 8; i++) { puts_(" "); putd(report[i]); }
    puts_("\n");

    check("submit another and cancel it", submit(&u, 1, 0x81, report, 8), 0);
    check("discard", ioctl(fd, DISCARDURB, &u), 0);
    check("reaped as cancelled", reap(&got, 20) == 0 ? u.status : 1, -2);

    // Close with an URB still waiting, as a program that crashes would: the
    // kernel cancels it and lets go of the claim, so the driver can come back.
    check("submit one and close without reaping", submit(&u, 1, 0x81, report, 8), 0);
    close(fd);
    fd = open(hid_path, O_RDWR);
    check("connect the kernel driver again", ifioctl(0, CONNECT), 0);
    check("bound to usb-hid again", driver_is(0, "usb-hid"), 1);
}

// --- descriptors, as read() on the node returns them ---------------------

static unsigned char desc[4096];
static int ndesc;

static void
load_desc(void)
{
    ndesc = read(fd, desc, sizeof desc);
}

// GET_CONFIGURATION, from the device itself.
static long
get_config(void)
{
    unsigned char v = 0xEE;
    struct ctrl c = { 0x80, 8, 0, 0, 1, 1000, &v };
    long r = ioctl(fd, CONTROL, &c);
    return r == 1 ? v : -1000 + r;
}

// A device with two configurations (QEMU's usb-net): switch to the other one
// and back, as libusb_set_configuration does.
static void
config(void)
{
    int vals[4], nv = 0;

    load_desc();
    check("descriptors read", ndesc > 18, 1);
    check("the device has two configurations", desc[17], 2);
    for (int off = 18; off + 9 <= ndesc && nv < 4; ) {
        int t = desc[off + 2] | desc[off + 3] << 8;
        if (t < 9) break;
        if (desc[off + 1] == 2) vals[nv++] = desc[off + 5];
        off += t;
    }
    check("both are in the descriptors (libusb reads them there)", nv, 2);
    long cur = get_config();
    check("GET_CONFIGURATION is the first", cur, vals[0]);
    unsigned int other = (unsigned int)vals[1];

    check("claim interface 0", ioctl(fd, CLAIMINTERFACE, &(unsigned){0}), 0);
    check("setting another configuration while claimed (EBUSY)",
          ioctl(fd, SETCONFIGURATION, &other), -16);
    check("release interface 0", ioctl(fd, RELEASEINTERFACE, &(unsigned){0}), 0);

    check("set the other configuration", ioctl(fd, SETCONFIGURATION, &other), 0);
    check("GET_CONFIGURATION says so", get_config(), other);
    check("an interface of it can be claimed", ioctl(fd, CLAIMINTERFACE, &(unsigned){0}), 0);
    check("and released", ioctl(fd, RELEASEINTERFACE, &(unsigned){0}), 0);
    unsigned int first = (unsigned int)vals[0];
    check("back to the first", ioctl(fd, SETCONFIGURATION, &first), 0);
    check("GET_CONFIGURATION says so", get_config(), first);
    check("a configuration it does not have (EINVAL)",
          ioctl(fd, SETCONFIGURATION, &(unsigned){9}), -22);
}

// USBDEVFS_RESET on a USB stick: with its kernel driver bound, and while
// claimed, which must leave the claim and its endpoints working.
static void
reset(void)
{
    static const unsigned char inquiry[6] = { 0x12, 0, 0, 0, 36, 0 };

    check("bound to usb-storage", driver_is(0, "usb-storage"), 1);
    check("reset with the driver bound", ioctl(fd, RESET, 0), 0);
    check("the driver is bound again", driver_is(0, "usb-storage"), 1);

    struct dclaim dc = { 0, 0, "" };
    check("disconnect-claim", ioctl(fd, DISCONNECT_CLAIM, &dc), 0);
    check("INQUIRY", scsi(inquiry, 6, 36, 1), 36);
    check("reset while claimed", ioctl(fd, RESET, 0), 0);
    check("INQUIRY after the reset (endpoints restored)", scsi(inquiry, 6, 36, 2), 36);
    check("GET_CONFIGURATION after the reset", get_config(), 1);
    check("release interface 0", ioctl(fd, RELEASEINTERFACE, &(unsigned){0}), 0);
    check("connect the kernel driver again", ifioctl(0, CONNECT), 0);
    check("bound to usb-storage again", driver_is(0, "usb-storage"), 1);
}

// Isochronous OUT on a USB speaker (QEMU's usb-audio): find the streaming
// interface's setting with an isochronous endpoint, select it, and stream.
static void
iso(void)
{
    static unsigned char pcm[16 * 1024];
    static struct isourb iu[3];
    int ifno = -1, alt = -1, ep = -1, mps = 0, cur_if = -1, cur_alt = -1;

    load_desc();
    for (int off = 18; off + 2 <= ndesc; off += desc[off]) {
        if (desc[off] < 2) break;
        if (desc[off + 1] == 4) { cur_if = desc[off + 2]; cur_alt = desc[off + 3]; }
        if (desc[off + 1] == 5 && (desc[off + 3] & 3) == 1 && ep < 0) {
            ifno = cur_if; alt = cur_alt; ep = desc[off + 2];
            mps = (desc[off + 4] | desc[off + 5] << 8) & 0x7FF;
        }
    }
    check("found an isochronous endpoint", ep >= 0, 1);
    if (ep < 0) return;
    puts_("  ...   interface "); putd(ifno); puts_(" setting "); putd(alt);
    puts_(" endpoint "); putd(ep); puts_(" packets of "); putd(mps); puts_("\n");

    check("claim the streaming interface", ioctl(fd, CLAIMINTERFACE, &ifno), 0);
    struct setif si = { ifno, alt };
    check("select the setting with the endpoint", ioctl(fd, SETINTERFACE, &si), 0);

    for (int i = 0; i < (int)sizeof pcm; i++)
        pcm[i] = (unsigned char)(i * 7);      // something, not silence

    // Three URBs of 16 one-packet frames in flight at once, then each
    // resubmitted: 30 URBs, about half a second of audio.
    int ok = 0, bytes = 0, done = 0, sent = 0;
    for (int k = 0; k < 3; k++) {
        struct isourb *x = &iu[k];
        for (int i = 0; i < (int)sizeof *x; i++) ((char *)x)[i] = 0;
        x->u.type = 0; x->u.endpoint = ep; x->u.buffer = pcm;
        x->u.buffer_length = 16 * mps; x->u.number_of_packets = 16;
        for (int p = 0; p < 16; p++) x->pk[p].length = mps;
        if (ioctl(fd, SUBMITURB, &x->u) == 0) sent++;
    }
    while (done < sent) {
        struct urb *got = 0;
        if (reap(&got, 30) < 0) break;
        struct isourb *x = (struct isourb *)got;
        done++;
        for (int p = 0; p < 16; p++) {

            if (x->pk[p].status == 0 && (int)x->pk[p].actual == mps) ok++;
            bytes += x->pk[p].actual;
        }
        if (sent < 30) {
            for (int p = 0; p < 16; p++) { x->pk[p].actual = 0; x->pk[p].status = 0; }
            x->u.status = 0; x->u.actual_length = 0; x->u.error_count = 0;
            if (ioctl(fd, SUBMITURB, &x->u) == 0) sent++;
        }
    }
    check("URBs completed", done, 30);
    check("packets sent whole", ok, 30 * 16);
    puts_("  ...   "); putd(bytes); puts_(" bytes streamed\n");

    // One cancelled: queued behind another on the same endpoint, so it is
    // still waiting when DISCARDURB arrives.
    struct isourb *a = &iu[0], *b = &iu[1];
    for (int i = 0; i < 2; i++) {
        struct isourb *x = i ? b : a;
        for (int p = 0; p < 16; p++) { x->pk[p].actual = 0; x->pk[p].status = 0; }
        x->u.status = 0;
        ioctl(fd, SUBMITURB, &x->u);
    }
    check("discard the second", ioctl(fd, DISCARDURB, &b->u), 0);
    int cancelled = 0;
    for (int i = 0; i < 2; i++) {
        struct urb *got = 0;
        if (reap(&got, 30) == 0 && got == &b->u)
            cancelled = b->u.status == -2 || b->pk[0].status == (unsigned)-2;
    }
    check("it was reaped as cancelled", cancelled, 1);

    si.alt = 0;
    check("back to the zero-bandwidth setting", ioctl(fd, SETINTERFACE, &si), 0);
    check("release", ioctl(fd, RELEASEINTERFACE, &ifno), 0);
}

// A hub: resetting one is refused (what is behind it would have to be found
// again); taking it from usb-hub takes its devices with it, and giving it back
// finds them again. Check `lsusb -t` before and after.
static void
hub(void)
{
    check("bound to usb-hub", driver_is(0, "usb-hub"), 1);
    check("reset a hub (EBUSY)", ioctl(fd, RESET, 0), -16);
    check("disconnect the hub driver", ifioctl(0, DISCONNECT), 0);
    check("claim it", ioctl(fd, CLAIMINTERFACE, &(unsigned){0}), 0);
    check("release it", ioctl(fd, RELEASEINTERFACE, &(unsigned){0}), 0);
    check("connect the hub driver again", ifioctl(0, CONNECT), 0);
    check("bound to usb-hub again", driver_is(0, "usb-hub"), 1);
}

// The device is pulled out while an URB waits on it: poll says POLLHUP, the URB
// can still be reaped and says the device went (-ENODEV), and closing the file
// does not hang. Run it, then unplug the keyboard within 20 s.
static void
unplug(void)
{
    static unsigned char report[8];
    struct urb u, *got = 0;
    struct dclaim dc = { 0, 0, "" };
    struct pollfd p;
    int hup = 0;

    check("disconnect-claim", ioctl(fd, DISCONNECT_CLAIM, &dc), 0);
    check("submit interrupt IN", submit(&u, 1, 0x81, report, 8), 0);
    puts_("  ...   unplug the device now\n");
    for (int t = 0; t < 200 && !hup; t++) {
        p.fd = fd; p.events = POLLOUT; p.revents = 0;
        if (poll(&p, 1, 100) > 0 && (p.revents & 0x010 /* POLLHUP */))
            hup = 1;
    }
    check("poll says POLLHUP", hup, 1);
    check("the waiting URB can still be reaped", ioctl(fd, REAPURBNDELAY, &got), 0);
    check("...and it says the device went (ENODEV)", got == &u ? u.status : 1, -19);
    check("a new URB is refused (ENODEV)", submit(&u, 1, 0x81, report, 8), -19);
}

int
main(int argc, char *argv[])
{
    if (argc != 3) {
        puts_("usage: usbtest storage|hid|hub|unplug|config|reset|iso /dev/bus/usb/BBB/DDD\n");
        exit();
    }
    fd = open(argv[2], O_RDWR);
    if (fd < 0) {
        puts_("usbtest: cannot open the device\n");
        exit();
    }
    hid_path = argv[2];
    if (argv[1][0] == 's')
        storage();
    else if (argv[1][0] == 'u')
        unplug();
    else if (argv[1][0] == 'c')
        config();
    else if (argv[1][0] == 'r')
        reset();
    else if (argv[1][0] == 'i')
        iso();
    else if (argv[1][0] == 'h' && argv[1][1] == 'u')
        hub();
    else
        hid();
    close(fd);
    puts_("usbtest: ");
    putd(failures);
    puts_(" failed\n");
    exit();
}
