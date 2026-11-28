// OHCI host controller driver: USB 1.1, 12 and 1.5 Mb/s.
//
// The other USB 1 controller: AMD, NVIDIA, SiS, ALi and Apple used it where
// Intel used UHCI, and on those chipsets it is the companion of every EHCI --
// a keyboard or mouse in a USB 2 port of such a machine ends up here. Written
// from the OpenHCI 1.0a specification, with Linux's ohci-hcd as the reference
// for its practical choices (buffer rounding only on a transfer's last TD,
// taking a list out of service to remove an ED from it, holding the root hub
// status-change interrupt off until the ports have been looked at).
//
// OHCI does more by itself than UHCI. An endpoint is an Endpoint Descriptor
// (ED) holding the address, speed, max packet size and the data toggle; its
// transfers are a queue of Transfer Descriptors (TDs) of up to 8 KB each,
// which the controller splits into packets on its own. EDs sit on three lists:
// control and bulk, named by registers, and interrupt, reached every frame
// through the 32 slots of the HCCA, a page the controller and driver share.
//
// A queue is empty when its head and tail pointers are equal. The tail is
// always a dummy TD the controller will not run: a transfer is queued by
// writing the TDs, the last pointing at a fresh dummy, and moving the head.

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

#define O_CTRL      0x04
#define O_CMDSTS    0x08
#define O_INTSTS    0x0C
#define O_INTEN     0x10
#define O_INTDIS    0x14
#define O_HCCA      0x18
#define O_CTRLHEAD  0x20
#define O_CTRLCUR   0x24
#define O_BULKHEAD  0x28
#define O_BULKCUR   0x2C
#define O_FMINTERVAL 0x34
#define O_FMNUMBER  0x3C
#define O_PERSTART  0x40
#define O_LSTHRESH  0x44
#define O_RHDESCA   0x48
#define O_RHSTATUS  0x50
#define O_PORT(p)   (0x54 + 4 * ((p) - 1))

#define CTRL_CBSR3  0x3
#define CTRL_PLE    (1 << 2)
#define CTRL_CLE    (1 << 4)
#define CTRL_BLE    (1 << 5)
#define CTRL_HCFS   (3 << 6)
#define HCFS_RESET  (0 << 6)
#define HCFS_RESUME (1 << 6)
#define HCFS_OPER   (2 << 6)
#define CTRL_IR     (1 << 8)
#define CTRL_RWC    (1 << 9)

#define CMD_HCR     (1 << 0)
#define CMD_CLF     (1 << 1)
#define CMD_BLF     (1 << 2)
#define CMD_OCR     (1 << 3)

#define INT_SO      (1 << 0)
#define INT_WDH     (1 << 1)
#define INT_SF      (1 << 2)
#define INT_RD      (1 << 3)
#define INT_UE      (1 << 4)
#define INT_FNO     (1 << 5)
#define INT_RHSC    (1 << 6)
#define INT_OC      (1u << 30)
#define INT_MIE     (1u << 31)
#define INT_ALL     0xC000007Fu

#define RHA_NDP(v)  ((v) & 0xFF)
#define RHA_PSM     (1 << 8)
#define RHA_NPS     (1 << 9)
#define RHA_POTPGT(v) (((v) >> 24) & 0xFF)
#define RHS_LPSC    (1 << 16)           // write: set global power

// Port status. Written, the low bits are commands (bit 0 CLEARS the enable),
// so a port register is never written back as read.
#define PS_CCS      (1 << 0)
#define PS_PES      (1 << 1)
#define PS_PRS      (1 << 4)
#define PS_PPS      (1 << 8)
#define PS_LSDA     (1 << 9)
#define PS_CSC      (1 << 16)
#define PS_PESC     (1 << 17)
#define PS_PRSC     (1 << 20)
#define PS_CHANGES  0x001F0000u

// ---------------------------------------------------------------------------
// Data structures
// ---------------------------------------------------------------------------

struct hcca {
  volatile uint32 int_table[32];
  volatile uint16 frame;
  volatile uint16 pad;
  volatile uint32 done_head;
  uint8  reserved[120];
};

#define ED_FA(a)    ((uint32)(a) & 0x7F)
#define ED_FA_MASK  0x7Fu
#define ED_EN(e)    ((uint32)(e) << 7)
#define ED_LS       (1u << 13)
#define ED_SKIP     (1u << 14)
#define ED_MPS(m)   ((uint32)(m) << 16)
#define ED_MPS_MASK (0x7FFu << 16)
#define ED_H        1u                  // headp: halted
#define ED_C        2u                  // headp: toggle carry
#define ED_PTR      (~0xFu)

struct oed {
  volatile uint32 info;
  volatile uint32 tailp;
  volatile uint32 headp;
  volatile uint32 next;
  struct oed *sw_next;
  uint32 phys;
  uint32 linked;
};

#define TD_R        (1u << 18)          // a short packet is not an error
#define TD_DP_SETUP (0u << 19)
#define TD_DP_OUT   (1u << 19)
#define TD_DP_IN    (2u << 19)
#define TD_DI(n)    ((uint32)(n) << 21)
#define TD_T_DATA0  (2u << 24)
#define TD_T_DATA1  (3u << 24)
#define TD_T_CARRY  (0u << 24)
#define TD_CC(i)    ((i) >> 28)
#define TD_CC_NA    (0xFu << 28)        // not accessed

#define CC_NOERROR  0
#define CC_STALL    4
#define CC_NORESP   5
#define CC_OVERRUN  8
#define CC_UNDERRUN 9
#define CC_BUFOVER  0xC

struct otd {
  volatile uint32 info;
  volatile uint32 cbp;                  // current buffer pointer, 0 when done
  volatile uint32 next;
  volatile uint32 be;                   // buffer end: the last byte
  uint32 len;
  uint32 pad[3];
};

_Static_assert(sizeof(struct hcca) == 256, "HCCA is 256 bytes");
_Static_assert(sizeof(struct oed) == 32, "ED is 32 bytes");
_Static_assert(sizeof(struct otd) == 32, "TD is 32 bytes");

#define NOHCI       8
#define O_MAXDEV    32
#define O_MAXEP     16
#define NTD         20                  // 16 data TDs of 4 KB, setup, status, dummy
#define TD_BYTES    4096                // never crosses more than one page
#define MAXPORTS    15

enum { LIST_CTRL, LIST_BULK, LIST_INTR };

struct ohci_ep {
  struct oed *ed;
  struct otd *td;                       // NTD, contiguous
  int    addr, type, mps, list;
  int    open, dead, sync;
  struct usb_dev *owner;
  void  *buf;
  int    len;
  int    rearm;

  int    busy;
  volatile int done;
  int    ntd;                           // TDs in this transfer; td[ntd] is the dummy
  int    d0, d1;
  int    in, control;
  int    result, actual;
  int    cancel_pending;
};

struct ohci_dev {
  int    used;
  struct usb_dev dev;
  struct ohci_ep ep0;
  struct ohci_ep ep[O_MAXEP];
  int    nep;
  int    parent, pport;
  struct usb_setup *setup;
};

struct ohci {
  struct pci_dev *pci;
  volatile uchar *regs;
  int    nports;
  struct spinlock lock;
  struct hcca *hcca;
  struct oed *ctrl_first, *bulk_first, *intr_first;
  uint32 fminterval;
  int    can_sleep, running, gone;
  volatile int port_event, need_resume;
  uchar  root_dev[MAXPORTS + 1];
  uchar  port_failed[MAXPORTS + 1];
  struct ohci_dev devs[O_MAXDEV];
  int    ndevices;
};

static struct ohci ohcis[NOHCI];
static int nohci;

static const struct usb_hc_ops ohci_ops;
static void free_device(struct ohci *x, int addr);
static void ohci_hotplug_tick(int due);
static int queue_in_locked(struct ohci *x, struct ohci_ep *ep);

static uint32 phys32(const void *p) { return (uint32)dma_phys(p); }
static inline uint32 rd32(struct ohci *x, int r)
{ return *(volatile uint32 *)(x->regs + r); }
static inline void wr32(struct ohci *x, int r, uint32 v)
{ *(volatile uint32 *)(x->regs + r) = v; }

// ---------------------------------------------------------------------------
// Lists
// ---------------------------------------------------------------------------

static void
frame_wait(struct ohci *x, int n)
{
  if(x->gone || (rd32(x, O_CTRL) & CTRL_HCFS) != HCFS_OPER)
    return;
  uint32 f0 = rd32(x, O_FMNUMBER) & 0xFFFF;
  for(int i = 0; i < 5000; i++){
    if(((rd32(x, O_FMNUMBER) - f0) & 0xFFFF) >= (uint32)n)
      return;
    microdelay(1);
  }
}

static struct oed **
list_first(struct ohci *x, int list)
{
  return list == LIST_CTRL ? &x->ctrl_first :
         list == LIST_BULK ? &x->bulk_first : &x->intr_first;
}

static void
list_publish(struct ohci *x, int list)
{
  struct oed *f = *list_first(x, list);
  uint32 v = f ? f->phys : 0;

  if(list == LIST_CTRL)
    wr32(x, O_CTRLHEAD, v);
  else if(list == LIST_BULK)
    wr32(x, O_BULKHEAD, v);
  else
    for(int i = 0; i < 32; i++)
      x->hcca->int_table[i] = v;
}

// At the head of its list. Caller holds x->lock, or is probing.
static void
ed_link(struct ohci *x, struct ohci_ep *ep)
{
  struct oed **first = list_first(x, ep->list);
  struct oed *e = ep->ed;

  if(e->linked)
    return;
  e->next = *first ? (*first)->phys : 0;
  e->sw_next = *first;
  __sync_synchronize();
  *first = e;
  list_publish(x, ep->list);
  e->linked = 1;
}

// Out of its list, and not referenced by the controller any more. A control
// or bulk list is taken out of service for it, because the controller keeps
// a "current ED" pointer into those lists from one frame to the next.
static void
ed_unlink(struct ohci *x, struct ohci_ep *ep)
{
  struct oed **first = list_first(x, ep->list);
  struct oed *e = ep->ed;
  uint32 enable = ep->list == LIST_CTRL ? CTRL_CLE :
                  ep->list == LIST_BULK ? CTRL_BLE : 0;
  int cur = ep->list == LIST_CTRL ? O_CTRLCUR : O_BULKCUR;

  if(!e || !e->linked)
    return;
  e->info |= ED_SKIP;
  if(enable && !x->gone)
    wr32(x, O_CTRL, rd32(x, O_CTRL) & ~enable);
  frame_wait(x, 2);

  if(*first == e){
    *first = e->sw_next;
    list_publish(x, ep->list);
  } else {
    struct oed *p = *first;
    while(p && p->sw_next != e)
      p = p->sw_next;
    if(p){
      p->next = e->next;
      p->sw_next = e->sw_next;
    }
  }
  e->linked = 0;
  if(enable && !x->gone){
    if(rd32(x, cur) == e->phys)
      wr32(x, cur, 0);
    wr32(x, O_CTRL, rd32(x, O_CTRL) | enable);
  } else
    frame_wait(x, 2);
}

// Make an ED's queue empty, with its toggle kept: head on the dummy.
static void
ed_empty(struct ohci_ep *ep, int dummy)
{
  uint32 c = ep->ed->headp & ED_C;
  ep->ed->tailp = phys32(&ep->td[dummy]);
  ep->ed->headp = phys32(&ep->td[dummy]) | c;
}

// Stop what is in flight. Caller holds x->lock.
static void
ep_quiesce(struct ohci *x, struct ohci_ep *ep)
{
  ep->ed->info |= ED_SKIP;
  __sync_synchronize();
  frame_wait(x, 2);
  ed_empty(ep, ep->ntd);
  ep->ed->info &= ~ED_SKIP;
}

static void
kick(struct ohci *x, struct ohci_ep *ep)
{
  if(ep->list == LIST_CTRL)
    wr32(x, O_CMDSTS, CMD_CLF);
  else if(ep->list == LIST_BULK)
    wr32(x, O_CMDSTS, CMD_BLF);
}

// ---------------------------------------------------------------------------
// Transfers
// ---------------------------------------------------------------------------

static void
td_fill(struct otd *td, uint32 phys, int len, uint32 info)
{
  td->info = info | TD_CC_NA;
  td->cbp  = len ? phys : 0;
  td->be   = len ? phys + len - 1 : 0;
  td->len  = len;
}

// Queue td[0..n) with td[n] as the new dummy, and start the list.
static void
ep_start(struct ohci *x, struct ohci_ep *ep, int n)
{
  struct oed *e = ep->ed;
  uint32 c = e->headp & ED_C;

  for(int i = 0; i < n; i++)
    ep->td[i].next = phys32(&ep->td[i + 1]);
  memset((void *)&ep->td[n], 0, sizeof(struct otd));
  ep->ntd = n;
  ep->done = 0;
  ep->result = 0;
  ep->actual = 0;
  ep->busy = 1;
  e->info |= ED_SKIP;
  __sync_synchronize();
  e->tailp = phys32(&ep->td[n]);
  e->headp = phys32(&ep->td[0]) | c;
  __sync_synchronize();
  e->info &= ~ED_SKIP;
  __sync_synchronize();
  kick(x, ep);
}

// Finished? Retired TDs have a completion code; ones never reached still say
// "not accessed". A short IN packet in any but a transfer's last TD is a data
// underrun, which halts the ED: for a control transfer that is the cue to go
// on to the status stage, for anything else it is the end.
static int
ep_check(struct ohci *x, struct ohci_ep *ep)
{
  struct oed *e = ep->ed;
  uint32 hp = e->headp;
  int halted = hp & ED_H;
  int actual = 0, result = 0;

  if(!halted && (hp & ED_PTR) != e->tailp)
    return 0;
  for(int i = 0; i < ep->ntd; i++){
    struct otd *td = &ep->td[i];
    uint32 cc = TD_CC(td->info);
    if(cc >= 0xE)
      break;
    int rem = td->cbp ? (int)(td->be - td->cbp + 1) : 0;
    int data = i >= ep->d0 && i < ep->d1;
    if(data)
      actual += td->len - rem;
    if(cc == CC_NOERROR)
      continue;
    if(cc == CC_UNDERRUN && data && ep->in){
      if(ep->control && halted){
        // On to the status stage, the last TD.
        e->headp = phys32(&ep->td[ep->ntd - 1]) | (hp & ED_C);
        __sync_synchronize();
        kick(x, ep);
        return 0;
      }
      break;
    }
    result = cc == CC_STALL ? -EPIPE :
             (cc == CC_OVERRUN || cc == CC_BUFOVER) ? -EOVERFLOW :
             cc == CC_NORESP ? -ETIMEDOUT : -EPROTO;
    break;
  }
  if(halted)
    ed_empty(ep, ep->ntd);
  ep->result = result;
  ep->actual = actual;
  return 1;
}

static void
scan(struct ohci *x)
{
  for(int a = 1; a < O_MAXDEV; a++){
    struct ohci_dev *d = &x->devs[a];
    if(!d->used)
      continue;
    for(int i = -1; i < d->nep; i++){
      struct ohci_ep *ep = i < 0 ? &d->ep0 : &d->ep[i];
      if(!ep->ed || !ep->busy || ep->done || ep->dead)
        continue;
      if(!ep_check(x, ep))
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
          ep->rearm = 1;
        continue;
      }
      ep->done = 1;
      if(x->can_sleep)
        wakeup(ep);
    }
  }
}

static int
ep_wait(struct ohci *x, struct ohci_ep *ep, int ms)
{
  uint deadline = ms ? ticks + (uint)(ms / MSEC_PER_TICK) + 2 : 0;
  int us = 0;

  if(deadline == 0 && ms)
    deadline = 1;
  for(;;){
    if(!ep->done && ep_check(x, ep))
      ep->done = 1;
    if(ep->done)
      return 0;
    if(ep->dead)
      return -ENODEV;
    if(!x->can_sleep){
      if(ms && us >= ms * 1000)
        return -ETIMEDOUT;
      release(&x->lock);
      microdelay(20);
      us += 20;
      acquire(&x->lock);
      continue;
    }
    if(deadline && (int)(ticks - deadline) >= 0)
      return -ETIMEDOUT;
    uint d = x->running ? deadline : ticks + 1;
    if(d == 0 && !x->running)
      d = 1;
    sleep_until(ep, &x->lock, d);
  }
}

static int
ep_acquire(struct ohci *x, struct ohci_ep *ep)
{
  while(ep->busy && !ep->dead){
    if(!x->can_sleep)
      return -1;
    sleep(ep, &x->lock);
  }
  return ep->dead ? -1 : 0;
}

static void
ep_release(struct ohci *x, struct ohci_ep *ep)
{
  ep->busy = 0;
  if(x->can_sleep)
    wakeup(ep);
}

static struct ohci_dev *
devof(struct usb_dev *u)
{
  struct ohci *x = u->hc;
  if(u->slot <= 0 || u->slot >= O_MAXDEV)
    return 0;
  struct ohci_dev *d = &x->devs[u->slot];
  return d->used ? d : 0;
}

static struct ohci_ep *
find_ep(struct ohci_dev *d, int addr)
{
  for(int i = 0; i < d->nep; i++)
    if(d->ep[i].ed && d->ep[i].addr == addr)
      return &d->ep[i];
  return 0;
}

// Data TDs from td[i], 4 KB each. Rounding (R) only on the last: a short
// packet before it must stop the queue. -1 if they do not fit below `max`.
static int
fill_data(struct ohci_ep *ep, int i, uint32 phys, int len, uint32 dir,
          uint32 first_toggle, int max)
{
  int off = 0;
  do {
    int n = len - off > TD_BYTES ? TD_BYTES : len - off;
    if(i >= max)
      return -1;
    uint32 info = dir | TD_DI(7) | (off == 0 ? first_toggle : TD_T_CARRY);
    if(off + n >= len)
      info |= TD_R;
    td_fill(&ep->td[i], phys + off, n, info);
    off += n;
    i++;
  } while(off < len);
  return i;
}

static int
ohci_control(struct usb_dev *u, struct usb_setup *s, void *buf, int len)
{
  struct ohci *x = u->hc;
  struct ohci_dev *d = devof(u);
  struct ohci_ep *ep;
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
  td_fill(&ep->td[0], phys32(d->setup), 8, TD_DP_SETUP | TD_T_DATA0 | TD_DI(7));
  ep->d0 = 1;
  n = 1;
  if(len > 0){
    n = fill_data(ep, 1, phys32(buf), len, in ? TD_DP_IN : TD_DP_OUT,
                  TD_T_DATA1, NTD - 2);
    if(n < 0){
      ep_release(x, ep);
      release(&x->lock);
      return -1;
    }
  }
  ep->d1 = n;
  td_fill(&ep->td[n], 0, 0, ((len == 0 || !in) ? TD_DP_IN : TD_DP_OUT) |
          TD_T_DATA1 | TD_DI(0));
  ep_start(x, ep, n + 1);

  rc = ep_wait(x, ep, 3000);
  if(rc < 0){
    if(rc == -ETIMEDOUT)
      cprintf("ohci: control transfer timed out (address %d, request 0x%x)\n",
              u->slot, s->bRequest);
    ep_quiesce(x, ep);
  } else
    rc = ep->result;
  ep_release(x, ep);
  release(&x->lock);

  if(rc == -EPIPE)
    kinfo("ohci: address %d stalled request 0x%x\n", u->slot, s->bRequest);
  else if(rc < 0 && rc != -ETIMEDOUT && rc != -ENODEV)
    cprintf("ohci: control transfer failed, %d (address %d, request 0x%x)\n",
            rc, u->slot, s->bRequest);
  return rc < 0 ? -1 : 0;
}

static int
run_xfer(struct ohci *x, struct ohci_ep *ep, void *buf, int len, int ms,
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
    if(chunk > (NTD - 1) * TD_BYTES)
      chunk = (NTD - 1) * TD_BYTES;
    ep->control = 0;
    ep->in = in;
    ep->d0 = 0;
    ep->d1 = fill_data(ep, 0, phys + total, chunk, in ? TD_DP_IN : TD_DP_OUT,
                       TD_T_CARRY, NTD - 1);
    ep->td[ep->d1 - 1].info = (ep->td[ep->d1 - 1].info & ~TD_DI(7)) | TD_DI(0);
    ep_start(x, ep, ep->d1);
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
sync_xfer(struct usb_dev *u, int ep_addr, void *buf, int len, int ms, int *actual)
{
  struct ohci *x = u->hc;
  struct ohci_dev *d = devof(u);
  struct ohci_ep *ep;
  int rc;

  *actual = 0;
  if(d == 0)
    return -ENODEV;
  if(len > 0 && buf == 0)
    return -EINVAL;
  acquire(&x->lock);
  ep = find_ep(d, ep_addr);
  if(ep == 0 || !ep->open || ep_acquire(x, ep) < 0){
    release(&x->lock);
    return -ENODEV;
  }
  rc = run_xfer(x, ep, buf, len, ms, actual);
  ep_release(x, ep);
  release(&x->lock);
  return rc;
}

static int
ohci_bulk(struct usb_dev *u, int ep_addr, void *buf, int len)
{
  int actual;
  int rc = sync_xfer(u, ep_addr, buf, len, 30000, &actual);
  if(rc == -ETIMEDOUT)
    cprintf("ohci: bulk transfer on ep 0x%x timed out\n", ep_addr);
  return rc < 0 ? rc : actual;
}

static int
ohci_xfer(struct usb_dev *u, int ep_addr, void *buf, int len, int *actual)
{
  return sync_xfer(u, ep_addr, buf, len, 0, actual);
}

static int
queue_in_locked(struct ohci *x, struct ohci_ep *ep)
{
  if(!ep->open || ep->dead || ep->busy || ep->buf == 0)
    return ep->busy ? 0 : -1;
  ep->control = 0;
  ep->in = 1;
  ep->d0 = 0;
  ep->d1 = 1;
  ep->rearm = 0;
  td_fill(&ep->td[0], phys32(ep->buf), ep->len,
          TD_DP_IN | TD_T_CARRY | TD_DI(0) | TD_R);
  ep_start(x, ep, 1);
  return 0;
}

static int
ohci_queue_in(struct usb_dev *u, int ep_addr, void *buf, int len)
{
  struct ohci *x = u->hc;
  struct ohci_dev *d = devof(u);
  struct ohci_ep *ep;
  int rc;

  (void)buf; (void)len;
  if(d == 0)
    return -1;
  acquire(&x->lock);
  ep = find_ep(d, ep_addr);
  rc = (ep && ep->type == USB_EP_INTERRUPT && !ep->sync) ? queue_in_locked(x, ep) : -1;
  release(&x->lock);
  return rc;
}

// ---------------------------------------------------------------------------
// Endpoints
// ---------------------------------------------------------------------------

static int
ep_alloc(struct ohci_ep *ep)
{
  ep->ed = dma_alloc(sizeof(struct oed), 32);
  ep->td = dma_alloc(sizeof(struct otd) * (NTD + 1), 32);
  if(ep->ed == 0 || ep->td == 0){
    if(ep->ed) dma_free(ep->ed, sizeof(struct oed));
    if(ep->td) dma_free(ep->td, sizeof(struct otd) * (NTD + 1));
    ep->ed = 0;
    ep->td = 0;
    return -1;
  }
  ep->ed->phys = phys32(ep->ed);
  ep->ntd = 0;
  ed_empty(ep, 0);
  return 0;
}

static void
ep_free(struct ohci_ep *ep)
{
  if(ep->ed) dma_free(ep->ed, sizeof(struct oed));
  if(ep->td) dma_free(ep->td, sizeof(struct otd) * (NTD + 1));
  if(ep->buf) dma_free(ep->buf, ep->len);
  ep->ed = 0;
  ep->td = 0;
  ep->buf = 0;
  ep->open = 0;
}

static void
ed_setup(struct ohci_ep *ep, struct usb_dev *dev, int usbaddr)
{
  ep->ed->info = ED_FA(usbaddr) | ED_EN(USB_EP_NUM(ep->addr)) |
                 ED_MPS(ep->mps) | (dev->speed == USB_SPEED_LOW ? ED_LS : 0);
  // Direction from the TD for every endpoint: the TDs say it anyway.
}

static int
open_ep(struct usb_dev *u, const struct usb_endpoint_desc *epd, int sync)
{
  struct ohci *x = u->hc;
  struct ohci_dev *d = devof(u);
  int type = USB_EP_XFERTYPE(epd->bmAttributes);
  struct ohci_ep *ep, nep;
  int mps = epd->wMaxPacketSize & 0x7FF;

  if(d == 0)
    return -1;
  if(type != USB_EP_BULK && type != USB_EP_INTERRUPT){
    cprintf("ohci: endpoint 0x%x: only bulk and interrupt are supported\n",
            epd->bEndpointAddress);
    return -1;
  }
  acquire(&x->lock);
  ep = find_ep(d, epd->bEndpointAddress);
  if(ep && ep->open){
    ep->owner = u;
    if(sync && !ep->sync && ep->busy && ep->type == USB_EP_INTERRUPT){
      ep_quiesce(x, ep);
      ep->busy = 0;
    }
    ep->sync = sync;
    release(&x->lock);
    if(!sync && ep->type == USB_EP_INTERRUPT && USB_EP_IS_IN(ep->addr) && ep->buf == 0){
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
  nep.len = nep.mps;
  nep.list = type == USB_EP_INTERRUPT ? LIST_INTR : LIST_BULK;
  nep.owner = u;
  nep.sync = sync;
  if(!sync && type == USB_EP_INTERRUPT && USB_EP_IS_IN(nep.addr)){
    nep.buf = dma_alloc(nep.len, 64);
    if(nep.buf == 0){
      ep_free(&nep);
      return -1;
    }
  }
  ed_setup(&nep, &d->dev, u->slot);
  nep.open = 1;

  acquire(&x->lock);
  ep = 0;
  for(int i = 0; i < d->nep; i++)
    if(d->ep[i].ed == 0 && !d->ep[i].busy){ ep = &d->ep[i]; break; }
  if(ep == 0 && d->nep < O_MAXEP)
    ep = &d->ep[d->nep++];
  if(ep == 0 || !d->used){
    release(&x->lock);
    ep_free(&nep);
    return -1;
  }
  *ep = nep;
  ed_link(x, ep);
  release(&x->lock);
  return 0;
}

static int ohci_open_ep(struct usb_dev *u, const struct usb_endpoint_desc *e)
{ return open_ep(u, e, 0); }

static int ohci_claim_ep(struct usb_dev *u, const struct usb_endpoint_desc *e,
                         const uchar *c)
{ (void)c; return open_ep(u, e, 1); }

static int
ohci_cancel(struct usb_dev *u, int ep_addr)
{
  struct ohci *x = u->hc;
  struct ohci_dev *d = devof(u);
  struct ohci_ep *ep;

  if(d == 0)
    return -ENODEV;
  acquire(&x->lock);
  ep = find_ep(d, ep_addr);
  if(ep && ep->busy && !ep->done){
    ep_quiesce(x, ep);
    ep->result = -ENOENT;
    ep->done = 1;
    if(x->can_sleep)
      wakeup(ep);
  } else if(ep && !ep->busy)
    ep->cancel_pending = 1;
  release(&x->lock);
  return ep ? 0 : -ENODEV;
}

// Out of a halt: the toggle back to DATA0, as the device's is.
static int
ohci_reset_ep(struct usb_dev *u, int ep_addr)
{
  struct ohci *x = u->hc;
  struct ohci_dev *d = devof(u);
  struct ohci_ep *ep;

  if(d == 0)
    return -1;
  acquire(&x->lock);
  ep = find_ep(d, ep_addr);
  if(ep){
    if(ep->busy)
      ep_quiesce(x, ep);
    ep->ed->headp = ep->ed->tailp;      // not halted, toggle carry 0
    ep->cancel_pending = 0;
  }
  release(&x->lock);
  return ep ? 0 : -1;
}

static int
ohci_drop_ep(struct usb_dev *u, int ep_addr)
{
  struct ohci *x = u->hc;
  struct ohci_dev *d = devof(u);
  struct ohci_ep *ep, old;

  if(d == 0)
    return -1;
  acquire(&x->lock);
  ep = find_ep(d, ep_addr);
  if(ep == 0 || ep->busy){
    release(&x->lock);
    return ep ? -1 : 0;
  }
  ed_unlink(x, ep);
  old = *ep;
  memset(ep, 0, sizeof *ep);
  release(&x->lock);
  ep_free(&old);
  return 0;
}

static int
ohci_set_hub(struct usb_dev *u, int nports, int mtt)
{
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
  return ohci_control(u, &s, buf, len);
}

static int
attach_device(struct ohci *x, const struct usb_dev *proto, int parent, int pport)
{
  struct usb_device_desc *desc = 0;
  struct ohci_dev *d;
  struct usb_setup s;
  int addr, mps0 = 8;

  for(addr = 1; addr < O_MAXDEV; addr++)
    if(!x->devs[addr].used)
      break;
  if(addr == O_MAXDEV){
    cprintf("ohci: %d devices already; this one is not used\n", O_MAXDEV - 1);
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
  d->dev.ops = &ohci_ops;
  d->dev.hc = x;
  d->dev.slot = addr;
  d->dev.in_use = 0;

  d->setup = dma_alloc(64, 64);
  desc = dma_alloc(64, 64);
  if(d->setup == 0 || desc == 0 || ep_alloc(&d->ep0) < 0)
    goto fail;
  d->ep0.type = USB_EP_CONTROL;
  d->ep0.addr = 0;
  d->ep0.mps = mps0;
  d->ep0.list = LIST_CTRL;
  d->ep0.open = 1;
  d->ep0.owner = &d->dev;
  ed_setup(&d->ep0, &d->dev, 0);        // address 0 until SET_ADDRESS
  acquire(&x->lock);
  ed_link(x, &d->ep0);
  release(&x->lock);

  if(get_descriptor(&d->dev, USB_DT_DEVICE, desc, 8) < 0){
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
  if(ohci_control(&d->dev, &s, 0, 0) < 0){
    cprintf("ohci: device on port %d would not take address %d\n",
            proto->port, addr);
    goto fail;
  }
  microdelay(10000);
  // The ED is read afresh every frame: an idle one can be changed in place,
  // with sKip set around it so the controller never sees half of it.
  acquire(&x->lock);
  d->ep0.mps = mps0;
  d->ep0.ed->info |= ED_SKIP;
  __sync_synchronize();
  frame_wait(x, 1);
  d->ep0.ed->info = (d->ep0.ed->info & ~(ED_FA_MASK | ED_MPS_MASK)) |
                    ED_FA(addr) | ED_MPS(mps0) | ED_SKIP;
  __sync_synchronize();
  d->ep0.ed->info &= ~ED_SKIP;
  release(&x->lock);

  if(get_descriptor(&d->dev, USB_DT_DEVICE, desc, sizeof(*desc)) < 0)
    goto fail;

  kinfo("usb: ohci port %d%s address %d %x:%x, %s speed\n",
        proto->port, proto->route ? " (via hub)" : "", addr,
        desc->idVendor, desc->idProduct,
        proto->speed == USB_SPEED_LOW ? "low" : "full");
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

static void
free_device(struct ohci *x, int addr)
{
  struct ohci_dev *d = &x->devs[addr];

  if(!d->used)
    return;
  for(int a = 1; a < O_MAXDEV; a++)
    if(a != addr && x->devs[a].used && x->devs[a].parent == addr)
      free_device(x, a);

  acquire(&x->lock);
  for(int i = -1; i < d->nep; i++){
    struct ohci_ep *ep = i < 0 ? &d->ep0 : &d->ep[i];
    if(!ep->ed)
      continue;
    ed_unlink(x, ep);
    ep->dead = 1;
    if(ep->busy && ep->type == USB_EP_INTERRUPT && !ep->sync)
      ep->busy = 0;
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

  acquire(&x->lock);
  for(int i = -1; i < d->nep; i++){
    struct ohci_ep *ep = i < 0 ? &d->ep0 : &d->ep[i];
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

static void
ohci_attach(struct usb_dev *hub, int hub_port, int speed)
{
  struct ohci *x = hub->hc;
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
  attach_device(x, &proto, hub->slot, hub_port);
}

static void
ohci_detach(struct usb_dev *hub, int hub_port)
{
  struct ohci *x = hub->hc;

  for(int a = 1; a < O_MAXDEV; a++)
    if(x->devs[a].used && x->devs[a].parent == hub->slot &&
       x->devs[a].pport == hub_port)
      free_device(x, a);
}

static int
enumerate_port(struct ohci *x, int p)
{
  struct usb_dev proto;
  uint32 sc = rd32(x, O_PORT(p));
  int addr, i;

  if(!(sc & PS_CCS))
    return 0;
  wr32(x, O_PORT(p), PS_PRS);
  for(i = 0; i < 100; i++){
    microdelay(1000);
    if(rd32(x, O_PORT(p)) & PS_PRSC)
      break;
  }
  wr32(x, O_PORT(p), PS_PRSC | PS_CSC | PS_PESC);
  microdelay(10000);
  sc = rd32(x, O_PORT(p));
  if(!(sc & PS_CCS))
    return 0;
  if(!(sc & PS_PES)){
    cprintf("ohci: port %d did not enable after reset\n", p);
    return -1;
  }

  memset(&proto, 0, sizeof proto);
  proto.port  = p;
  proto.speed = (sc & PS_LSDA) ? USB_SPEED_LOW : USB_SPEED_FULL;
  addr = attach_device(x, &proto, 0, p);
  if(addr > 0)
    x->root_dev[p] = addr;
  return addr;
}

// ---------------------------------------------------------------------------
// Bring-up
// ---------------------------------------------------------------------------

// Take the controller from whoever has it: from SMM (InterruptRouting set) by
// an ownership change request, from a firmware driver by a reset.
static void
take_ownership(struct ohci *x)
{
  uint32 c = rd32(x, O_CTRL);

  if(c & CTRL_IR){
    wr32(x, O_CMDSTS, CMD_OCR);
    for(int i = 0; i < 1000 && (rd32(x, O_CTRL) & CTRL_IR); i++)
      microdelay(1000);
    if(rd32(x, O_CTRL) & CTRL_IR){
      kinfo("ohci: firmware would not hand over; taking it anyway\n");
      wr32(x, O_CTRL, rd32(x, O_CTRL) & ~CTRL_IR);
    } else
      kinfo("ohci: firmware handed the controller over\n");
  }
}

static int
reset_controller(struct ohci *x)
{
  int i;

  x->fminterval = rd32(x, O_FMINTERVAL) & 0x3FFF;
  if(x->fminterval < 0x2E00 || x->fminterval > 0x2FFF)
    x->fminterval = 0x2EDF;             // 12000 bit times, minus one
  wr32(x, O_INTDIS, INT_ALL);
  // USB reset on the bus first, long enough for every device to notice.
  wr32(x, O_CTRL, (rd32(x, O_CTRL) & CTRL_RWC) | HCFS_RESET);
  microdelay(50000);
  wr32(x, O_CMDSTS, CMD_HCR);
  for(i = 0; i < 100 && (rd32(x, O_CMDSTS) & CMD_HCR); i++)
    microdelay(100);
  if(rd32(x, O_CMDSTS) & CMD_HCR){
    cprintf("ohci: controller would not reset\n");
    return -1;
  }
  return 0;
}

// From here the controller is in USBSUSPEND and must be made operational
// within 2 ms, or it decides it has been forgotten.
static int
start_controller(struct ohci *x)
{
  uint32 fi = x->fminterval;
  uint32 fsmps = ((fi - 210) * 6) / 7;
  uint32 rha;

  wr32(x, O_HCCA, phys32(x->hcca));
  wr32(x, O_CTRLHEAD, x->ctrl_first ? x->ctrl_first->phys : 0);
  wr32(x, O_BULKHEAD, x->bulk_first ? x->bulk_first->phys : 0);
  wr32(x, O_CTRLCUR, 0);
  wr32(x, O_BULKCUR, 0);
  wr32(x, O_INTSTS, INT_ALL);
  wr32(x, O_CTRL, (rd32(x, O_CTRL) & CTRL_RWC) | HCFS_OPER | CTRL_CBSR3 |
                  CTRL_PLE | CTRL_CLE | CTRL_BLE);
  wr32(x, O_FMINTERVAL, (((rd32(x, O_FMINTERVAL) & (1u << 31)) ^ (1u << 31))) |
                        (fsmps << 16) | fi);
  wr32(x, O_PERSTART, (fi * 9) / 10);
  wr32(x, O_LSTHRESH, 0x628);
  if((rd32(x, O_CTRL) & CTRL_HCFS) != HCFS_OPER){
    cprintf("ohci: controller would not become operational\n");
    return -1;
  }

  // Power: globally, and port by port where the hub switches them singly.
  rha = rd32(x, O_RHDESCA);
  if(!(rha & RHA_NPS)){
    wr32(x, O_RHSTATUS, RHS_LPSC);
    if(rha & RHA_PSM)
      for(int p = 1; p <= x->nports; p++)
        wr32(x, O_PORT(p), PS_PPS);
  }
  microdelay((RHA_POTPGT(rha) * 2 + 20) * 1000);
  return 0;
}

static void
ohci_irq(void *arg)
{
  struct ohci *x = arg;
  uint32 sts = rd32(x, O_INTSTS);

  if(sts == 0xFFFFFFFF)
    return;
  sts &= rd32(x, O_INTEN) & ~INT_MIE;
  if(sts == 0)
    return;
  if(sts & INT_WDH)
    x->hcca->done_head = 0;             // the done queue is not used: read the EDs
  if(sts & INT_RHSC){
    // Level-like: it would fire again at once while a port's change bits are
    // set. Off until the hot-plug thread has dealt with them.
    wr32(x, O_INTDIS, INT_RHSC);
    x->port_event = 1;
  }
  if(sts & INT_UE)
    cprintf("ohci: unrecoverable error; the controller has stopped\n");
  wr32(x, O_INTSTS, sts);
  acquire(&x->lock);
  scan(x);
  release(&x->lock);
}

static int
ohci_probe(struct pci_dev *d)
{
  struct ohci *x;

  if(d->prog_if != 0x10)
    return -1;
  if(nohci >= NOHCI || d->bar[0].base == 0 || d->bar[0].is_io)
    return -1;

  x = &ohcis[nohci];
  memset(x, 0, sizeof *x);
  x->pci = d;
  x->regs = (volatile uchar *)ioremap(d->bar[0].base, d->bar[0].size ? d->bar[0].size : 4096);
  if(x->regs == 0){
    cprintf("ohci: cannot map BAR0 at 0x%p\n", d->bar[0].base);
    return -1;
  }
  initlock(&x->lock, "ohci");
  pci_enable(d, PCI_CMD_MEMORY | PCI_CMD_BUS_MASTER);

  x->hcca = dma_alloc(sizeof(struct hcca), 256);
  if(x->hcca == 0){
    cprintf("ohci: out of DMA memory\n");
    return -1;
  }
  take_ownership(x);
  if(reset_controller(x) < 0)
    return -1;
  x->nports = RHA_NDP(rd32(x, O_RHDESCA));
  if(x->nports > MAXPORTS)
    x->nports = MAXPORTS;
  if(start_controller(x) < 0)
    return -1;
  kinfo("ohci: revision %x, %d ports\n", rd32(x, 0) & 0xFF, x->nports);

  microdelay(100000);
  for(int p = 1; p <= x->nports; p++)
    if(enumerate_port(x, p) < 0)
      x->port_failed[p] = 1;
  for(int p = 1; p <= x->nports; p++)
    wr32(x, O_PORT(p), rd32(x, O_PORT(p)) & PS_CHANGES);

  usb_bus_add(x, d->bus, d->slot, d->func);
  usb_bus_ports(x, x->nports);

  x->can_sleep = 1;
  if(pci_irq_attach(d, ohci_irq, x, "ohci", 0) < 0)
    kinfo("ohci: no interrupt; transfers will be polled\n");
  else {
    x->running = 1;
    wr32(x, O_INTSTS, INT_ALL);
    wr32(x, O_INTEN, INT_MIE | INT_WDH | INT_RHSC | INT_UE);
  }
  usb_tick_register(ohci_hotplug_tick);
  nohci++;
  return 0;
}

// ---------------------------------------------------------------------------
// Hot-plug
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
scan_ports(struct ohci *x)
{
  for(int p = 1; p <= x->nports; p++){
    uint32 sc = rd32(x, O_PORT(p));
    uint32 chg = sc & PS_CHANGES;
    int addr = x->root_dev[p];

    if(chg)
      wr32(x, O_PORT(p), chg);
    if(!(sc & PS_CCS)){
      x->port_failed[p] = 0;
      if(addr){
        kinfo("usb: ohci port %d: unplugged\n", p);
        free_device(x, addr);
      }
      continue;
    }
    if(addr && (chg & PS_CSC)){
      free_device(x, addr);
      addr = 0;
    }
    if(addr || x->port_failed[p])
      continue;
    sleep_ms(100);
    if(!(rd32(x, O_PORT(p)) & PS_CCS))
      continue;
    kinfo("usb: ohci port %d: plugged in\n", p);
    if(enumerate_port(x, p) < 0)
      x->port_failed[p] = 1;
  }
  if(x->running)
    wr32(x, O_INTEN, INT_RHSC);
}

static void
reinit(struct ohci *x)
{
  int was_running = x->running;

  x->need_resume = 0;
  x->gone = 1;
  x->running = 0;
  for(int a = 1; a < O_MAXDEV; a++)
    if(x->devs[a].used)
      free_device(x, a);
  memset(x->root_dev, 0, sizeof x->root_dev);
  memset(x->port_failed, 0, sizeof x->port_failed);
  x->ctrl_first = x->bulk_first = x->intr_first = 0;
  memset(x->hcca, 0, sizeof(struct hcca));
  pci_enable(x->pci, PCI_CMD_MEMORY | PCI_CMD_BUS_MASTER);
  take_ownership(x);
  if(reset_controller(x) < 0 || start_controller(x) < 0)
    return;
  x->gone = 0;
  if(was_running){
    x->running = 1;
    wr32(x, O_INTSTS, INT_ALL);
    wr32(x, O_INTEN, INT_MIE | INT_WDH | INT_RHSC | INT_UE);
  }
  x->port_event = 1;
}

static int
ohci_resume(struct pci_dev *d)
{
  for(int i = 0; i < nohci; i++)
    if(ohcis[i].pci == d){
      ohcis[i].gone = 1;
      ohcis[i].need_resume = 1;
    }
  return 0;
}

static void
ohci_hotplug_tick(int due)
{
  for(int i = 0; i < nohci; i++){
    struct ohci *x = &ohcis[i];

    if(x->need_resume)
      reinit(x);
    if(x->gone)
      continue;
    acquire(&x->lock);
    scan(x);
    for(int a = 1; a < O_MAXDEV; a++){
      struct ohci_dev *d = &x->devs[a];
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

void
ohci_dump(void)
{
  for(int i = 0; i < nohci; i++){
    struct ohci *x = &ohcis[i];
    cprintf("ohci%d: ctrl %x cmdsts %x intsts %x inten %x frame %x, %d devices, %s\n",
            i, rd32(x, O_CTRL), rd32(x, O_CMDSTS), rd32(x, O_INTSTS),
            rd32(x, O_INTEN), rd32(x, O_FMNUMBER), x->ndevices,
            x->running ? "interrupts" : "polled");
    for(int p = 1; p <= x->nports; p++)
      cprintf("  port %d: status %x, address %d\n", p, rd32(x, O_PORT(p)),
              x->root_dev[p]);
  }
}

static const struct usb_hc_ops ohci_ops = {
  .control   = ohci_control,
  .open_ep   = ohci_open_ep,
  .queue_in  = ohci_queue_in,
  .bulk      = ohci_bulk,
  .attach    = ohci_attach,
  .set_hub   = ohci_set_hub,
  .detach    = ohci_detach,
  .claim_ep  = ohci_claim_ep,
  .xfer      = ohci_xfer,
  .cancel    = ohci_cancel,
  .reset_ep  = ohci_reset_ep,
  .drop_ep   = ohci_drop_ep,
};

static const struct pci_match ohci_match[] = {
  { PCI_ANY, PCI_ANY, PCI_CLASS_SERIAL_BUS, 0x03 },
  { 0, 0, 0, 0 },
};

const struct pci_driver ohci_driver = {
  .name   = "ohci",
  .match  = ohci_match,
  .probe  = ohci_probe,
  .resume = ohci_resume,
};
