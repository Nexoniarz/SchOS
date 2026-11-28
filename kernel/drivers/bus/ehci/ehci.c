// EHCI host controller driver: USB 2.0, 480 Mb/s.
//
// Written from the EHCI 1.0 specification, the way xhci.c was written from
// xHCI's. EHCI is still worth having in 2026: it is on every PC from 2002 to
// about 2015, a good few later boards keep one next to the xHCI for their rear
// ports, and a pendrive plugged into a port that is wired to it is otherwise
// simply not there.
//
// What EHCI is, in one paragraph. There are no rings and no commands. The
// controller walks two schedules in memory on its own: the *asynchronous*
// schedule, a circular list of queue heads (QHs) it visits round and round for
// control and bulk, and the *periodic* schedule, a 1024-entry frame list it
// visits once per millisecond for interrupt endpoints. A QH is one endpoint;
// hanging off it is a chain of queue element transfer descriptors (qTDs), each
// up to 20 KB of one transfer. The controller copies the next qTD into the
// QH's "overlay", runs it, writes the result back into the qTD, and moves on.
// So a transfer here is: write qTDs, point the QH at them, wait until the
// controller has marked them done.
//
// What EHCI is not: it speaks only high speed on its root ports. A full- or
// low-speed device plugged straight into one belongs to a "companion" UHCI or
// OHCI controller, and is handed to it (PORT_OWNER). SchOS has no driver for
// those, so such a device is reported and left alone. Boards from Intel's 5
// series on have no companions at all: each EHCI has a built-in "rate matching
// hub" on its single root port, and every device -- keyboard included -- sits
// behind that hub, which this driver reaches with split transactions.
//
// Isochronous transfers (webcams, audio) are not implemented: they need
// iTDs/siTDs, which nothing in the kernel asks for over EHCI yet.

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

// ---------------------------------------------------------------------------
// Registers
// ---------------------------------------------------------------------------

#define CAP_HCSPARAMS   0x04
#define CAP_HCCPARAMS   0x08

#define OP_USBCMD       0x00
#define OP_USBSTS       0x04
#define OP_USBINTR      0x08
#define OP_FRINDEX      0x0C
#define OP_CTRLDSSEG    0x10
#define OP_PERIODIC     0x14
#define OP_ASYNC        0x18
#define OP_CONFIGFLAG   0x40
#define OP_PORTSC(p)    (0x44 + 4 * ((p) - 1))

#define CMD_RS          (1 << 0)
#define CMD_HCRESET     (1 << 1)
#define CMD_PSE         (1 << 4)
#define CMD_ASE         (1 << 5)
#define CMD_IAAD        (1 << 6)
#define CMD_ITC(n)      ((uint32)(n) << 16)

#define STS_USBINT      (1 << 0)
#define STS_ERRINT      (1 << 1)
#define STS_PCD         (1 << 2)
#define STS_FLR         (1 << 3)
#define STS_HSE         (1 << 4)
#define STS_IAA         (1 << 5)
#define STS_HCH         (1 << 12)
#define STS_PSS         (1 << 14)
#define STS_ASS         (1 << 15)
// What the interrupt handler acknowledges. Not IAA: that one is polled by
// whoever rang the doorbell (async_unlink), and is never enabled as an
// interrupt, so the handler leaving it alone is what lets the poller see it.
#define STS_HANDLED     (STS_USBINT | STS_ERRINT | STS_PCD | STS_FLR | STS_HSE)

#define PS_CCS          (1 << 0)
#define PS_CSC          (1 << 1)
#define PS_PE           (1 << 2)
#define PS_PEC          (1 << 3)
#define PS_OCC          (1 << 5)
#define PS_PR           (1 << 8)
#define PS_LS(sc)       (((sc) >> 10) & 3)
#define PS_PP           (1 << 12)
#define PS_PO           (1 << 13)
// Write-one-to-clear. Writing PORTSC back as it was read would acknowledge
// every one of these by accident, so they are masked out of every write that
// is not meant to clear them.
#define PS_RW1C         (PS_CSC | PS_PEC | PS_OCC)
#define LS_K            1                   // line state K: a low-speed device

// ---------------------------------------------------------------------------
// Schedule data structures
// ---------------------------------------------------------------------------

// Link pointers: a 32-byte aligned physical address, a type, and T.
#define LP_T            1
#define LP_QH           (1 << 1)

// qTD token
#define TOK_PING        (1 << 0)
#define TOK_XACT        (1 << 3)
#define TOK_BABBLE      (1 << 4)
#define TOK_DBE         (1 << 5)
#define TOK_HALTED      (1 << 6)
#define TOK_ACTIVE      (1 << 7)
#define TOK_PID_OUT     (0 << 8)
#define TOK_PID_IN      (1 << 8)
#define TOK_PID_SETUP   (2 << 8)
#define TOK_CERR3       (3 << 10)
#define TOK_IOC         (1 << 15)
#define TOK_BYTES(n)    ((uint32)(n) << 16)
#define TOK_REMAINING(t) (((t) >> 16) & 0x7FFF)
#define TOK_TOGGLE      (1u << 31)

// QH endpoint characteristics
#define QH_ADDR(a)      ((uint32)(a))
#define QH_EP(e)        ((uint32)(e) << 8)
#define QH_EPS_FULL     (0u << 12)
#define QH_EPS_LOW      (1u << 12)
#define QH_EPS_HIGH     (2u << 12)
#define QH_DTC          (1u << 14)          // toggle from the qTD, not the QH
#define QH_HEAD         (1u << 15)          // head of the reclamation list
#define QH_MPS(m)       ((uint32)(m) << 16)
#define QH_CTRL         (1u << 27)          // a full/low-speed control endpoint
#define QH_RL(n)        ((uint32)(n) << 28)
#define QH_ADDR_MASK    0x7Fu
#define QH_MPS_MASK     (0x7FFu << 16)
// QH endpoint capabilities
#define QH_SMASK(m)     ((uint32)(m))
#define QH_CMASK(m)     ((uint32)(m) << 8)
#define QH_HUB(a)       ((uint32)(a) << 16)
#define QH_PORT(p)      ((uint32)(p) << 23)
#define QH_MULT(n)      ((uint32)(n) << 30)

// A qTD as the controller sees it (the 64-bit layout, whose extra five words a
// 32-bit controller never reads), and what we keep beside it.
struct qtd {
  volatile uint32 next;
  volatile uint32 alt;
  volatile uint32 token;
  volatile uint32 buf[5];
  volatile uint32 buf_hi[5];
  uint32 len;                               // bytes this qTD was asked for
  uint32 pad[2];
};

// A queue head: the controller's part, then ours. The controller reads 68
// bytes at most, and the software fields live past them.
struct qh {
  volatile uint32 horiz;
  volatile uint32 epchar;
  volatile uint32 epcaps;
  volatile uint32 cur;
  // The overlay: the qTD being run, copied here by the controller.
  volatile uint32 next;
  volatile uint32 alt;
  volatile uint32 token;
  volatile uint32 buf[5];
  volatile uint32 buf_hi[5];
  uint32 pad[3];
  struct qh *sw_next;                       // the same list, for us to walk
  uint32 phys;
  uint32 linked;
};

_Static_assert(sizeof(struct qtd) == 64, "qTD is 64 bytes");
_Static_assert(sizeof(struct qh) == 96, "QH is 96 bytes");

#define NEHCI       4
#define EHCI_MAXDEV 32                      // USB addresses 1..31
#define EHCI_MAXEP  16                      // endpoints beyond EP0, per device
#define NTD         8                       // qTDs per endpoint
#define TD_MAX      16384                   // bytes per qTD: 4 pages, any alignment
#define NFRAMES     1024
#define MAXPORTS    16

// One endpoint: its QH, its qTDs, and the transfer on them.
struct ehci_ep {
  struct qh  *qh;
  struct qtd *td;                           // NTD of them, contiguous
  int    addr;                              // bEndpointAddress
  int    type;                              // USB_EP_*
  int    mps;
  int    periodic;                          // in the frame list, not the async ring
  int    open;
  int    dead;                              // its device has gone
  struct usb_dev *owner;                    // completions go to its `complete`
  int    sync;                              // caller-driven (usbfs), even if interrupt

  // A standing interrupt IN transfer (HID, hub status): re-queued after every
  // completion, into `buf`.
  void  *buf;
  int    len;
  int    rearm;                             // failed: queue again on the next tick

  // The transfer on the qTDs now.
  int    busy;
  volatile int done;
  int    ntd;
  int    d0, d1;                            // the data qTDs are td[d0..d1)
  int    in, control;
  int    result;                            // 0 or -errno
  int    actual;
  int    cancel_pending;
};

struct ehci_dev {
  int    used;
  struct usb_dev dev;
  struct ehci_ep ep0;
  struct ehci_ep ep[EHCI_MAXEP];
  int    nep;
  int    parent;                            // the hub's address, 0 on a root port
  int    pport;                             // the port on that hub, or the root port
  struct usb_setup *setup;                  // DMA: the SETUP packet travels by pointer
};

struct ehci {
  struct pci_dev *pci;
  volatile uchar *cap;
  volatile uchar *op;
  int    nports, ppc, ncc, is64;
  struct spinlock lock;

  uint32 *frames;                           // the periodic frame list
  struct qh *async_head;                    // the reclamation-list head, never run
  struct qh *intr_first;                    // the periodic chain, every frame
  struct qtd *dead_td;                      // where a short packet goes to stop

  int    can_sleep;                         // probing is over
  int    running;                           // interrupts are on
  int    gone;                              // reset under us (hibernation)
  volatile int port_event;
  volatile int need_resume;

  uchar  root_dev[MAXPORTS + 1];            // address on each root port
  uchar  port_failed[MAXPORTS + 1];
  uchar  port_told[MAXPORTS + 1];           // said once why a port is not ours

  struct ehci_dev devs[EHCI_MAXDEV];        // indexed by USB address
  int    ndevices;
};

static struct ehci ehcis[NEHCI];
static int nehci;

static const struct usb_hc_ops ehci_ops;
static void free_device(struct ehci *x, int addr);
static void ehci_hotplug_tick(int due);

static inline uint32 rd32(volatile uchar *b, int off)
{ return *(volatile uint32 *)(b + off); }
static inline void wr32(volatile uchar *b, int off, uint32 v)
{ *(volatile uint32 *)(b + off) = v; }

static uint32
phys32(const void *p)
{
  // The DMA arena is carved below 4 GB (kernel/core/main.c), which is what
  // lets a 32-bit EHCI, and CTRLDSSEGMENT = 0 on a 64-bit one, reach it.
  return (uint32)dma_phys(p);
}

static const char *
speed_name(int speed)
{
  switch(speed){
  case USB_SPEED_LOW:  return "low";
  case USB_SPEED_FULL: return "full";
  case USB_SPEED_HIGH: return "high";
  default:             return "unknown";
  }
}

// ---------------------------------------------------------------------------
// Queue heads and the two schedules
// ---------------------------------------------------------------------------

static struct qh *
qh_alloc(void)
{
  struct qh *q = dma_alloc(sizeof(struct qh), 64);
  if(q == 0)
    return 0;
  q->phys  = phys32(q);
  q->horiz = LP_T;
  q->next  = LP_T;
  q->alt   = LP_T;
  return q;
}

// Fill in what the controller needs to know about an endpoint: who it is, how
// fast, how big its packets are, and -- for a full/low-speed device behind a
// high-speed hub -- which hub's transaction translator speaks to it.
static void
qh_setup(struct qh *q, struct usb_dev *dev, int epnum, int mps, int type,
         int mult)
{
  int speed = dev->speed;
  uint32 c = QH_ADDR(dev->slot) | QH_EP(epnum) | QH_MPS(mps);
  uint32 k = QH_MULT(mult < 1 ? 1 : mult);

  c |= speed == USB_SPEED_HIGH ? QH_EPS_HIGH :
       speed == USB_SPEED_LOW  ? QH_EPS_LOW  : QH_EPS_FULL;
  if(type == USB_EP_CONTROL){
    c |= QH_DTC;
    if(speed != USB_SPEED_HIGH)
      c |= QH_CTRL;
  }
  // NAK reload: let the controller retry a NAKing high-speed endpoint a few
  // times per visit. Must be 0 in the periodic schedule and through a TT.
  if(type != USB_EP_INTERRUPT && speed == USB_SPEED_HIGH)
    c |= QH_RL(4);

  if(speed != USB_SPEED_HIGH)
    k |= QH_HUB(dev->tt_slot) | QH_PORT(dev->tt_port);
  if(type == USB_EP_INTERRUPT){
    // Once a frame, in microframe 0; a split transaction's complete-splits in
    // microframes 2, 3 and 4, as EHCI 4.12.2 lays out for the simple case.
    // Polling more often than bInterval asks is allowed; the device NAKs.
    k |= QH_SMASK(0x01);
    if(speed != USB_SPEED_HIGH)
      k |= QH_CMASK(0x1C);
  }
  q->epchar = c;
  q->epcaps = k;
}

// Wait for the controller to let go of anything it read from the async
// schedule before now: ring the Interrupt on Async Advance doorbell, and see
// it answered. After this a QH taken out of the ring may be changed or freed.
// Caller holds x->lock.
static void
iaa_wait(struct ehci *x)
{
  uint32 sts = rd32(x->op, OP_USBSTS);

  if(x->gone || (sts & STS_HCH) || !(sts & STS_ASS))
    return;
  wr32(x->op, OP_USBSTS, STS_IAA);
  wr32(x->op, OP_USBCMD, rd32(x->op, OP_USBCMD) | CMD_IAAD);
  for(int i = 0; i < 20000; i++){
    if(rd32(x->op, OP_USBSTS) & STS_IAA)
      break;
    microdelay(1);
  }
  wr32(x->op, OP_USBSTS, STS_IAA);
}

// Caller holds x->lock, or is probing.
static void
async_link(struct ehci *x, struct qh *q)
{
  struct qh *h = x->async_head;

  q->horiz = h->horiz;
  q->sw_next = h->sw_next;
  __sync_synchronize();
  h->horiz = q->phys | LP_QH;
  h->sw_next = q;
  q->linked = 1;
}

static void
async_unlink(struct ehci *x, struct qh *q)
{
  struct qh *p = x->async_head;

  while(p && p->sw_next != q)
    p = p->sw_next;
  if(p == 0)
    return;
  p->horiz = q->horiz;
  p->sw_next = q->sw_next;
  q->linked = 0;
  __sync_synchronize();
  iaa_wait(x);
}

// Every frame list entry points at the first interrupt QH, and the QHs are a
// chain: each endpoint is visited every frame.
static void
frames_point(struct ehci *x, struct qh *first)
{
  uint32 v = first ? (first->phys | LP_QH) : LP_T;
  for(int i = 0; i < NFRAMES; i++)
    x->frames[i] = v;
}

static void
periodic_link(struct ehci *x, struct qh *q)
{
  q->horiz = x->intr_first ? (x->intr_first->phys | LP_QH) : LP_T;
  q->sw_next = x->intr_first;
  __sync_synchronize();
  x->intr_first = q;
  frames_point(x, q);
  q->linked = 1;
}

// The periodic schedule has no doorbell. A QH out of the chain is safe once
// the controller has moved on by a whole frame or two, so wait for that.
static void
periodic_wait(struct ehci *x)
{
  if(x->gone || !(rd32(x->op, OP_USBSTS) & STS_PSS))
    return;
  uint32 f0 = rd32(x->op, OP_FRINDEX);
  for(int i = 0; i < 5000; i++){
    if(((rd32(x->op, OP_FRINDEX) - f0) & 0x3FFF) >= 16)
      return;
    microdelay(1);
  }
}

static void
periodic_unlink(struct ehci *x, struct qh *q)
{
  if(x->intr_first == q){
    x->intr_first = q->sw_next;
    frames_point(x, x->intr_first);
  } else {
    struct qh *p = x->intr_first;
    while(p && p->sw_next != q)
      p = p->sw_next;
    if(p == 0)
      return;
    p->horiz = q->horiz;
    p->sw_next = q->sw_next;
  }
  q->linked = 0;
  __sync_synchronize();
  periodic_wait(x);
}

static void
ep_link(struct ehci *x, struct ehci_ep *ep)
{
  if(ep->qh->linked)
    return;
  if(ep->periodic)
    periodic_link(x, ep->qh);
  else
    async_link(x, ep->qh);
}

static void
ep_unlink(struct ehci *x, struct ehci_ep *ep)
{
  if(!ep->qh || !ep->qh->linked)
    return;
  if(ep->periodic)
    periodic_unlink(x, ep->qh);
  else
    async_unlink(x, ep->qh);
}

// Take whatever the controller is doing on this endpoint away from it: out of
// the schedule, every qTD inactive, the overlay idle with its data toggle
// kept, and back in. For a timeout and a cancel. Caller holds x->lock.
static void
ep_quiesce(struct ehci *x, struct ehci_ep *ep)
{
  int was = ep->qh->linked;

  ep_unlink(x, ep);
  for(int i = 0; i < NTD; i++)
    ep->td[i].token = 0;
  ep->qh->next  = LP_T;
  ep->qh->alt   = LP_T;
  ep->qh->token &= TOK_TOGGLE;
  __sync_synchronize();
  if(was && !ep->dead)
    ep_link(x, ep);
}

// ---------------------------------------------------------------------------
// Transfers
// ---------------------------------------------------------------------------

static void
td_fill(struct qtd *td, uint32 phys, int len, uint32 token)
{
  td->buf[0] = phys;
  for(int k = 1; k < 5; k++)
    td->buf[k] = (phys & ~0xFFFu) + 4096u * k;
  for(int k = 0; k < 5; k++)
    td->buf_hi[k] = 0;
  td->len   = len;
  td->token = token | TOK_BYTES(len) | TOK_CERR3 | TOK_ACTIVE;
}

// Hand the qTDs to the controller. The overlay is made idle and pointed at
// the first one; the controller fetches it the next time it visits the QH.
// The data toggle stays in the overlay for bulk and interrupt (QH_DTC clear),
// so it is carried over from the last transfer. Caller holds x->lock.
static void
ep_start(struct ehci_ep *ep)
{
  struct qh *q = ep->qh;

  ep->done = 0;
  ep->result = 0;
  ep->actual = 0;
  ep->busy = 1;
  q->alt = LP_T;
  q->token &= TOK_TOGGLE;                   // not active, not halted
  __sync_synchronize();
  q->next = phys32(&ep->td[0]);
  __sync_synchronize();
}

// Has the controller finished with the qTDs? Fills in result and actual if it
// has. A short packet on an IN stage ends the transfer early: the controller
// took the qTD's alternate pointer, to the status stage of a control transfer
// or to dead_td for anything else, and the qTDs after it stay active.
static int
ep_check(struct ehci_ep *ep)
{
  int actual = 0;

  for(int i = 0; i < ep->ntd; i++){
    uint32 tok = ep->td[i].token;

    if(tok & TOK_HALTED){
      if(i >= ep->d0 && i < ep->d1)
        actual += ep->td[i].len - TOK_REMAINING(tok);
      ep->result = (tok & TOK_BABBLE) ? -EOVERFLOW :
                   (tok & (TOK_DBE | TOK_XACT)) ? -EPROTO : -EPIPE;
      ep->actual = actual;
      return 1;
    }
    if(tok & TOK_ACTIVE)
      return 0;
    if(i >= ep->d0 && i < ep->d1){
      int rem = TOK_REMAINING(tok);
      actual += ep->td[i].len - rem;
      if(rem && ep->in){
        if(ep->control){
          i = ep->ntd - 2;                  // on to the status stage
          continue;
        }
        break;
      }
    }
  }
  ep->result = 0;
  ep->actual = actual;
  return 1;
}

static int queue_in_locked(struct ehci *x, struct ehci_ep *ep);

// Look at every transfer in flight. From the interrupt handler, the tick, and
// a polling waiter. Caller holds x->lock.
static void
scan(struct ehci *x)
{
  for(int a = 1; a < EHCI_MAXDEV; a++){
    struct ehci_dev *d = &x->devs[a];
    if(!d->used)
      continue;
    for(int i = -1; i < d->nep; i++){
      struct ehci_ep *ep = i < 0 ? &d->ep0 : &d->ep[i];
      if(!ep->qh || !ep->busy || ep->done || ep->dead)
        continue;
      if(!ep_check(ep))
        continue;
      if(ep->type == USB_EP_INTERRUPT && !ep->sync){
        struct usb_dev *u = ep->owner ? ep->owner : &d->dev;
        ep->busy = 0;
        if(ep->result == 0){
          if(ep->actual > 0 && u->complete)
            u->complete(u, ep->buf, ep->actual);
          if(!ep->busy)
            queue_in_locked(x, ep);
        } else
          ep->rearm = 1;                    // not at once: a stall would storm
        continue;
      }
      ep->done = 1;
      if(x->can_sleep)
        wakeup(ep);
    }
  }
}

// Wait for the transfer on `ep` to finish: 0, or -ETIMEDOUT / -ENODEV.
// `ms` 0 is no time limit. Caller holds x->lock.
static int
ep_wait(struct ehci *x, struct ehci_ep *ep, int ms)
{
  uint deadline = ms ? ticks + (uint)(ms / MSEC_PER_TICK) + 2 : 0;
  int us = 0;

  if(deadline == 0 && ms)
    deadline = 1;
  for(;;){
    if(!ep->done && ep_check(ep))
      ep->done = 1;
    if(ep->done)
      return 0;
    if(ep->dead)
      return -ENODEV;
    if(!x->can_sleep){
      // Still probing: no scheduler to sleep into. Spin.
      if(ms && us >= ms * 1000)
        return -ETIMEDOUT;
      release(&x->lock);
      microdelay(10);
      us += 10;
      acquire(&x->lock);
      continue;
    }
    if(deadline && (int)(ticks - deadline) >= 0)
      return -ETIMEDOUT;
    // With an interrupt, the handler wakes us. Without one, look again on
    // every tick.
    uint d = x->running ? deadline : ticks + 1;
    if(d == 0 && !x->running)
      d = 1;
    sleep_until(ep, &x->lock, d);
  }
}

// One at a time on an endpoint. Caller holds x->lock. 0, or -1 if the
// endpoint is busy and we cannot sleep to wait for it.
static int
ep_acquire(struct ehci *x, struct ehci_ep *ep)
{
  while(ep->busy && !ep->dead){
    if(!x->can_sleep)
      return -1;
    sleep(ep, &x->lock);
  }
  return ep->dead ? -1 : 0;
}

static void
ep_release(struct ehci *x, struct ehci_ep *ep)
{
  ep->busy = 0;
  if(x->can_sleep)
    wakeup(ep);
}

// Lay `len` bytes at `phys` out over qTDs from td[i], each with `pid`. The
// chunk size is a multiple of every max packet size, so a qTD never ends in
// the middle of a packet. Returns the index after the last, or -1.
static int
fill_data(struct ehci_ep *ep, int i, uint32 phys, int len, uint32 pid,
          uint32 toggle)
{
  int off = 0;

  do {
    int n = len - off > TD_MAX ? TD_MAX : len - off;
    if(i >= NTD)
      return -1;
    td_fill(&ep->td[i], phys + off, n, pid | toggle);
    off += n;
    i++;
  } while(off < len);
  return i;
}

// Chain td[0..n) together and set where a short packet goes.
static void
chain(struct ehci *x, struct ehci_ep *ep, int n, uint32 short_to)
{
  for(int i = 0; i < n; i++){
    ep->td[i].next = i + 1 < n ? phys32(&ep->td[i + 1]) : LP_T;
    ep->td[i].alt  = (i >= ep->d0 && i < ep->d1 && ep->in) ? short_to : LP_T;
  }
  (void)x;
}

static struct ehci_dev *
devof(struct usb_dev *u)
{
  struct ehci *x = u->hc;
  if(u->slot <= 0 || u->slot >= EHCI_MAXDEV)
    return 0;
  struct ehci_dev *d = &x->devs[u->slot];
  return d->used ? d : 0;
}

static struct ehci_ep *
find_ep(struct ehci_dev *d, int addr)
{
  for(int i = 0; i < d->nep; i++)
    if(d->ep[i].qh && d->ep[i].addr == addr)
      return &d->ep[i];
  return 0;
}

// A control transfer: SETUP, an optional data stage, and a status stage in
// the other direction. Toggles come from the qTDs (QH_DTC): 0 for SETUP, 1
// for the first data packet and for the status stage. Returns 0 or -1, as
// xhci.c's does: a short reply is not a failure.
static int
ehci_control(struct usb_dev *u, struct usb_setup *s, void *buf, int len)
{
  struct ehci *x = u->hc;
  struct ehci_dev *d = devof(u);
  struct ehci_ep *ep;
  int in = (s->bmRequestType & USB_DIR_IN) != 0;
  int n, rc;

  if(d == 0 || (len > 0 && buf == 0))
    return -1;
  ep = &d->ep0;
  acquire(&x->lock);
  if(ep_acquire(x, ep) < 0){
    release(&x->lock);
    return -1;
  }
  *d->setup = *s;
  ep->control = 1;
  ep->in = in;
  td_fill(&ep->td[0], phys32(d->setup), 8, TOK_PID_SETUP);
  ep->d0 = 1;
  n = 1;
  if(len > 0){
    n = fill_data(ep, 1, phys32(buf), len, in ? TOK_PID_IN : TOK_PID_OUT,
                  TOK_TOGGLE);
    if(n < 0 || n >= NTD){
      ep_release(x, ep);
      release(&x->lock);
      return -1;
    }
  }
  ep->d1 = n;
  td_fill(&ep->td[n], 0, 0,
          ((len == 0 || !in) ? TOK_PID_IN : TOK_PID_OUT) | TOK_TOGGLE | TOK_IOC);
  ep->ntd = n + 1;
  chain(x, ep, ep->ntd, phys32(&ep->td[n]));
  ep_start(ep);

  rc = ep_wait(x, ep, 3000);
  if(rc < 0){
    if(rc == -ETIMEDOUT)
      cprintf("ehci: control transfer timed out (address %d, request 0x%x)\n",
              u->slot, s->bRequest);
    ep_quiesce(x, ep);
  } else
    rc = ep->result;
  ep_release(x, ep);
  release(&x->lock);

  if(rc == -EPIPE)
    kinfo("ehci: address %d stalled request 0x%x (type 0x%x, value 0x%x)\n",
          u->slot, s->bRequest, s->bmRequestType, s->wValue);
  else if(rc < 0 && rc != -ETIMEDOUT && rc != -ENODEV)
    cprintf("ehci: control transfer failed, %d (address %d, request 0x%x)\n",
            rc, u->slot, s->bRequest);
  return rc < 0 ? -1 : 0;
}

// One bulk or interrupt transfer, synchronously, of any length: as many
// rounds of up to NTD qTDs as it takes, stopping at a short packet. Returns
// 0 or -errno, and the bytes moved in *actual. Caller holds x->lock and has
// the endpoint.
static int
run_xfer(struct ehci *x, struct ehci_ep *ep, void *buf, int len, int ms,
         int *actual)
{
  int in = USB_EP_IS_IN(ep->addr);
  uint32 phys = len ? phys32(buf) : 0;
  int total = 0, rc = 0;

  *actual = 0;
  if(ep->cancel_pending){
    ep->cancel_pending = 0;
    return -ENOENT;
  }
  do {
    int chunk = len - total;
    if(chunk > NTD * TD_MAX)
      chunk = NTD * TD_MAX;
    ep->control = 0;
    ep->in = in;
    ep->d0 = 0;
    ep->d1 = fill_data(ep, 0, phys + total, chunk,
                       in ? TOK_PID_IN : TOK_PID_OUT, 0);
    ep->ntd = ep->d1;
    ep->td[ep->ntd - 1].token |= TOK_IOC;
    chain(x, ep, ep->ntd, phys32(x->dead_td));
    ep_start(ep);
    rc = ep_wait(x, ep, ms);
    if(rc < 0){
      ep_quiesce(x, ep);
      break;
    }
    total += ep->actual;
    rc = ep->result;
    if(rc < 0 || ep->actual < chunk)
      break;
  } while(total < len);
  *actual = total;
  return rc;
}

static int
sync_xfer(struct usb_dev *u, int ep_addr, void *buf, int len, int ms,
          int *actual)
{
  struct ehci *x = u->hc;
  struct ehci_dev *d = devof(u);
  struct ehci_ep *ep;
  int rc;

  *actual = 0;
  if(d == 0)
    return -ENODEV;
  if(len > 0 && buf == 0)
    return -EINVAL;
  acquire(&x->lock);
  ep = find_ep(d, ep_addr);
  if(ep == 0 || !ep->open){
    release(&x->lock);
    return -ENODEV;
  }
  if(ep_acquire(x, ep) < 0){
    release(&x->lock);
    return -ENODEV;
  }
  rc = run_xfer(x, ep, buf, len, ms, actual);
  ep_release(x, ep);
  release(&x->lock);
  return rc;
}

// The storage driver's transfer: bytes, or -errno (-EPIPE for a stall). A
// stick that stops answering costs half a minute, not the machine.
static int
ehci_bulk(struct usb_dev *u, int ep_addr, void *buf, int len)
{
  int actual;
  int rc = sync_xfer(u, ep_addr, buf, len, 30000, &actual);

  if(rc == -ETIMEDOUT)
    cprintf("ehci: bulk transfer on ep 0x%x timed out\n", ep_addr);
  else if(rc < 0 && rc != -EPIPE && rc != -ENODEV)
    cprintf("ehci: bulk transfer on ep 0x%x failed, %d\n", ep_addr, rc);
  return rc < 0 ? rc : actual;
}

// usbfs: no time limit, a program cancels what it no longer wants.
static int
ehci_xfer(struct usb_dev *u, int ep_addr, void *buf, int len, int *actual)
{
  return sync_xfer(u, ep_addr, buf, len, 0, actual);
}

// The standing interrupt transfer. Caller holds x->lock.
static int
queue_in_locked(struct ehci *x, struct ehci_ep *ep)
{
  if(!ep->open || ep->dead || ep->busy || ep->buf == 0)
    return ep->busy ? 0 : -1;
  ep->control = 0;
  ep->in = 1;
  ep->d0 = 0;
  ep->d1 = 1;
  ep->ntd = 1;
  ep->rearm = 0;
  td_fill(&ep->td[0], phys32(ep->buf), ep->len, TOK_PID_IN | TOK_IOC);
  chain(x, ep, 1, LP_T);
  ep_start(ep);
  return 0;
}

static int
ehci_queue_in(struct usb_dev *u, int ep_addr, void *buf, int len)
{
  struct ehci *x = u->hc;
  struct ehci_dev *d = devof(u);
  struct ehci_ep *ep;
  int rc;

  (void)buf; (void)len;                     // always into the endpoint's own
  if(d == 0)
    return -1;
  acquire(&x->lock);
  ep = find_ep(d, ep_addr);
  rc = (ep && ep->type == USB_EP_INTERRUPT && !ep->sync) ?
       queue_in_locked(x, ep) : -1;
  release(&x->lock);
  return rc;
}

// ---------------------------------------------------------------------------
// Endpoints
// ---------------------------------------------------------------------------

static int
ep_alloc(struct ehci_ep *ep)
{
  ep->qh = qh_alloc();
  ep->td = dma_alloc(sizeof(struct qtd) * NTD, 64);
  if(ep->qh == 0 || ep->td == 0){
    if(ep->qh) dma_free(ep->qh, sizeof(struct qh));
    if(ep->td) dma_free(ep->td, sizeof(struct qtd) * NTD);
    ep->qh = 0;
    ep->td = 0;
    return -1;
  }
  return 0;
}

static void
ep_free(struct ehci_ep *ep)
{
  if(ep->qh) dma_free(ep->qh, sizeof(struct qh));
  if(ep->td) dma_free(ep->td, sizeof(struct qtd) * NTD);
  if(ep->buf) dma_free(ep->buf, ep->len);
  ep->qh = 0;
  ep->td = 0;
  ep->buf = 0;
  ep->open = 0;
}

static int
open_ep(struct usb_dev *u, const struct usb_endpoint_desc *epd, int sync)
{
  struct ehci *x = u->hc;
  struct ehci_dev *d = devof(u);
  int type = USB_EP_XFERTYPE(epd->bmAttributes);
  struct ehci_ep *ep, nep;
  int mps = epd->wMaxPacketSize & 0x7FF;
  int mult = ((epd->wMaxPacketSize >> 11) & 3) + 1;

  if(d == 0)
    return -1;
  if(type != USB_EP_BULK && type != USB_EP_INTERRUPT){
    cprintf("ehci: endpoint 0x%x: only bulk and interrupt are supported\n",
            epd->bEndpointAddress);
    return -1;
  }

  // Opened before: hand it to whoever is asking now.
  acquire(&x->lock);
  ep = find_ep(d, epd->bEndpointAddress);
  if(ep && ep->open){
    ep->owner = u;
    if(sync && !ep->sync && ep->busy && ep->type == USB_EP_INTERRUPT){
      ep_quiesce(x, ep);                    // the standing transfer goes
      ep->busy = 0;
    }
    ep->sync = sync;
    release(&x->lock);
    if(!sync && ep->type == USB_EP_INTERRUPT && USB_EP_IS_IN(ep->addr) &&
       ep->buf == 0){
      void *b = dma_alloc(ep->len, 64);
      if(b == 0)
        return -1;
      acquire(&x->lock);
      if(ep->buf == 0) ep->buf = b; else dma_free(b, ep->len);
      release(&x->lock);
    }
    return 0;
  }
  release(&x->lock);

  memset(&nep, 0, sizeof nep);
  if(ep_alloc(&nep) < 0)
    return -1;
  nep.addr = epd->bEndpointAddress;
  nep.type = type;
  nep.mps = mps ? mps : 8;
  nep.len = nep.mps * (type == USB_EP_INTERRUPT && u->speed == USB_SPEED_HIGH ? mult : 1);
  nep.periodic = type == USB_EP_INTERRUPT;
  nep.owner = u;
  nep.sync = sync;
  if(!sync && type == USB_EP_INTERRUPT && USB_EP_IS_IN(nep.addr)){
    nep.buf = dma_alloc(nep.len, 64);
    if(nep.buf == 0){
      ep_free(&nep);
      return -1;
    }
  }
  qh_setup(nep.qh, &d->dev, USB_EP_NUM(nep.addr), nep.mps, type,
           type == USB_EP_INTERRUPT ? mult : 1);
  nep.open = 1;

  acquire(&x->lock);
  ep = 0;
  for(int i = 0; i < d->nep; i++)
    if(d->ep[i].qh == 0 && !d->ep[i].busy){ ep = &d->ep[i]; break; }
  if(ep == 0 && d->nep < EHCI_MAXEP)
    ep = &d->ep[d->nep++];
  if(ep == 0 || !d->used){
    release(&x->lock);
    ep_free(&nep);
    return -1;
  }
  *ep = nep;
  ep_link(x, ep);
  release(&x->lock);
  return 0;
}

static int
ehci_open_ep(struct usb_dev *u, const struct usb_endpoint_desc *epd)
{
  return open_ep(u, epd, 0);
}

static int
ehci_claim_ep(struct usb_dev *u, const struct usb_endpoint_desc *epd,
              const uchar *ss_companion)
{
  (void)ss_companion;
  return open_ep(u, epd, 1);
}

static int
ehci_cancel(struct usb_dev *u, int ep_addr)
{
  struct ehci *x = u->hc;
  struct ehci_dev *d = devof(u);
  struct ehci_ep *ep;

  if(d == 0)
    return -ENODEV;
  acquire(&x->lock);
  ep = find_ep(d, ep_addr);
  if(ep == 0){
    release(&x->lock);
    return -ENODEV;
  }
  if(ep->busy && !ep->done){
    ep_quiesce(x, ep);
    ep_check(ep);                           // what did arrive, it keeps
    ep->result = -ENOENT;
    ep->done = 1;
    if(x->can_sleep)
      wakeup(ep);
  } else if(!ep->busy)
    ep->cancel_pending = 1;
  release(&x->lock);
  return 0;
}

// Out of a halt: the device's toggle went back to DATA0 with its
// CLEAR_FEATURE(ENDPOINT_HALT), so ours does too.
static int
ehci_reset_ep(struct usb_dev *u, int ep_addr)
{
  struct ehci *x = u->hc;
  struct ehci_dev *d = devof(u);
  struct ehci_ep *ep;

  if(d == 0)
    return -1;
  acquire(&x->lock);
  ep = find_ep(d, ep_addr);
  if(ep == 0){
    release(&x->lock);
    return -1;
  }
  if(ep->busy)
    ep_quiesce(x, ep);
  ep->qh->next = LP_T;
  ep->qh->alt = LP_T;
  ep->qh->token = 0;
  ep->cancel_pending = 0;
  __sync_synchronize();
  release(&x->lock);
  return 0;
}

static int
ehci_drop_ep(struct usb_dev *u, int ep_addr)
{
  struct ehci *x = u->hc;
  struct ehci_dev *d = devof(u);
  struct ehci_ep *ep, old;

  if(d == 0)
    return -1;
  acquire(&x->lock);
  ep = find_ep(d, ep_addr);
  if(ep == 0 || ep->busy){
    release(&x->lock);
    return ep ? -1 : 0;
  }
  ep_unlink(x, ep);
  old = *ep;
  memset(ep, 0, sizeof *ep);
  release(&x->lock);
  ep_free(&old);
  return 0;
}

static int
ehci_set_hub(struct usb_dev *u, int nports, int mtt)
{
  // Nothing to tell the controller: a device behind this hub names it in its
  // own QH (hub address and port) when it is full or low speed.
  (void)u; (void)nports; (void)mtt;
  return 0;
}

// ---------------------------------------------------------------------------
// Enumeration
// ---------------------------------------------------------------------------

static int
get_descriptor(struct usb_dev *u, int type, void *buf, int len)
{
  struct usb_setup s;
  s.bmRequestType = USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE;
  s.bRequest = USB_REQ_GET_DESCRIPTOR;
  s.wValue = (uint16)(type << 8);
  s.wIndex = 0;
  s.wLength = (uint16)len;
  return ehci_control(u, &s, buf, len);
}

// EP0's QH, changed in place: out of the ring, rewritten, back in.
static void
ep0_retarget(struct ehci *x, struct ehci_dev *d, int addr, int mps)
{
  acquire(&x->lock);
  ep_unlink(x, &d->ep0);
  d->ep0.qh->epchar = (d->ep0.qh->epchar & ~(QH_ADDR_MASK | QH_MPS_MASK)) |
                      QH_ADDR(addr) | QH_MPS(mps);
  d->ep0.mps = mps;
  ep_link(x, &d->ep0);
  release(&x->lock);
}

// Bring up one device at address 0, wherever it is. Returns its address, or
// -1 having freed everything it took.
static int
attach_device(struct ehci *x, const struct usb_dev *proto, int parent,
              int pport)
{
  struct usb_device_desc *desc = 0;
  struct ehci_dev *d;
  struct usb_setup s;
  int addr, mps0;

  for(addr = 1; addr < EHCI_MAXDEV; addr++)
    if(!x->devs[addr].used)
      break;
  if(addr == EHCI_MAXDEV){
    cprintf("ehci: %d devices already; this one is not used\n", EHCI_MAXDEV - 1);
    return -1;
  }
  d = &x->devs[addr];
  acquire(&x->lock);
  memset(d, 0, sizeof *d);
  d->used = 1;
  release(&x->lock);
  d->parent = parent;
  d->pport = pport;
  d->dev = *proto;
  d->dev.ops = &ehci_ops;
  d->dev.hc = x;
  d->dev.in_use = 0;                        // not the core's until usb_attach

  d->setup = dma_alloc(64, 64);
  desc = dma_alloc(64, 64);
  if(d->setup == 0 || desc == 0 || ep_alloc(&d->ep0) < 0)
    goto fail;

  // EP0 at address 0 until SET_ADDRESS. A high-speed device's EP0 is always
  // 64 bytes; a full- or low-speed one's is 8 until its descriptor says.
  mps0 = proto->speed == USB_SPEED_HIGH ? 64 : 8;
  d->dev.slot = 0;
  qh_setup(d->ep0.qh, &d->dev, 0, mps0, USB_EP_CONTROL, 1);
  d->dev.slot = addr;                       // the ops find the device by it
  d->ep0.type = USB_EP_CONTROL;
  d->ep0.addr = 0;
  d->ep0.mps = mps0;
  d->ep0.open = 1;
  d->ep0.owner = &d->dev;
  acquire(&x->lock);
  ep_link(x, &d->ep0);
  release(&x->lock);

  if(get_descriptor(&d->dev, USB_DT_DEVICE, desc, 8) < 0){
    // One more try, after a moment: some sticks are slow to wake.
    microdelay(100000);
    if(get_descriptor(&d->dev, USB_DT_DEVICE, desc, 8) < 0)
      goto fail;
  }
  if(desc->bMaxPacketSize0 == 8 || desc->bMaxPacketSize0 == 16 ||
     desc->bMaxPacketSize0 == 32 || desc->bMaxPacketSize0 == 64)
    mps0 = desc->bMaxPacketSize0;

  s.bmRequestType = USB_DIR_OUT | USB_TYPE_STANDARD | USB_RECIP_DEVICE;
  s.bRequest = USB_REQ_SET_ADDRESS;
  s.wValue = (uint16)addr;
  s.wIndex = 0;
  s.wLength = 0;
  if(ehci_control(&d->dev, &s, 0, 0) < 0){
    cprintf("ehci: device on port %d would not take address %d\n",
            proto->port, addr);
    goto fail;
  }
  microdelay(10000);                        // SET_ADDRESS recovery, 2 ms and then some
  ep0_retarget(x, d, addr, mps0);

  if(get_descriptor(&d->dev, USB_DT_DEVICE, desc, sizeof(*desc)) < 0)
    goto fail;

  kinfo("usb: ehci port %d%s address %d %x:%x, %s speed\n",
        proto->port, proto->route ? " (via hub)" : "", addr,
        desc->idVendor, desc->idProduct, speed_name(proto->speed));
  d->dev.desc = *desc;
  dma_free(desc, 64);
  x->ndevices++;
  d->dev.in_use = 1;
  usb_attach(&d->dev);
  return addr;

fail:
  if(desc)
    dma_free(desc, 64);
  free_device(x, addr);
  return -1;
}

// A device, gone: the devices behind it first, then its endpoints out of the
// schedules -- so the controller has let go of them -- then anyone waiting on
// one told, then its drivers, and only then its memory.
static void
free_device(struct ehci *x, int addr)
{
  struct ehci_dev *d = &x->devs[addr];

  if(!d->used)
    return;
  for(int a = 1; a < EHCI_MAXDEV; a++)
    if(a != addr && x->devs[a].used && x->devs[a].parent == addr)
      free_device(x, a);

  acquire(&x->lock);
  for(int i = -1; i < d->nep; i++){
    struct ehci_ep *ep = i < 0 ? &d->ep0 : &d->ep[i];
    if(!ep->qh)
      continue;
    ep_unlink(x, ep);
    ep->dead = 1;
    if(ep->busy && ep->type == USB_EP_INTERRUPT && !ep->sync)
      ep->busy = 0;                         // a standing transfer has no waiter
    else if(ep->busy){
      ep->result = -ENODEV;
      ep->done = 1;
    }
    if(x->can_sleep)
      wakeup(ep);
  }
  release(&x->lock);

  if(d->dev.in_use){
    usb_detach(&d->dev);
    x->ndevices--;
  }

  // A waiter woken above may still be on its way out of an endpoint; it
  // leaves through ep_release, which takes the lock we take here.
  acquire(&x->lock);
  for(int i = -1; i < d->nep; i++){
    struct ehci_ep *ep = i < 0 ? &d->ep0 : &d->ep[i];
    while(ep->busy && x->can_sleep)
      sleep(ep, &x->lock);
  }
  release(&x->lock);

  for(int i = -1; i < d->nep; i++)
    ep_free(i < 0 ? &d->ep0 : &d->ep[i]);
  if(d->setup)
    dma_free(d->setup, 64);
  for(int p = 1; p <= MAXPORTS; p++)
    if(x->root_dev[p] == addr)
      x->root_dev[p] = 0;
  acquire(&x->lock);
  memset(d, 0, sizeof *d);
  release(&x->lock);
}

// From the hub driver: something on a hub's downstream port.
static void
ehci_attach(struct usb_dev *hub, int hub_port, int speed)
{
  struct ehci *x = hub->hc;
  struct usb_dev proto;

  memset(&proto, 0, sizeof proto);
  proto.port  = hub->port;
  proto.speed = speed;
  proto.tier  = hub->tier + 1;
  if(proto.tier > 5){
    cprintf("usb: device too deep in the hub tree to address\n");
    return;
  }
  proto.route = hub->route | (((uint32)hub_port & 0xF) << (4 * (proto.tier - 1)));

  // A full- or low-speed device is reached through the transaction translator
  // of the nearest high-speed hub above it.
  if(speed == USB_SPEED_LOW || speed == USB_SPEED_FULL){
    if(hub->speed == USB_SPEED_HIGH){
      proto.tt_slot = hub->slot;
      proto.tt_port = hub_port;
    } else {
      proto.tt_slot = hub->tt_slot;
      proto.tt_port = hub->tt_port;
    }
  }
  attach_device(x, &proto, hub->slot, hub_port);
}

static void
ehci_detach(struct usb_dev *hub, int hub_port)
{
  struct ehci *x = hub->hc;

  for(int a = 1; a < EHCI_MAXDEV; a++)
    if(x->devs[a].used && x->devs[a].parent == hub->slot &&
       x->devs[a].pport == hub_port){
      kinfo("usb: ehci address %d unplugged from hub %d port %d\n",
            a, hub->slot, hub_port);
      free_device(x, a);
    }
}

// A full- or low-speed device on a root port is the companion controller's.
static int
release_port(struct ehci *x, int port, const char *what)
{
  uint32 sc = rd32(x->op, OP_PORTSC(port));

  if(x->ncc == 0){
    if(!x->port_told[port])
      cprintf("ehci: port %d: a %s-speed device, and this controller has no "
              "companion to hand it to\n", port, what);
    x->port_told[port] = 1;
    return -1;
  }
  if(!x->port_told[port])
    kinfo("ehci: port %d: a %s-speed device; handed to the companion "
          "controller\n", port, what);
  x->port_told[port] = 1;
  wr32(x->op, OP_PORTSC(port), (sc & ~PS_RW1C) | PS_PO);
  return 0;
}

// Reset a root port and bring up what is on it. The address, 0 if there is
// nothing of ours there, -1 if something is and it would not enumerate.
static int
enumerate_port(struct ehci *x, int port)
{
  uint32 sc = rd32(x->op, OP_PORTSC(port));
  struct usb_dev proto;
  int addr, i;

  if(!(sc & PS_CCS) || (sc & PS_PO))
    return 0;
  if(PS_LS(sc) == LS_K)
    return release_port(x, port, "low");

  // Reset: PR for 50 ms (USB 2.0 7.1.7.5), then clear it and wait for the
  // controller to finish. A high-speed device comes out of it enabled; a
  // full-speed one does not, and is not ours.
  wr32(x->op, OP_PORTSC(port), (sc & ~(PS_RW1C | PS_PE)) | PS_PR);
  microdelay(50000);
  sc = rd32(x->op, OP_PORTSC(port));
  wr32(x->op, OP_PORTSC(port), sc & ~(PS_RW1C | PS_PR));
  for(i = 0; i < 100; i++){
    microdelay(1000);
    if(!(rd32(x->op, OP_PORTSC(port)) & PS_PR))
      break;
  }
  microdelay(2000);
  sc = rd32(x->op, OP_PORTSC(port));
  if(sc & PS_PR){
    cprintf("ehci: port %d would not come out of reset\n", port);
    return -1;
  }
  if(!(sc & PS_CCS))
    return 0;
  if(!(sc & PS_PE))
    return release_port(x, port, "full");
  microdelay(10000);                        // TRSTRCY

  memset(&proto, 0, sizeof proto);
  proto.port  = port;
  proto.speed = USB_SPEED_HIGH;
  addr = attach_device(x, &proto, 0, port);
  if(addr > 0)
    x->root_dev[port] = addr;
  return addr;
}

// ---------------------------------------------------------------------------
// Controller bring-up
// ---------------------------------------------------------------------------

// Take the controller from the firmware, which has been driving it from SMM
// for the boot menu's keyboard: set OS Owned, wait for BIOS Owned to clear,
// and turn its SMIs off. Overruled after a second if it does not answer.
static void
bios_handoff(struct ehci *x, int eecp)
{
  struct pci_dev *d = x->pci;

  for(int n = 0; eecp >= 0x40 && n < 16; n++){
    uint32 v = pci_read32(d->bus, d->slot, d->func, (uint8)eecp);
    if((v & 0xFF) == 1){
      if(v & (1u << 16)){
        pci_write32(d->bus, d->slot, d->func, (uint8)eecp, v | (1u << 24));
        int i;
        for(i = 0; i < 1000; i++){
          if(!(pci_read32(d->bus, d->slot, d->func, (uint8)eecp) & (1u << 16)))
            break;
          microdelay(1000);
        }
        if(i == 1000){
          kinfo("ehci: firmware would not hand over; taking it anyway\n");
          v = pci_read32(d->bus, d->slot, d->func, (uint8)eecp);
          pci_write32(d->bus, d->slot, d->func, (uint8)eecp,
                      (v & ~(1u << 16)) | (1u << 24));
        } else
          kinfo("ehci: firmware handed the controller over\n");
      } else
        pci_write32(d->bus, d->slot, d->func, (uint8)eecp, v | (1u << 24));
      // USBLEGCTLSTS: no SMIs, and the pending ones acknowledged.
      pci_write32(d->bus, d->slot, d->func, (uint8)(eecp + 4), 0xE0000000u);
      return;
    }
    eecp = (v >> 8) & 0xFF;
  }
}

static int
reset_controller(struct ehci *x)
{
  int i;

  wr32(x->op, OP_USBINTR, 0);
  wr32(x->op, OP_USBCMD, rd32(x->op, OP_USBCMD) & ~CMD_RS);
  for(i = 0; i < 100 && !(rd32(x->op, OP_USBSTS) & STS_HCH); i++)
    microdelay(1000);
  if(!(rd32(x->op, OP_USBSTS) & STS_HCH)){
    cprintf("ehci: controller would not halt\n");
    return -1;
  }
  wr32(x->op, OP_USBCMD, CMD_HCRESET);
  for(i = 0; i < 500 && (rd32(x->op, OP_USBCMD) & CMD_HCRESET); i++)
    microdelay(1000);
  if(rd32(x->op, OP_USBCMD) & CMD_HCRESET){
    cprintf("ehci: controller would not reset\n");
    return -1;
  }
  return 0;
}

// The async head: a QH that is never run (halted, no qTDs), pointing at
// itself, and marked as the head so the controller can tell when it has been
// all the way round.
static void
init_head(struct ehci *x)
{
  struct qh *h = x->async_head;

  h->horiz  = h->phys | LP_QH;
  h->sw_next = 0;
  h->epchar = QH_HEAD | QH_EPS_HIGH;
  h->epcaps = QH_MULT(1);
  h->cur    = 0;
  h->next   = LP_T;
  h->alt    = LP_T;
  h->token  = TOK_HALTED;
  h->linked = 1;
  x->intr_first = 0;
  frames_point(x, 0);
  x->dead_td->next = LP_T;
  x->dead_td->alt = LP_T;
  x->dead_td->token = 0;
}

static int
start_controller(struct ehci *x)
{
  int i;

  if(x->is64)
    wr32(x->op, OP_CTRLDSSEG, 0);
  wr32(x->op, OP_USBINTR, 0);
  wr32(x->op, OP_PERIODIC, phys32(x->frames));
  wr32(x->op, OP_ASYNC, x->async_head->phys);
  wr32(x->op, OP_USBSTS, 0x3F);
  // ITC 1: interrupt at the end of the microframe a transfer finished in.
  // The default, 8, holds every completion for up to a millisecond, and a
  // bulk-only read is three transfers -- which made a stick run at 1 MB/s.
  wr32(x->op, OP_USBCMD, CMD_ITC(1) | CMD_PSE | CMD_ASE | CMD_RS);
  for(i = 0; i < 100 && (rd32(x->op, OP_USBSTS) & STS_HCH); i++)
    microdelay(1000);
  if(rd32(x->op, OP_USBSTS) & STS_HCH){
    cprintf("ehci: controller would not start\n");
    return -1;
  }
  // Route every port to this controller rather than the companions.
  wr32(x->op, OP_CONFIGFLAG, 1);
  microdelay(5000);
  if(x->ppc){
    for(int p = 1; p <= x->nports; p++){
      uint32 sc = rd32(x->op, OP_PORTSC(p));
      wr32(x->op, OP_PORTSC(p), (sc & ~PS_RW1C) | PS_PP);
    }
    microdelay(20000);
  }
  return 0;
}

static void
ack_ports(struct ehci *x)
{
  for(int p = 1; p <= x->nports; p++){
    uint32 sc = rd32(x->op, OP_PORTSC(p));
    if(sc & PS_RW1C)
      wr32(x->op, OP_PORTSC(p), (sc & ~PS_RW1C) | (sc & PS_RW1C));
  }
}

static void
ehci_irq(void *arg)
{
  struct ehci *x = arg;
  uint32 sts = rd32(x->op, OP_USBSTS);
  uint32 bits = sts & STS_HANDLED;

  // A shared line: not necessarily us.
  if(bits == 0 || sts == 0xFFFFFFFF)
    return;
  wr32(x->op, OP_USBSTS, bits);
  if(bits & STS_HSE)
    cprintf("ehci: host system error; the controller has stopped\n");
  if(bits & STS_PCD)
    x->port_event = 1;
  acquire(&x->lock);
  scan(x);
  release(&x->lock);
}

static int
ehci_probe(struct pci_dev *d)
{
  struct ehci *x;
  uint32 hcs, hcc;
  int caplen;

  if(d->prog_if != 0x20)                    // UHCI 0x00, OHCI 0x10, xHCI 0x30
    return -1;
  if(nehci >= NEHCI || d->bar[0].base == 0)
    return -1;

  x = &ehcis[nehci];
  memset(x, 0, sizeof *x);
  x->pci = d;
  x->cap = (volatile uchar *)ioremap(d->bar[0].base, d->bar[0].size ? d->bar[0].size : 4096);
  if(x->cap == 0){
    cprintf("ehci: cannot map BAR0 at 0x%p\n", d->bar[0].base);
    return -1;
  }
  initlock(&x->lock, "ehci");
  pci_enable(d, PCI_CMD_MEMORY | PCI_CMD_BUS_MASTER);

  caplen = rd32(x->cap, 0) & 0xFF;
  x->op = x->cap + caplen;
  hcs = rd32(x->cap, CAP_HCSPARAMS);
  hcc = rd32(x->cap, CAP_HCCPARAMS);
  x->nports = hcs & 0xF;
  x->ppc = (hcs >> 4) & 1;
  x->ncc = (hcs >> 12) & 0xF;
  x->is64 = hcc & 1;
  if(x->nports > MAXPORTS)
    x->nports = MAXPORTS;
  {
    uint32 v = rd32(x->cap, 0) >> 16;
    kinfo("ehci: version %x.%x, %d ports, %d companion controller%s%s\n",
          (v >> 8) & 0xFF, v & 0xFF, x->nports, x->ncc,
          x->ncc == 1 ? "" : "s", x->is64 ? ", 64-bit" : "");
  }

  bios_handoff(x, (hcc >> 8) & 0xFF);
  if(reset_controller(x) < 0)
    return -1;

  x->frames = dma_alloc(NFRAMES * 4, 4096);
  x->async_head = qh_alloc();
  x->dead_td = dma_alloc(sizeof(struct qtd), 64);
  if(x->frames == 0 || x->async_head == 0 || x->dead_td == 0){
    cprintf("ehci: out of DMA memory\n");
    return -1;
  }
  init_head(x);
  if(start_controller(x) < 0)
    return -1;

  // Give what was plugged in at power-on time to show itself after the
  // ports were routed here.
  microdelay(100000);
  for(int p = 1; p <= x->nports; p++)
    if(enumerate_port(x, p) < 0)
      x->port_failed[p] = 1;
  ack_ports(x);

  usb_bus_add(x, d->bus, d->slot, d->func);
  usb_bus_ports(x, x->nports);

  x->can_sleep = 1;
  if(pci_irq_attach(d, ehci_irq, x, "ehci", 0) < 0){
    kinfo("ehci: no interrupt; transfers will be polled\n");
  } else {
    x->running = 1;
    wr32(x->op, OP_USBSTS, STS_HANDLED);
    wr32(x->op, OP_USBINTR, STS_USBINT | STS_ERRINT | STS_PCD | STS_HSE);
  }
  if(x->ndevices == 0)
    kinfo("ehci: no devices attached\n");
  usb_tick_register(ehci_hotplug_tick);
  nehci++;
  return 0;
}

// ---------------------------------------------------------------------------
// Hot-plug, from xhci.c's thread
// ---------------------------------------------------------------------------

static void
sleep_ms(int ms)
{
  acquire(&tickslock);
  uint start = ticks;
  while(ticks - start < (uint)(ms / MSEC_PER_TICK + 1))
    sleep(&ticks, &tickslock);
  release(&tickslock);
}

static void
scan_ports(struct ehci *x)
{
  for(int p = 1; p <= x->nports; p++){
    uint32 sc = rd32(x->op, OP_PORTSC(p));
    uint32 chg = sc & PS_RW1C;
    int addr = x->root_dev[p];

    if(chg)
      wr32(x->op, OP_PORTSC(p), (sc & ~PS_RW1C) | chg);
    if(sc & PS_PO){
      // The companion's now; if it was ours, it is not any more.
      if(addr)
        free_device(x, addr);
      continue;
    }
    if(!(sc & PS_CCS)){
      x->port_failed[p] = 0;
      x->port_told[p] = 0;
      if(addr){
        kinfo("usb: ehci port %d: unplugged\n", p);
        free_device(x, addr);
      }
      continue;
    }
    if(addr && (chg & PS_CSC)){
      kinfo("usb: ehci port %d: replugged\n", p);
      free_device(x, addr);
      addr = 0;
    }
    if(addr || x->port_failed[p])
      continue;
    sleep_ms(100);                          // debounce, USB 2.0 7.1.7.3
    if(!(rd32(x->op, OP_PORTSC(p)) & PS_CCS))
      continue;
    kinfo("usb: ehci port %d: plugged in\n", p);
    if(enumerate_port(x, p) < 0)
      x->port_failed[p] = 1;
  }
}

// Back from hibernation: the controller was reset with the machine. Every
// device goes as though unplugged, the controller comes up again on the memory
// it had, and the next port scan finds what is there now.
static void
reinit(struct ehci *x)
{
  int was_running = x->running;

  x->need_resume = 0;
  x->gone = 1;
  x->running = 0;
  for(int a = 1; a < EHCI_MAXDEV; a++)
    if(x->devs[a].used)
      free_device(x, a);
  memset(x->root_dev, 0, sizeof x->root_dev);
  memset(x->port_failed, 0, sizeof x->port_failed);
  memset(x->port_told, 0, sizeof x->port_told);

  pci_enable(x->pci, PCI_CMD_MEMORY | PCI_CMD_BUS_MASTER);
  bios_handoff(x, (rd32(x->cap, CAP_HCCPARAMS) >> 8) & 0xFF);
  if(reset_controller(x) < 0)
    return;
  init_head(x);
  if(start_controller(x) < 0)
    return;
  x->gone = 0;
  if(was_running){
    x->running = 1;
    wr32(x->op, OP_USBSTS, STS_HANDLED);
    wr32(x->op, OP_USBINTR, STS_USBINT | STS_ERRINT | STS_PCD | STS_HSE);
  }
  x->port_event = 1;
  kinfo("ehci: back after resume; looking for devices\n");
}

static int
ehci_resume(struct pci_dev *d)
{
  for(int i = 0; i < nehci; i++)
    if(ehcis[i].pci == d){
      ehcis[i].gone = 1;
      ehcis[i].need_resume = 1;
    }
  return 0;
}

// Every tick: catch completions whose interrupt went missing (or that never
// had one), re-arm interrupt endpoints that failed, and look at the root ports
// on a change or every quarter second.
static void
ehci_hotplug_tick(int due)
{
  for(int i = 0; i < nehci; i++){
    struct ehci *x = &ehcis[i];

    if(x->need_resume)
      reinit(x);
    if(x->gone)
      continue;
    acquire(&x->lock);
    scan(x);
    for(int a = 1; a < EHCI_MAXDEV; a++){
      struct ehci_dev *d = &x->devs[a];
      if(!d->used)
        continue;
      for(int k = 0; k < d->nep; k++)
        if(d->ep[k].rearm && !d->ep[k].busy && !d->ep[k].sync)
          queue_in_locked(x, &d->ep[k]);
    }
    release(&x->lock);
    if(x->port_event || due){
      x->port_event = 0;
      scan_ports(x);
    }
  }
}

// `echo u > /proc/sysrq`: what each controller and port says.
void
ehci_dump(void)
{
  for(int i = 0; i < nehci; i++){
    struct ehci *x = &ehcis[i];
    cprintf("ehci%d: cmd %x sts %x intr %x frindex %x, %d devices, %s\n", i,
            rd32(x->op, OP_USBCMD), rd32(x->op, OP_USBSTS),
            rd32(x->op, OP_USBINTR), rd32(x->op, OP_FRINDEX), x->ndevices,
            x->running ? "interrupts" : "polled");
    for(int p = 1; p <= x->nports; p++)
      cprintf("  port %d: portsc %x, address %d\n", p,
              rd32(x->op, OP_PORTSC(p)), x->root_dev[p]);
  }
}

static const struct usb_hc_ops ehci_ops = {
  .control   = ehci_control,
  .open_ep   = ehci_open_ep,
  .queue_in  = ehci_queue_in,
  .bulk      = ehci_bulk,
  .attach    = ehci_attach,
  .set_hub   = ehci_set_hub,
  .detach    = ehci_detach,
  .claim_ep  = ehci_claim_ep,
  .xfer      = ehci_xfer,
  .cancel    = ehci_cancel,
  .reset_ep  = ehci_reset_ep,
  .drop_ep   = ehci_drop_ep,
  .isoch     = 0,
  .reset_device = 0,
};

// Class 0x0C, subclass 0x03, prog-if 0x20. The probe checks prog-if.
static const struct pci_match ehci_match[] = {
  { PCI_ANY, PCI_ANY, PCI_CLASS_SERIAL_BUS, 0x03 },
  { 0, 0, 0, 0 },
};

const struct pci_driver ehci_driver = {
  .name   = "ehci",
  .match  = ehci_match,
  .probe  = ehci_probe,
  .resume = ehci_resume,
};
