// The USB core: everything between "the controller can talk to a device" and
// "a driver knows what the device is".
//
// The split matters. xhci.c deals in TRBs, slot IDs and doorbells; nothing
// here knows any of those words. A class driver deals in reports and
// commands; nothing here knows those either. What lives in the middle is the
// part of USB that is the same for every device ever made: read the
// configuration, choose one, look at the interface, find someone who wants it.

#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "arch/memlayout.h"
#include "arch/mmu.h"
#include "core/spinlock.h"
#include "core/dma.h"
#include "dev/usb.h"
#include "core/hwinfo.h"
#include "core/sleeplock.h"
#include "core/uaccess.h"
#include "core/proc.h"
#include "core/kmem.h"
#include "fs/fs.h"
#include "fs/file.h"
#include "uapi/errno.h"
#include "dev/usbdev.h"
#include "uapi/posix.h"

// A staging buffer for control transfers.
//
// It exists because a descriptor has to be read into memory the controller
// can reach and that does not straddle a 64 KB boundary -- a rule that holds
// for xHCI data stages and that a static buffer inside some other structure
// satisfies only by luck. One page, allocated once, copied out of afterwards.
static void *scratch;

static void *
get_scratch(void)
{
  if(scratch == 0)
    scratch = dma_alloc(4096, 4096);
  return scratch;
}

// String descriptor `index` in language `lang` into `buf`. Its bLength, or -1.
// Asked for in full (255 bytes): a short reply is the normal answer.
static int
read_string(struct usb_dev *dev, int index, uint16 lang, void *buf)
{
  struct usb_setup s;
  uchar *b = buf;

  memset(buf, 0, 255);
  s.bmRequestType = USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE;
  s.bRequest      = USB_REQ_GET_DESCRIPTOR;
  s.wValue        = (USB_DT_STRING << 8) | index;
  s.wIndex        = lang;
  s.wLength       = 255;
  if(dev->ops->control(dev, &s, buf, 255) < 0 || b[0] < 2 || b[1] != USB_DT_STRING)
    return -1;
  return b[0];
}

// String `index` as ASCII in `out`: UTF-16 down to what fits in seven bits,
// '?' for the rest, trailing spaces dropped. Empty if there is none.
static void
string_ascii(struct usb_dev *dev, int index, uint16 lang, void *buf, char *out, int cap)
{
  uchar *b = buf;
  int n = 0, len;

  out[0] = 0;
  if(index == 0 || (len = read_string(dev, index, lang, buf)) < 0)
    return;
  for(int i = 2; i + 1 < len && n < cap - 1; i += 2){
    uint16 c = (uint16)(b[i] | b[i + 1] << 8);
    out[n++] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
  }
  while(n > 0 && out[n - 1] == ' ')
    n--;
  out[n] = 0;
}

static int
get_descriptor(struct usb_dev *dev, int type, int index, void *buf, int len)
{
  struct usb_setup s;

  // Clear first. The scratch buffer is shared by every device on the bus, and
  // a control transfer reports success without saying how many bytes it
  // actually moved -- so a device that answers short leaves the previous
  // device's descriptor visible past the end of its own, and the parser
  // happily walks into it. Zeroed bytes stop the walk instead, because a
  // descriptor whose length is 0 is rejected.
  memset(buf, 0, len);

  s.bmRequestType = USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE;
  s.bRequest      = USB_REQ_GET_DESCRIPTOR;
  s.wValue        = (type << 8) | index;
  s.wIndex        = 0;
  s.wLength       = len;
  return dev->ops->control(dev, &s, buf, len);
}

static int
set_configuration(struct usb_dev *dev, int value)
{
  struct usb_setup s;

  s.bmRequestType = USB_DIR_OUT | USB_TYPE_STANDARD | USB_RECIP_DEVICE;
  s.bRequest      = USB_REQ_SET_CONFIG;
  s.wValue        = value;
  s.wIndex        = 0;
  s.wLength       = 0;
  return dev->ops->control(dev, &s, 0, 0);
}

// Walk the configuration descriptor.
//
// What comes back from GET_DESCRIPTOR(CONFIG) is not one descriptor: it is
// the configuration descriptor followed by every interface and endpoint
// descriptor belonging to it, packed end to end, each one starting with its
// own length. That length is the only thing that can be relied on to find the
// next -- descriptor types this kernel has never heard of appear in the
// middle (HID's own, class-specific ones) and skipping them by size is the
// only way through. A parser that assumed a fixed order would work on one
// device and fail on the next.
//
// `nth` picks the interface: the nth one at alternate setting 0, counted from
// zero. Returns 0 if there is one, -1 when there are no more.
static int
parse_config(struct usb_dev *dev, int nth)
{
  int off = 0;
  int seen_iface = 0;
  int count = 0;

  dev->has_intr_in = dev->has_bulk_in = dev->has_bulk_out = 0;

  while(off + 2 <= dev->conflen){
    uint8 len  = dev->conf[off];
    uint8 type = dev->conf[off + 1];

    if(len < 2 || off + len > dev->conflen)
      break;                            // malformed: stop rather than guess

    if(type == USB_DT_INTERFACE && len >= (int)sizeof(dev->iface)){
      struct usb_interface_desc *id = (struct usb_interface_desc *)&dev->conf[off];
      if(seen_iface)
        break;                          // the next interface: this one is done
      // Alternate settings are the same interface again with other
      // endpoints. Setting 0 is the one in force after SET_CONFIGURATION.
      if(id->bAlternateSetting == 0 && count++ == nth){
        memmove(&dev->iface, id, sizeof(dev->iface));
        seen_iface = 1;
      }
    } else if(type == USB_DT_ENDPOINT && seen_iface &&
              len >= (int)sizeof(struct usb_endpoint_desc)){
      struct usb_endpoint_desc ep;
      int in;

      memmove(&ep, &dev->conf[off], sizeof(ep));
      in = USB_EP_IS_IN(ep.bEndpointAddress);

      switch(USB_EP_XFERTYPE(ep.bmAttributes)){
      case USB_EP_INTERRUPT:
        if(in && !dev->has_intr_in){ dev->intr_in = ep; dev->has_intr_in = 1; }
        break;
      case USB_EP_BULK:
        if(in && !dev->has_bulk_in){ dev->bulk_in = ep; dev->has_bulk_in = 1; }
        if(!in && !dev->has_bulk_out){ dev->bulk_out = ep; dev->has_bulk_out = 1; }
        break;
      }
    }
    off += len;
  }
  return seen_iface ? 0 : -1;
}

// One usb_dev for every interface after the first. See `base` in
// include/dev/usb.h. A fixed pool, like everything else here. It was sixteen,
// which a dock -- hub, Ethernet, audio, card reader, each two or three
// interfaces -- and a couple of receivers already reach. 672 bytes each.
#define NIFDEV 64
static struct usb_dev ifdevs[NIFDEV];

// ---------------------------------------------------------------------------
// Class drivers
// ---------------------------------------------------------------------------

extern const struct usb_driver usb_hid_driver;
void usb_bind_all(struct usb_dev *dev);

static int
matches(const struct usb_driver *drv, struct usb_dev *dev)
{
  if(drv->class != 0xFF && drv->class != dev->iface.bInterfaceClass)
    return 0;
  if(drv->subclass != 0xFF && drv->subclass != dev->iface.bInterfaceSubClass)
    return 0;
  if(drv->protocol != 0xFF && drv->protocol != dev->iface.bInterfaceProtocol)
    return 0;
  return 1;
}

// Offer a device to one driver. Returns 1 if it was claimed.
int
usb_offer(const struct usb_driver *drv, struct usb_dev *dev)
{
  if(dev->driver || !matches(drv, dev))
    return 0;
  if(drv->probe(dev) != 0)
    return 0;
  dev->driver = drv->name;
  dev->drv = drv;
  return 1;
}

// ---------------------------------------------------------------------------
// What is plugged in, for /sys/bus/usb/devices.
//
// The controller owns each usb_dev; this only remembers which ones are
// attached, from usb_attach until usb_detach, and copies their identity out
// under the lock so a reader never follows a pointer the controller may be
// about to reuse. A bus number is handed to each controller the first time one
// of its devices appears, in that order, as Linux numbers usb1, usb2.

#define NPRESENT 64
#define NBUSES   8

static struct spinlock present_lock;
static int    present_init;
static struct usb_dev *present[NPRESENT];
static void  *buses[NBUSES];
// The device's number on its bus, as /sys and /dev/bus/usb show it: the xHCI
// slot plus one, because Linux numbers each bus's root hub 1 and its devices
// from 2. It was the slot itself, so the first device was number 1 as well,
// and libusb -- which keys a device on (bus, number) -- dropped one of the two.
#define DEVNUM(d) ((d)->slot + 1)

static uint8  bus_pci[NBUSES][3];       // the controller's PCI bus, slot, function
static uint8  bus_ports[NBUSES];        // its root ports

// Give a controller its bus number if it has none. Caller holds present_lock.
// Returns the number (1-based), or 0 if there is no room.
static int
bus_number(void *hc)
{
  for(int b = 0; b < NBUSES; b++){
    if(buses[b] == hc) return b + 1;
    if(buses[b] == 0){ buses[b] = hc; return b + 1; }
  }
  return 0;
}

static void
present_init_once(void)
{
  if(!present_init){
    initlock(&present_lock, "usbpresent");
    present_init = 1;
  }
}

// A controller is up: number its bus now and announce its root hub, so usbN
// is in /sys before anything is plugged into it. The loader of the driver that
// calls this runs once per controller, in PCI order -- which is what ties bus
// N to the Nth controller in sysfs.c.
void
usb_bus_add(void *hc, int pci_bus, int pci_slot, int pci_func)
{
  int n;

  present_init_once();
  acquire(&present_lock);
  n = bus_number(hc);
  if(n){
    bus_pci[n - 1][0] = (uint8)pci_bus;
    bus_pci[n - 1][1] = (uint8)pci_slot;
    bus_pci[n - 1][2] = (uint8)pci_func;
  }
  release(&present_lock);
  if(n)
    sysfs_usb_root_uevent(n, "add");
}

void
usb_bus_ports(void *hc, int nports)
{
  present_init_once();
  acquire(&present_lock);
  int b = bus_number(hc);
  if(b > 0)
    bus_ports[b - 1] = (uint8)(nports > 255 ? 255 : nports);
  release(&present_lock);
}

int
usb_bus_maxchild(int bus)
{
  return bus >= 1 && bus <= NBUSES ? bus_ports[bus - 1] : 0;
}

int
usb_bus_pci(int bus, int *pb, int *ps, int *pf)
{
  int r = -1;

  if(!present_init || bus < 1 || bus > NBUSES)
    return -1;
  acquire(&present_lock);
  if(buses[bus - 1]){
    *pb = bus_pci[bus - 1][0];
    *ps = bus_pci[bus - 1][1];
    *pf = bus_pci[bus - 1][2];
    r = 0;
  }
  release(&present_lock);
  return r;
}

// The nth interface (alternate setting 0) in `dev`'s configuration descriptor.
// Returns 0, or -1 if there are fewer. The driver is whatever is bound to an
// interface of that number, on the device itself or on one of its interface
// slots.
static int
if_desc(struct usb_dev *dev, int nth, struct usb_if_info *o)
{
  int off = 0, count = 0;

  while(off + 2 <= dev->conflen){
    uint8 len  = dev->conf[off];
    uint8 type = dev->conf[off + 1];

    if(len < 2 || off + len > dev->conflen)
      break;
    if(type == USB_DT_INTERFACE && len >= (int)sizeof(struct usb_interface_desc)){
      struct usb_interface_desc *id = (struct usb_interface_desc *)&dev->conf[off];
      if(id->bAlternateSetting == 0 && count++ == nth){
        memset(o, 0, sizeof *o);
        o->num    = id->bInterfaceNumber;
        o->cls    = id->bInterfaceClass;
        o->subcls = id->bInterfaceSubClass;
        o->proto  = id->bInterfaceProtocol;
        o->nendp  = id->bNumEndpoints;
        if(dev->driver && dev->iface.bInterfaceNumber == o->num)
          safestrcpy(o->driver, dev->driver, sizeof o->driver);
        for(int k = 0; !o->driver[0] && k < NIFDEV; k++)
          if(ifdevs[k].in_use && ifdevs[k].base == dev && ifdevs[k].driver &&
             ifdevs[k].iface.bInterfaceNumber == o->num)
            safestrcpy(o->driver, ifdevs[k].driver, sizeof o->driver);
        return 0;
      }
    }
    off += len;
  }
  return -1;
}

int
usb_if_nth(int bus, int devnum, int n, struct usb_if_info *o)
{
  int r = -1;

  if(!present_init)
    return -1;
  acquire(&present_lock);
  for(int i = 0; i < NPRESENT; i++){
    struct usb_dev *d = present[i];
    if(d == 0 || DEVNUM(d) != devnum)
      continue;
    int b = 1;
    for(int k = 0; k < NBUSES; k++)
      if(buses[k] == d->hc){ b = k + 1; break; }
    if(b != bus)
      continue;
    r = if_desc(d, n, o);
    break;
  }
  release(&present_lock);
  return r;
}

static void
present_add(struct usb_dev *dev)
{
  present_init_once();
  acquire(&present_lock);
  for(int i = 0; i < NPRESENT; i++)
    if(present[i] == 0){ present[i] = dev; break; }
  bus_number(dev->hc);
  release(&present_lock);
}

static void
present_del(struct usb_dev *dev)
{
  if(!present_init)
    return;
  acquire(&present_lock);
  for(int i = 0; i < NPRESENT; i++)
    if(present[i] == dev) present[i] = 0;
  release(&present_lock);
}

static void
put_num(char *out, int *n, int cap, int v)
{
  char t[12];
  int k = 0;
  do { t[k++] = '0' + v % 10; v /= 10; } while(v);
  while(k && *n < cap - 1) out[(*n)++] = t[--k];
  out[*n] = 0;
}

// Copy `d`'s identity out. Caller holds present_lock, or is the one thread
// that owns `d` (attach and detach).
static void
fill_info(struct usb_dev *d, struct usb_info *o)
{
  memset(o, 0, sizeof *o);
  o->bus = 1;
  for(int b = 0; b < NBUSES; b++)
    if(buses[b] == d->hc){ o->bus = b + 1; break; }
  o->devnum = DEVNUM(d);
  o->maxchild = d->maxchild;
  o->speed  = d->speed;
  o->vid    = d->desc.idVendor;
  o->pid    = d->desc.idProduct;
  o->bcd    = d->desc.bcdDevice;
  o->cls    = d->desc.bDeviceClass;
  o->subcls = d->desc.bDeviceSubClass;
  o->proto  = d->desc.bDeviceProtocol;
  o->nconf  = d->desc.bNumConfigurations;
  o->bcdusb = d->desc.bcdUSB;
  o->maxp0  = d->desc.bMaxPacketSize0;
  if(d->conflen >= 9){
    o->nif      = d->conf[4];
    o->confval  = d->conf[5];
    o->attrs    = d->conf[7];
    // bMaxPower counts 2 mA below SuperSpeed and 8 mA from it.
    o->maxpower = (uint16)(d->conf[8] * (d->speed >= 4 ? 8 : 2));
  }

  // "<bus>-<root port>[.<hub port>...]": the route string holds one
  // downstream port per tier below the root, a nibble each.
  int n = 0, cap = (int)sizeof o->path;
  put_num(o->path, &n, cap, o->bus);
  o->path[n++] = '-';
  put_num(o->path, &n, cap, d->port);
  for(int t = 0; t < d->tier && n < cap - 3; t++){
    o->path[n++] = '.';
    put_num(o->path, &n, cap, (int)((d->route >> (4 * t)) & 0xF));
  }

  safestrcpy(o->manufacturer, d->manufacturer, sizeof o->manufacturer);
  safestrcpy(o->product, d->product, sizeof o->product);
  safestrcpy(o->serial, d->serial, sizeof o->serial);

  const char *drv = d->driver;
  for(int k = 0; !drv && k < NIFDEV; k++)
    if(ifdevs[k].in_use && ifdevs[k].base == d)
      drv = ifdevs[k].driver;
  if(drv)
    safestrcpy(o->driver, drv, sizeof o->driver);
}

int
usb_info_nth(int idx, struct usb_info *o)
{
  if(!present_init)
    return -1;
  acquire(&present_lock);
  int seen = 0;
  for(int i = 0; i < NPRESENT; i++){
    struct usb_dev *d = present[i];
    if(d == 0 || seen++ != idx)
      continue;
    fill_info(d, o);
    release(&present_lock);
    return 0;
  }
  release(&present_lock);
  return -1;
}

// The device's descriptors as Linux's sysfs `descriptors` file has them: the
// 18-byte device descriptor, then the configuration descriptor and everything
// that follows it, exactly as the device sent them. libusb reads this to list
// devices without opening them; lsusb printed nothing until it existed.
// With `out` 0, only the length. -1 if there is no such device.
int
usb_descriptors(int bus, int devnum, uchar *out, int cap)
{
  int r = -1;

  if(!present_init)
    return -1;
  acquire(&present_lock);
  for(int i = 0; i < NPRESENT; i++){
    struct usb_dev *d = present[i];
    if(d == 0 || DEVNUM(d) != devnum)
      continue;
    int b = 1;
    for(int k = 0; k < NBUSES; k++)
      if(buses[k] == d->hc){ b = k + 1; break; }
    if(b != bus)
      continue;
    const uchar *cf = d->allconflen ? d->allconf : d->conf;
    int dl = (int)sizeof d->desc, cl = d->allconflen ? d->allconflen
                                     : d->conflen > 0 ? d->conflen : 0;
    r = dl + cl;
    if(out){
      if(r > cap)
        r = cap;
      memmove(out, &d->desc, dl < r ? dl : r);
      if(r > dl)
        memmove(out + dl, cf, r - dl);
    }
    break;
  }
  release(&present_lock);
  return r;
}

int
usb_nbuses(void)
{
  int n = 0;
  if(!present_init)
    return 0;
  acquire(&present_lock);
  for(int b = 0; b < NBUSES; b++)
    if(buses[b])
      n++;
  release(&present_lock);
  return n;
}

static void announce_ifaces(struct usb_dev *dev, const char *action);

// Announce `dev` to udev. Attach says "add" once the device is in the table,
// so a rule that opens its /sys directory finds it; detach says "remove"
// first, while the directory still exists.
static void
announce(struct usb_dev *dev, const char *action)
{
  struct usb_info u;
  if(!present_init)
    return;
  acquire(&present_lock);
  fill_info(dev, &u);
  release(&present_lock);
  sysfs_usb_uevent(&u, action);
}

static void bind_interfaces(struct usb_dev *dev);

void
usb_attach(struct usb_dev *dev)
{
  struct usb_config_desc *cd;
  void *buf = get_scratch();
  int total;

  if(buf == 0)
    return;
  present_add(dev);
  announce(dev, "add");

  // Nine bytes first, because wTotalLength is in them and there is no other
  // way to know how much to ask for.
  if(get_descriptor(dev, USB_DT_CONFIG, 0, buf, 9) < 0){
    cprintf("usb: slot %d would not give up its configuration\n", dev->slot);
    return;
  }
  cd = buf;
  total = cd->wTotalLength;

  // A configuration that does not contain its own descriptor is not one we
  // can do anything with, and reading it as a length would walk off the end.
  if(cd->bDescriptorType != USB_DT_CONFIG || total < (int)sizeof(*cd)){
    cprintf("usb: slot %d returned a malformed configuration descriptor\n",
            dev->slot);
    return;
  }
  if(total > USB_MAXCONF)
    total = USB_MAXCONF;

  if(get_descriptor(dev, USB_DT_CONFIG, 0, buf, total) < 0)
    return;
  memmove(dev->conf, buf, total);
  dev->conflen = total;

  // The strings, while the scratch buffer is free: what lsusb names a device
  // by when the hardware database does not know it.
  {
    uint16 lang = 0;
    if(read_string(dev, 0, 0, buf) >= 4)
      lang = (uint16)(((uchar *)buf)[2] | ((uchar *)buf)[3] << 8);
    if(lang){
      string_ascii(dev, dev->desc.iManufacturer, lang, buf, dev->manufacturer,
                   sizeof dev->manufacturer);
      string_ascii(dev, dev->desc.iProduct, lang, buf, dev->product,
                   sizeof dev->product);
      string_ascii(dev, dev->desc.iSerialNumber, lang, buf, dev->serial,
                   sizeof dev->serial);
    }
  }

  // Every configuration the device has, end to end, as Linux's sysfs
  // `descriptors` holds them: libusb reads a configuration that is not the
  // active one from there, and USBDEVFS_SETCONFIGURATION switches to one.
  dev->allconflen = 0;
  for(int i = 0; i < dev->desc.bNumConfigurations && i < 8; i++){
    if(get_descriptor(dev, USB_DT_CONFIG, i, buf, 9) < 0)
      break;
    int t = ((struct usb_config_desc *)buf)->wTotalLength;
    if(t < 9 || dev->allconflen + t > USB_MAXALLCONF)
      break;
    if(get_descriptor(dev, USB_DT_CONFIG, i, buf, t) < 0)
      break;
    memmove(dev->allconf + dev->allconflen, buf, t);
    dev->allconflen += t;
  }

  // A device is not obliged to do anything at all until it has been
  // configured -- before this, endpoints other than 0 do not exist. The value
  // comes from the copy in dev->conf: `cd` points into the scratch buffer,
  // which the strings and the configurations above have since overwritten
  // (it was read from there, and sent a string's byte as the configuration).
  if(set_configuration(dev, dev->conf[5]) < 0){
    cprintf("usb: slot %d refused SET_CONFIGURATION\n", dev->slot);
    return;
  }

  bind_interfaces(dev);
}

// Offer every interface of the active configuration to the class drivers,
// each on its own, and announce them. From attach, and again after a new
// configuration or a reset.
static void
bind_interfaces(struct usb_dev *dev)
{

  // Every interface, each offered to the class drivers on its own. This used
  // to stop after the first, which is how a wireless receiver's mouse --
  // interface 1, behind the keyboard on 0 -- was never heard from.
  for(int n = 0; ; n++){
    struct usb_dev *d = dev;

    if(n > 0){
      d = 0;
      for(int i = 0; i < NIFDEV; i++)
        if(!ifdevs[i].in_use){ d = &ifdevs[i]; break; }
      if(d == 0){
        cprintf("usb:   out of interface slots; the rest are not used\n");
        break;
      }
      *d = *dev;
      d->base     = dev;
      d->driver   = 0;
      d->drv      = 0;
      d->drvdata  = 0;
      d->complete = 0;
    }
    if(parse_config(d, n) < 0){
      if(n > 0)
        d->in_use = 0;
      break;
    }

    kinfo("usb:   interface %d: class %d.%d protocol %d, %d endpoint%s%s%s%s\n",
            d->iface.bInterfaceNumber,
            d->iface.bInterfaceClass, d->iface.bInterfaceSubClass,
            d->iface.bInterfaceProtocol, d->iface.bNumEndpoints,
            d->iface.bNumEndpoints == 1 ? "" : "s",
            d->has_intr_in  ? ", interrupt IN" : "",
            d->has_bulk_in  ? ", bulk IN" : "",
            d->has_bulk_out ? ", bulk OUT" : "");

    usb_bind_all(d);

    if(d->driver == 0){
      kinfo("usb:   no driver for this interface\n");
      if(n > 0)
        d->in_use = 0;            // nothing will ever use it; give it back
    }
  }

  // Every interface, once all of them have been offered to the drivers, so the
  // event says which one was taken.
  announce_ifaces(dev, "add");
}

static void
announce_ifaces(struct usb_dev *dev, const char *action)
{
  struct usb_info u;
  struct usb_if_info ii;

  if(!present_init)
    return;
  acquire(&present_lock);
  fill_info(dev, &u);
  release(&present_lock);
  for(int n = 0; if_desc(dev, n, &ii) == 0; n++)
    sysfs_usb_if_uevent(&u, &ii, action);
}

// Tell every driver bound to any interface of `dev` that it is gone, and give
// the interface slots back. The controller frees the endpoints afterwards.
static void usbfs_quiesce(struct usb_dev *dev);

void
usb_detach(struct usb_dev *dev)
{
  announce_ifaces(dev, "remove");
  announce(dev, "remove");
  // Out of the table first, so usbfs can no longer find it, then wait for
  // what usbfs already had in flight on it.
  present_del(dev);
  usbfs_quiesce(dev);
  for(int i = 0; i < NIFDEV; i++){
    struct usb_dev *d = &ifdevs[i];
    if(!d->in_use || d->base != dev)
      continue;
    if(d->drv && d->drv->disconnect)
      d->drv->disconnect(d);
    d->in_use = 0;
  }
  if(dev->drv && dev->drv->disconnect)
    dev->drv->disconnect(dev);
  dev->drv = 0;
  dev->driver = 0;
}

// ---------------------------------------------------------------------------
// usbfs: /dev/bus/usb/BBB/DDD. See include/dev/usbdev.h.
//
// What a program can do through it, as on Linux:
//   - read the descriptors; control transfers in both directions;
//   - claim and release interfaces, and take one from the kernel driver bound
//     to it (DISCONNECT, DISCONNECT_CLAIM) or give it back (CONNECT);
//   - bulk and interrupt URBs, asynchronously, with DISCARDURB to cancel one;
//   - switch an interface's alternate setting and clear an endpoint's halt.
//   - isochronous URBs, a result per packet;
//   - USBDEVFS_RESET and USBDEVFS_SETCONFIGURATION.
// ---------------------------------------------------------------------------

// A USB 3 root hub's descriptors, as Linux reports 1d6b:0003: the device, one
// configuration, one hub interface and its status-change endpoint with its
// SuperSpeed companion. No string indices: there are no strings to read. Both
// /sys/.../usbN/descriptors and /dev/bus/usb/BBB/001 answer with these.
static const uchar roothub_descs[] = {
  18, 1, 0x00, 0x03, 9, 0, 3, 9, 0x6b, 0x1d, 0x03, 0x00, 0x01, 0x06, 0, 0, 0, 1,
  9, 2, 31, 0, 1, 1, 0, 0xe0, 0,
  9, 4, 0, 0, 1, 9, 0, 0, 0,
  7, 5, 0x81, 3, 4, 0, 12,
  6, 0x30, 0, 0, 2, 0,
};

const uchar *
usb_roothub_descs(int *len)
{
  *len = (int)sizeof roothub_descs;
  return roothub_descs;
}

// Serialises everything that looks a device up and uses it: control
// transfers, claims, driver (dis)connection, and a worker picking up an URB.
// usb_detach takes it (in usbfs_quiesce) after removing the device from the
// table, so once it has, nothing new can start on that device.
static struct sleeplock usbfs_lock;
static int usbfs_ready;
static uchar *usbfs_buf;              // control data stage: DMA memory, one page

static void
usbfs_init(void)
{
  if(!usbfs_ready){
    initsleeplock(&usbfs_lock, "usbfs");
    usbfs_ready = 1;
  }
}

// The usb_dev at (bus, devnum), or 0. Caller holds usbfs_lock.
static struct usb_dev *
usbfs_find(int bus, int devnum)
{
  struct usb_dev *r = 0;

  if(!present_init)
    return 0;
  acquire(&present_lock);
  for(int i = 0; i < NPRESENT && !r; i++){
    struct usb_dev *d = present[i];
    if(d == 0 || DEVNUM(d) != devnum)
      continue;
    int b = 1;
    for(int k = 0; k < NBUSES; k++)
      if(buses[k] == d->hc){ b = k + 1; break; }
    if(b == bus)
      r = d;
  }
  release(&present_lock);
  return r;
}

int
usbdev_present(int bus, int devnum)
{
  if(bus < 1 || bus > usb_nbuses() || devnum < 1 || devnum > 128)
    return 0;
  if(devnum == 1)
    return 1;                         // the root hub
  return usb_descriptors(bus, devnum, 0, 0) >= 0;
}

int
usbdev_read(struct inode *ip, uint64 off, char *dst, int n)
{
  int bus = USBDEV_BUS(ip->minor), devnum = USBDEV_DEVNUM(ip->minor);
  uchar *buf = (uchar *)kalloc();
  int len;

  if(buf == 0)
    return -ENOMEM;
  if(devnum == 1 && bus >= 1 && bus <= usb_nbuses()){
    len = (int)sizeof roothub_descs;
    memmove(buf, roothub_descs, len);
  } else {
    len = usb_descriptors(bus, devnum, buf, PGSIZE);
  }
  if(len < 0){
    kfree((char *)buf);
    return -ENODEV;
  }
  if(n < 0 || off >= (uint64)len){
    kfree((char *)buf);
    return 0;
  }
  if(off + (uint64)n > (uint64)len)
    n = (int)((uint64)len - off);
  // `dst` is the kernel page fileread() bounces through (kernel/fs/file.c),
  // not the caller's buffer; copy_to_user refused it, and lsusb and libusb
  // could not read a single device descriptor.
  memmove(dst, buf + off, n);
  kfree((char *)buf);
  return n;
}

int
usbdev_write(struct inode *ip, uint64 off, char *src, int n)
{
  (void)ip; (void)off; (void)src; (void)n;
  return -EINVAL;
}

// --- Linux's ioctl numbers and layouts (include/uapi/linux/usbdevice_fs.h) --

struct usbdevfs_ctrltransfer {
  uint8  bRequestType, bRequest;
  uint16 wValue, wIndex, wLength;
  uint32 timeout;                   // ms; the controller has its own
  uint64 data;                      // a user pointer
};
struct usbdevfs_connectinfo { uint32 devnum; uint8 slow; };
struct usbdevfs_setinterface { uint32 interface, altsetting; };
struct usbdevfs_getdriver { uint32 interface; char driver[256]; };
struct usbdevfs_ioctl { int32 ifno, ioctl_code; uint64 data; };
struct usbdevfs_disconnect_claim { uint32 interface, flags; char driver[256]; };
struct usbdevfs_urb {
  uint8  type, endpoint;
  int32  status;
  uint32 flags;
  uint64 buffer;
  int32  buffer_length, actual_length, start_frame, number_of_packets;
  int32  error_count;
  uint32 signr;
  uint64 usercontext;
};

#define USBDEVFS_CONTROL          0xC0185500u
#define USBDEVFS_SETINTERFACE     0x80085504u
#define USBDEVFS_SETCONFIGURATION 0x80045505u
#define USBDEVFS_GETDRIVER        0x41045508u
#define USBDEVFS_SUBMITURB        0x8038550Au
#define USBDEVFS_DISCARDURB       0x0000550Bu
#define USBDEVFS_REAPURB          0x4008550Cu
#define USBDEVFS_REAPURBNDELAY    0x4008550Du
#define USBDEVFS_CLAIMINTERFACE   0x8004550Fu
#define USBDEVFS_RELEASEINTERFACE 0x80045510u
#define USBDEVFS_CONNECTINFO      0x40085511u
#define USBDEVFS_IOCTL            0xC0105512u
#define USBDEVFS_RESET            0x00005514u
#define USBDEVFS_CLEAR_HALT       0x80045515u
#define USBDEVFS_DISCONNECT       0x00005516u
#define USBDEVFS_CONNECT          0x00005517u
#define USBDEVFS_GET_CAPABILITIES 0x8004551Au
#define USBDEVFS_DISCONNECT_CLAIM 0x8108551Bu
#define USBDEVFS_GET_SPEED        0x0000551Fu

#define URB_TYPE_ISO        0
#define URB_TYPE_INTERRUPT  1
#define URB_TYPE_CONTROL    2
#define URB_TYPE_BULK       3

#define DISCONNECT_CLAIM_IF_DRIVER     0x01
#define DISCONNECT_CLAIM_EXCEPT_DRIVER 0x02

// The largest bulk or interrupt URB. libusb splits bulk transfers into URBs
// of this size when the kernel does not claim USBDEVFS_CAP_NO_PACKET_SIZE_LIM,
// which this one does not.
#define URB_MAX 16384
// An isochronous URB: 128 packets, and as much data as a high-bandwidth
// webcam moves in a few milliseconds.
#define URB_ISO_MAX (192 * 1024)

// Linux's enum usb_device_speed, from ours.
static int
linux_speed(int s)
{
  switch(s){
  case USB_SPEED_LOW:   return 1;
  case USB_SPEED_FULL:  return 2;
  case USB_SPEED_HIGH:  return 3;
  case USB_SPEED_SUPER: return 5;
  }
  return 0;
}

// Who is asking: the address space, which every thread of a process shares,
// so libusb's event thread reaps what its main thread submitted.
static void *
usbfs_owner(void)
{
  struct proc *p = myproc();
  return p ? (void *)p->mm : 0;
}

// Anything that changes the device needs write permission on the node, as an
// open with O_RDWR would on Linux.
static int
usbfs_may_write(struct inode *ip)
{
  return inode_permission(ip, 2, 0) == 0;
}

// --- the configuration descriptor -------------------------------------------

// Offset of interface `ifno` alternate setting `alt` in d->conf, or -1.
static int
conf_iface(struct usb_dev *d, int ifno, int alt)
{
  for(int off = 0; off + 2 <= d->conflen; ){
    int len = d->conf[off], type = d->conf[off + 1];
    if(len < 2 || off + len > d->conflen)
      break;
    if(type == USB_DT_INTERFACE && len >= 9 && d->conf[off + 2] == ifno &&
       d->conf[off + 3] == alt)
      return off;
    off += len;
  }
  return -1;
}

// The endpoint descriptors of the interface at `off`, up to `max`, and with
// each its SuperSpeed companion descriptor (the 6 bytes after it) if `comp`
// is given -- a pointer into d->conf, or 0 if it has none. How many.
#define USB_DT_SS_EP_COMP 0x30
static int
iface_eps_comp(struct usb_dev *d, int off, struct usb_endpoint_desc *out,
               const uchar **comp, int max)
{
  int n = 0;
  off += d->conf[off];
  while(off + 2 <= d->conflen){
    int len = d->conf[off], type = d->conf[off + 1];
    if(len < 2 || off + len > d->conflen || type == USB_DT_INTERFACE)
      break;
    if(type == USB_DT_ENDPOINT && len >= (int)sizeof *out && n < max){
      memmove(&out[n], &d->conf[off], sizeof *out);
      if(comp){
        int c = off + len;
        comp[n] = (c + 6 <= d->conflen && d->conf[c] >= 6 &&
                   d->conf[c + 1] == USB_DT_SS_EP_COMP) ? &d->conf[c] : 0;
      }
      n++;
    }
    off += len;
  }
  return n;
}

static int
iface_eps(struct usb_dev *d, int off, struct usb_endpoint_desc *out, int max)
{
  return iface_eps_comp(d, off, out, 0, max);
}

// Hand every endpoint of the interface at `off` to the caller (usbfs).
static int
claim_eps(struct usb_dev *d, int off)
{
  struct usb_endpoint_desc e[32];
  const uchar *c[32];
  int n = iface_eps_comp(d, off, e, c, 32);
  for(int k = 0; k < n; k++)
    if(d->ops->claim_ep == 0 || d->ops->claim_ep(d, &e[k], c[k]) < 0)
      return -EIO;
  return 0;
}

// --- claims -------------------------------------------------------------------
//
// One row per interface anyone has claimed or set an alternate setting on.
// The row outlives a release so the alternate setting is remembered; it goes
// when the device does. Under usbfs_lock.

#define NCLAIM 64
static struct {
  struct usb_dev *dev;            // 0: free
  int    ifno, alt;
  void  *owner;                   // 0: not claimed
} claims[NCLAIM];

static int
claim_row(struct usb_dev *d, int ifno, int make)
{
  int freer = -1;
  for(int i = 0; i < NCLAIM; i++){
    if(claims[i].dev == d && claims[i].ifno == ifno)
      return i;
    if(claims[i].dev == 0 && freer < 0)
      freer = i;
  }
  if(!make || freer < 0)
    return -1;
  claims[freer].dev = d;
  claims[freer].ifno = ifno;
  claims[freer].alt = 0;
  claims[freer].owner = 0;
  return freer;
}

static int
cur_alt(struct usb_dev *d, int ifno)
{
  int r = claim_row(d, ifno, 0);
  return r < 0 ? 0 : claims[r].alt;
}

// The usb_dev record a kernel driver holds interface `ifno` through, or 0.
static struct usb_dev *
if_record(struct usb_dev *d, int ifno)
{
  if(d->iface.bInterfaceNumber == ifno)
    return d;
  for(int i = 0; i < NIFDEV; i++)
    if(ifdevs[i].in_use && ifdevs[i].base == d && ifdevs[i].iface.bInterfaceNumber == ifno)
      return &ifdevs[i];
  return 0;
}

static const char *
if_driver(struct usb_dev *d, int ifno)
{
  struct usb_dev *r = if_record(d, ifno);
  return r && r->drv ? r->driver : 0;
}

// The interface whose current alternate setting has endpoint `ep`, or -1.
static int
ep_iface(struct usb_dev *d, int ep)
{
  for(int off = 0; off + 2 <= d->conflen; ){
    int len = d->conf[off], type = d->conf[off + 1];
    if(len < 2 || off + len > d->conflen)
      break;
    if(type == USB_DT_INTERFACE && len >= 9 && d->conf[off + 3] == cur_alt(d, d->conf[off + 2])){
      struct usb_endpoint_desc e[32];
      int n = iface_eps(d, off, e, 32);
      for(int k = 0; k < n; k++)
        if(e[k].bEndpointAddress == ep)
          return d->conf[off + 2];
    }
    off += len;
  }
  return -1;
}

// Claim `ifno` for the caller: nobody else's, no kernel driver on it, and
// every endpoint of its current setting handed over. Under usbfs_lock.
static int
claim_locked(struct usb_dev *d, int ifno)
{
  void *me = usbfs_owner();
  int r = claim_row(d, ifno, 0);
  struct usb_endpoint_desc e[32];

  if(r >= 0 && claims[r].owner)
    return claims[r].owner == me ? 0 : -EBUSY;
  if(if_driver(d, ifno))
    return -EBUSY;
  int alt = r >= 0 ? claims[r].alt : 0;
  int off = conf_iface(d, ifno, alt);
  if(off < 0)
    return -EINVAL;
  (void)e;
  if(claim_eps(d, off) < 0)
    return -EIO;
  if(r < 0 && (r = claim_row(d, ifno, 1)) < 0)
    return -ENOMEM;
  claims[r].owner = me;
  return 0;
}

static int
release_locked(struct usb_dev *d, int ifno)
{
  int r = claim_row(d, ifno, 0);
  if(r < 0 || claims[r].owner != usbfs_owner())
    return -EINVAL;
  claims[r].owner = 0;
  return 0;
}

// Take interface `ifno` from its kernel driver. Under usbfs_lock.
static int
disconnect_locked(struct usb_dev *d, int ifno)
{
  struct usb_dev *r = if_record(d, ifno);
  if(r == 0 || r->drv == 0)
    return -ENODATA;
  if(r->drv->disconnect == 0)
    return -EBUSY;                  // a driver that cannot let go
  kinfo("usb: %s lets go of interface %d of slot %d for usbfs\n",
          r->driver, ifno, d->slot);
  r->drv->disconnect(r);
  r->drv = 0;
  r->driver = 0;
  r->complete = 0;
  r->drvdata = 0;
  return 0;
}

// Offer interface `ifno` to the kernel drivers again. Under usbfs_lock.
static int
connect_locked(struct usb_dev *d, int ifno)
{
  int row = claim_row(d, ifno, 0);
  if(row >= 0 && claims[row].owner)
    return -EBUSY;
  struct usb_dev *r = if_record(d, ifno);
  if(r && r->drv)
    return 0;
  if(r == 0){
    // No record: no driver ever wanted it. Make one, the way usb_attach does.
    int nth = 0, found = 0;
    for(int off = 0; off + 2 <= d->conflen; ){
      int len = d->conf[off];
      if(len < 2 || off + len > d->conflen)
        break;
      if(d->conf[off + 1] == USB_DT_INTERFACE && len >= 9 && d->conf[off + 3] == 0){
        if(d->conf[off + 2] == ifno){ found = 1; break; }
        nth++;
      }
      off += len;
    }
    if(!found)
      return -EINVAL;
    for(int i = 0; i < NIFDEV && !r; i++)
      if(!ifdevs[i].in_use)
        r = &ifdevs[i];
    if(r == 0)
      return -ENOMEM;
    *r = *d;
    r->base = d;
    r->driver = 0; r->drv = 0; r->drvdata = 0; r->complete = 0;
    r->in_use = 1;
    if(parse_config(r, nth) < 0){
      r->in_use = 0;
      return -EINVAL;
    }
  }
  // A program may have left an endpoint halted, on the device or on the
  // controller; a kernel driver expects to start from clean ones.
  {
    struct usb_endpoint_desc e[32];
    int off = conf_iface(d, ifno, cur_alt(d, ifno));
    int n = off < 0 ? 0 : iface_eps(d, off, e, 32);
    for(int k = 0; k < n; k++){
      struct usb_setup s;
      s.bmRequestType = USB_TYPE_STANDARD | USB_RECIP_ENDPOINT;
      s.bRequest      = USB_REQ_CLEAR_FEATURE;
      s.wValue        = 0;          // ENDPOINT_HALT
      s.wIndex        = e[k].bEndpointAddress;
      s.wLength       = 0;
      d->ops->control(d, &s, 0, 0);
      if(d->ops->reset_ep)
        d->ops->reset_ep(d, e[k].bEndpointAddress);
    }
  }
  usb_bind_all(r);
  if(r->driver == 0 && r != d)
    r->in_use = 0;
  return 0;
}

// --- control transfers --------------------------------------------------------

// Whether a host-to-device control request may go, Linux's rules: one aimed at
// an interface or an endpoint needs that interface claimed (claimed for you if
// nobody has it), and the standard requests the kernel itself manages go
// through their own ioctls instead. Under usbfs_lock.
static int
control_check_locked(struct usb_dev *d, const struct usbdevfs_ctrltransfer *ct)
{
  int recip = ct->bRequestType & 0x1F, type = ct->bRequestType & 0x60;

  if(type == USB_TYPE_STANDARD){
    if(ct->bRequest == USB_REQ_SET_ADDRESS || ct->bRequest == USB_REQ_SET_CONFIG)
      return -EPERM;
    if(ct->bRequest == USB_REQ_SET_INTERFACE && recip == USB_RECIP_INTERFACE)
      return -EPERM;                // USBDEVFS_SETINTERFACE
  }
  if(recip == USB_RECIP_INTERFACE)
    return claim_locked(d, ct->wIndex & 0xFF);
  if(recip == USB_RECIP_ENDPOINT){
    int ifno = ep_iface(d, ct->wIndex & 0xFF);
    return ifno < 0 ? -ENOENT : claim_locked(d, ifno);
  }
  return 0;
}

// The root hub has no usb_dev to send a request to; answer the descriptor
// requests from the table and stall everything else, as a hub that does not
// understand a request would.
static int
roothub_control(const struct usbdevfs_ctrltransfer *ct, uchar *out)
{
  int type = ct->wValue >> 8, off, len;

  if(!(ct->bRequestType & USB_DIR_IN) || ct->bRequest != USB_REQ_GET_DESCRIPTOR)
    return -EPIPE;
  if(type == USB_DT_DEVICE){
    off = 0; len = 18;
  } else if(type == USB_DT_CONFIG && (ct->wValue & 0xFF) == 0){
    off = 18; len = (int)sizeof roothub_descs - 18;
  } else {
    return -EPIPE;
  }
  if(len > ct->wLength)
    len = ct->wLength;
  memmove(out, roothub_descs + off, len);
  return len;
}

// One control transfer on (bus, devnum). OUT data comes from the user address
// `udata`; IN data goes there. Bytes moved, or a negative errno.
static int
usbfs_xfer(struct inode *ip, int bus, int devnum,
           const struct usbdevfs_ctrltransfer *ct, addr_t udata)
{
  int in = (ct->bRequestType & USB_DIR_IN) != 0, r;

  if(ct->wLength > PGSIZE)
    return -EINVAL;
  if(!in && !usbfs_may_write(ip))
    return -EPERM;

  usbfs_init();
  acquiresleep(&usbfs_lock);
  if(usbfs_buf == 0)
    usbfs_buf = dma_alloc(PGSIZE, PGSIZE);
  if(usbfs_buf == 0){
    releasesleep(&usbfs_lock);
    return -ENOMEM;
  }
  memset(usbfs_buf, 0, ct->wLength);
  if(!in && ct->wLength && copy_from_user(usbfs_buf, udata, ct->wLength) < 0){
    releasesleep(&usbfs_lock);
    return -EFAULT;
  }

  if(devnum == 1){
    r = roothub_control(ct, usbfs_buf);
  } else {
    struct usb_dev *d = usbfs_find(bus, devnum);
    struct usb_setup s;
    if(d == 0){
      releasesleep(&usbfs_lock);
      return -ENODEV;
    }
    if(!in && (r = control_check_locked(d, ct)) < 0){
      releasesleep(&usbfs_lock);
      return r;
    }
    s.bmRequestType = ct->bRequestType;
    s.bRequest      = ct->bRequest;
    s.wValue        = ct->wValue;
    s.wIndex        = ct->wIndex;
    s.wLength       = ct->wLength;
    // The controller reports success, not a byte count. Anything with a
    // length says so in its first byte, and the rest of the buffer was
    // zeroed, so handing back wLength bytes is what a caller can parse. A
    // string descriptor is the common case, and it is trimmed to its own
    // bLength so a caller that trusts actual_length sees no trailing zeros.
    r = d->ops->control(d, &s, ct->wLength ? usbfs_buf : 0, ct->wLength) < 0
        ? -EPIPE : ct->wLength;
    if(r > 0 && in && ct->bRequest == USB_REQ_GET_DESCRIPTOR &&
       (ct->wValue >> 8) == USB_DT_STRING && usbfs_buf[0] >= 2 && usbfs_buf[0] < r)
      r = usbfs_buf[0];
  }
  if(r > 0 && in && udata && copy_to_user(udata, usbfs_buf, r) < 0)
    r = -EFAULT;
  releasesleep(&usbfs_lock);
  return r;
}

// --- URBs -----------------------------------------------------------------------
//
// libusb does every transfer as an URB: SUBMITURB, then poll() for POLLOUT,
// then REAPURBNDELAY. A control URB is carried out while SUBMITURB runs and is
// complete when it returns. A bulk or interrupt URB is queued for a worker
// thread, because it may take as long as the device likes -- an interrupt IN
// waits for the next key or report -- and SUBMITURB must not. Its data lives
// in a DMA buffer of its own: copied in at submit and out at reap, both in
// the process that owns it, since a worker has no business in anybody's
// address space.
//
// Workers take one URB per endpoint at a time, in the order they were
// submitted, which is the order USB delivers them in.

enum { U_FREE, U_QUEUED, U_RUNNING, U_DONE };

#define NURB      64
#define NWORKERS  4

static struct urb {
  int    state;
  int    minor, bus, devnum, ep, type, len;
  void  *owner;
  addr_t uurb, ubuf;
  uchar *kbuf;
  int    kcap;
  int    status, actual;
  int    started;                 // a worker is inside the transfer
  int    cancel;                  // DISCARDURB or unplug asked for it to stop
  int    orphan;                  // its file is closed: free it on completion
  struct usb_dev *dev;            // while RUNNING
  int    niso;                    // isochronous: packets, and their table
  struct isopk { int len[128], actual[128], status[128]; } *iso;
} urbs[NURB];

static struct spinlock urb_lock;
static int urb_ready, nworkers;

static void
urb_init(void)
{
  if(!urb_ready){
    initlock(&urb_lock, "usbfsurb");
    urb_ready = 1;
  }
}

static void
urb_free_locked(struct urb *u)
{
  if(u->kbuf)
    dma_free(u->kbuf, u->kcap);
  u->kbuf = 0;
  if(u->iso)
    kmfree(u->iso);
  u->iso = 0;
  u->state = U_FREE;
}

// Caller holds urb_lock. Wakes whoever is waiting: reapers, poll, unplug.
static void
urb_complete_locked(struct urb *u, int status, int actual)
{
  u->status = status;
  u->actual = actual;
  u->started = 0;
  u->dev = 0;
  if(u->orphan)
    urb_free_locked(u);
  else
    u->state = U_DONE;
  wakeup(urbs);
}

static int
ep_running_locked(struct urb *u)
{
  for(int i = 0; i < NURB; i++)
    if(urbs[i].state == U_RUNNING && urbs[i].bus == u->bus &&
       urbs[i].devnum == u->devnum && urbs[i].ep == u->ep)
      return 1;
  return 0;
}

static void
urb_worker(void)
{
  for(;;){
    struct urb *u = 0;

    acquire(&urb_lock);
    while(u == 0){
      for(int i = 0; i < NURB && !u; i++)
        if(urbs[i].state == U_QUEUED && !ep_running_locked(&urbs[i]))
          u = &urbs[i];
      if(u == 0)
        sleep(urbs, &urb_lock);
    }
    u->state = U_RUNNING;
    release(&urb_lock);

    // Find the device under usbfs_lock: once unplug has taken that lock the
    // device is out of the table and this finds nothing.
    usbfs_init();
    acquiresleep(&usbfs_lock);
    struct usb_dev *d = usbfs_find(u->bus, u->devnum);
    acquire(&urb_lock);
    u->dev = d;
    int go = d && !u->cancel;
    u->started = go;
    release(&urb_lock);
    releasesleep(&usbfs_lock);

    int st = d ? -ENOENT : -ENODEV, actual = 0;
    if(go && u->type == URB_TYPE_ISO){
      st = d->ops->isoch ? d->ops->isoch(d, u->ep, u->kbuf, u->niso, u->iso->len,
                                         u->iso->actual, u->iso->status)
                         : -EINVAL;
      for(int k = 0; st == 0 && k < u->niso; k++)
        actual += u->iso->actual[k];
    } else if(go){
      st = d->ops->xfer(d, u->ep, u->kbuf, u->len, &actual);
    } else if(u->iso){
      for(int k = 0; k < u->niso; k++)
        u->iso->status[k] = st;
    }

    acquire(&urb_lock);
    urb_complete_locked(u, st, actual);
    release(&urb_lock);
    poll_kick();
  }
}

static void
workers_start(void)
{
  while(nworkers < NWORKERS){
    if(kthread_create(urb_worker, "usbfs") < 0)
      break;
    nworkers++;
  }
}

static struct urb *
urb_alloc_locked(void)
{
  for(int i = 0; i < NURB; i++)
    if(urbs[i].state == U_FREE){
      memset(&urbs[i], 0, sizeof urbs[i]);
      return &urbs[i];
    }
  return 0;
}

static int
urb_submit(struct inode *ip, int bus, int devnum, addr_t argp)
{
  struct usbdevfs_urb uu;
  struct urb *u;

  if(copy_from_user(&uu, argp, sizeof uu) < 0)
    return -EFAULT;
  urb_init();

  if(uu.type == URB_TYPE_CONTROL){
    struct usbdevfs_ctrltransfer ct;
    uchar setup[8];
    if(uu.buffer_length < 8 || copy_from_user(setup, (addr_t)uu.buffer, 8) < 0)
      return -EINVAL;
    memset(&ct, 0, sizeof ct);
    ct.bRequestType = setup[0];
    ct.bRequest     = setup[1];
    ct.wValue       = (uint16)(setup[2] | setup[3] << 8);
    ct.wIndex       = (uint16)(setup[4] | setup[5] << 8);
    ct.wLength      = (uint16)(setup[6] | setup[7] << 8);
    if(ct.wLength > uu.buffer_length - 8)
      return -EINVAL;
    acquire(&urb_lock);
    u = urb_alloc_locked();
    if(u){
      u->state = U_RUNNING;         // reserved; not on any endpoint queue
      u->ep = -1;
    }
    release(&urb_lock);
    if(u == 0)
      return -ENOMEM;
    int r = usbfs_xfer(ip, bus, devnum, &ct, (addr_t)uu.buffer + 8);
    acquire(&urb_lock);
    u->minor = ip->minor; u->owner = usbfs_owner(); u->uurb = argp;
    u->bus = bus; u->devnum = devnum;
    urb_complete_locked(u, r < 0 ? r : 0, r < 0 ? 0 : r);
    release(&urb_lock);
    poll_kick();
    return 0;
  }

  struct isopk *iso = 0;
  int niso = 0, total = uu.buffer_length;
  if(uu.type == URB_TYPE_ISO){
    // The packet table follows the URB: length, actual length and status,
    // twelve bytes each. Packets lie end to end in the buffer.
    niso = uu.number_of_packets;
    if(niso < 1 || niso > 128)
      return -EINVAL;
    if((iso = kmalloc(sizeof *iso)) == 0)
      return -ENOMEM;
    total = 0;
    for(int k = 0; k < niso; k++){
      uint32 pl;
      if(copy_from_user(&pl, argp + sizeof uu + 12 * k, 4) < 0){
        kmfree(iso);
        return -EFAULT;
      }
      if(pl > 49152){               // three 16 KB SuperSpeed bursts at most
        kmfree(iso);
        return -EINVAL;
      }
      iso->len[k] = (int)pl;
      iso->actual[k] = 0;
      iso->status[k] = 0;
      total += (int)pl;
    }
    if(total > uu.buffer_length || total > URB_ISO_MAX){
      kmfree(iso);
      return -EINVAL;
    }
  } else if(uu.type != URB_TYPE_BULK && uu.type != URB_TYPE_INTERRUPT){
    return -EINVAL;
  } else if(uu.buffer_length < 0 || uu.buffer_length > URB_MAX){
    return -EINVAL;
  }
  if(!usbfs_may_write(ip))
    return -EPERM;
  if(devnum == 1)
    return -ENOENT;                 // the root hub has no endpoint to give

  // The endpoint's interface must be the caller's: claimed for it here if
  // nobody has it, as Linux does.
  usbfs_init();
  acquiresleep(&usbfs_lock);
  struct usb_dev *d = usbfs_find(bus, devnum);
  int r = d ? 0 : -ENODEV;
  if(r == 0){
    int ifno = ep_iface(d, uu.endpoint);
    r = ifno < 0 ? -ENOENT : claim_locked(d, ifno);
  }
  releasesleep(&usbfs_lock);
  if(r < 0){
    if(iso) kmfree(iso);
    return r;
  }

  // Bulk and interrupt: aligned to its own size, so it never straddles the
  // 64 KB boundary an xHCI transfer may not cross. Isochronous ones can be
  // bigger than that, so they are page-aligned and the xHCI driver splits a
  // packet that crosses one.
  int cap = 64;
  uchar *kb;
  if(iso){
    cap = (total + PGSIZE - 1) & ~(PGSIZE - 1);
    if(cap == 0) cap = PGSIZE;
    kb = dma_alloc(cap, PGSIZE);
  } else {
    while(cap < uu.buffer_length)
      cap <<= 1;
    kb = dma_alloc(cap, cap);
  }
  if(kb == 0){
    if(iso) kmfree(iso);
    return -ENOMEM;
  }
  int in = (uu.endpoint & USB_DIR_IN) != 0;
  if(!in && total && copy_from_user(kb, (addr_t)uu.buffer, total) < 0){
    dma_free(kb, cap);
    if(iso) kmfree(iso);
    return -EFAULT;
  }

  acquire(&urb_lock);
  u = urb_alloc_locked();
  if(u == 0){
    release(&urb_lock);
    dma_free(kb, cap);
    if(iso) kmfree(iso);
    return -ENOMEM;
  }
  u->iso = iso;
  u->niso = niso;
  u->minor = ip->minor; u->owner = usbfs_owner();
  u->bus = bus; u->devnum = devnum; u->ep = uu.endpoint; u->type = uu.type;
  u->len = total; u->uurb = argp; u->ubuf = (addr_t)uu.buffer;
  u->kbuf = kb; u->kcap = cap;
  u->state = U_QUEUED;
  wakeup(urbs);
  release(&urb_lock);
  workers_start();
  return 0;
}

// Hand back one finished URB of the caller's: status and length into its
// struct, IN data into its buffer, and its address into *argp.
static int
urb_reap(struct inode *ip, addr_t argp, int wait)
{
  void *me = usbfs_owner();
  struct urb *u = 0;

  urb_init();
  acquire(&urb_lock);
  for(;;){
    for(int i = 0; i < NURB && !u; i++)
      if(urbs[i].state == U_DONE && urbs[i].minor == ip->minor && urbs[i].owner == me)
        u = &urbs[i];
    if(u || !wait)
      break;
    if(myproc() && myproc()->killed){
      release(&urb_lock);
      return -EINTR;
    }
    sleep(urbs, &urb_lock);
  }
  if(u == 0){
    release(&urb_lock);
    return -EAGAIN;
  }
  // Out of the table before copying, which can fault and sleep.
  struct urb c = *u;
  u->kbuf = 0;
  u->iso = 0;
  u->state = U_FREE;
  release(&urb_lock);

  int r = 0;
  int32 st = c.status, ac = c.actual;
  if(c.iso){
    // Each packet's data where the program put that packet, and its result
    // in the table after the URB.
    int off = 0, errs = 0;
    for(int k = 0; k < c.niso && r == 0; k++){
      int32 pa = c.iso->actual[k], ps = c.iso->status[k];
      if((c.ep & USB_DIR_IN) && pa > 0 &&
         copy_to_user(c.ubuf + off, c.kbuf + off, pa) < 0)
        r = -EFAULT;
      if(r == 0 && (copy_to_user(c.uurb + sizeof(struct usbdevfs_urb) + 12 * k + 4, &pa, 4) < 0 ||
                    copy_to_user(c.uurb + sizeof(struct usbdevfs_urb) + 12 * k + 8, &ps, 4) < 0))
        r = -EFAULT;
      errs += ps != 0;
      off += c.iso->len[k];
    }
    int32 ec = errs;
    if(r == 0 && copy_to_user(c.uurb + 40, &ec, 4) < 0)
      r = -EFAULT;
    kmfree(c.iso);
  } else if(c.kbuf && (c.ep & USB_DIR_IN) && c.actual > 0 &&
     copy_to_user(c.ubuf, c.kbuf, c.actual) < 0)
    r = -EFAULT;
  if(c.kbuf)
    dma_free(c.kbuf, c.kcap);
  if(r == 0 && (copy_to_user(c.uurb + 4, &st, 4) < 0 ||
                copy_to_user(c.uurb + 28, &ac, 4) < 0 || put_user(c.uurb, argp) < 0))
    r = -EFAULT;
  return r;
}

// Stop one URB. Queued: it completes now, as cancelled. Running: the
// controller is told to stop the endpoint and the worker completes it. Already
// complete: -EINVAL, as on Linux.
static int
urb_discard(struct inode *ip, addr_t uurb)
{
  void *me = usbfs_owner();
  struct usb_dev *d = 0;
  int ep = 0;

  urb_init();
  acquire(&urb_lock);
  for(int i = 0; i < NURB; i++){
    struct urb *u = &urbs[i];
    if(u->uurb != uurb || u->owner != me || u->minor != ip->minor)
      continue;
    if(u->state == U_QUEUED){
      urb_complete_locked(u, -ENOENT, 0);
      release(&urb_lock);
      poll_kick();
      return 0;
    }
    if(u->state == U_RUNNING && u->ep >= 0){
      u->cancel = 1;
      if(u->started){ d = u->dev; ep = u->ep; }
      release(&urb_lock);
      if(d)
        d->ops->cancel(d, ep);
      return 0;
    }
  }
  release(&urb_lock);
  return -EINVAL;
}

// poll(): POLLOUT while a finished URB waits to be reaped, and POLLERR |
// POLLHUP once the device has gone -- which is how libusb learns of an unplug
// on a device it has open, as on Linux.
int
usbdev_poll(int minor, int events)
{
  void *me = usbfs_owner();
  int r = 0, rev = 0;
  urb_init();
  acquire(&urb_lock);
  for(int i = 0; i < NURB && !r; i++)
    r = urbs[i].state == U_DONE && urbs[i].minor == minor && urbs[i].owner == me;
  release(&urb_lock);
  if(r && (events & POLLOUT))
    rev |= POLLOUT;
  if(!usbdev_present(USBDEV_BUS(minor), USBDEV_DEVNUM(minor)))
    rev |= POLLERR | POLLHUP;
  return rev;
}

// Wait one tick.
static void
usbfs_tick(void)
{
  acquire(&tickslock);
  uint t = ticks;
  while(ticks == t)
    sleep(&ticks, &tickslock);
  release(&tickslock);
}

// Stop everything this owner has in flight on the device behind `minor`, and
// wait for the workers to let go: for close and for unplug. `all` takes every
// owner's, for a device that is going.
static void
urbs_stop(int bus, int devnum, int minor, void *owner, int all, int status)
{
  for(;;){
    struct usb_dev *d[NURB];
    int ep[NURB], n = 0, running = 0;

    acquire(&urb_lock);
    for(int i = 0; i < NURB; i++){
      struct urb *u = &urbs[i];
      if(u->state == U_FREE || u->bus != bus || u->devnum != devnum)
        continue;
      if(!all && (u->minor != minor || u->owner != owner))
        continue;
      if(u->state == U_QUEUED){
        u->orphan = !all;
        if(u->iso)
          for(int k = 0; k < u->niso; k++)
            u->iso->status[k] = status;
        urb_complete_locked(u, status, 0);
      } else if(u->state == U_DONE){
        if(!all)
          urb_free_locked(u);
      } else if(u->ep >= 0){
        u->cancel = 1;
        u->orphan |= !all;
        // Only one already inside a transfer is waited for. One that a worker
        // has picked up but not yet started will see `cancel` (or find the
        // device gone) and complete by itself -- and it may be waiting for
        // usbfs_lock, which the caller may hold.
        if(u->started){
          running++;
          if(u->dev){ d[n] = u->dev; ep[n] = u->ep; n++; }
        }
      }
    }
    release(&urb_lock);
    if(running == 0)
      break;
    for(int k = 0; k < n; k++)
      d[k]->ops->cancel(d[k], ep[k]);
    usbfs_tick();
  }
  poll_kick();
}

// The file is closed: its URBs go, and so do its claims.
void
usbdev_close(struct inode *ip)
{
  int bus = USBDEV_BUS(ip->minor), devnum = USBDEV_DEVNUM(ip->minor);
  void *me = usbfs_owner();

  urb_init();
  urbs_stop(bus, devnum, ip->minor, me, 0, -ENOENT);
  usbfs_init();
  acquiresleep(&usbfs_lock);
  for(int i = 0; i < NCLAIM; i++)
    if(claims[i].dev && claims[i].owner == me)
      claims[i].owner = 0;
  releasesleep(&usbfs_lock);
}

// From usb_detach, once the device is out of the table: nothing new can start
// on it, so stop what has and forget its claims.
static void
usbfs_quiesce(struct usb_dev *dev)
{
  struct usb_info u;
  int bus = 1;

  usbfs_init();
  urb_init();
  // A worker mid-lookup finishes first. Unless this detach comes from inside
  // usbfs itself -- a hub's driver let go through usbfs takes the devices
  // behind it along -- in which case the lock is already this thread's.
  int mine = holdingsleep(&usbfs_lock);
  if(!mine)
    acquiresleep(&usbfs_lock);
  for(int k = 0; k < NBUSES; k++)
    if(buses[k] == dev->hc){ bus = k + 1; break; }
  for(int i = 0; i < NCLAIM; i++)
    if(claims[i].dev == dev)
      claims[i].dev = 0;
  if(!mine)
    releasesleep(&usbfs_lock);
  (void)u;
  urbs_stop(bus, DEVNUM(dev), 0, 0, 1, -ENODEV);
}

// --- the other ioctls ------------------------------------------------------------

static int
set_interface_locked(struct usb_dev *d, int ifno, int alt)
{
  struct usb_endpoint_desc e[32];
  struct usb_setup s;
  int r, cur, off;

  if((r = claim_locked(d, ifno)) < 0)
    return r;
  if((off = conf_iface(d, ifno, alt)) < 0)
    return -EINVAL;
  cur = cur_alt(d, ifno);

  if(cur != alt){
    int co = conf_iface(d, ifno, cur);
    int n = co < 0 ? 0 : iface_eps(d, co, e, 32);
    for(int k = 0; k < n; k++)
      if(d->ops->drop_ep)
        d->ops->drop_ep(d, e[k].bEndpointAddress);
  }

  s.bmRequestType = USB_TYPE_STANDARD | USB_RECIP_INTERFACE;
  s.bRequest      = USB_REQ_SET_INTERFACE;
  s.wValue        = (uint16)alt;
  s.wIndex        = (uint16)ifno;
  s.wLength       = 0;
  // A device with one setting may stall the request: it is already in it,
  // which is what Linux concludes too.
  if(d->ops->control(d, &s, 0, 0) < 0 && conf_iface(d, ifno, 1) >= 0)
    return -EPIPE;

  if(claim_eps(d, off) < 0)
    return -EIO;
  claims[claim_row(d, ifno, 1)].alt = alt;
  return 0;
}

static int
clear_halt_locked(struct usb_dev *d, int ep)
{
  struct usb_setup s;
  int ifno = ep_iface(d, ep), r;

  if(ifno < 0)
    return -ENOENT;
  if((r = claim_locked(d, ifno)) < 0)
    return r;
  s.bmRequestType = USB_TYPE_STANDARD | USB_RECIP_ENDPOINT;
  s.bRequest      = USB_REQ_CLEAR_FEATURE;
  s.wValue        = 0;              // ENDPOINT_HALT
  s.wIndex        = (uint16)ep;
  s.wLength       = 0;
  if(d->ops->control(d, &s, 0, 0) < 0)
    return -EPIPE;
  return d->ops->reset_ep(d, ep) < 0 ? -EIO : 0;
}

// The interface numbers of the active configuration (alternate setting 0
// each), up to `max`. How many.
static int
conf_ifnos(struct usb_dev *d, int *out, int max)
{
  int n = 0;
  for(int off = 0; off + 2 <= d->conflen; ){
    int len = d->conf[off];
    if(len < 2 || off + len > d->conflen)
      break;
    if(d->conf[off + 1] == USB_DT_INTERFACE && len >= 9 && d->conf[off + 3] == 0 && n < max)
      out[n++] = d->conf[off + 2];
    off += len;
  }
  return n;
}

// USBDEVFS_SETCONFIGURATION. Linux's rule: every interface of the configuration
// in force must be let go of first -- no kernel driver on it and no claim on
// it -- or the answer is EBUSY. Then its endpoints go, the device is told,
// the new configuration replaces the old, and its interfaces are offered to
// the kernel drivers, as Linux does. 0 is "unconfigured". Setting the one in
// force is accepted as it is. Under usbfs_lock.
static int
set_config_locked(struct usb_dev *d, int v)
{
  int ifn[32], n, noff = -1, ntot = 0;

  if(d->conflen >= 6 && v == d->conf[5])
    return 0;
  n = conf_ifnos(d, ifn, 32);
  for(int k = 0; k < n; k++){
    int row = claim_row(d, ifn[k], 0);
    if(if_driver(d, ifn[k]) || (row >= 0 && claims[row].owner))
      return -EBUSY;
  }
  if(v > 0){
    for(int off = 0; off + 9 <= d->allconflen; ){
      int t = d->allconf[off + 2] | d->allconf[off + 3] << 8;
      if(t < 9 || off + t > d->allconflen)
        break;
      if(d->allconf[off + 1] == USB_DT_CONFIG && d->allconf[off + 5] == v){
        noff = off; ntot = t;
        break;
      }
      off += t;
    }
    if(noff < 0 || ntot > USB_MAXCONF)
      return -EINVAL;
  }

  announce_ifaces(d, "remove");
  for(int k = 0; k < n; k++){
    struct usb_endpoint_desc e[32];
    int off = conf_iface(d, ifn[k], cur_alt(d, ifn[k]));
    int m = off < 0 ? 0 : iface_eps(d, off, e, 32);
    for(int j = 0; j < m; j++)
      if(d->ops->drop_ep)
        d->ops->drop_ep(d, e[j].bEndpointAddress);
  }
  if(set_configuration(d, v) < 0)
    return -EPIPE;

  // The interfaces are new ones: forget what was known about the old.
  for(int i = 0; i < NCLAIM; i++)
    if(claims[i].dev == d)
      claims[i].dev = 0;
  for(int i = 0; i < NIFDEV; i++)
    if(ifdevs[i].in_use && ifdevs[i].base == d)
      ifdevs[i].in_use = 0;
  d->driver = 0;
  d->drv = 0;
  if(v > 0){
    memmove(d->conf, d->allconf + noff, ntot);
    d->conflen = ntot;
    bind_interfaces(d);
  } else {
    d->conflen = 0;
  }
  return 0;
}

// USBDEVFS_RESET. Everything in flight on the device ends (-ENOENT); kernel
// drivers let go for the reset and are offered their interfaces again after
// it, as Linux's do around pre_reset/post_reset; the controller resets the
// port and restores the slot; and the configuration and every alternate
// setting usbfs set are put back. Claims survive. Under usbfs_lock.
static int
reset_locked(struct usb_dev *d, int bus, int devnum)
{
  int ifn[32], had[32], n, nh = 0, r;

  if(d->ops->reset_device == 0)
    return -EOPNOTSUPP;
  if(d->maxchild)
    return -EBUSY;                  // a hub: its devices would need finding again

  (void)bus; (void)devnum;         // URBs were stopped before the lock was taken
  n = conf_ifnos(d, ifn, 32);
  for(int k = 0; k < n; k++)
    if(if_driver(d, ifn[k]) && disconnect_locked(d, ifn[k]) == 0)
      had[nh++] = ifn[k];

  r = d->ops->reset_device(d);
  if(r == 0 && d->conflen >= 6 && set_configuration(d, d->conf[5]) < 0)
    r = -EPIPE;
  for(int i = 0; r == 0 && i < NCLAIM; i++){
    if(claims[i].dev != d || claims[i].alt == 0)
      continue;
    struct usb_setup s;
    s.bmRequestType = USB_TYPE_STANDARD | USB_RECIP_INTERFACE;
    s.bRequest      = USB_REQ_SET_INTERFACE;
    s.wValue        = (uint16)claims[i].alt;
    s.wIndex        = (uint16)claims[i].ifno;
    s.wLength       = 0;
    d->ops->control(d, &s, 0, 0);
  }

  for(int k = 0; k < nh; k++){
    struct usb_dev *rec = if_record(d, had[k]);
    if(rec == 0)
      continue;
    usb_bind_all(rec);
    if(rec->driver == 0 && rec != d)
      rec->in_use = 0;
  }
  if(r == 0)
    kinfo("usb: slot %d reset\n", d->slot);
  return r;
}

static int
safestreq(const char *a, const char *b)
{
  while(*a && *a == *b){ a++; b++; }
  return *a == *b;
}

int
usbdev_ioctl(struct inode *ip, uint64 request, addr_t argp)
{
  int bus = USBDEV_BUS(ip->minor), devnum = USBDEV_DEVNUM(ip->minor);
  uint32 req = (uint32)request;
  struct usb_info info;
  int have = 0;

  // What was submitted before an unplug can still be collected after it, so
  // a program learns what became of every transfer.
  if(req == USBDEVFS_REAPURB || req == USBDEVFS_REAPURBNDELAY)
    return urb_reap(ip, argp, req == USBDEVFS_REAPURB && usbdev_present(bus, devnum));
  if(req == USBDEVFS_DISCARDURB)
    return urb_discard(ip, argp);
  if(!usbdev_present(bus, devnum))
    return -ENODEV;
  for(int i = 0; devnum != 1 && usb_info_nth(i, &info) == 0; i++)
    if(info.bus == bus && info.devnum == devnum){ have = 1; break; }

  switch(req){
  case USBDEVFS_CONTROL: {
    struct usbdevfs_ctrltransfer ct;
    if(copy_from_user(&ct, argp, sizeof ct) < 0)
      return -EFAULT;
    return usbfs_xfer(ip, bus, devnum, &ct, (addr_t)ct.data);
  }
  case USBDEVFS_SUBMITURB:
    return urb_submit(ip, bus, devnum, argp);
  case USBDEVFS_REAPURB:
    return urb_reap(ip, argp, 1);
  case USBDEVFS_REAPURBNDELAY:
    return urb_reap(ip, argp, 0);
  case USBDEVFS_DISCARDURB:
    return urb_discard(ip, argp);
  case USBDEVFS_GET_CAPABILITIES: {
    uint32 caps = 0;
    return put_user(caps, argp) < 0 ? -EFAULT : 0;
  }
  case USBDEVFS_CONNECTINFO: {
    struct usbdevfs_connectinfo ci;
    memset(&ci, 0, sizeof ci);
    ci.devnum = (uint32)devnum;
    ci.slow = have && info.speed == USB_SPEED_LOW;
    return copy_to_user(argp, &ci, sizeof ci) < 0 ? -EFAULT : 0;
  }
  case USBDEVFS_GET_SPEED:
    return devnum == 1 ? 5 : have ? linux_speed(info.speed) : -ENODEV;
  }

  // Everything below acts on an interface or the device itself.
  if(devnum == 1)
    return req == USBDEVFS_SETCONFIGURATION ? 0 : req == USBDEVFS_RESET ? -EBUSY : -ENOTTY;

  uint32 v = 0;
  struct usbdevfs_setinterface si;
  struct usbdevfs_getdriver gd;
  struct usbdevfs_ioctl io;
  struct usbdevfs_disconnect_claim dc;

  switch(req){
  case USBDEVFS_CLAIMINTERFACE:
  case USBDEVFS_RELEASEINTERFACE:
  case USBDEVFS_CLEAR_HALT:
  case USBDEVFS_SETCONFIGURATION:
    if(copy_from_user(&v, argp, 4) < 0)
      return -EFAULT;
    break;
  case USBDEVFS_SETINTERFACE:
    if(copy_from_user(&si, argp, sizeof si) < 0)
      return -EFAULT;
    break;
  case USBDEVFS_GETDRIVER:
    if(copy_from_user(&gd, argp, 4) < 0)
      return -EFAULT;
    break;
  case USBDEVFS_IOCTL:
    if(copy_from_user(&io, argp, sizeof io) < 0)
      return -EFAULT;
    break;
  case USBDEVFS_DISCONNECT_CLAIM:
    if(copy_from_user(&dc, argp, sizeof dc) < 0)
      return -EFAULT;
    dc.driver[255] = 0;
    break;
  case USBDEVFS_RESET:
    break;
  default:
    return -ENOTTY;
  }
  if(req != USBDEVFS_GETDRIVER && !usbfs_may_write(ip))
    return -EPERM;

  int r;
  usbfs_init();
  // A reset ends everything in flight on the device. Done before taking
  // usbfs_lock: a worker that has just picked up an URB takes that lock to
  // find the device, and waiting for it to finish while holding the lock
  // would wait for ever.
  if(req == USBDEVFS_RESET){
    urb_init();
    urbs_stop(bus, devnum, 0, 0, 1, -ENOENT);
  }
  acquiresleep(&usbfs_lock);
  struct usb_dev *d = usbfs_find(bus, devnum);
  if(d == 0){
    releasesleep(&usbfs_lock);
    return -ENODEV;
  }
  switch(req){
  case USBDEVFS_CLAIMINTERFACE:   r = claim_locked(d, (int)v); break;
  case USBDEVFS_RELEASEINTERFACE: r = release_locked(d, (int)v); break;
  case USBDEVFS_CLEAR_HALT:       r = clear_halt_locked(d, (int)v); break;
  case USBDEVFS_SETINTERFACE:
    r = set_interface_locked(d, (int)si.interface, (int)si.altsetting);
    break;
  case USBDEVFS_SETCONFIGURATION:
    r = set_config_locked(d, (int)v);
    break;
  case USBDEVFS_RESET:
    r = reset_locked(d, bus, devnum);
    break;
  case USBDEVFS_GETDRIVER: {
    const char *n = if_driver(d, (int)gd.interface);
    if(n == 0){ r = -ENODATA; break; }
    memset(gd.driver, 0, sizeof gd.driver);
    safestrcpy(gd.driver, n, sizeof gd.driver);
    r = copy_to_user(argp, &gd, sizeof gd) < 0 ? -EFAULT : 0;
    break;
  }
  case USBDEVFS_IOCTL:
    if(io.ioctl_code == (int32)USBDEVFS_DISCONNECT)
      r = disconnect_locked(d, io.ifno);
    else if(io.ioctl_code == (int32)USBDEVFS_CONNECT)
      r = connect_locked(d, io.ifno);
    else
      r = -ENOTTY;
    break;
  case USBDEVFS_DISCONNECT_CLAIM: {
    const char *n = if_driver(d, (int)dc.interface);
    r = 0;
    if(n){
      int same = safestreq(n, dc.driver);
      if((dc.flags & DISCONNECT_CLAIM_IF_DRIVER) && !same)
        r = -EBUSY;
      else if((dc.flags & DISCONNECT_CLAIM_EXCEPT_DRIVER) && same)
        r = -EBUSY;
      else
        r = disconnect_locked(d, (int)dc.interface);
    }
    if(r == 0)
      r = claim_locked(d, (int)dc.interface);
    break;
  }
  default:
    r = -ENOTTY;
  }
  releasesleep(&usbfs_lock);
  return r;
}

// ---------------------------------------------------------------------------
// Hot-plug thread hooks
// ---------------------------------------------------------------------------

#define NUSBTICK 8
static void (*tick_fns[NUSBTICK])(int due);
static int ntick_fns;

int
usb_tick_register(void (*fn)(int due))
{
  for(int i = 0; i < ntick_fns; i++)
    if(tick_fns[i] == fn)
      return 0;
  if(ntick_fns == NUSBTICK)
    return -1;
  tick_fns[ntick_fns++] = fn;
  return 0;
}

int
usb_tick_count(void)
{
  return ntick_fns;
}

void
usb_ticks_run(int due)
{
  for(int i = 0; i < ntick_fns; i++)
    tick_fns[i](due);
}
