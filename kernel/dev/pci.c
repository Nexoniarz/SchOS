// PCI bus enumeration.
//
// Everything here is done through the two-port configuration mechanism at
// 0xCF8/0xCFC: write a (bus, slot, function, register) address to one port,
// read or write the value at the other. It is the oldest and least clever way
// to reach config space, and it is the one that works everywhere without
// first having to find an ACPI table to tell you where the memory-mapped
// version lives.
//
// The scan is recursive rather than a flat sweep of all 256 buses. A flat
// sweep does find everything on a PC, but it also probes 8192 slots that are
// not there, and it cannot tell you which bridge a device sits behind -- and
// that matters as soon as interrupt routing does.

#include "core/types.h"
#include "core/defs.h"
#include "core/hwinfo.h"
#include "core/param.h"
#include "arch/x86.h"
#include "core/spinlock.h"
#include "core/sleeplock.h"
#include "fs/fs.h"
#include "fs/file.h"
#include "dev/pci.h"
#include "core/sbuf.h"
#include "core/dbg.h"
#include "dev/device.h"
#include "arch/traps.h"
#include "core/irq.h"
#include "dev/acpi.h"
#include "arch/memlayout.h"
#include "arch/schboot.h"
#include "core/proc.h"
#include "core/kmem.h"

static struct pci_dev devs[NPCI];
static int ndevs;

static void scan_bus(uint8 bus);

// ---------------------------------------------------------------------------
// Configuration space access
// ---------------------------------------------------------------------------

static uint32
cfg_addr(uint8 bus, uint8 slot, uint8 func, uint8 off)
{
  return 0x80000000u
       | ((uint32)bus  << 16)
       | ((uint32)slot << 11)
       | ((uint32)func << 8)
       | (off & 0xFC);          // the low two bits are not part of the address
}

uint32
pci_read32(uint8 bus, uint8 slot, uint8 func, uint8 off)
{
  outl(PCI_CONFIG_ADDR, cfg_addr(bus, slot, func, off));
  return inl(PCI_CONFIG_DATA);
}

void
pci_write32(uint8 bus, uint8 slot, uint8 func, uint8 off, uint32 val)
{
  outl(PCI_CONFIG_ADDR, cfg_addr(bus, slot, func, off));
  outl(PCI_CONFIG_DATA, val);
}

// Narrower writes are narrower bus cycles: mechanism #1 decodes a byte or a
// word at 0xCFC + (off & 3). Not read-modify-write of the dword, which would
// write the status register's sticky bits back as ones and clear them.
void
pci_write16(uint8 bus, uint8 slot, uint8 func, uint8 off, uint16 val)
{
  outl(PCI_CONFIG_ADDR, cfg_addr(bus, slot, func, off));
  outw(PCI_CONFIG_DATA + (off & 2), val);
}

void
pci_write8(uint8 bus, uint8 slot, uint8 func, uint8 off, uint8 val)
{
  outl(PCI_CONFIG_ADDR, cfg_addr(bus, slot, func, off));
  outb(PCI_CONFIG_DATA + (off & 3), val);
}

// Config space is only addressable in dwords, so narrower reads are a shift
// and a mask of the containing dword rather than a narrower bus cycle.
uint16
pci_read16(uint8 bus, uint8 slot, uint8 func, uint8 off)
{
  return (uint16)(pci_read32(bus, slot, func, off) >> ((off & 2) * 8));
}

uint8
pci_read8(uint8 bus, uint8 slot, uint8 func, uint8 off)
{
  return (uint8)(pci_read32(bus, slot, func, off) >> ((off & 3) * 8));
}

void
pci_enable(struct pci_dev *d, uint16 bits)
{
  uint32 cmd = pci_read32(d->bus, d->slot, d->func, PCI_COMMAND);
  pci_write32(d->bus, d->slot, d->func, PCI_COMMAND, cmd | bits);
}

// The other direction, and PCI_CMD_BUS_MASTER is the reason it exists.
//
// Clearing that bit is the only way this kernel can stop a device it does not
// understand from touching memory. Everything else about halting a device is
// device-specific -- a different register on every chip -- but bus mastering is
// in the standard config header of every PCI device ever made, and clearing it
// means the next DMA cycle does not happen.
//
// That makes it the correct thing to do when a userspace driver dies: the
// kernel is about to take its DMA buffers back, and a device still scanning out
// of them would read whatever is put there next. See kernel/dev/pciuser.c.
void
pci_disable(struct pci_dev *d, uint16 bits)
{
  uint32 cmd = pci_read32(d->bus, d->slot, d->func, PCI_COMMAND);
  pci_write32(d->bus, d->slot, d->func, PCI_COMMAND, cmd & ~(uint32)bits);
}

// ---------------------------------------------------------------------------
// Capabilities
//
// Everything a device can do beyond the 64 bytes of standard config header --
// MSI, MSI-X, power management, and the whole of virtio's configuration -- is
// described by a singly linked list of capability structures living in the
// device's config space. A driver that needs any of it has to walk that list.
// ---------------------------------------------------------------------------

// Returns the config-space offset of the first capability with this ID, or 0.
uint8
pci_find_cap(struct pci_dev *d, uint8 id)
{
  uint8 off;
  int guard;

  if(!(pci_read16(d->bus, d->slot, d->func, PCI_STATUS) & PCI_STATUS_CAPLIST))
    return 0;

  off = pci_read8(d->bus, d->slot, d->func, PCI_CAP_PTR) & 0xFC;

  // The list is built by the device, so it can be circular if the device is
  // broken or if we misread it. 48 is more capabilities than the 192 usable
  // bytes can hold; past that we are certainly looping.
  for(guard = 0; off >= 0x40 && guard < 48; guard++){
    if(pci_read8(d->bus, d->slot, d->func, off) == id)
      return off;
    off = pci_read8(d->bus, d->slot, d->func, off + 1) & 0xFC;
  }
  return 0;
}

// Point a device's MSI at a CPU and a vector.
//
// MSI is not a wire: it is a memory write the device performs to a magic
// address that the local APIC decodes as an interrupt. That makes it strictly
// better than INTx for anything modern -- no sharing, no level/edge question,
// and no chance of the interrupt arriving before the DMA it announces, since
// both are posted writes travelling the same path in order.
//
// Returns 0 on success, -1 if the device has no MSI capability.
int
pci_msi_enable(struct pci_dev *d, int vector, int cpu)
{
  uint8 cap = pci_find_cap(d, PCI_CAP_MSI);
  uint16 ctl;

  if(cap == 0)
    return -1;

  ctl = pci_read16(d->bus, d->slot, d->func, cap + 2);

  // 0xFEE00000 | (apic id << 12) is the LAPIC's message address; the data
  // word is the vector, with delivery mode 000 (fixed) and edge trigger.
  pci_write32(d->bus, d->slot, d->func, cap + 4,
              0xFEE00000u | ((uint32)cpu << 12));

  if(ctl & (1 << 7)){          // 64-bit address capable: data moved to +12
    pci_write32(d->bus, d->slot, d->func, cap + 8, 0);
    pci_write32(d->bus, d->slot, d->func, cap + 12, (uint32)vector);
  } else {
    pci_write32(d->bus, d->slot, d->func, cap + 8, (uint32)vector);
  }

  // Enable, and request exactly one vector (multiple-message-enable = 0).
  // Message control shares its dword with the capability ID and next pointer,
  // and config space is only writable a dword at a time, so read-modify-write
  // the whole thing rather than clobbering the list this capability is on.
  {
    uint32 dw = pci_read32(d->bus, d->slot, d->func, cap);
    ctl = (ctl & ~0x0070) | 1;
    dw = (dw & 0x0000FFFF) | ((uint32)ctl << 16);
    pci_write32(d->bus, d->slot, d->func, cap, dw);
  }

  // INTx must be masked or the device will signal both.
  pci_write32(d->bus, d->slot, d->func, PCI_COMMAND,
              pci_read32(d->bus, d->slot, d->func, PCI_COMMAND) | (1 << 10));
  return 0;
}

// The same for MSI-X, entry 0 only.
//
// MSI-X keeps its address/data pairs in a table inside one of the device's
// own BARs rather than in config space, which is the whole difference. Some
// controllers -- several AMD xHCIs among them -- offer MSI-X and no MSI, and
// without this they had only INTx, which on real hardware is the line that
// does not arrive.
static int
pci_msix_enable(struct pci_dev *d, int vector, int apicid)
{
  uint8 cap = pci_find_cap(d, PCI_CAP_MSIX);
  if(cap == 0)
    return -1;

  uint32 tbl = pci_read32(d->bus, d->slot, d->func, cap + 4);
  int bir = tbl & 7;
  uint64 off = tbl & ~7u;
  if(bir > 5 || d->bar[bir].base == 0 || d->bar[bir].is_io)
    return -1;

  volatile uint32 *t = ioremap(d->bar[bir].base + off, 16);
  if(t == 0)
    return -1;

  // Enable with the whole function masked, program entry 0, unmask it, then
  // drop the function mask: at no point is an entry live with half an
  // address in it. The other entries come out of reset masked and stay so.
  uint32 dw = pci_read32(d->bus, d->slot, d->func, cap);
  pci_write32(d->bus, d->slot, d->func, cap, dw | (3u << 30));   // enable + fmask
  t[0] = 0xFEE00000u | ((uint32)apicid << 12);
  t[1] = 0;
  t[2] = (uint32)vector;
  t[3] = 0;                                                      // unmask
  dw = pci_read32(d->bus, d->slot, d->func, cap);
  pci_write32(d->bus, d->slot, d->func, cap, (dw | (1u << 31)) & ~(1u << 30));

  pci_write32(d->bus, d->slot, d->func, PCI_COMMAND,
              pci_read32(d->bus, d->slot, d->func, PCI_COMMAND) | (1 << 10));
  return 0;
}

// Turn off whichever of MSI or MSI-X is on. A later INTx attachment enables
// the pin only once its handler is installed.
static void
pci_msi_off(struct pci_dev *d)
{
  uint8 cap;
  uint32 dw;

  if((cap = pci_find_cap(d, PCI_CAP_MSI)) != 0){
    dw = pci_read32(d->bus, d->slot, d->func, cap);
    pci_write32(d->bus, d->slot, d->func, cap, dw & ~(1u << 16));
  }
  if((cap = pci_find_cap(d, PCI_CAP_MSIX)) != 0){
    dw = pci_read32(d->bus, d->slot, d->func, cap);
    pci_write32(d->bus, d->slot, d->func, cap, dw & ~(1u << 31));
  }
}

int
pci_irq_attach(struct pci_dev *d, irq_handler_t fn, void *arg,
               const char *name, int flags)
{
  // The processor the interrupt goes to, by APIC ID: the boot processor's,
  // which is the one IOAPIC lines are routed to as well.
  int dest = cpus[0].apicid;
  int irq = irq_alloc_msi();

  if(irq >= 0){
    // Handler first, then the device. An MSI is an edge: one that arrives
    // before anything is listening is gone, and an xHCI whose first event
    // interrupt is lost will not raise another until it is acknowledged.
    if(irq_register(irq, fn, arg, name, 0) == 0){
      int kind = PCI_IRQ_NONE;
      if(pci_msi_enable(d, T_IRQ0 + irq, dest) == 0)
        kind = PCI_IRQ_MSI;
      else if((flags & PCI_IRQF_MSIX) &&
              pci_msix_enable(d, T_IRQ0 + irq, dest) == 0)
        kind = PCI_IRQ_MSIX;
      if(kind != PCI_IRQ_NONE){
        d->irq_kind = kind;
        d->irq_line = irq;
        return irq;
      }
      irq_unregister(irq, fn, arg);
    }
    irq_free_msi(irq);
  }

  if((flags & PCI_IRQF_NO_INTX) || d->irq == 0xFF || d->irq >= NIRQ_IOAPIC)
    return -1;
  if(irq_register(d->irq, fn, arg, name, d->irq_mode) < 0)
    return -1;
  d->irq_kind = PCI_IRQ_INTX;
  d->irq_line = d->irq;
  pci_disable(d, PCI_CMD_INTX_DISABLE);
  return d->irq;
}

void
pci_irq_detach(struct pci_dev *d, irq_handler_t fn, void *arg)
{
  switch(d->irq_kind){
  case PCI_IRQ_MSI:
  case PCI_IRQ_MSIX:
    // The device first, so nothing is written to a vector being taken away.
    pci_msi_off(d);
    irq_unregister(d->irq_line, fn, arg);
    irq_free_msi(d->irq_line);
    break;
  case PCI_IRQ_INTX:
    irq_unregister(d->irq_line, fn, arg);
    break;
  }
  d->irq_kind = PCI_IRQ_NONE;
}

const char *
pci_irq_kind(const struct pci_dev *d)
{
  switch(d->irq_kind){
  case PCI_IRQ_MSI:  return "msi";
  case PCI_IRQ_MSIX: return "msi-x";
  case PCI_IRQ_INTX: return "intx";
  default:           return "none";
  }
}

// ---------------------------------------------------------------------------
// Base address registers
// ---------------------------------------------------------------------------

// A BAR does not report its own size. You find it by writing all ones and
// reading back: the device leaves the bits it does not decode as zero, so the
// size is one more than the inverse of what comes back. The original value
// has to be put back afterwards -- this is a live device whose decoder is
// briefly pointed at the top of the address space while we look.
static void
read_bars(struct pci_dev *d)
{
  for (int i = 0; i < 6; i++) {
    uint8  off = PCI_BAR0 + i * 4;
    uint32 lo  = pci_read32(d->bus, d->slot, d->func, off);

    if (lo == 0)
      continue;

    pci_write32(d->bus, d->slot, d->func, off, 0xFFFFFFFF);
    uint32 mask = pci_read32(d->bus, d->slot, d->func, off);
    pci_write32(d->bus, d->slot, d->func, off, lo);

    if (mask == 0)
      continue;

    if (lo & 1) {                       // I/O space
      d->bar[i].is_io = 1;
      d->bar[i].base  = lo & ~0x3u;
      d->bar[i].size  = (~(mask & ~0x3u) + 1) & 0xFFFF;
      continue;
    }

    d->bar[i].prefetch = (lo >> 3) & 1;

    if (((lo >> 1) & 3) == 2) {         // 64-bit BAR: eats the next slot
      uint32 hi = pci_read32(d->bus, d->slot, d->func, off + 4);
      pci_write32(d->bus, d->slot, d->func, off + 4, 0xFFFFFFFF);
      uint32 hmask = pci_read32(d->bus, d->slot, d->func, off + 4);
      pci_write32(d->bus, d->slot, d->func, off + 4, hi);

      d->bar[i].is_64 = 1;
      d->bar[i].base  = ((uint64)hi << 32) | (lo & ~0xFu);
      d->bar[i].size  = ~(((uint64)hmask << 32) | (mask & ~0xFu)) + 1;
      i++;                              // the upper half is not its own BAR
      continue;
    }

    d->bar[i].base = lo & ~0xFu;
    d->bar[i].size = (~(mask & ~0xFu) + 1) & 0xFFFFFFFF;
  }
}

// ---------------------------------------------------------------------------
// Enumeration
// ---------------------------------------------------------------------------

static void
add_func(uint8 bus, uint8 slot, uint8 func)
{
  uint16 vendor = pci_read16(bus, slot, func, PCI_VENDOR_ID);

  if (vendor == 0xFFFF)                 // nothing plugged in
    return;

  if (ndevs >= NPCI) {
    cprintf("pci: more than %d devices, ignoring the rest\n", NPCI);
    return;
  }

  struct pci_dev *d = &devs[ndevs++];
  d->bus  = bus;
  d->slot = slot;
  d->func = func;

  d->vendor      = vendor;
  d->device      = pci_read16(bus, slot, func, PCI_DEVICE_ID);
  d->revision    = pci_read8(bus, slot, func, PCI_REVISION);
  d->prog_if     = pci_read8(bus, slot, func, PCI_PROG_IF);
  d->subclass    = pci_read8(bus, slot, func, PCI_SUBCLASS);
  d->class       = pci_read8(bus, slot, func, PCI_CLASS);
  d->header_type = pci_read8(bus, slot, func, PCI_HEADER_TYPE);
  d->irq         = pci_read8(bus, slot, func, PCI_INTERRUPT_LINE);
  d->irq_mode    = IRQ_LEVEL_LOW;

  // Only header type 0 has six BARs. A bridge (type 1) has two and a very
  // different layout, and reading it as though it had six would hand out
  // window registers as if they were device apertures.
  if ((d->header_type & 0x7F) == 0)
    read_bars(d);

  // Walk down through a PCI-to-PCI bridge to whatever is behind it.
  if ((d->header_type & 0x7F) == 1) {
    uint8 secondary = pci_read8(bus, slot, func, PCI_SECONDARY_BUS);
    if (secondary != 0 && secondary != bus)
      scan_bus(secondary);
  }
}

static void
scan_bus(uint8 bus)
{
  for (uint8 slot = 0; slot < 32; slot++) {
    if (pci_read16(bus, slot, 0, PCI_VENDOR_ID) == 0xFFFF)
      continue;

    add_func(bus, slot, 0);

    // Bit 7 of the header type says the device has more than one function.
    // Probing all eight unconditionally is harmless on real hardware but
    // produces phantom entries on some emulated devices, which answer every
    // function with a copy of function 0.
    if (pci_read8(bus, slot, 0, PCI_HEADER_TYPE) & 0x80)
      for (uint8 func = 1; func < 8; func++)
        add_func(bus, slot, func);
  }
}

// ---------------------------------------------------------------------------
// Lookup
// ---------------------------------------------------------------------------

int
pci_count(void)
{
  return ndevs;
}

struct pci_dev *
pci_get(int i)
{
  return (i >= 0 && i < ndevs) ? &devs[i] : 0;
}

// Prefer the device selected by UEFI, then the BAR that owns the framebuffer.
// With neither hint, use the first display controller.
static int boot_display = -1;

static int
find_boot_display(void)
{
  uint64 fb = vga_fb_phys();
  uint32 bdf = fb && boot_is_efi() ? *(uint32 *)P2V(SCHBOOT_FB_PCI) : 0;
  int first = -1, bar_match = -1;

  for (int i = 0; i < pci_count(); i++) {
    struct pci_dev *d = pci_get(i);
    if (d->class != 0x03)
      continue;
    if (bdf == (SCHBOOT_FB_PCI_VALID | ((uint32)d->bus << 8) |
                ((uint32)d->slot << 3) | d->func)) {
      kinfo("pci: UEFI display at %x:%x.%x\n", d->bus, d->slot, d->func);
      return i;
    }
    if (first < 0)
      first = i;
    for (int b = 0; fb && bar_match < 0 && b < 6; b++)
      if (!d->bar[b].is_io && d->bar[b].base && fb >= d->bar[b].base &&
          fb - d->bar[b].base < d->bar[b].size)
        bar_match = i;
  }
  return bar_match >= 0 ? bar_match : first;
}

int
pci_boot_display(void)
{
  return boot_display;
}

// ---------------------------------------------------------------------------
// Driver binding
// ---------------------------------------------------------------------------

static int
matches(const struct pci_match *m, struct pci_dev *d)
{
  if (m->vendor != PCI_ANY)
    return m->vendor == d->vendor &&
           (m->device == PCI_ANY || m->device == d->device);

  // A class match, for drivers that handle a kind of device rather than a
  // particular model.
  return m->class == d->class &&
         (m->subclass == 0xFF || m->subclass == d->subclass);
}

// Offer every unclaimed device to a driver. Called by pci_init() for each
// entry in the registry; see kernel/drivers/registry.c.
// Defined further down with the /proc/pci formatting it was written for.
static const char *class_name(uint8 class, uint8 subclass);

// Translate a PCI class code into the bus-agnostic one the device model uses.
//
// The two vocabularies are deliberately separate. PCI's class byte describes
// how the card presents itself on that bus; DEVCLASS describes what the rest of
// the kernel can *do* with it, and a USB disk has to land in the same bucket as
// a SATA one despite sharing no numbering with it at all.
enum dev_class
pci_class_of(const struct pci_dev *d)
{
  switch (d->class) {
  case PCI_CLASS_DISPLAY:    return DEVCLASS_DISPLAY;
  case PCI_CLASS_STORAGE:    return DEVCLASS_STORAGE;
  case PCI_CLASS_NETWORK:    return DEVCLASS_NET;
  case PCI_CLASS_SERIAL_BUS: return DEVCLASS_BUS;
  case PCI_CLASS_MULTIMEDIA: return DEVCLASS_AUDIO;
  default:                   return DEVCLASS_OTHER;
  }
}

// Human-readable description, the same text /proc/pci prints for the device.
void
pci_describe(const struct pci_dev *d, char *out, int cap)
{
  const char *s = class_name(d->class, d->subclass);
  int n = 0;
  while (s[n] && n < cap - 1) {
    out[n] = s[n];
    n++;
  }
  out[n] = '\0';
}

void
pci_bind(const struct pci_driver *drv)
{
  for (int i = 0; i < ndevs; i++) {
    struct pci_dev *d = &devs[i];
    if (d->driver)
      continue;
    for (const struct pci_match *m = drv->match; m->vendor || m->class; m++) {
      if (!matches(m, d))
        continue;
      if (drv->probe(d) == 0) {
        d->driver = drv->name;
        d->drv    = drv;
        // Publish it in the bus-agnostic device list. Done here rather than in
        // each driver's probe() so that a driver cannot forget to, and so the
        // list is populated in bind order -- which is the order a device
        // manager should show.
        struct device *dev = device_add(drv->devname ? drv->devname : drv->name,
                                        DEVBUS_PCI, pci_class_of(d), drv->name);
        if (dev) {
          dev->ops     = (void *)drv->ops;
          dev->vendor  = d->vendor;
          dev->product = d->device;
          dev->b = d->bus; dev->s = d->slot; dev->f = d->func;
          pci_describe(d, dev->desc, sizeof(dev->desc));
          // Now, and only now, can a multi-instance driver say which of its
          // own this device is: the object it would hang that on did not
          // exist until the line above.
          if (drv->attached)
            drv->attached(d, dev);
        }
      }
      break;
    }
  }
}

// ---------------------------------------------------------------------------

// Fixed-width lowercase hex, the way lspci prints addresses.
static int
put_hex(char *out, uint64 v, int digits)
{
  static const char d[] = "0123456789abcdef";
  for (int i = digits - 1; i >= 0; i--)
    *out++ = d[(v >> (i * 4)) & 0xF];
  return digits;
}

static int
put_str(char *out, const char *s)
{
  int n = 0;
  while (s[n]) { out[n] = s[n]; n++; }
  return n;
}

static const char *
class_name(uint8 class, uint8 subclass)
{
  switch (class) {
  case PCI_CLASS_STORAGE:
    return subclass == 0x01 ? "IDE controller"
         : subclass == 0x06 ? "SATA controller"
         : subclass == 0x08 ? "NVMe controller"
                            : "storage controller";
  case PCI_CLASS_NETWORK:    return "network controller";
  case PCI_CLASS_DISPLAY:    return "display controller";
  case PCI_CLASS_MULTIMEDIA: return "multimedia device";
  case PCI_CLASS_BRIDGE:
    return subclass == 0x00 ? "host bridge"
         : subclass == 0x01 ? "ISA bridge"
         : subclass == 0x04 ? "PCI bridge"
                            : "bridge";
  case PCI_CLASS_SERIAL_BUS:
    return subclass == 0x03 ? "USB controller" : "serial bus controller";
  }
  return "device";
}

// Fills a buffer for /proc/pci. Returns bytes written.
//
// There is no snprintf in the kernel, so this appends by hand in the same
// style as kernel/dev/procfs.c. The output is deliberately lspci-shaped --
// "bus:slot.func vendor:device description" -- because that is the format
// anyone reading it will already know how to scan.
int
pci_info(char *buf, int cap)
{
  int len = 0;

  for (int i = 0; i < ndevs; i++) {
    struct pci_dev *d = &devs[i];

    if (len > cap - 96)                 // room for one more line
      break;

    len += put_hex(buf + len, d->bus, 2);
    buf[len++] = ':';
    len += put_hex(buf + len, d->slot, 2);
    buf[len++] = '.';
    len += put_hex(buf + len, d->func, 1);
    buf[len++] = ' ';
    len += put_hex(buf + len, d->vendor, 4);
    buf[len++] = ':';
    len += put_hex(buf + len, d->device, 4);
    buf[len++] = ' ';
    len += put_str(buf + len, class_name(d->class, d->subclass));
    len += put_str(buf + len, "  [");
    len += put_str(buf + len, d->driver ? d->driver : "-");
    buf[len++] = ']';
    buf[len++] = '\n';
  }

  return len;
}

// The same lines /proc/pci carries, plus the command register, which is the
// bit that says whether a device can still reach memory. pciuser.c clears bus
// mastering when a userspace driver dies -- see "Taking it back" in
// docs/architecture/devices.md -- and "did that actually happen" is a question
// worth being able to ask without a userspace program.
static void
pci_dump(struct sbuf *out, const char *arg)
{
  (void)arg;
  sb_puts(out, "  bdf       vendor:device  class                    "
               "cmd   bm  io  mem  driver\n");

  for (int i = 0; i < ndevs; i++) {
    struct pci_dev *d = &devs[i];
    uint32 cmd = pci_read32(d->bus, d->slot, d->func, PCI_COMMAND) & 0xFFFF;

    sb_puts(out, "  ");
    sb_puthex(out, d->bus, 2);  sb_putc(out, ':');
    sb_puthex(out, d->slot, 2); sb_putc(out, '.');
    sb_puthex(out, d->func, 1);
    sb_puts(out, "   ");
    sb_puthex4(out, d->vendor); sb_putc(out, ':');
    sb_puthex4(out, d->device);
    sb_puts(out, "    ");
    sb_pad(out, class_name(d->class, d->subclass), 25);
    sb_puthex4(out, cmd);
    sb_puts(out, (cmd & PCI_CMD_BUS_MASTER) ? "  on " : "  -- ");
    sb_puts(out, (cmd & PCI_CMD_IO)         ? "  on " : "  -- ");
    sb_puts(out, (cmd & PCI_CMD_MEMORY)     ? "  on " : "  -- ");
    sb_puts(out, " ");
    {
      int pid = pciuser_owner_pid(i);
      if (pid) {
        sb_puts(out, "userspace pid ");
        sb_putu(out, pid);
      } else {
        sb_puts(out, d->driver ? d->driver : "-");
      }
    }
    sb_putc(out, '\n');
  }
}

// ASPM off on Realtek NICs, as Linux's r8169 does at probe through
// pci_disable_link_state(): "Disable ASPM L1 as that cause random device stop
// working problems as well as full system hangs". Here because the driver now
// runs in a process, and /dev/pci gives a process no config writes. Both ends
// of the link: the NIC's PCIe Link Control and the bridge above it, low two
// bits, L0s and L1.
static void
link_aspm_off(struct pci_dev *d)
{
  uint8 cap = pci_find_cap(d, 0x10);
  if (cap) {
    uint32 v = pci_read32(d->bus, d->slot, d->func, cap + 0x10);
    if (v & 3)
      pci_write32(d->bus, d->slot, d->func, cap + 0x10, v & ~3u);
  }
}

static void
realtek_aspm_off(void)
{
  for (int i = 0; i < ndevs; i++) {
    struct pci_dev *d = &devs[i];
    if (d->vendor != 0x10EC || (d->device != 0x8168 && d->device != 0x8161 &&
                                d->device != 0x8125 && d->device != 0x8136))
      continue;
    link_aspm_off(d);
    for (int j = 0; j < ndevs; j++)
      if ((devs[j].header_type & 0x7F) == 1 &&
          pci_read8(devs[j].bus, devs[j].slot, devs[j].func, PCI_SECONDARY_BUS) == d->bus)
        link_aspm_off(&devs[j]);
    kinfo("pci: %02x:%02x.%d Realtek NIC, ASPM off on its link\n",
          d->bus, d->slot, d->func);
  }
}

void
pci_init(void)
{
  ndevs = 0;
  dbg_register("pci", pci_dump, "the bus, with each device's command register");

  // If there is no host bridge at 0:0.0 there is no PCI, and every config
  // read will come back 0xFFFFFFFF. Saying so once beats 8192 silent probes.
  if (pci_read16(0, 0, 0, PCI_VENDOR_ID) == 0xFFFF) {
    cprintf("pci: no host bridge; bus not present\n");
    return;
  }

  scan_bus(0);
  boot_display = find_boot_display();
  kinfo("pci: %d device%s\n", ndevs, ndevs == 1 ? "" : "s");
  realtek_aspm_off();

  // Before any driver binds: the line each device's config space names is
  // the 8259's number, which is not the IOAPIC pin it is wired to. ACPI's
  // _PRT says which pin it really is; see kernel/acpi/aml.c.
  acpi_pci_route();

  pci_bind_all();
}

// ---------------------------------------------------------------------------
// Hibernation: the configuration space, kept and put back
// ---------------------------------------------------------------------------
//
// Coming back from hibernation, every device has been through a power cycle
// and the firmware's boot. BARs usually come back where they were -- the same
// firmware assigns them the same way, and resuming is refused when the
// firmware has changed (boot/uefi/main.c) -- but the command register, MSI and
// MSI-X, the PCIe control registers and the power state are whatever reset and
// the firmware left. Linux keeps and restores the same set.
//
// MSI-X's table lives in the device's own memory rather than config space, so
// entry 0 -- the only one this kernel programs -- is kept separately.

struct pci_saved {
  uint32 cfg[64];
  uint32 msix[4];
  int    have_msix;
};
static struct pci_saved *saved[NPCI];
static int have_saved;

void
pci_save_all(void)
{
  for(int i = 0; i < ndevs; i++){
    if(!saved[i] && !(saved[i] = kmalloc(sizeof(struct pci_saved))))
      return;
  }
  have_saved = 1;
  for(int i = 0; i < ndevs; i++){
    struct pci_dev *d = &devs[i];
    struct pci_saved *s = saved[i];
    for(int r = 0; r < 64; r++)
      s->cfg[r] = pci_read32(d->bus, d->slot, d->func, r * 4);
    s->have_msix = 0;
    uint8 cap = pci_find_cap(d, PCI_CAP_MSIX);
    if(cap && (s->cfg[cap / 4] >> 31) & 1){
      uint32 tbl = s->cfg[cap / 4 + 1];
      int bir = tbl & 7;
      if(bir <= 5 && d->bar[bir].base && !d->bar[bir].is_io){
        volatile uint32 *t = ioremap(d->bar[bir].base + (tbl & ~7u), 16);
        if(t){
          for(int k = 0; k < 4; k++)
            s->msix[k] = t[k];
          s->have_msix = 1;
        }
      }
    }
  }
}

static void
put(struct pci_dev *d, int off, uint32 v)
{
  pci_write32(d->bus, d->slot, d->func, off, v);
}

void
pci_restore_all(void)
{
  if(!have_saved)
    return;
  // Bridges come before what is behind them in devs[], because the scan
  // found them first; their bus numbers and windows go back before anything
  // below them is touched.
  for(int i = 0; i < ndevs; i++){
    struct pci_dev *d = &devs[i];
    struct pci_saved *s = saved[i];
    if(s->cfg[0] == 0xFFFFFFFF)
      continue;
    if(pci_read32(d->bus, d->slot, d->func, 0) != s->cfg[0]){
      cprintf("pci: %x:%x.%x is not the device it was; left alone\n",
              d->bus, d->slot, d->func);
      continue;
    }
    // Decoding off while the BARs change.
    put(d, PCI_COMMAND, s->cfg[1] & 0xFFFF & ~0x7u);

    // Power state first: a function in D3 ignores the rest. PMCSR's
    // state field to D0 and nothing else of it.
    uint8 pm = pci_find_cap(d, 0x01);
    if(pm){
      uint32 cur = pci_read32(d->bus, d->slot, d->func, pm + 4);
      if(cur & 3){
        put(d, pm + 4, cur & ~3u);
        microdelay(10000);                 // D3hot to D0: 10 ms, the spec says
      }
    }

    int type = (s->cfg[3] >> 16) & 0x7F;
    if(type == 0){
      for(int r = 4; r <= 9; r++)          // BARs
        put(d, r * 4, s->cfg[r]);
      put(d, 0x30, s->cfg[12]);            // expansion ROM
    } else if(type == 1){
      for(int r = 4; r <= 5; r++)          // bridge BARs
        put(d, r * 4, s->cfg[r]);
      for(int r = 6; r <= 12; r++)         // buses, windows, limits
        put(d, r * 4, s->cfg[r]);
      put(d, 0x3C, s->cfg[15]);            // interrupt line, bridge control
    }
    put(d, 0x0C, s->cfg[3] & 0xFFFF);      // cache line, latency
    if(type == 0)
      put(d, 0x3C, (s->cfg[15] & 0xFF) | (pci_read32(d->bus, d->slot, d->func, 0x3C) & ~0xFFu));

    uint8 ex = pci_find_cap(d, 0x10);     // PCI Express
    if(ex){
      put(d, ex + 8, s->cfg[(ex + 8) / 4] & 0xFFFF);        // device control
      put(d, ex + 16, s->cfg[(ex + 16) / 4] & 0xFFFF);      // link control
      put(d, ex + 40, s->cfg[(ex + 40) / 4] & 0xFFFF);      // device control 2
    }
    uint8 msi = pci_find_cap(d, PCI_CAP_MSI);
    if(msi){
      uint32 ctl = s->cfg[msi / 4];
      int is64 = (ctl >> 16) & 0x80;
      put(d, msi + 4, s->cfg[(msi + 4) / 4]);
      if(is64){
        put(d, msi + 8, s->cfg[(msi + 8) / 4]);
        put(d, msi + 12, s->cfg[(msi + 12) / 4]);
      } else {
        put(d, msi + 8, s->cfg[(msi + 8) / 4]);
      }
      put(d, msi, ctl);
    }
    uint8 mx = pci_find_cap(d, PCI_CAP_MSIX);
    if(mx){
      uint32 ctl = s->cfg[mx / 4];
      if(s->have_msix){
        put(d, mx, (ctl & 0xFFFF0000u) | (1u << 31) | (1u << 30)); // on, masked
        uint32 tbl = s->cfg[mx / 4 + 1];
        int bir = tbl & 7;
        put(d, PCI_COMMAND, (s->cfg[1] & 0xFFFF) | 0x2);           // memory, for the table
        volatile uint32 *t = ioremap(d->bar[bir].base + (tbl & ~7u), 16);
        if(t)
          for(int k = 0; k < 4; k++)
            t[k] = s->msix[k];
      }
      put(d, mx, ctl);
    }
    put(d, PCI_COMMAND, s->cfg[1] & 0xFFFF);
  }
}

// After pci_restore_all(): each driver puts its device back as it was. A
// device whose driver cannot is said, and is left as reset left it.
void
pci_resume_drivers(void)
{
  for(int i = 0; i < ndevs; i++){
    struct pci_dev *d = &devs[i];
    if(!d->drv)
      continue;
    if(!d->drv->resume){
      cprintf("pci: %s at %x:%x.%x does not support resume; it stays off\n",
              d->drv->name, d->bus, d->slot, d->func);
      continue;
    }
    if(d->drv->resume(d) < 0)
      cprintf("pci: %s at %x:%x.%x did not come back\n",
              d->drv->name, d->bus, d->slot, d->func);
  }
}
