// xHCI host controller driver.
//
// This is written from the xHCI 1.2 specification rather than ported from
// FreeBSD or NetBSD. That was a deliberate choice and worth recording,
// because "take the USB stack from BSD" is the obvious plan and it does not
// survive contact with the code: sys/dev/usb is welded to newbus, devclass,
// bus_dma, callouts, taskqueues and FreeBSD's locking primitives, none of
// which exist here. Porting it means porting FreeBSD's device framework and
// then discovering the USB stack underneath. The specification is public and
// the controller is not complicated; BSD is much more valuable as the
// reference you check yourself against than as the code you paste.
//
// (Licensing no longer decides it: the BSD stacks are BSD-2/3-clause and
// Linux's drivers are GPL-2.0-only, and both combine with GPL-2.0-or-later.
// The argument above is the whole reason. See docs/licensing.md.)
//
// Enumeration polls the event ring instead of using interrupts. That is not
// laziness: pci_bind_all() runs from kmain() with interrupts disabled and no
// scheduler, so a driver that waited for an interrupt during probe would wait
// forever. Interrupts are for later, when a device is delivering data.

#include "core/types.h"
#include "core/defs.h"
#include "core/irq.h"
#include "core/dma.h"
#include "core/param.h"
#include "arch/memlayout.h"
#include "arch/mmu.h"
#include "core/spinlock.h"
#include "core/sleeplock.h"
#include "fs/fs.h"
#include "fs/file.h"
#include "dev/pci.h"
#include "dev/usb.h"
#include "core/hwinfo.h"
#include "uapi/errno.h"
#include "xhci.h"

#define RING_TRBS   256                 // TRBs per ring, including the link: one
                                        // page, and room for an isochronous URB's
                                        // 128 packets
#define RING_BYTES  (RING_TRBS * 16)
#define MAX_SLOTS   16                  // device slots we are willing to use

// A producer ring: we write TRBs, the controller reads them. The last entry
// is a Link TRB pointing back at the start, which is how a fixed-size buffer
// becomes an endless queue.
struct ring {
  volatile struct trb *trb;
  addr_t phys;
  int    enq;                           // next index to write
  int    cycle;                         // cycle bit we are currently producing
};

// The event ring is the other direction: the controller writes, we read. It
// has no link TRB -- it wraps at the end of the segment and inverts the cycle
// bit, and the segment is described to the controller by a separate table.
struct event_ring {
  volatile struct trb *trb;
  addr_t phys;
  void  *erst;
  addr_t erst_phys;
  int    deq;
  int    cycle;
};

#define MAX_EPS     30                  // endpoints beyond EP0, per device: all of them

// One non-control endpoint. `buf` stays allocated for the life of the
// endpoint and is re-queued after every completion, because an interrupt
// endpoint is a standing request rather than a one-off: the device has
// nothing to say until it does, and there must already be a TRB waiting when
// that happens.
struct xhci_ep {
  struct ring ring;
  int    dci;
  int    addr;                          // bEndpointAddress
  int    type;                          // USB_EP_INTERRUPT or USB_EP_BULK
  void  *buf;
  int    len;
  int    open;

  // Completion state, used only by bulk transfers. An interrupt endpoint
  // never waits -- its whole point is that the report arrives when it
  // arrives -- but a bulk transfer is a caller sitting in a read() who has to
  // be put to sleep and woken when the data lands.
  volatile int done;
  int    cc;
  int    residue;

  // Whose endpoint this is: the usb_dev of the interface that opened it,
  // which for a composite device is not the slot's own. Completions are
  // delivered to its `complete`.
  struct usb_dev *owner;
  // Caller-driven, the way bulk always is, for an interrupt endpoint too:
  // usbfs hands every endpoint of an interface it claims to the program that
  // claimed it, which brings its own buffers and waits for each transfer.
  // Without it an interrupt endpoint re-arms itself into `buf` forever.
  int    sync;
  int    busy;                          // a transfer is on the ring (sync mode)
  int    reqlen;                        // ...and this is how long it was
  // A cancel that arrived before the transfer reached the ring: the next
  // xhci_xfer returns -ENOENT at once instead of waiting for ever.
  int    cancel_pending;
  // What it was opened with, to configure it again after a device reset.
  struct usb_endpoint_desc desc;
  uchar  comp[6];                       // SuperSpeed companion descriptor
  int    has_comp;
  // An isochronous transfer in flight: one TD per packet, matched to its
  // events by TRB address, since each packet has a result of its own. The
  // arrays belong to the waiting caller.
  int    iso_n, iso_left;
  uint64 *iso_first, *iso_last;         // TRB addresses of each packet's TD
  int    *iso_flen;                     // bytes in a TD's first TRB
  int    *iso_len, *iso_actual, *iso_status;
};

struct xhci {
  struct pci_dev *pci;
  volatile uchar *cap;                  // BAR0
  volatile uchar *op;                   // cap + CAPLENGTH
  volatile uchar *rt;                   // cap + RTSOFF
  volatile uint32 *db;                  // cap + DBOFF

  int maxslots, maxports, ctxsize;

  uint64 *dcbaa;
  addr_t  dcbaa_phys;

  struct ring cmd;
  struct event_ring ev;

  // Guards the bulk completion handshake between a sleeping caller and the
  // interrupt handler. Deliberately not held across the interrupt-endpoint
  // callback path, which reaches into the console.
  struct spinlock lock;

  // Set once probing is over. Until then there is no scheduler and no
  // process table -- sleep() would have nothing to switch to and wakeup()
  // would take a lock pinit() has not initialised yet -- so a bulk transfer
  // has to poll instead. See xhci_bulk().
  int can_sleep;

  // Set with can_sleep, once interrupts are on. From then the interrupt
  // handler is the event ring's only reader, and a command or a control
  // transfer issued later -- by the hot-plug thread -- cannot pop its own
  // completion. The handler files it here instead; see wait_flag().
  int running;
  volatile int cmd_done;
  struct trb cmd_ev;
  volatile int port_event;              // a Port Status Change arrived

  // Back from hibernation (xhci_resume): the controller was reset with the
  // machine, so every slot it knew is gone. `gone` stops free_slot() from
  // asking it to disable them; `need_resume` has the hot-plug thread bring it
  // up again and enumerate what is plugged in now.
  int gone;
  volatile int need_resume;

  // What is on each root port, and ports whose device would not enumerate
  // (left alone until it is unplugged, rather than retried every scan).
  uchar root_slot[256];
  uchar port_failed[256];

  // Per-slot state. Slot 0 is not a device slot; index by slot ID directly.
  struct {
    void  *devctx;
    addr_t devctx_phys;
    struct ring ep0;
    struct xhci_ep ep[MAX_EPS];
    int    nep;
    int    max_dci;                     // highest DCI configured so far
    int    port;
    int    speed;
    struct usb_dev dev;
    int    used;
    int    parent;                      // the hub's slot, 0 on a root port
    int    pport;                       // the port on that hub, or root port
    volatile int ep0_done;              // see `running`
    struct trb ep0_ev;
  } slot[MAX_SLOTS + 1];

  int ndevices;
};

static void xhci_attach(struct usb_dev *hub, int hub_port, int speed);
static void xhci_detach(struct usb_dev *hub, int hub_port);
static void free_slot(struct xhci *x, int slot);

static struct xhci xhcis[2];
static int nxhci;

static void transfer_done(struct xhci *x, struct trb *ev);
static struct xhci_ep *find_ep(struct xhci *x, int slot, int dci);

// ---------------------------------------------------------------------------
// Register access
//
// BAR0 is device memory, so every access has to actually happen -- hence
// volatile. It reaches the CPU uncached because the kernel's page tables mark
// the whole 3-4 GB range PCD|PWT (kvmalloc in vm.c), which is where a PC's
// PCI apertures live. A BAR above 4 GB would need a mapping of its own; we
// check for that rather than silently reading nonsense.
// ---------------------------------------------------------------------------

static inline uint32 rd32(volatile uchar *p, int off)
{ return *(volatile uint32*)(p + off); }

static inline void wr32(volatile uchar *p, int off, uint32 v)
{ *(volatile uint32*)(p + off) = v; }

static inline uint64 rd64(volatile uchar *p, int off)
{ return *(volatile uint64*)(p + off); }

static inline void wr64(volatile uchar *p, int off, uint64 v)
{ *(volatile uint64*)(p + off) = v; }

// ---------------------------------------------------------------------------
// Rings
// ---------------------------------------------------------------------------

static int
ring_init(struct ring *r)
{
  volatile struct trb *link;

  r->trb = dma_alloc(RING_BYTES, 4096);
  if(r->trb == 0)
    return -1;
  r->phys  = dma_phys((void*)r->trb);
  r->enq   = 0;
  r->cycle = 1;

  // The link TRB's Toggle Cycle bit is what makes the ring work: when the
  // controller follows it back to the start it flips the cycle bit it expects,
  // so entries we have not written yet still look stale to it.
  link = &r->trb[RING_TRBS - 1];
  link->param   = r->phys;
  link->status  = 0;
  link->control = TRB_TYPE(TRB_LINK) | TRB_TC;
  return 0;
}

// Write one TRB and advance. The cycle bit is set *last*, because it is what
// tells the controller the entry is ready -- a controller reading the ring
// concurrently must never see a valid cycle bit over a half-written TRB.
static void
ring_push(struct ring *r, uint64 param, uint32 status, uint32 control)
{
  volatile struct trb *t = &r->trb[r->enq];

  t->param  = param;
  t->status = status;
  __sync_synchronize();
  t->control = (control & ~TRB_C) | (r->cycle ? TRB_C : 0);
  __sync_synchronize();

  r->enq++;
  if(r->enq == RING_TRBS - 1){
    // Hand the link TRB the current cycle too, then wrap and invert.
    volatile struct trb *link = &r->trb[RING_TRBS - 1];
    link->control = TRB_TYPE(TRB_LINK) | TRB_TC | (r->cycle ? TRB_C : 0);
    __sync_synchronize();
    r->enq = 0;
    r->cycle ^= 1;
  }
}

static int
event_ring_init(struct xhci *x)
{
  uint64 *erst;

  x->ev.trb = dma_alloc(RING_BYTES, 4096);
  if(x->ev.trb == 0)
    return -1;
  x->ev.phys  = dma_phys((void*)x->ev.trb);
  x->ev.deq   = 0;
  x->ev.cycle = 1;

  // The Event Ring Segment Table: one 16-byte entry per segment. One segment
  // is plenty here.
  erst = dma_alloc(64, 64);
  if(erst == 0)
    return -1;
  erst[0] = x->ev.phys;
  erst[1] = RING_TRBS;                  // size in TRBs, high half reserved
  x->ev.erst      = erst;
  x->ev.erst_phys = dma_phys(erst);
  return 0;
}

// Pull the next event, if the controller has produced one. Returns 1 and
// copies it out, or 0 if the ring is empty.
//
// "Empty" is decided by the cycle bit, not by a pointer comparison: the
// controller does not tell us where it stopped writing, it just leaves the
// cycle bit of every entry it has produced matching the value we expect.
static int
event_pop(struct xhci *x, struct trb *out)
{
  volatile struct trb *e = &x->ev.trb[x->ev.deq];
  uint32 ctrl = e->control;

  if(((ctrl & TRB_C) ? 1 : 0) != x->ev.cycle)
    return 0;

  __sync_synchronize();
  out->param   = e->param;
  out->status  = e->status;
  out->control = ctrl;

  x->ev.deq++;
  if(x->ev.deq == RING_TRBS){
    x->ev.deq = 0;
    x->ev.cycle ^= 1;
  }

  // Tell the controller how far we have read, and clear Event Handler Busy.
  wr64(x->rt, XHCI_IR0 + IR_ERDP,
       (x->ev.phys + x->ev.deq * 16) | ERDP_EHB);
  return 1;
}

// Wait for an event of a given type. Returns 0 on success.
static int
event_wait(struct xhci *x, int type, struct trb *out, int ms)
{
  int i;

  for(i = 0; i < ms * 1000; i++){
    for(;;){
      // Under the lock: with no interrupt, a bulk transfer spinning in some
      // process drains this ring too.
      acquire(&x->lock);
      int got = event_pop(x, out);
      release(&x->lock);
      if(!got)
        break;
      int t = TRB_GET_TYPE(out->control);
      if(t == type)
        return 0;
      // Port status changes arrive unbidden throughout enumeration. They are
      // not errors and must not be mistaken for the event being waited on.
      //
      // A transfer on some other endpoint is not either: with no interrupt
      // the hot-plug thread is the only reader of this ring, and a keyboard
      // report it threw away here would be a lost keypress.
      //
      // One on endpoint 0 is a straggler from a control transfer that has
      // already been given up on -- an error ends a transfer at the TRB that
      // failed, and its completion can trail the wait that returned for it.
      if(t == TRB_XFER_EVENT && TRB_GET_EPID(out->control) != DCI_EP0){
        acquire(&x->lock);
        transfer_done(x, out);
        release(&x->lock);
      } else if(t == TRB_XFER_EVENT)
        kinfo("xhci: late completion on slot %d endpoint 0, code %d\n",
              TRB_GET_SLOT(out->control), TRB_CC(out->status));
      else if(t != TRB_PORT_STATUS)
        cprintf("xhci: unexpected event type %d while waiting for %d\n",
                t, type);
    }
    microdelay(1);
  }
  return -1;
}

// Wait for the interrupt handler to file a completion. Caller holds x->lock.
//
// Sleeps a tick at a time rather than on a channel of its own, which is what
// gives it a timeout -- a controller that has stopped answering costs this
// thread a second, not the rest of its life. The handler wakes the tick
// sleepers when it files something, so the usual wait is microseconds.
static int
wait_flag(struct xhci *x, volatile int *flag, int ms)
{
  uint start = ticks;
  while(!*flag){
    if(ticks - start > (uint)(ms / MSEC_PER_TICK) + 2)
      return -1;
    sleep(&ticks, &x->lock);
  }
  return 0;
}

// Submit a command and wait for its completion event. Returns the completion
// code, or -1 on timeout.
static int
command(struct xhci *x, uint64 param, uint32 status, uint32 control,
        struct trb *result)
{
  struct trb ev;

  if(x->running){
    acquire(&x->lock);
    x->cmd_done = 0;
    ring_push(&x->cmd, param, status, control);
    x->db[0] = 0;
    __sync_synchronize();
    int rc = wait_flag(x, &x->cmd_done, 1000);
    ev = x->cmd_ev;
    release(&x->lock);
    if(rc < 0){
      cprintf("xhci: command %d timed out\n", TRB_GET_TYPE(control));
      return -1;
    }
    if(result)
      *result = ev;
    return TRB_CC(ev.status);
  }

  ring_push(&x->cmd, param, status, control);
  x->db[0] = 0;                         // doorbell 0 = command ring
  __sync_synchronize();

  if(event_wait(x, TRB_CMD_COMPLETE, &ev, 1000) < 0)
    return -1;
  if(result)
    *result = ev;
  return TRB_CC(ev.status);
}

// ---------------------------------------------------------------------------
// Device and input contexts
//
// A context is the controller's own record of a device or an endpoint, living
// in memory it reads directly. Their size is 32 or 64 bytes depending on the
// HCCPARAMS1.CSZ bit -- an easy thing to hardcode and a miserable thing to
// debug, because a 32-byte assumption on a 64-byte controller puts every
// field at half the right offset and the controller simply rejects commands
// with no explanation.
// ---------------------------------------------------------------------------

static inline uint32 *
ctx_at(struct xhci *x, void *base, int index)
{
  return (uint32*)((uchar*)base + index * x->ctxsize);
}

// Default max packet size for endpoint 0, by speed. Full-speed devices are
// the awkward case: theirs may be 8, 16, 32 or 64 and the only way to find
// out is to ask the device -- which requires a working control endpoint. The
// standard answer is to start at 8, read the first 8 bytes of the device
// descriptor, and correct it.
static int
default_mps0(int speed)
{
  switch(speed){
  case XSPEED_LOW:   return 8;
  case XSPEED_FULL:  return 8;
  case XSPEED_HIGH:  return 64;
  case XSPEED_SUPER: return 512;
  default:           return 8;
  }
}

static const char *
speed_name(int speed)
{
  switch(speed){
  case XSPEED_LOW:   return "low (1.5 Mb/s)";
  case XSPEED_FULL:  return "full (12 Mb/s)";
  case XSPEED_HIGH:  return "high (480 Mb/s)";
  case XSPEED_SUPER: return "super (5 Gb/s)";
  default:           return "unknown";
  }
}

// ---------------------------------------------------------------------------
// Control transfers
// ---------------------------------------------------------------------------

// Put endpoint 0 back in service after a transfer that did not finish.
//
// A STALL or a babble halts the endpoint, and a halted endpoint refuses every
// transfer after it -- so one request a device did not like (plenty stall a
// string descriptor or SET_IDLE they do not implement) used to cost the whole
// device: everything that followed timed out. A timeout leaves it running
// with TRBs still queued, which is no better. Either way it is stopped or
// reset, and its dequeue pointer moved past whatever was left on the ring.
static void
ep0_recover(struct xhci *x, int slot, int halted)
{
  struct ring *r = &x->slot[slot].ep0;

  command(x, 0, 0, TRB_TYPE(halted ? TRB_RESET_EP : TRB_STOP_EP) |
                   ((uint32)DCI_EP0 << 16) | TRB_SLOT(slot), 0);
  command(x, (r->phys + (uint64)r->enq * 16) | (r->cycle ? 1 : 0), 0,
          TRB_TYPE(TRB_SET_TR_DEQ) | ((uint32)DCI_EP0 << 16) | TRB_SLOT(slot),
          0);
}

// A control transfer is three stages on the endpoint ring: Setup, an optional
// Data stage, and Status. Only the last carries IOC, so one transfer produces
// one event.
static int
control_xfer(struct xhci *x, int slot, struct usb_setup *s, void *buf, int len)
{
  struct ring *r = &x->slot[slot].ep0;
  struct trb ev;
  addr_t bufphys = 0;
  int in = (s->bmRequestType & USB_DIR_IN) != 0;
  uint64 setup;

  if(len > 0){
    if(buf == 0)
      return -1;
    bufphys = dma_phys(buf);
  }

  // The setup packet travels inside the TRB itself (Immediate Data) rather
  // than by pointer -- it is exactly eight bytes, which is what the parameter
  // field holds.
  setup = *(uint64*)s;
  ring_push(r, setup, 8,
            TRB_TYPE(TRB_SETUP) | TRB_IDT |
            ((uint32)(len ? (in ? TRT_IN : TRT_OUT) : TRT_NONE) << 16));

  if(len > 0)
    ring_push(r, bufphys, len,
              TRB_TYPE(TRB_DATA) | (in ? DIR_IN : 0));

  // The status stage runs in the opposite direction to the data stage, which
  // is how the device acknowledges. With no data stage it is always IN.
  ring_push(r, 0, 0,
            TRB_TYPE(TRB_STATUS) | TRB_IOC |
            ((len == 0 || !in) ? DIR_IN : 0));

  if(x->running){
    // Pushed above without the lock: EP0 of one slot has one user at a time,
    // the hot-plug thread. The doorbell and the wait are under it, because the
    // handler writes ep0_done.
    acquire(&x->lock);
    x->slot[slot].ep0_done = 0;
    x->db[slot] = DCI_EP0;
    __sync_synchronize();
    int rc = wait_flag(x, &x->slot[slot].ep0_done, 1000);
    ev = x->slot[slot].ep0_ev;
    release(&x->lock);
    if(rc < 0){
      cprintf("xhci: control transfer timed out (slot %d, request 0x%x)\n",
              slot, s->bRequest);
      ep0_recover(x, slot, 0);
      return -1;
    }
  } else {
  x->db[slot] = DCI_EP0;
  __sync_synchronize();

  if(event_wait(x, TRB_XFER_EVENT, &ev, 1000) < 0){
    cprintf("xhci: control transfer timed out (slot %d, request 0x%x)\n",
            slot, s->bRequest);
    ep0_recover(x, slot, 0);
    return -1;
  }
  }

  // A short packet is not a failure: it is the device saying "that is all I
  // have", which is the normal reply to asking for more than it holds.
  int cc = TRB_CC(ev.status);
  if(cc != CC_SUCCESS && cc != CC_SHORT_PACKET){
    // A stall is a device declining a request, which is its right and
    // which callers already treat as "not supported". Only say so on a
    // verbose boot; anything else is worth a line.
    if(cc == CC_STALL)
      kinfo("xhci: slot %d stalled request 0x%x (type 0x%x, value 0x%x)\n",
            slot, s->bRequest, s->bmRequestType, s->wValue);
    else
      cprintf("xhci: control transfer failed, completion code %d "
              "(slot %d, request 0x%x, value 0x%x)\n",
              cc, slot, s->bRequest, s->wValue);
    ep0_recover(x, slot, 1);
    return -1;
  }
  return 0;
}

static int
get_descriptor(struct xhci *x, int slot, int type, int index, void *buf,
               int len)
{
  struct usb_setup s;

  s.bmRequestType = USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE;
  s.bRequest      = USB_REQ_GET_DESCRIPTOR;
  s.wValue        = (type << 8) | index;
  s.wIndex        = 0;
  s.wLength       = len;
  return control_xfer(x, slot, &s, buf, len);
}

// ---------------------------------------------------------------------------
// Enumeration
// ---------------------------------------------------------------------------

// Build the input context for Address Device and issue it. The input context
// is a request, not a record: the Input Control Context's add-flags say which
// of the following contexts the controller should actually take.
static int
address_device(struct xhci *x, int slot, struct usb_dev *dev)
{
  void *input;
  uint32 *ctrl, *sc, *ep0;
  int cc;

  // Input context = control context + slot context + endpoint contexts, so it
  // is one context larger than the device context it describes.
  input = dma_alloc(x->ctxsize * 3, 64);
  if(input == 0)
    return -1;

  ctrl = ctx_at(x, input, 0);
  sc   = ctx_at(x, input, 1);
  ep0  = ctx_at(x, input, 2);

  ctrl[0] = 0;                          // drop nothing
  ctrl[1] = 0x3;                        // add slot context and EP0

  // Route string plus speed, and one valid endpoint context. The route is
  // what lets the controller find a device several hubs deep: the root port
  // number says which tree, the route says which branch of it.
  sc[0] = (dev->route & 0xFFFFF) | ((uint32)dev->speed << 20) | (1u << 27);
  sc[1] = (uint32)dev->port << 16;

  // A full or low speed device behind a high-speed hub is reached through
  // that hub's transaction translator, and the controller has to be told
  // which one -- it schedules against the hub, not the device.
  if(dev->tt_slot)
    sc[2] = (uint32)dev->tt_slot | ((uint32)dev->tt_port << 8);
  else
    sc[2] = 0;
  sc[3] = 0;

  // Control endpoint, three retries before giving up, dequeue pointer at the
  // start of the ring with the cycle state we are producing.
  ep0[0] = 0;
  ep0[1] = (EPTYPE_CONTROL << 3) | (3 << 1) |
           ((uint32)default_mps0(dev->speed) << 16);
  *(uint64*)&ep0[2] = x->slot[slot].ep0.phys | 1;
  ep0[4] = 8;                           // average TRB length

  cc = command(x, dma_phys(input), 0,
               TRB_TYPE(TRB_ADDRESS_DEV) | TRB_SLOT(slot), 0);

  dma_free(input, x->ctxsize * 3);

  if(cc != CC_SUCCESS){
    cprintf("xhci: Address Device failed on port %d route %x, code %d\n",
            dev->port, dev->route, cc);
    return -1;
  }
  return 0;
}

// Mark a slot as a hub. Must happen before anything behind it is addressed.
static int
xhci_set_hub(struct usb_dev *dev, int nports, int mtt)
{
  struct xhci *x = dev->hc;
  void *input;
  uint32 *ctrl, *sc;
  int cc;

  input = dma_alloc(x->ctxsize * 3, 64);
  if(input == 0)
    return -1;

  ctrl = ctx_at(x, input, 0);
  sc   = ctx_at(x, input, 1);

  ctrl[0] = 0;
  ctrl[1] = 1;                          // slot context only

  sc[0] = (dev->route & 0xFFFFF) | ((uint32)dev->speed << 20) |
          ((uint32)x->slot[dev->slot].max_dci << 27) |
          (1u << 26) | (mtt ? (1u << 25) : 0);      // Hub, Multi-TT
  sc[1] = ((uint32)dev->port << 16) | ((uint32)nports << 24);
  sc[2] = dev->tt_slot ? ((uint32)dev->tt_slot | ((uint32)dev->tt_port << 8))
                       : 0;

  cc = command(x, dma_phys(input), 0,
               TRB_TYPE(TRB_EVAL_CTX) | TRB_SLOT(dev->slot), 0);
  dma_free(input, x->ctxsize * 3);

  if(cc != CC_SUCCESS){
    cprintf("xhci: could not mark slot %d as a hub, code %d\n",
            dev->slot, cc);
    return -1;
  }
  return 0;
}

// Correct EP0's max packet size once the device has told us what it really is.
static int
set_mps0(struct xhci *x, int slot, int mps)
{
  void *input;
  uint32 *ctrl, *ep0;
  int cc;

  input = dma_alloc(x->ctxsize * 3, 64);
  if(input == 0)
    return -1;

  ctrl = ctx_at(x, input, 0);
  ep0  = ctx_at(x, input, 2);
  ctrl[0] = 0;
  ctrl[1] = 0x2;                        // EP0 only
  ep0[1] = (EPTYPE_CONTROL << 3) | (3 << 1) | ((uint32)mps << 16);
  *(uint64*)&ep0[2] = x->slot[slot].ep0.phys | 1;
  ep0[4] = 8;

  cc = command(x, dma_phys(input), 0,
               TRB_TYPE(TRB_EVAL_CTX) | TRB_SLOT(slot), 0);
  dma_free(input, x->ctxsize * 3);
  return cc == CC_SUCCESS ? 0 : -1;
}

// ---------------------------------------------------------------------------
// Non-control endpoints
// ---------------------------------------------------------------------------

// Device Context Index. Endpoint 0 is DCI 1; after that each endpoint number
// has two, OUT then IN. This packing is why an endpoint context array has 31
// entries for 15 endpoints.
static int
endpoint_dci(int addr)
{
  return USB_EP_NUM(addr) * 2 + (USB_EP_IS_IN(addr) ? 1 : 0);
}

// xHCI wants the polling interval as a power-of-two number of 125 us
// microframes; the descriptor gives it in two different units depending on
// speed. High and super speed already report an exponent. Full and low speed
// report whole 1 ms frames, and a frame is eight microframes, hence the +3.
static int
endpoint_interval(int speed, const struct usb_endpoint_desc *ep)
{
  int i;

  if(speed == XSPEED_HIGH || speed == XSPEED_SUPER){
    i = ep->bInterval - 1;
  } else {
    int frames = ep->bInterval ? ep->bInterval : 1;
    for(i = 0; (1 << (i + 1)) <= frames; i++)
      ;
    i += 3;
  }
  if(i < 0) i = 0;
  if(i > 15) i = 15;
  return i;
}

// The service interval of a periodic endpoint, as the exponent xHCI wants
// (2^n 125 us microframes). Isochronous endpoints give an exponent at every
// speed -- 2^(bInterval-1) frames at full speed, microframes above it -- where
// full- and low-speed interrupt endpoints give plain milliseconds.
static int
periodic_interval(int speed, const struct usb_endpoint_desc *ep)
{
  if(USB_EP_XFERTYPE(ep->bmAttributes) != USB_EP_ISOC)
    return endpoint_interval(speed, ep);
  int i = (ep->bInterval ? ep->bInterval : 1) - 1;
  if(speed != XSPEED_HIGH && speed != XSPEED_SUPER)
    i += 3;
  return i > 15 ? 15 : i;
}

// Tell the controller about one endpoint: Configure Endpoint with its context
// built from the descriptor it was opened with. Used when it is opened, and
// again for every open endpoint after a device reset, which leaves only EP0.
static int
ep_configure(struct xhci *x, struct usb_dev *dev, struct xhci_ep *ep)
{
  const struct usb_endpoint_desc *epd = &ep->desc;
  int slot = dev->slot, dci = ep->dci, xfer = ep->type, in = USB_EP_IS_IN(ep->addr);
  int mps = epd->wMaxPacketSize & 0x7FF, burst = 0, mult = 0, type, cc;
  uint32 esit, *ctrl, *sc, *ec;
  void *input;

  // How much more than one packet per interval it may move. High speed says
  // so in bits 11-12 of wMaxPacketSize; SuperSpeed in the companion
  // descriptor that follows the endpoint descriptor.
  if(dev->speed == XSPEED_SUPER && ep->has_comp){
    burst = ep->comp[2];
    if(xfer == USB_EP_ISOC)
      mult = ep->comp[3] & 3;
    esit = (uint32)(ep->comp[4] | ep->comp[5] << 8);
  } else {
    if(dev->speed == XSPEED_HIGH && (xfer == USB_EP_ISOC || xfer == USB_EP_INTERRUPT))
      burst = (epd->wMaxPacketSize >> 11) & 3;
    esit = (uint32)(mps * (burst + 1));
  }

  input = dma_alloc(x->ctxsize * 33, 64);
  if(input == 0)
    return -1;
  ctrl = ctx_at(x, input, 0);
  sc   = ctx_at(x, input, 1);
  ec   = ctx_at(x, input, dci + 1);

  // The slot context has to be in the add list as well as the endpoint: its
  // Context Entries field says how far the device context extends, and the
  // controller will not look past it. Adding an endpoint without raising it
  // configures an endpoint the controller then refuses to see.
  ctrl[0] = 0;
  ctrl[1] = 1 | (1u << dci);

  // Context Entries must be the *highest* DCI in use, not the one being
  // added. Writing the new endpoint's own DCI works only while endpoints
  // happen to be opened in increasing order -- open a bulk IN (DCI 3) and
  // then something at DCI 2 and the field shrinks, silently invalidating the
  // endpoint that was already working. Mass storage got away with it because
  // its IN endpoint happens to come first.
  if(dci > x->slot[slot].max_dci)
    x->slot[slot].max_dci = dci;

  // Everything else in the slot context is copied from what the controller
  // holds now. Building it afresh, as this used to, wrote a route string of
  // zero, no transaction translator and no hub bit -- harmless on a root port
  // and wrong for anything behind a hub.
  {
    uint32 *cur = ctx_at(x, x->slot[slot].devctx, 0);
    sc[0] = cur[0]; sc[1] = cur[1]; sc[2] = cur[2]; sc[3] = 0;
  }
  sc[0] = (sc[0] & ~(0x1Fu << 27)) | ((uint32)x->slot[slot].max_dci << 27);

  if(xfer == USB_EP_INTERRUPT)
    type = in ? EPTYPE_INT_IN : EPTYPE_INT_OUT;
  else if(xfer == USB_EP_ISOC)
    type = in ? EPTYPE_ISOCH_IN : EPTYPE_ISOCH_OUT;
  else
    type = in ? EPTYPE_BULK_IN : EPTYPE_BULK_OUT;

  // Bulk has no service interval -- it is "whenever there is bus time left",
  // which is exactly why it is the right transfer type for a disk and the
  // wrong one for a keyboard. Isochronous gets no retries (CErr 0): a packet
  // late is a packet lost, and retrying it would only make the next one late.
  ec[0] = (xfer == USB_EP_BULK) ? 0
        : ((uint32)periodic_interval(dev->speed, epd) << 16) |
          ((uint32)mult << 8) | ((esit >> 16) << 24);
  ec[1] = ((uint32)type << 3) | ((xfer == USB_EP_ISOC ? 0u : 3u) << 1) |
          ((uint32)burst << 8) | ((uint32)mps << 16);
  *(uint64*)&ec[2] = ep->ring.phys | 1;

  // Max ESIT Payload is how much the endpoint may move per service interval,
  // which only means anything for a periodic endpoint. Bulk has no service
  // interval, so it must be left zero rather than filled in with the packet
  // size for symmetry.
  ec[4] = (uint32)mps;
  if(xfer != USB_EP_BULK)
    ec[4] |= (esit & 0xFFFF) << 16;

  cc = command(x, dma_phys(input), 0, TRB_TYPE(TRB_CONFIG_EP) | TRB_SLOT(slot), 0);
  dma_free(input, x->ctxsize * 33);
  if(cc != CC_SUCCESS){
    cprintf("xhci: Configure Endpoint failed for ep 0x%x, code %d\n",
            epd->bEndpointAddress, cc);
    return -1;
  }
  return 0;
}

// Open an endpoint. `comp` is its SuperSpeed companion descriptor (6 bytes),
// or 0 -- kernel drivers pass 0, and a SuperSpeed endpoint then runs without
// bursting, which is slower but correct.
static int
open_ep(struct usb_dev *dev, const struct usb_endpoint_desc *epd, const uchar *comp)
{
  struct xhci *x = dev->hc;
  int slot = dev->slot;
  struct xhci_ep *ep;
  int xfer = USB_EP_XFERTYPE(epd->bmAttributes);

  // Opened before -- by a driver that has since let go of the interface, or by
  // usbfs -- so the controller has it configured already. Hand it to the new
  // owner in the standing mode a kernel driver expects; see `sync`.
  {
    struct xhci_ep *old = find_ep(x, slot, endpoint_dci(epd->bEndpointAddress));
    if(old && old->open){
      acquire(&x->lock);
      old->owner = dev;
      old->sync  = 0;
      release(&x->lock);
      if(old->type == USB_EP_INTERRUPT && USB_EP_IS_IN(old->addr) && old->buf == 0 &&
         (old->buf = dma_alloc(old->len, 64)) == 0)
        return -1;
      return 0;
    }
  }
  if(x->slot[slot].nep >= MAX_EPS)
    return -1;
  if(xfer == USB_EP_CONTROL){
    cprintf("xhci: endpoint 0x%x is a control endpoint\n", epd->bEndpointAddress);
    return -1;
  }

  ep = &x->slot[slot].ep[x->slot[slot].nep];
  memset(ep, 0, sizeof *ep);
  if(ring_init(&ep->ring) < 0)
    return -1;
  ep->dci   = endpoint_dci(epd->bEndpointAddress);
  ep->addr  = epd->bEndpointAddress;
  ep->type  = xfer;
  ep->len   = epd->wMaxPacketSize & 0x7FF;
  ep->owner = dev;
  ep->desc  = *epd;
  if(comp){
    memmove(ep->comp, comp, 6);
    ep->has_comp = 1;
  }

  // An interrupt endpoint owns a standing buffer, because it is re-armed
  // immediately after every report and there is nobody to supply one. A bulk
  // or isochronous endpoint is driven by a caller who brings their own.
  if(xfer == USB_EP_INTERRUPT && USB_EP_IS_IN(epd->bEndpointAddress)){
    ep->buf = dma_alloc(ep->len, 64);
    if(ep->buf == 0)
      return -1;
  }
  if(ep_configure(x, dev, ep) < 0)
    return -1;

  ep->open = 1;
  x->slot[slot].nep++;
  return 0;
}

static int
xhci_open_ep(struct usb_dev *dev, const struct usb_endpoint_desc *epd)
{
  if(USB_EP_XFERTYPE(epd->bmAttributes) != USB_EP_INTERRUPT &&
     USB_EP_XFERTYPE(epd->bmAttributes) != USB_EP_BULK){
    cprintf("xhci: endpoint 0x%x is neither interrupt nor bulk\n",
            epd->bEndpointAddress);
    return -1;
  }
  return open_ep(dev, epd, 0);
}

static struct xhci_ep *
find_ep(struct xhci *x, int slot, int dci)
{
  int i;

  for(i = 0; i < x->slot[slot].nep; i++)
    if(x->slot[slot].ep[i].dci == dci)
      return &x->slot[slot].ep[i];
  return 0;
}

// Caller holds x->lock, or is still probing and single-threaded.
static int
queue_in_locked(struct usb_dev *dev, int ep_addr, void *buf, int len)
{
  struct xhci *x = dev->hc;
  struct xhci_ep *ep = find_ep(x, dev->slot, endpoint_dci(ep_addr));

  if(ep == 0 || !ep->open)
    return -1;
  if(buf == 0){
    buf = ep->buf;
    len = ep->len;
  }

  // ISP asks for an event even when the device sends less than a full packet,
  // which for an 8-byte HID report on an 8-byte endpoint is every time it has
  // nothing new to add.
  ring_push(&ep->ring, dma_phys(buf), len, TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
  x->db[dev->slot] = ep->dci;
  __sync_synchronize();
  return 0;
}

static int
xhci_queue_in(struct usb_dev *dev, int ep_addr, void *buf, int len)
{
  struct xhci *x = dev->hc;
  int rc;

  acquire(&x->lock);
  rc = queue_in_locked(dev, ep_addr, buf, len);
  release(&x->lock);
  return rc;
}

static int
xhci_control(struct usb_dev *dev, struct usb_setup *s, void *buf, int len)
{
  return control_xfer(dev->hc, dev->slot, s, buf, len);
}

// One bulk transfer, synchronously.
//
// Unlike everything else here this runs in process context, from somewhere
// under bread(), so it can and must sleep rather than spin -- a disk read
// that busy-waited would burn a CPU for the duration and, on a single-core
// machine, prevent the very interrupt it is waiting for from being handled.
//
// Returns the number of bytes transferred or a negative errno.
static int
xhci_bulk(struct usb_dev *dev, int ep_addr, void *buf, int len)
{
  struct xhci *x = dev->hc;
  struct xhci_ep *ep = find_ep(x, dev->slot, endpoint_dci(ep_addr));
  int in = USB_EP_IS_IN(ep_addr);
  int rc, cc;

  if(ep == 0 || !ep->open)
    return -ENODEV;

  acquire(&x->lock);
  ep->done = 0;
  ep->cc = 0;
  ep->residue = 0;

  ring_push(&ep->ring, dma_phys(buf), len,
            TRB_TYPE(TRB_NORMAL) | TRB_IOC | (in ? TRB_ISP : 0));
  x->db[dev->slot] = ep->dci;
  __sync_synchronize();

  if(!x->can_sleep){
    // Still probing. This is the same constraint that makes enumeration poll
    // the event ring: pci_bind_all() runs from kmain() with interrupts off,
    // before pinit(), so there is no scheduler to sleep into and no process
    // table to be woken from. Sleeping here does not fail loudly -- it wedges
    // the machine mid-enumeration with no message at all.
    int i;
    for(i = 0; i < 5000000 && !ep->done; i++){
      struct trb ev;
      while(event_pop(x, &ev))
        if(TRB_GET_TYPE(ev.control) == TRB_XFER_EVENT)
          transfer_done(x, &ev);
      release(&x->lock);
      microdelay(1);
      acquire(&x->lock);
    }
    if(!ep->done){
      release(&x->lock);
      cprintf("xhci: bulk transfer on ep 0x%x timed out\n", ep_addr);
      return -ETIMEDOUT;
    }
  } else {
    while(!ep->done)
      sleep(ep, &x->lock);
  }

  cc = ep->cc;
  rc = (cc == CC_SUCCESS || cc == CC_SHORT_PACKET) ? len - ep->residue : -EIO;
  release(&x->lock);

  // BOT clears the device's halt, then resets this endpoint before retrying.
  if(cc == CC_STALL)
    return -EPIPE;
  if(rc < 0)
    cprintf("xhci: bulk transfer on ep 0x%x failed, code %d\n", ep_addr, cc);
  return rc;
}

// --- endpoints a program drives, through usbfs -------------------------------

// The Dequeue Pointer to hand Set TR Dequeue: where the next TRB will be
// written, so everything still on the ring is skipped.
static uint64
ring_deq(struct ring *r)
{
  return (r->phys + (uint64)r->enq * 16) | (r->cycle ? 1 : 0);
}

// Take an endpoint out of whatever it is doing and point it past everything
// queued: Stop Endpoint, then Set TR Dequeue. A transfer that was waiting
// completes as CC_STOPPED -- by the controller's own event if it sends one,
// and by hand if it does not, because a program waiting for a cancelled
// interrupt transfer must not wait for ever.
static void
ep_stop(struct xhci *x, int slot, struct xhci_ep *ep)
{
  uint64 deq;

  command(x, 0, 0, TRB_TYPE(TRB_STOP_EP) | ((uint32)ep->dci << 16) | TRB_SLOT(slot), 0);
  acquire(&x->lock);
  deq = ring_deq(&ep->ring);
  release(&x->lock);
  command(x, deq, 0, TRB_TYPE(TRB_SET_TR_DEQ) | ((uint32)ep->dci << 16) | TRB_SLOT(slot), 0);

  acquire(&x->lock);
  if(ep->type == USB_EP_ISOC && ep->busy && !ep->done){
    for(int k = 0; k < ep->iso_n; k++)
      if(ep->iso_status[k] == 1)
        ep->iso_status[k] = -ENOENT;
    ep->iso_left = 0;
    ep->done = 1;
    wakeup(ep);
  } else if(ep->sync && ep->busy && !ep->done){
    ep->cc      = CC_STOPPED;
    ep->residue = ep->reqlen;
    ep->done    = 1;
    wakeup(ep);
  }
  release(&x->lock);
}

// Make an endpoint of `dev` the caller's: open it if nobody has, and switch it
// to caller-driven. One a kernel driver was using is stopped first, which
// throws away the transfer it kept queued.
static int
xhci_claim_ep(struct usb_dev *dev, const struct usb_endpoint_desc *epd, const uchar *comp)
{
  struct xhci *x = dev->hc;
  struct xhci_ep *ep = find_ep(x, dev->slot, endpoint_dci(epd->bEndpointAddress));

  if(ep == 0 || !ep->open){
    if(open_ep(dev, epd, comp) < 0)
      return -1;
    ep = find_ep(x, dev->slot, endpoint_dci(epd->bEndpointAddress));
    if(ep == 0)
      return -1;
    acquire(&x->lock);
    ep->sync = 1;
    ep->owner = dev;
    release(&x->lock);
    return 0;
  }
  if(ep->sync)
    return 0;
  acquire(&x->lock);
  ep->sync  = 1;                        // the stop's event lands nowhere now
  ep->busy  = 0;
  ep->owner = dev;
  release(&x->lock);
  if(ep->type == USB_EP_INTERRUPT && USB_EP_IS_IN(ep->addr))
    ep_stop(x, dev->slot, ep);
  return 0;
}

// One transfer on a caller-driven endpoint, synchronously. 0 or a negative
// errno, and the bytes moved in *actual either way: -EPIPE for a stall (the
// endpoint stays halted until xhci_reset_ep, as Linux leaves it), -ENOENT for
// a transfer xhci_cancel stopped, -EOVERFLOW for babble.
static int
xhci_xfer(struct usb_dev *dev, int ep_addr, void *buf, int len, int *actual)
{
  struct xhci *x = dev->hc;
  struct xhci_ep *ep = find_ep(x, dev->slot, endpoint_dci(ep_addr));
  int in = USB_EP_IS_IN(ep_addr), cc, res;

  *actual = 0;
  if(ep == 0 || !ep->open || !ep->sync || !x->can_sleep)
    return -ENOENT;
  acquire(&x->lock);
  if(ep->busy){
    release(&x->lock);
    return -EBUSY;
  }
  if(ep->cancel_pending){
    ep->cancel_pending = 0;
    release(&x->lock);
    return -ENOENT;
  }
  ep->busy    = 1;
  ep->done    = 0;
  ep->cc      = 0;
  ep->residue = 0;
  ep->reqlen  = len;
  ring_push(&ep->ring, len ? dma_phys(buf) : 0, len,
            TRB_TYPE(TRB_NORMAL) | TRB_IOC | (in ? TRB_ISP : 0));
  x->db[dev->slot] = ep->dci;
  __sync_synchronize();
  while(!ep->done)
    sleep(ep, &x->lock);
  cc  = ep->cc;
  res = ep->residue;
  ep->busy = 0;
  ep->cancel_pending = 0;               // whatever it was for has finished
  release(&x->lock);

  if(cc == CC_SUCCESS || cc == CC_SHORT_PACKET || cc == CC_STOPPED)
    *actual = res <= len ? len - res : 0;
  switch(cc){
  case CC_SUCCESS:
  case CC_SHORT_PACKET:     return 0;
  case CC_STALL:            return -EPIPE;
  case CC_STOPPED:
  case CC_STOPPED_LEN_INV:  return -ENOENT;
  case CC_BABBLE:           return -EOVERFLOW;
  case 0:                   return -ENODEV;   // unplugged: see free_slot
  }
  return -EIO;
}

// Stop whatever is in flight on the endpoint; its xhci_xfer returns -ENOENT.
static int
xhci_cancel(struct usb_dev *dev, int ep_addr)
{
  struct xhci *x = dev->hc;
  struct xhci_ep *ep = find_ep(x, dev->slot, endpoint_dci(ep_addr));

  if(ep == 0 || !ep->open)
    return -1;
  acquire(&x->lock);
  int idle = !ep->busy;
  if(idle && ep->sync)
    ep->cancel_pending = 1;
  release(&x->lock);
  if(!idle)
    ep_stop(x, dev->slot, ep);
  return 0;
}

// Out of the Halted state a stall leaves an endpoint in: Reset Endpoint, then
// skip whatever was queued behind the failed transfer.
static int
xhci_reset_ep(struct usb_dev *dev, int ep_addr)
{
  struct xhci *x = dev->hc;
  struct xhci_ep *ep = find_ep(x, dev->slot, endpoint_dci(ep_addr));
  uint64 deq;
  int cc;

  if(ep == 0 || !ep->open)
    return -1;
  cc = command(x, 0, 0, TRB_TYPE(TRB_RESET_EP) | ((uint32)ep->dci << 16) |
               TRB_SLOT(dev->slot), 0);
  if(cc == CC_CTX_STATE)
    return 0;                           // not halted: nothing to clear
  if(cc != CC_SUCCESS)
    return -1;
  acquire(&x->lock);
  deq = ring_deq(&ep->ring);
  release(&x->lock);
  cc = command(x, deq, 0, TRB_TYPE(TRB_SET_TR_DEQ) | ((uint32)ep->dci << 16) |
               TRB_SLOT(dev->slot), 0);
  return cc == CC_SUCCESS ? 0 : -1;
}

// Unconfigure an endpoint, for an interface switching alternate setting: the
// controller is told to drop it, and its ring goes.
static int
xhci_drop_ep(struct usb_dev *dev, int ep_addr)
{
  struct xhci *x = dev->hc;
  int slot = dev->slot, dci = endpoint_dci(ep_addr), cc;
  struct xhci_ep *ep = find_ep(x, slot, dci);
  void *input;
  uint32 *ctrl, *sc;

  if(ep == 0 || !ep->open)
    return 0;
  if(ep->sync || ep->type == USB_EP_INTERRUPT)
    ep_stop(x, slot, ep);

  input = dma_alloc(x->ctxsize * 33, 64);
  if(input == 0)
    return -1;
  ctrl = ctx_at(x, input, 0);
  sc   = ctx_at(x, input, 1);
  ctrl[0] = 1u << dci;                  // drop this one
  ctrl[1] = 1;                          // and restate the slot
  {
    uint32 *cur = ctx_at(x, x->slot[slot].devctx, 0);
    sc[0] = cur[0]; sc[1] = cur[1]; sc[2] = cur[2]; sc[3] = 0;
  }
  cc = command(x, dma_phys(input), 0, TRB_TYPE(TRB_CONFIG_EP) | TRB_SLOT(slot), 0);
  dma_free(input, x->ctxsize * 33);
  if(cc != CC_SUCCESS)
    return -1;

  acquire(&x->lock);
  ep->open = 0;
  void *ring = (void *)ep->ring.trb, *buf = ep->buf;
  int blen = ep->len;
  int i = (int)(ep - x->slot[slot].ep);
  x->slot[slot].ep[i] = x->slot[slot].ep[x->slot[slot].nep - 1];
  x->slot[slot].nep--;
  release(&x->lock);
  dma_free(ring, RING_BYTES);
  if(buf)
    dma_free(buf, blen);
  return 0;
}

// One isochronous URB, synchronously: n packets of len[i] bytes laid end to
// end in `buf`, one TD each, started as soon as the controller can. Fills
// actual[] and status[] (0, -EXDEV for a missed interval, -ENOENT if
// cancelled, -ENODEV if unplugged, -EPROTO/-EOVERFLOW for a bad packet).
// 0, or a negative errno if it could not be queued at all.
static int
xhci_isoch(struct usb_dev *dev, int ep_addr, void *buf, int n, const int *len,
           int *actual, int *status)
{
  struct xhci *x = dev->hc;
  struct xhci_ep *ep = find_ep(x, dev->slot, endpoint_dci(ep_addr));
  uint64 first[128], last[128];
  int flen[128], trbs = 0, off = 0;

  if(ep == 0 || !ep->open || ep->type != USB_EP_ISOC || !x->can_sleep)
    return -ENOENT;
  if(n < 1 || n > 128)
    return -EINVAL;
  addr_t base = dma_phys(buf);
  for(int i = 0; i < n; i++){
    addr_t p = base + off;
    trbs += (len[i] && (p & 0xFFFF) + len[i] > 0x10000) ? 2 : 1;
    off += len[i];
  }
  if(trbs > RING_TRBS - 2)
    return -EINVAL;

  acquire(&x->lock);
  if(ep->busy){
    release(&x->lock);
    return -EBUSY;
  }
  if(ep->cancel_pending){
    ep->cancel_pending = 0;
    release(&x->lock);
    return -ENOENT;
  }
  ep->busy = 1;
  ep->done = 0;
  ep->iso_n = n;
  ep->iso_left = n;
  ep->iso_first = first; ep->iso_last = last; ep->iso_flen = flen;
  ep->iso_len = (int *)len; ep->iso_actual = actual; ep->iso_status = status;
  off = 0;
  for(int i = 0; i < n; i++){
    addr_t p = base + off;
    int l = len[i];
    actual[i] = 0;
    status[i] = 1;                      // in flight
    first[i] = ep->ring.phys + (uint64)ep->ring.enq * 16;
    // A TRB may not cross a 64 KB boundary: such a packet is a TD of two,
    // an Isoch TRB chained to a Normal one.
    if(l && (p & 0xFFFF) + l > 0x10000){
      int l1 = (int)(0x10000 - (p & 0xFFFF));
      flen[i] = l1;
      ring_push(&ep->ring, p, (uint32)l1 | (1u << 17),
                TRB_TYPE(TRB_ISOCH) | TRB_SIA | TRB_ISP | TRB_CH);
      last[i] = ep->ring.phys + (uint64)ep->ring.enq * 16;
      ring_push(&ep->ring, p + l1, (uint32)(l - l1),
                TRB_TYPE(TRB_NORMAL) | TRB_ISP | TRB_IOC);
    } else {
      flen[i] = l;
      last[i] = first[i];
      ring_push(&ep->ring, l ? p : 0, (uint32)l,
                TRB_TYPE(TRB_ISOCH) | TRB_SIA | TRB_ISP | TRB_IOC);
    }
    off += l;
  }
  x->db[dev->slot] = ep->dci;
  __sync_synchronize();

  // Every TD has a result coming. If the controller loses one -- a missed
  // interval reported without saying which TD -- the endpoint is stopped
  // after far longer than the packets could take, and the rest count as
  // missed.
  int ms = 2000 + n * 32;
  int rc = wait_flag(x, &ep->done, ms);
  release(&x->lock);
  if(rc < 0){
    ep_stop(x, dev->slot, ep);
    acquire(&x->lock);
    for(int k = 0; k < n; k++)
      if(status[k] == 1 || status[k] == -ENOENT)
        status[k] = -EXDEV;
    release(&x->lock);
  }
  acquire(&x->lock);
  ep->busy = 0;
  ep->iso_n = 0;
  ep->cancel_pending = 0;
  release(&x->lock);
  return 0;
}

// Put a ring back to empty, as ring_init left it, for a reset device.
static void
ring_reset(struct ring *r)
{
  for(int i = 0; i < RING_TRBS - 1; i++){
    r->trb[i].param = 0; r->trb[i].status = 0; r->trb[i].control = 0;
  }
  r->trb[RING_TRBS - 1].control = TRB_TYPE(TRB_LINK) | TRB_TC;
  r->enq = 0;
  r->cycle = 1;
}

// USBDEVFS_RESET: a USB reset of the device's port, then the slot brought
// back to where it was -- Reset Device, Address Device, EP0's packet size,
// and every endpoint that was open configured again on an empty ring. The
// configuration and alternate settings are the core's to restore. A hub is
// refused: the devices behind it would need enumerating again.
static int
xhci_reset_device(struct usb_dev *dev)
{
  struct xhci *x = dev->hc;
  int slot = dev->slot, parent = x->slot[slot].parent, cc, i;

  if(dev->maxchild)
    return -EBUSY;

  if(parent == 0){
    int port = x->slot[slot].port;
    uint32 sc = rd32(x->op, XHCI_PORTSC(port));
    wr32(x->op, XHCI_PORTSC(port), (sc & ~PORT_RW1C) | PORT_PR);
    for(i = 0; i < 500; i++){
      microdelay(1000);
      sc = rd32(x->op, XHCI_PORTSC(port));
      if(!(sc & PORT_PR) && (sc & PORT_PED))
        break;
    }
    // The hot-plug thread may acknowledge PRC before this does; it only acts
    // on a connect change, so a reset never looks like an unplug.
    wr32(x->op, XHCI_PORTSC(port), (sc & ~PORT_RW1C) | PORT_PRC);
    if(!(rd32(x->op, XHCI_PORTSC(port)) & PORT_PED))
      return -ENODEV;
  } else if(usb_hub_port_reset(&x->slot[parent].dev, x->slot[slot].pport) < 0){
    return -ENODEV;
  }
  microdelay(20000);                    // TRSTRCY, as after enumeration

  cc = command(x, 0, 0, TRB_TYPE(TRB_RESET_DEV) | TRB_SLOT(slot), 0);
  if(cc != CC_SUCCESS && cc != CC_CTX_STATE){
    cprintf("xhci: Reset Device failed on slot %d, code %d\n", slot, cc);
    return -EIO;
  }

  // Endpoints are all disabled now except EP0, which starts over too.
  acquire(&x->lock);
  ring_reset(&x->slot[slot].ep0);
  x->slot[slot].max_dci = DCI_EP0;
  for(i = 0; i < x->slot[slot].nep; i++){
    struct xhci_ep *ep = &x->slot[slot].ep[i];
    ring_reset(&ep->ring);
    ep->busy = 0;
    ep->cancel_pending = 0;
  }
  release(&x->lock);

  if(address_device(x, slot, dev) < 0)
    return -EIO;
  if(dev->desc.bMaxPacketSize0 != default_mps0(dev->speed) && dev->desc.bMaxPacketSize0 >= 8)
    set_mps0(x, slot, dev->desc.bMaxPacketSize0);

  // The same device must answer: Linux gives up on a reset that brings back
  // something else, and so does this.
  struct usb_device_desc *d = dma_alloc(sizeof *d, 64);
  if(d == 0)
    return -ENOMEM;
  int same = get_descriptor(x, slot, USB_DT_DEVICE, 0, d, sizeof *d) == 0 &&
             d->idVendor == dev->desc.idVendor && d->idProduct == dev->desc.idProduct;
  dma_free(d, sizeof *d);
  if(!same)
    return -ENODEV;

  for(i = 0; i < x->slot[slot].nep; i++)
    if(x->slot[slot].ep[i].open && ep_configure(x, dev, &x->slot[slot].ep[i]) < 0)
      return -EIO;
  return 0;
}

static const struct usb_hc_ops xhci_ops = {
  .control  = xhci_control,
  .open_ep  = xhci_open_ep,
  .queue_in = xhci_queue_in,
  .bulk     = xhci_bulk,
  .xfer     = xhci_xfer,
  .claim_ep = xhci_claim_ep,
  .cancel   = xhci_cancel,
  .reset_ep = xhci_reset_ep,
  .drop_ep  = xhci_drop_ep,
  .isoch    = xhci_isoch,
  .reset_device = xhci_reset_device,
  .attach   = xhci_attach,
  .set_hub  = xhci_set_hub,
  .detach   = xhci_detach,
};

static const char *
class_name(int cls)
{
  switch(cls){
  case USB_CLASS_HID:          return "HID";
  case USB_CLASS_MASS_STORAGE: return "mass storage";
  case USB_CLASS_HUB:          return "hub";
  case 0:                      return "per-interface";
  default:                     return "other";
  }
}

// Bring up whatever is plugged into one root port.
// Bring up one device, wherever it is in the tree.
//
// `proto` carries everything the caller already knows about where the device
// sits: root port, route string, tier, speed, and which transaction
// translator serves it. Everything past that is the same whether it is
// plugged into the machine or four hubs away, which is the point of splitting
// it out of the root-port scan.
//
// `parent` and `pport` say what it is plugged into -- a hub's slot and port,
// or 0 and the root port -- which is what finds it again when it goes.
// Returns the slot, or -1. A device that fails part way is torn down again,
// slot and all, rather than left holding one of the sixteen.
static int
attach_device(struct xhci *x, const struct usb_dev *proto, int parent,
              int pport)
{
  struct trb ev;
  struct usb_device_desc *desc;
  struct usb_dev *dev;
  int slot, cc;
  int speed = proto->speed;

  cc = command(x, 0, 0, TRB_TYPE(TRB_ENABLE_SLOT), &ev);
  if(cc != CC_SUCCESS){
    cprintf("xhci: Enable Slot failed on port %d, completion code %d\n",
            proto->port, cc);
    return -1;
  }
  slot = TRB_GET_SLOT(ev.control);
  if(slot <= 0 || slot > MAX_SLOTS){
    cprintf("xhci: controller returned slot %d, out of range\n", slot);
    return -1;
  }
  x->slot[slot].used   = 1;
  x->slot[slot].parent = parent;
  x->slot[slot].pport  = pport;
  x->ndevices++;

  // The device context is the controller's; we allocate it and hand over the
  // address, and from then on it writes there and we only read.
  x->slot[slot].devctx = dma_alloc(x->ctxsize * 32, 64);
  if(x->slot[slot].devctx == 0)
    goto fail;
  x->slot[slot].devctx_phys = dma_phys(x->slot[slot].devctx);
  x->dcbaa[slot] = x->slot[slot].devctx_phys;

  if(ring_init(&x->slot[slot].ep0) < 0)
    goto fail;

  x->slot[slot].port    = proto->port;
  x->slot[slot].speed   = speed;
  x->slot[slot].max_dci = DCI_EP0;      // EP0 exists from Address Device on
  x->slot[slot].nep     = 0;

  dev = &x->slot[slot].dev;
  *dev = *proto;
  dev->ops    = &xhci_ops;
  dev->hc     = x;
  dev->slot   = slot;
  dev->in_use = 1;

  if(address_device(x, slot, dev) < 0)
    goto fail;

  desc = dma_alloc(sizeof(*desc), 64);
  if(desc == 0)
    goto fail;

  // Ask for eight bytes first. That is all a full-speed device is guaranteed
  // to manage in one packet, and byte 7 is the max packet size that tells us
  // how much it can manage from here on.
  if(get_descriptor(x, slot, USB_DT_DEVICE, 0, desc, 8) < 0){
    dma_free(desc, sizeof(*desc));
    goto fail;
  }

  if(desc->bMaxPacketSize0 != default_mps0(speed) &&
     desc->bMaxPacketSize0 >= 8)
    set_mps0(x, slot, desc->bMaxPacketSize0);

  if(get_descriptor(x, slot, USB_DT_DEVICE, 0, desc, sizeof(*desc)) < 0){
    dma_free(desc, sizeof(*desc));
    goto fail;
  }

  // cprintf does not pad: "%04x" prints like "%x". It used to be worse -- an
  // unknown directive consumed no argument and every one after it landed in
  // the wrong place, which is what once turned this line into rubbish.
  kinfo("usb: port %d%s slot %d %x:%x %s, %s speed, %d configuration%s\n",
          proto->port, proto->route ? " (via hub)" : "", slot,
          desc->idVendor, desc->idProduct,
          class_name(desc->bDeviceClass), speed_name(speed),
          desc->bNumConfigurations,
          desc->bNumConfigurations == 1 ? "" : "s");

  dev->desc = *desc;
  dma_free(desc, sizeof(*desc));

  // Hand it to the core, which knows about configurations and class drivers
  // and nothing about TRBs.
  usb_attach(dev);
  return slot;

fail:
  free_slot(x, slot);
  return -1;
}

// Everything about one slot, gone: the devices behind it if it is a hub, its
// drivers, the slot itself and the memory the controller was using for it.
//
// The order matters. Endpoints are closed first, and a bulk transfer asleep
// on one is woken with a failure -- an unplugged device will never complete
// it, and the storage driver's disconnect waits for that transfer to let go
// of its lock. Only then are the drivers told, and only after Disable Slot
// has told the controller to stop is any of its memory handed back.
static void
free_slot(struct xhci *x, int slot)
{
  struct usb_dev *dev = &x->slot[slot].dev;
  int i;

  if(!x->slot[slot].used)
    return;

  for(i = 1; i <= MAX_SLOTS; i++)
    if(i != slot && x->slot[i].used && x->slot[i].parent == slot)
      free_slot(x, i);

  acquire(&x->lock);
  for(i = 0; i < x->slot[slot].nep; i++){
    struct xhci_ep *ep = &x->slot[slot].ep[i];
    ep->open = 0;
    // Whoever is waiting on it -- the storage driver on a bulk endpoint, a
    // usbfs program on any it drives -- is told now: nothing will ever
    // complete on a device that has gone, and a cancel cannot reach a closed
    // endpoint either.
    if(ep->type == USB_EP_ISOC && ep->busy){
      for(int k = 0; k < ep->iso_n; k++)
        if(ep->iso_status[k] == 1)
          ep->iso_status[k] = -ENODEV;
      ep->iso_left = 0;
      ep->done = 1;
      if(x->can_sleep)
        wakeup(ep);
    } else if(ep->type == USB_EP_BULK || ep->sync){
      ep->cc = 0;                       // not CC_SUCCESS: the caller fails
      ep->done = 1;
      if(x->can_sleep)
        wakeup(ep);
    }
  }
  release(&x->lock);

  if(dev->in_use)
    usb_detach(dev);

  // Every slot here came from Enable Slot, so there is always one to disable
  // -- unless the controller has been reset under it, and forgot it already.
  if(!x->gone)
    command(x, 0, 0, TRB_TYPE(TRB_DISABLE_SLOT) | TRB_SLOT(slot), 0);
  x->dcbaa[slot] = 0;

  for(i = 0; i < x->slot[slot].nep; i++){
    struct xhci_ep *ep = &x->slot[slot].ep[i];
    if(ep->ring.trb)
      dma_free((void*)ep->ring.trb, RING_BYTES);
    if(ep->type == USB_EP_INTERRUPT && ep->buf)
      dma_free(ep->buf, ep->len);
  }
  if(x->slot[slot].ep0.trb)
    dma_free((void*)x->slot[slot].ep0.trb, RING_BYTES);
  if(x->slot[slot].devctx)
    dma_free(x->slot[slot].devctx, x->ctxsize * 32);

  for(i = 1; i <= x->maxports && i < 256; i++)
    if(x->root_slot[i] == slot)
      x->root_slot[i] = 0;

  acquire(&x->lock);
  memset(&x->slot[slot], 0, sizeof(x->slot[slot]));
  release(&x->lock);
  x->ndevices--;
}

// A device found on a downstream port of a hub.
static void
xhci_attach(struct usb_dev *hub, int hub_port, int speed)
{
  struct xhci *x = hub->hc;
  struct usb_dev proto;

  memset(&proto, 0, sizeof(proto));
  proto.port  = hub->port;              // same root port, deeper in the tree
  proto.speed = speed;
  proto.tier  = hub->tier + 1;

  // Each tier contributes one nibble. Five tiers is the limit the route
  // string can express, and also the limit USB itself allows.
  if(proto.tier > 5){
    cprintf("usb: device too deep in the hub tree to address\n");
    return;
  }
  proto.route = hub->route |
                (((uint32)hub_port & 0xF) << (4 * (proto.tier - 1)));

  // If this device is slower than high speed, it is reached through a
  // transaction translator. That is the hub's, unless the hub is itself
  // behind one -- in which case the one further up is still doing the work.
  if(speed == XSPEED_LOW || speed == XSPEED_FULL){
    if(hub->speed == XSPEED_HIGH){
      proto.tt_slot = hub->slot;
      proto.tt_port = hub_port;
    } else {
      proto.tt_slot = hub->tt_slot;
      proto.tt_port = hub->tt_port;
    }
  }

  attach_device(x, &proto, hub->slot, hub_port);
}

// Whatever was on a hub's downstream port has gone.
static void
xhci_detach(struct usb_dev *hub, int hub_port)
{
  struct xhci *x = hub->hc;
  int i;

  for(i = 1; i <= MAX_SLOTS; i++)
    if(x->slot[i].used && x->slot[i].parent == hub->slot &&
       x->slot[i].pport == hub_port){
      kinfo("usb: slot %d unplugged from hub slot %d port %d\n",
              i, hub->slot, hub_port);
      free_slot(x, i);
    }
}

// Returns the slot of what is now on the port, 0 if nothing is, or -1 if
// something is and it would not enumerate.
static int
enumerate_port(struct xhci *x, int port)
{
  uint32 sc = rd32(x->op, XHCI_PORTSC(port));
  struct usb_dev proto;
  int i, slot;

  if(!(sc & PORT_CCS))
    return 0;

  // USB2 ports need an explicit reset before they will enable. USB3 ports
  // train themselves and come up already enabled, so resetting one is at best
  // wasted time. PED tells the two apart without having to know which is
  // which from the extended capabilities.
  if(!(sc & PORT_PED)){
    wr32(x->op, XHCI_PORTSC(port), (sc & ~PORT_RW1C) | PORT_PR);
    for(i = 0; i < 1000; i++){
      microdelay(1000);
      sc = rd32(x->op, XHCI_PORTSC(port));
      if(sc & PORT_PRC)
        break;
    }
    // Acknowledge the reset-complete and connect-status change bits.
    wr32(x->op, XHCI_PORTSC(port),
         (sc & ~PORT_RW1C) | PORT_PRC | PORT_CSC);
    sc = rd32(x->op, XHCI_PORTSC(port));
  }

  if(!(sc & PORT_PED)){
    cprintf("xhci: port %d did not enable after reset\n", port);
    return -1;
  }

  // A root port device is tier 0: no route string, no transaction translator.
  memset(&proto, 0, sizeof(proto));
  proto.port  = port;
  proto.speed = PORT_SPEED(sc);
  proto.tier  = 0;

  slot = attach_device(x, &proto, 0, port);
  if(slot > 0 && port < 256)
    x->root_slot[port] = slot;
  return slot;
}

// ---------------------------------------------------------------------------
// Controller bring-up
// ---------------------------------------------------------------------------

static int
reset_controller(struct xhci *x)
{
  int i;

  // Stop it before resetting it. A controller that is still running when
  // HCRST is written is not required to do anything sensible.
  wr32(x->op, XHCI_USBCMD, rd32(x->op, XHCI_USBCMD) & ~CMD_RS);
  for(i = 0; i < 1000; i++){
    if(rd32(x->op, XHCI_USBSTS) & STS_HCH)
      break;
    microdelay(1000);
  }
  if(!(rd32(x->op, XHCI_USBSTS) & STS_HCH)){
    cprintf("xhci: controller would not halt\n");
    return -1;
  }

  wr32(x->op, XHCI_USBCMD, CMD_HCRST);
  for(i = 0; i < 1000; i++){
    microdelay(1000);
    if(!(rd32(x->op, XHCI_USBCMD) & CMD_HCRST) &&
       !(rd32(x->op, XHCI_USBSTS) & STS_CNR))
      return 0;
  }
  cprintf("xhci: reset did not complete\n");
  return -1;
}

// Scratchpad buffers are memory the controller asks to borrow for its own
// internal use. If it asks and does not get them, it will not run.
static int
alloc_scratchpad(struct xhci *x, int count)
{
  uint64 *array;
  int i;

  if(count == 0)
    return 0;

  array = dma_alloc(count * 8, 4096);
  if(array == 0)
    return -1;
  for(i = 0; i < count; i++){
    void *p = dma_alloc(4096, 4096);
    if(p == 0)
      return -1;
    array[i] = dma_phys(p);
  }
  // The scratchpad array hangs off DCBAA entry 0, which is otherwise unused
  // because slot numbering starts at 1.
  x->dcbaa[0] = dma_phys(array);
  return 0;
}

// One completed transfer on a non-control endpoint. Caller holds x->lock,
// which is also what makes it safe for the debug dump and the interrupt
// handler to drain the same event ring.
static void
transfer_done(struct xhci *x, struct trb *ev)
{
  int slot = TRB_GET_SLOT(ev->control);
  int dci  = TRB_GET_EPID(ev->control);
  struct xhci_ep *ep;
  struct usb_dev *dev;
  int cc, got;

  if(slot <= 0 || slot > MAX_SLOTS)
    return;
  ep = find_ep(x, slot, dci);
  if(ep == 0 || !ep->open)
    return;
  dev = ep->owner ? ep->owner : &x->slot[slot].dev;

  cc = TRB_CC(ev->status);

  // Isochronous: the TD this event belongs to, by the address of its TRB.
  if(ep->type == USB_EP_ISOC){
    uint64 ptr = ev->param;
    int res = (int)(ev->status & 0xFFFFFF), i;
    if(!ep->busy || ep->iso_n == 0)
      return;
    if(cc == CC_RING_UNDERRUN || cc == CC_RING_OVERRUN)
      return;                           // about the ring, not about a TD
    if(cc == CC_STOPPED || cc == CC_STOPPED_LEN_INV){
      // Cancelled: every packet not yet done is.
      for(i = 0; i < ep->iso_n; i++)
        if(ep->iso_status[i] == 1){ ep->iso_status[i] = -ENOENT; ep->iso_left--; }
    } else {
      for(i = 0; i < ep->iso_n; i++)
        if(ep->iso_status[i] == 1 && (ptr == ep->iso_first[i] || ptr == ep->iso_last[i]))
          break;
      if(i == ep->iso_n)
        return;                         // no TD of ours: nothing to record
      // A missed service interval may skip several TDs with one event: the
      // ones before this are lost too.
      if(cc == CC_MISSED_SERVICE)
        for(int k = 0; k < i; k++)
          if(ep->iso_status[k] == 1){ ep->iso_status[k] = -EXDEV; ep->iso_left--; }
      int got;
      if(ptr == ep->iso_first[i] && ep->iso_first[i] != ep->iso_last[i])
        got = ep->iso_flen[i] - res;    // short in the first of two TRBs
      else if(ep->iso_first[i] != ep->iso_last[i])
        got = ep->iso_flen[i] + (ep->iso_len[i] - ep->iso_flen[i]) - res;
      else
        got = ep->iso_len[i] - res;
      ep->iso_actual[i] = got < 0 ? 0 : got;
      ep->iso_status[i] = (cc == CC_SUCCESS || cc == CC_SHORT_PACKET) ? 0
                        : cc == CC_MISSED_SERVICE ? -EXDEV
                        : cc == CC_BABBLE ? -EOVERFLOW : -EPROTO;
      if(cc == CC_MISSED_SERVICE)
        ep->iso_actual[i] = 0;
      ep->iso_left--;
    }
    if(ep->iso_left <= 0){
      ep->done = 1;
      if(x->can_sleep)
        wakeup(ep);
    }
    return;
  }

  // A bulk transfer has somebody asleep waiting for it; an interrupt endpoint
  // has nobody, and must instead be re-armed at once or the device is never
  // heard from again.
  if(ep->type == USB_EP_BULK || ep->sync){
    if(ep->sync && !ep->busy)
      return;                           // a stop with nothing in flight
    ep->cc      = cc;
    ep->residue = (int)(ev->status & 0xFFFFFF);
    __sync_synchronize();
    ep->done    = 1;
    // Before the scheduler exists the caller is spinning on ep->done a few
    // frames away, and there is no process table to wake anything in.
    if(x->can_sleep)
      wakeup(ep);
    return;
  }

  if(cc == CC_SUCCESS || cc == CC_SHORT_PACKET){
    // The status field holds the residue -- what was *not* transferred --
    // so the length actually received is the request minus that.
    got = ep->len - (int)(ev->status & 0xFFFFFF);
    if(got > 0 && dev->complete)
      dev->complete(dev, ep->buf, got);
  }

  queue_in_locked(dev, ep->addr, 0, 0);  // re-arm, even after an error
}

// One event, from whichever reader found it. Caller holds x->lock.
//
// Completions of commands and of control transfers are filed for whoever is
// waiting in command() or control_xfer(), and the tick sleepers woken so
// that they look; a port status change is noted for the hot-plug thread.
static void
dispatch_event(struct xhci *x, struct trb *ev)
{
  int slot;

  switch(TRB_GET_TYPE(ev->control)){
  case TRB_XFER_EVENT:
    if(TRB_GET_EPID(ev->control) != DCI_EP0){
      transfer_done(x, ev);
      break;
    }
    slot = TRB_GET_SLOT(ev->control);
    if(slot > 0 && slot <= MAX_SLOTS){
      x->slot[slot].ep0_ev = *ev;
      x->slot[slot].ep0_done = 1;
      wakeup(&ticks);
    }
    break;
  case TRB_CMD_COMPLETE:
    x->cmd_ev = *ev;
    x->cmd_done = 1;
    wakeup(&ticks);
    break;
  case TRB_PORT_STATUS:
    x->port_event = 1;
    break;
  default:
    break;
  }
}

static void
xhci_irq(void *arg)
{
  struct xhci *x = arg;
  struct trb ev;
  uint32 sts = rd32(x->op, XHCI_USBSTS);

  // A shared line means this may not be us at all. Say nothing and return.
  if(!(sts & STS_EINT))
    return;

  wr32(x->op, XHCI_USBSTS, STS_EINT);
  wr32(x->rt, XHCI_IR0 + IR_IMAN,
       rd32(x->rt, XHCI_IR0 + IR_IMAN) | IMAN_IP);

  // The event ring has exactly one consumer at a time. Without this the debug
  // dump, which drains it from process context, could take an event out from
  // under this handler mid-update and leave the dequeue index wrong for good.
  acquire(&x->lock);
  while(event_pop(x, &ev))
    dispatch_event(x, &ev);
  release(&x->lock);
}

// Print everything the controller thinks is true, and drain the event ring by
// hand.
//
// This exists because "nothing happened" has at least two causes that look
// identical from outside: the device never produced an event, or it did and
// the interrupt carrying the news was lost. Printing the ring separates them
// in one look. Reached with `echo u > /proc/sysrq`.
void
xhci_dump(void)
{
  struct trb ev;
  int i, p, n;

  for(i = 0; i < nxhci; i++){
    struct xhci *x = &xhcis[i];

    cprintf("xhci%d: usbcmd %x usbsts %x crcr %p\n", i,
            rd32(x->op, XHCI_USBCMD), rd32(x->op, XHCI_USBSTS),
            rd64(x->op, XHCI_CRCR));
    cprintf("  iman %x imod %x erstsz %d erdp %p (deq %d cycle %d)\n",
            rd32(x->rt, XHCI_IR0 + IR_IMAN), rd32(x->rt, XHCI_IR0 + IR_IMOD),
            rd32(x->rt, XHCI_IR0 + IR_ERSTSZ),
            rd64(x->rt, XHCI_IR0 + IR_ERDP), x->ev.deq, x->ev.cycle);
    cprintf("  pci irq %d (%s)\n", x->pci->irq_line, pci_irq_kind(x->pci));

    for(p = 1; p <= x->maxports; p++){
      uint32 sc = rd32(x->op, XHCI_PORTSC(p));
      if(sc & PORT_CCS)
        cprintf("  port %d: portsc %x (ccs=%d ped=%d speed=%d)\n",
                p, sc, sc & PORT_CCS ? 1 : 0, sc & PORT_PED ? 1 : 0,
                PORT_SPEED(sc));
    }

    for(p = 1; p <= MAX_SLOTS; p++){
      int e;
      if(x->slot[p].nep == 0)
        continue;
      for(e = 0; e < x->slot[p].nep; e++)
        cprintf("  slot %d ep dci %d addr %x enq %d cycle %d\n",
                p, x->slot[p].ep[e].dci, x->slot[p].ep[e].addr,
                x->slot[p].ep[e].ring.enq, x->slot[p].ep[e].ring.cycle);
    }

    n = 0;
    acquire(&x->lock);          // the interrupt handler drains the same ring
    while(event_pop(x, &ev)){
      cprintf("  event: type %d cc %d slot %d epid %d len %d\n",
              TRB_GET_TYPE(ev.control), TRB_CC(ev.status),
              TRB_GET_SLOT(ev.control), TRB_GET_EPID(ev.control),
              ev.status & 0xFFFFFF);
      if(x->running)
        dispatch_event(x, &ev);
      else if(TRB_GET_TYPE(ev.control) == TRB_XFER_EVENT)
        transfer_done(x, &ev);
      if(++n > 16)
        break;
    }
    release(&x->lock);
    if(n == 0)
      cprintf("  event ring empty\n");
  }
}

// Take the controller from the firmware: set OS Owned in USB Legacy Support
// and wait for it to clear BIOS Owned, then turn off every SMI it had
// enabled. A firmware that has not let go within a second is overruled; one
// that never answers is broken, and waiting longer will not mend it.
static void
bios_handoff(struct xhci *x)
{
  int off = HCC1_XECP(rd32(x->cap, XHCI_HCCPARAMS1)) << 2;
  int i, n;

  for(n = 0; off != 0 && n < 64; n++){
    uint32 v = rd32(x->cap, off);
    if(XECP_ID(v) == XECP_LEGACY){
      if(v & LEGSUP_BIOS_OWNED){
        wr32(x->cap, off, v | LEGSUP_OS_OWNED);
        for(i = 0; i < 1000 && (rd32(x->cap, off) & LEGSUP_BIOS_OWNED); i++)
          microdelay(1000);
        if(rd32(x->cap, off) & LEGSUP_BIOS_OWNED){
          kinfo("xhci: firmware would not hand over; taking it anyway\n");
          wr32(x->cap, off,
               (rd32(x->cap, off) & ~LEGSUP_BIOS_OWNED) | LEGSUP_OS_OWNED);
        } else
          kinfo("xhci: firmware handed the controller over\n");
      } else
        wr32(x->cap, off, v | LEGSUP_OS_OWNED);

      v = rd32(x->cap, off + 4);
      wr32(x->cap, off + 4, (v & LEGCTL_KEEP) | LEGCTL_EVENTS);
      return;
    }
    off = XECP_NEXT(v) ? off + (XECP_NEXT(v) << 2) : 0;
  }
}

// Intel's 7, 8 and 9 series chipsets wire every USB port to the EHCI
// controllers at power-on and to the xHCI only when told. A firmware that
// leaves them there -- many do, for an OS that has no xHCI driver -- leaves
// this controller with no ports and the keyboard on a controller nobody here
// drives. The masks say which ports may be switched; switch all of them,
// SuperSpeed first, the way Linux does.
static void
intel_route_ports(struct pci_dev *d)
{
  static const uint16 ids[] = { 0x1E31, 0x8C31, 0x9C31, 0x9CB1, 0x8CB1, 0 };
  uint32 mask;
  int i;

  if(d->vendor != 0x8086)
    return;
  for(i = 0; ids[i] && ids[i] != d->device; i++)
    ;
  if(ids[i] == 0)
    return;

  mask = pci_read32(d->bus, d->slot, d->func, 0xDC);      // USB3PRM
  pci_write32(d->bus, d->slot, d->func, 0xD8, mask);      // USB3_PSSEN
  mask = pci_read32(d->bus, d->slot, d->func, 0xD4);      // USB2PRM
  pci_write32(d->bus, d->slot, d->func, 0xD0, mask);      // XUSB2PR
  kinfo("xhci: ports switched over from EHCI (mask %x)\n", mask);
}

static int
xhci_probe(struct pci_dev *d)
{
  struct xhci *x;
  uint32 hcs1, hcs2, hcc1;
  int caplen, port, spb;

  // The match table only checks class/subclass. UHCI, OHCI and EHCI have
  // different registers, even when they share a machine with xHCI.
  if(d->prog_if != 0x30)
    return -1;
  if(nxhci >= (int)(sizeof(xhcis)/sizeof(xhcis[0])))
    return -1;
  if(d->bar[0].base == 0)
    return -1;

  x = &xhcis[nxhci];
  x->pci = d;
  // A BAR above 4 GB used to be refused here: the direct map covers only the
  // first 4 GB, so there was nowhere to put it. ioremap() gives it somewhere,
  // and returns the direct-map address unchanged when the BAR is low -- which
  // every BAR is under SeaBIOS.
  x->cap = (volatile uchar*)ioremap(d->bar[0].base, d->bar[0].size);
  if(x->cap == 0){
    cprintf("xhci: cannot map BAR0 at 0x%p\n", d->bar[0].base);
    return -1;
  }
  initlock(&x->lock, "xhci");

  // Bus mastering is not optional: every structure below is read by the
  // controller itself, and without this bit set those reads never leave it.
  pci_enable(d, PCI_CMD_MEMORY | PCI_CMD_BUS_MASTER);

  caplen = rd32(x->cap, XHCI_CAPLENGTH) & 0xFF;
  x->op  = x->cap + caplen;
  x->rt  = x->cap + (rd32(x->cap, XHCI_RTSOFF) & ~0x1Fu);
  x->db  = (volatile uint32*)(x->cap + (rd32(x->cap, XHCI_DBOFF) & ~0x3u));

  hcs1 = rd32(x->cap, XHCI_HCSPARAMS1);
  hcs2 = rd32(x->cap, XHCI_HCSPARAMS2);
  hcc1 = rd32(x->cap, XHCI_HCCPARAMS1);

  x->maxslots = HCS1_MAXSLOTS(hcs1);
  x->maxports = HCS1_MAXPORTS(hcs1);
  x->ctxsize  = (hcc1 & HCC1_CSZ) ? 64 : 32;

  // HCIVERSION is a *word* at offset 2, and MMIO does not promise anything
  // about an unaligned access -- reading a uint32 from offset 2 returned zero
  // rather than the version. It shares its dword with CAPLENGTH, so read that
  // dword and take the top half.
  {
    uint32 v = rd32(x->cap, 0) >> 16;
    kinfo("xhci: version %d.%d%d, %d ports, %d slots, %d-byte contexts\n",
            (v >> 8) & 0xFF, (v >> 4) & 0xF, v & 0xF,
            x->maxports, x->maxslots, x->ctxsize);
  }

  // The firmware has been driving this controller to give the boot menu a
  // keyboard. Until it is asked to stop, it goes on doing so from SMM --
  // behind our back, on the same registers -- so ask before the reset.
  bios_handoff(x);
  intel_route_ports(d);

  if(reset_controller(x) < 0)
    return -1;

  if(x->maxslots > MAX_SLOTS)
    x->maxslots = MAX_SLOTS;

  // Device Context Base Address Array: one 64-bit pointer per slot, plus
  // entry 0 for the scratchpad array.
  x->dcbaa = dma_alloc((x->maxslots + 1) * 8, 4096);
  if(x->dcbaa == 0)
    return -1;
  x->dcbaa_phys = dma_phys(x->dcbaa);

  spb = (HCS2_SPB_HI(hcs2) << 5) | HCS2_SPB_LO(hcs2);
  if(alloc_scratchpad(x, spb) < 0){
    cprintf("xhci: could not allocate %d scratchpad buffers\n", spb);
    return -1;
  }

  if(ring_init(&x->cmd) < 0 || event_ring_init(x) < 0)
    return -1;

  wr32(x->op, XHCI_CONFIG, x->maxslots);
  wr64(x->op, XHCI_DCBAAP, x->dcbaa_phys);
  wr64(x->op, XHCI_CRCR, x->cmd.phys | CRCR_RCS);

  wr32(x->rt, XHCI_IR0 + IR_ERSTSZ, 1);
  wr64(x->rt, XHCI_IR0 + IR_ERDP, x->ev.phys);
  // ERSTBA last: writing it is what makes the controller start using the
  // event ring, so everything it will consult must already be valid.
  wr64(x->rt, XHCI_IR0 + IR_ERSTBA, x->ev.erst_phys);

  // Interrupts stay OFF through enumeration -- IMAN.IE and USBCMD.INTE are
  // both deliberately clear here. Enumeration polls, so it does not need
  // them, and enabling them early is actively harmful: the controller would
  // assert its INTx line during enumeration, while the IOAPIC entry for that
  // line is still masked. An interrupt that arrives at a masked pin is
  // *dropped*, not deferred -- and because INTx is a level, the line then
  // simply stays high with no further transition for the IOAPIC to notice.
  // Unmasking afterwards finds nothing pending and the device is never heard
  // from again, which is exactly the symptom this produced: successful
  // transfers, a completion event sitting in the ring, and an interrupt count
  // stuck at zero.
  wr32(x->op, XHCI_USBCMD, CMD_RS);
  for(port = 0; port < 100; port++){
    if(!(rd32(x->op, XHCI_USBSTS) & STS_HCH))
      break;
    microdelay(1000);
  }
  if(rd32(x->op, XHCI_USBSTS) & STS_HCH){
    cprintf("xhci: controller would not start\n");
    return -1;
  }

  // Prove the ring and the event path work before trusting them with a real
  // command. A No-Op does nothing except complete, which is exactly the point
  // -- if this fails, the fault is in our plumbing and not in any device.
  if(command(x, 0, 0, TRB_TYPE(TRB_NOOP_CMD), 0) != CC_SUCCESS){
    cprintf("xhci: command ring no-op failed; not enumerating\n");
    return -1;
  }

  for(port = 1; port <= x->maxports; port++)
    if(enumerate_port(x, port) < 0 && port < 256)
      x->port_failed[port] = 1;

  // Acknowledge every change bit left from enumeration, so that the hot-plug
  // thread's first look does not take a device that was always there for one
  // that has just been plugged in again.
  for(port = 1; port <= x->maxports; port++){
    uint32 sc = rd32(x->op, XHCI_PORTSC(port));
    if(sc & PORT_CHANGES)
      wr32(x->op, XHCI_PORTSC(port), (sc & ~PORT_RW1C) | (sc & PORT_CHANGES));
  }

  if(x->ndevices == 0)
    kinfo("xhci: no devices attached\n");


  // Number the bus and announce its root hub before the first port can be
  // scanned, so `usbN` is in /sys, and udev knows of it, ahead of anything
  // plugged into it.
  usb_bus_add(x, d->bus, d->slot, d->func);
  usb_bus_ports(x, x->maxports);

  // Now, and only now, turn interrupts on. The order is: claim the line
  // (which unmasks it and sets level/active-low), clear anything the
  // controller already considers pending so that it drives INTx low, and then
  // let it interrupt. The next event is a genuine low-to-high transition,
  // which is the only thing an interrupt controller can act on.
  //
  // MSI or MSI-X when the controller has either, which every xHCI does. On
  // real hardware that is not a refinement: the INTx line the config space
  // names is the 8259's number, the IOAPIC pin the controller is really on
  // is a different one, and an xHCI waiting on INTx waited for ever -- the
  // USB keyboard dead and a USB root never mounted.
  //
  // Probing is over: from here a bulk transfer has a process behind it and
  // can sleep rather than spin -- but only if something will wake it. With
  // no interrupt at all, transfers go on spinning as they did during probe.
  if(pci_irq_attach(d, xhci_irq, x, "xhci", PCI_IRQF_MSIX) < 0){
    kinfo("xhci: no interrupt; transfers will be polled\n");
  } else {
    x->can_sleep = 1;
    x->running = 1;

    wr32(x->op, XHCI_USBSTS, STS_EINT);
    wr32(x->rt, XHCI_IR0 + IR_IMAN, IMAN_IP | IMAN_IE);
    wr32(x->op, XHCI_USBCMD, rd32(x->op, XHCI_USBCMD) | CMD_INTE);
  }

  nxhci++;
  return 0;
}

// For GMMOS, after a panic: each controller's registers, as mapped here. Its
// micro driver resets the controller and starts again, so this is all it
// takes -- a BAR above 4 GB has no address of its own without ioremap(),
// which is not a thing to call on a dead kernel.
int
xhci_gmmos_controllers(volatile uchar **caps, int max)
{
  int i;

  for(i = 0; i < nxhci && i < max; i++)
    caps[i] = xhcis[i].cap;
  return i;
}

// ---------------------------------------------------------------------------
// Hot-plug
// ---------------------------------------------------------------------------

static void
sleep_ticks(uint n)
{
  acquire(&tickslock);
  uint start = ticks;
  while(ticks - start < n)
    sleep(&ticks, &tickslock);
  release(&tickslock);
}

// Look at every root port and bring what is on it into line with what is
// there: tear down what has gone, enumerate what has arrived.
//
// A change bit with the device still present is a device pulled out and put
// back between two looks; the slot it had is for the old one, so it goes too.
static void
scan_ports(struct xhci *x)
{
  int port;

  for(port = 1; port <= x->maxports && port < 256; port++){
    uint32 sc = rd32(x->op, XHCI_PORTSC(port));
    uint32 chg = sc & PORT_CHANGES;
    int slot = x->root_slot[port];

    // PED is write-one-to-clear as well, and writing it back would disable
    // the port -- so the change bits are acknowledged on their own.
    if(chg)
      wr32(x->op, XHCI_PORTSC(port), (sc & ~PORT_RW1C) | chg);

    if(!(sc & PORT_CCS)){
      x->port_failed[port] = 0;
      if(slot){
        kinfo("usb: port %d: unplugged\n", port);
        free_slot(x, slot);
      }
      continue;
    }
    if(slot && (chg & PORT_CSC)){
      kinfo("usb: port %d: replugged\n", port);
      free_slot(x, slot);
      slot = 0;
    }
    if(slot || x->port_failed[port])
      continue;

    // USB 2.0 7.1.7.3: give the contacts 100 ms to stop bouncing before
    // believing in the connection.
    sleep_ticks(100 / MSEC_PER_TICK);
    if(!(rd32(x->op, XHCI_PORTSC(port)) & PORT_CCS))
      continue;
    kinfo("usb: port %d: plugged in\n", port);
    if(enumerate_port(x, port) < 0)
      x->port_failed[port] = 1;
  }
}

// The hot-plug thread. It owns every enumeration after boot: devices arriving
// on root ports and on hubs, devices leaving, and the HID key repeat, which
// needs a clock.
//
// It looks at the root ports when the controller has reported a port change
// and every quarter second regardless. The quarter-second look costs a few
// register reads, and it is what makes a lost or never-delivered interrupt
// cost a delay rather than a device.
// After hibernation, from the hot-plug thread: the controller came back from a
// power cycle knowing nothing. Every device is let go as though unplugged --
// its drivers are told, its programs see it leave -- the controller is brought
// up again on the memory it already had, and the next port scan enumerates
// whatever is plugged in now. A keyboard comes back as a keyboard; a USB disk
// comes back as a new disk (what was mounted from it is gone, as on Linux when
// the device does not survive "reset-resume").
static void
xhci_reinit(struct xhci *x)
{
  x->need_resume = 0;
  x->gone = 1;
  int was_running = x->running;
  x->running = 0;
  for(int i = 1; i <= MAX_SLOTS; i++)
    if(x->slot[i].used)
      free_slot(x, i);
  for(int p = 0; p < 256; p++){
    x->root_slot[p] = 0;
    x->port_failed[p] = 0;
  }

  pci_enable(x->pci, PCI_CMD_MEMORY | PCI_CMD_BUS_MASTER);
  bios_handoff(x);
  intel_route_ports(x->pci);
  if(reset_controller(x) < 0){
    cprintf("xhci: the controller would not reset after resume\n");
    return;
  }
  for(int i = 1; i <= x->maxslots; i++)
    x->dcbaa[i] = 0;
  ring_reset(&x->cmd);
  for(int i = 0; i < RING_TRBS; i++){
    x->ev.trb[i].param = 0; x->ev.trb[i].status = 0; x->ev.trb[i].control = 0;
  }
  x->ev.deq = 0;
  x->ev.cycle = 1;
  x->cmd_done = 0;

  wr32(x->op, XHCI_CONFIG, x->maxslots);
  wr64(x->op, XHCI_DCBAAP, x->dcbaa_phys);
  wr64(x->op, XHCI_CRCR, x->cmd.phys | CRCR_RCS);
  wr32(x->rt, XHCI_IR0 + IR_ERSTSZ, 1);
  wr64(x->rt, XHCI_IR0 + IR_ERDP, x->ev.phys);
  wr64(x->rt, XHCI_IR0 + IR_ERSTBA, x->ev.erst_phys);
  wr32(x->op, XHCI_USBCMD, CMD_RS);
  for(int i = 0; i < 100 && (rd32(x->op, XHCI_USBSTS) & STS_HCH); i++)
    microdelay(1000);
  if(rd32(x->op, XHCI_USBSTS) & STS_HCH){
    cprintf("xhci: the controller would not start after resume\n");
    return;
  }
  x->gone = 0;
  if(was_running){
    x->running = 1;
    wr32(x->op, XHCI_USBSTS, STS_EINT);
    wr32(x->rt, XHCI_IR0 + IR_IMAN, IMAN_IP | IMAN_IE);
    wr32(x->op, XHCI_USBCMD, rd32(x->op, XHCI_USBCMD) | CMD_INTE);
  }
  x->port_event = 1;
  kinfo("xhci: back after resume; looking for devices\n");
}

// The PCI half of a resume, with interrupts off: only a note for the thread.
static int
xhci_resume(struct pci_dev *d)
{
  for(int i = 0; i < nxhci; i++)
    if(xhcis[i].pci == d){
      xhcis[i].gone = 1;
      xhcis[i].need_resume = 1;
    }
  return 0;
}

static void
usb_hotplug_thread(void)
{
  uint last = 0;
  int i;

  for(;;){
    sleep_ticks(1);
    uint now = ticks;
    int due = now - last >= HZ / 4;

    usb_hid_tick();

    for(i = 0; i < nxhci; i++){
      struct xhci *x = &xhcis[i];

      if(x->need_resume)
        xhci_reinit(x);

      // With no interrupt at all, nothing else reads the event ring.
      if(!x->running){
        struct trb ev;
        for(;;){
          acquire(&x->lock);
          int got = event_pop(x, &ev);
          if(got && TRB_GET_TYPE(ev.control) == TRB_XFER_EVENT)
            transfer_done(x, &ev);
          release(&x->lock);
          if(!got)
            break;
        }
      }
      if(x->port_event || due){
        x->port_event = 0;
        scan_ports(x);
      }
    }
    usb_ticks_run(due);
    usb_hub_poll();
    if(due)
      last = now;
  }
}

void
usb_hotplug_start(void)
{
  if(nxhci == 0 && usb_tick_count() == 0)
    return;
  if(kthread_create(usb_hotplug_thread, "usbhotplug") < 0)
    cprintf("usb: no hot-plug thread; only boot-time devices will work\n");
}

// Class 0x0C subclass 0x03 prog-if 0x30 is xHCI. Matching on class rather
// than on vendor/device is the whole point of a standardised controller: one
// entry covers every xHCI ever made.
static const struct pci_match xhci_match[] = {
  { PCI_ANY, PCI_ANY, PCI_CLASS_SERIAL_BUS, 0x03 },
  { 0, 0, 0, 0 },
};

const struct pci_driver xhci_driver = {
  .name  = "xhci",
  .match = xhci_match,
  .probe = xhci_probe,
  .resume = xhci_resume,
};
