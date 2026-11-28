// UHCI host controller driver: USB 1.1, 12 and 1.5 Mb/s.
//
// Intel's (and VIA's) USB 1 controller, and on those chipsets the companion
// of every EHCI: a keyboard or mouse plugged into a USB 2 port on a machine
// from before about 2010 is handed by the EHCI to one of these. Written from
// the UHCI 1.1 design guide, with Linux's uhci-hcd as the reference for the
// places where hardware and the document disagree (the legacy-support word,
// the short-packet fix-up of a control transfer).
//
// The controller is the simplest there is. It has a list of 1024 pointers,
// one per millisecond frame; each frame it follows its pointer through queue
// heads (QHs, one per endpoint here) and executes transfer descriptors (TDs)
// hanging off them. One TD is one packet -- at most 64 bytes at full speed,
// 8 at low speed -- so a transfer is a chain of them, linked depth first so
// the controller runs as many as fit in the frame. The data toggle lives in
// each TD, so it is kept here, per endpoint, in software.
//
// Each frame visits the interrupt QHs first, then control and bulk. There is
// no bandwidth reclamation loop: bulk on a USB 1 controller is a keyboard's
// neighbour, not something to make fast.

#include "core/types.h"
#include "core/defs.h"
#include "core/irq.h"
#include "core/dma.h"
#include "core/param.h"
#include "arch/memlayout.h"
#include "arch/mmu.h"
#include "arch/x86.h"
#include "core/spinlock.h"
#include "core/sleeplock.h"
#include "fs/fs.h"
#include "fs/file.h"
#include "dev/pci.h"
#include "dev/usb.h"
#include "core/hwinfo.h"
#include "uapi/errno.h"

// ---------------------------------------------------------------------------
// Registers (I/O space, BAR 4)
// ---------------------------------------------------------------------------

#define U_CMD       0x00
#define U_STS       0x02
#define U_INTR      0x04
#define U_FRNUM     0x06
#define U_FLBASE    0x08
#define U_SOF       0x0C
#define U_PORTSC(p) (0x10 + 2 * ((p) - 1))

#define CMD_RS      (1 << 0)
#define CMD_HCRESET (1 << 1)
#define CMD_GRESET  (1 << 2)
#define CMD_CF      (1 << 6)
#define CMD_MAXP    (1 << 7)

#define STS_USBINT  (1 << 0)
#define STS_ERR     (1 << 1)
#define STS_RD      (1 << 2)
#define STS_HSE     (1 << 3)
#define STS_HCPE    (1 << 4)
#define STS_HCH     (1 << 5)
#define STS_ALL     0x3F

#define INTR_TIMEOUT (1 << 0)
#define INTR_IOC    (1 << 2)
#define INTR_SP     (1 << 3)

#define PS_CCS      (1 << 0)
#define PS_CSC      (1 << 1)
#define PS_PE       (1 << 2)
#define PS_PEC      (1 << 3)
#define PS_RD       (1 << 6)
#define PS_LSDA     (1 << 8)
#define PS_PR       (1 << 9)
#define PS_SUSP     (1 << 12)
// The bits that keep their value when written back. CSC and PEC are
// write-one-to-clear, and the reserved bits must be written as zero -- so a
// write is built from these and from what is meant to change.
#define PS_KEEP     (PS_PE | PS_RD | PS_PR | PS_SUSP)

#define USBLEGSUP       0xC0            // PCI config: legacy keyboard emulation
#define USBLEGSUP_RWC   0x8F00          // off, and its status bits cleared

// ---------------------------------------------------------------------------
// Schedule
// ---------------------------------------------------------------------------

#define LP_T        1
#define LP_QH       (1 << 1)
#define LP_VF       (1 << 2)            // depth first: the next TD this frame

#define CS_ACTLEN(cs)  (((cs) + 1) & 0x7FF)
#define CS_BITSTUFF (1u << 17)
#define CS_CRCTO    (1u << 18)
#define CS_NAK      (1u << 19)
#define CS_BABBLE   (1u << 20)
#define CS_DBE      (1u << 21)
#define CS_STALLED  (1u << 22)
#define CS_ACTIVE   (1u << 23)
#define CS_IOC      (1u << 24)
#define CS_LS       (1u << 26)
#define CS_CERR3    (3u << 27)
#define CS_SPD      (1u << 29)
#define CS_ERRORS   (CS_BITSTUFF | CS_CRCTO | CS_BABBLE | CS_DBE | CS_STALLED)

#define PID_SETUP   0x2D
#define PID_IN      0x69
#define PID_OUT     0xE1

struct utd {
  volatile uint32 link;
  volatile uint32 cs;
  volatile uint32 token;
  volatile uint32 buf;
  uint32 len;                           // bytes asked of this packet
  uint32 pad[3];
};

struct uqh {
  volatile uint32 head;                 // the next QH
  volatile uint32 elem;                 // the first TD not yet done
  struct uqh *sw_next;
  uint32 phys;
  uint32 linked;
  uint32 pad;
};

_Static_assert(sizeof(struct utd) == 32, "TD is 32 bytes");
_Static_assert(sizeof(struct uqh) == 32, "QH is 32 bytes");

#define NUHCI       8                   // a chipset has up to six
#define U_MAXDEV    32
#define U_MAXEP     16
#define NTD_EP0     160                 // a 1 KB descriptor at 8 bytes a packet, and more
#define NTD_EP      128
#define NFRAMES     1024
#define MAXPORTS    8

struct uhci_ep {
  struct uqh *qh;
  struct utd *td;
  int    ntdmax;
  int    addr, type, mps;
  int    periodic, open, dead, sync;
  int    toggle;                        // DATA0/1 of the next packet
  struct usb_dev *owner;
  void  *buf;
  int    len;
  int    rearm;

  int    busy;
  volatile int done;
  int    ntd;
  int    d0, d1;
  int    in, control;
  int    t0;                            // the toggle the data started on
  int    result, actual;
  int    cancel_pending;
};

struct uhci_dev {
  int    used;
  struct usb_dev dev;
  struct uhci_ep ep0;
  struct uhci_ep ep[U_MAXEP];
  int    nep;
  int    parent, pport;
  int    usbaddr;                       // 0 until SET_ADDRESS, then slot
  struct usb_setup *setup;
};

struct uhci {
  struct pci_dev *pci;
  uint16 io;
  int    nports;
  struct spinlock lock;
  uint32 *frames;
  struct uqh *skel_int;                 // every frame starts here
  struct uqh *skel_async;               // ...and goes on to control and bulk
  int    can_sleep, running, gone;
  volatile int port_event, need_resume;
  uchar  root_dev[MAXPORTS + 1];
  uchar  port_failed[MAXPORTS + 1];
  struct uhci_dev devs[U_MAXDEV];
  int    ndevices;
};

static struct uhci uhcis[NUHCI];
static int nuhci;

static const struct usb_hc_ops uhci_ops;
static void free_device(struct uhci *x, int addr);
static void uhci_hotplug_tick(int due);
static int queue_in_locked(struct uhci *x, struct uhci_ep *ep);

static uint32 phys32(const void *p) { return (uint32)dma_phys(p); }

static inline uint16 rd16(struct uhci *x, int r) { return inw(x->io + r); }
static inline void wr16(struct uhci *x, int r, uint16 v) { outw(x->io + r, v); }

// ---------------------------------------------------------------------------
// Queue heads
// ---------------------------------------------------------------------------

static struct uqh *
qh_alloc(void)
{
  struct uqh *q = dma_alloc(sizeof(struct uqh), 32);
  if(q == 0)
    return 0;
  q->phys = phys32(q);
  q->head = LP_T;
  q->elem = LP_T;
  return q;
}

// Wait until the controller has gone on to another frame or two: then nothing
// it read from the schedule before now is in use. There is no doorbell.
static void
frame_wait(struct uhci *x)
{
  if(x->gone || (rd16(x, U_STS) & STS_HCH))
    return;
  uint16 f0 = rd16(x, U_FRNUM) & 0x7FF;
  for(int i = 0; i < 5000; i++){
    if(((rd16(x, U_FRNUM) - f0) & 0x7FF) >= 2)
      return;
    microdelay(1);
  }
}

// After the skeleton QH of its list: interrupt QHs after skel_int, control
// and bulk after skel_async. Caller holds x->lock, or is probing.
static void
qh_link(struct uhci *x, struct uhci_ep *ep)
{
  struct uqh *skel = ep->periodic ? x->skel_int : x->skel_async;
  struct uqh *q = ep->qh;

  if(q->linked)
    return;
  q->head = skel->head;
  q->sw_next = skel->sw_next;
  __sync_synchronize();
  skel->head = q->phys | LP_QH;
  skel->sw_next = q;
  q->linked = 1;
}

static void
qh_unlink(struct uhci *x, struct uhci_ep *ep)
{
  struct uqh *q = ep->qh;
  struct uqh *p = ep->periodic ? x->skel_int : x->skel_async;

  if(!q || !q->linked)
    return;
  while(p && p->sw_next != q)
    p = p->sw_next;
  if(p == 0)
    return;
  p->head = q->head;
  p->sw_next = q->sw_next;
  q->linked = 0;
  __sync_synchronize();
  frame_wait(x);
}

// Stop whatever is in flight: the QH pointed at nothing, a frame for the
// controller to notice, every TD inactive. Caller holds x->lock.
static void
ep_quiesce(struct uhci *x, struct uhci_ep *ep)
{
  ep->qh->elem = LP_T;
  __sync_synchronize();
  frame_wait(x);
  for(int i = 0; i < ep->ntdmax; i++)
    ep->td[i].cs &= ~CS_ACTIVE;
}

// ---------------------------------------------------------------------------
// Transfers
// ---------------------------------------------------------------------------

static void
td_fill(struct uhci_ep *ep, struct uhci_dev *ud, int i, int pid, uint32 phys,
        int len, int toggle, uint32 extra)
{
  struct utd *td = &ep->td[i];
  struct usb_dev *dev = &ud->dev;
  int ep_num = USB_EP_NUM(ep->addr);

  td->buf = len ? phys : 0;
  td->len = len;
  td->token = (uint32)pid | ((uint32)ud->usbaddr << 8) | ((uint32)ep_num << 15) |
              ((uint32)(toggle & 1) << 19) | ((uint32)((len - 1) & 0x7FF) << 21);
  td->cs = CS_ACTIVE | CS_CERR3 | extra |
           (dev->speed == USB_SPEED_LOW ? CS_LS : 0);
}

static void
chain(struct uhci_ep *ep, int n)
{
  for(int i = 0; i < n; i++)
    ep->td[i].link = i + 1 < n ? (phys32(&ep->td[i + 1]) | LP_VF) : LP_T;
}

static void
ep_start(struct uhci_ep *ep)
{
  ep->done = 0;
  ep->result = 0;
  ep->actual = 0;
  ep->busy = 1;
  __sync_synchronize();
  ep->qh->elem = phys32(&ep->td[0]);
  __sync_synchronize();
}

// Has the transfer finished? A short packet stops the queue where it is (SPD):
// for a control transfer that is the cue to go on to the status stage, which
// is done by pointing the QH at it; for anything else it is the end.
static int
ep_check(struct uhci_ep *ep)
{
  int actual = 0, good = 0;

  for(int i = 0; i < ep->ntd; i++){
    uint32 cs = ep->td[i].cs;

    if(cs & CS_ACTIVE)
      return 0;
    if(cs & CS_ERRORS){
      ep->result = (cs & CS_STALLED) && !(cs & (CS_BABBLE | CS_CRCTO | CS_BITSTUFF)) ? -EPIPE :
                   (cs & CS_BABBLE) ? -EOVERFLOW : -EPROTO;
      ep->actual = actual;
      if(!ep->control)
        ep->toggle = ep->t0 ^ (good & 1);
      ep->qh->elem = LP_T;
      return 1;
    }
    if(i >= ep->d0 && i < ep->d1){
      int got = (ep->td[i].token >> 21) == 0x7FF ? 0 : CS_ACTLEN(cs);
      if(got > (int)ep->td[i].len)
        got = ep->td[i].len;
      actual += got;
      good++;
      if(got < (int)ep->td[i].len && ep->in){
        if(ep->control && i != ep->ntd - 1){
          i = ep->ntd - 2;
          if(ep->td[ep->ntd - 1].cs & CS_ACTIVE){
            ep->qh->elem = phys32(&ep->td[ep->ntd - 1]);
            return 0;
          }
          continue;
        }
        break;
      }
    }
  }
  ep->result = 0;
  ep->actual = actual;
  if(!ep->control)
    ep->toggle = ep->t0 ^ (good & 1);
  ep->qh->elem = LP_T;
  return 1;
}

static void
scan(struct uhci *x)
{
  for(int a = 1; a < U_MAXDEV; a++){
    struct uhci_dev *d = &x->devs[a];
    if(!d->used)
      continue;
    for(int i = -1; i < d->nep; i++){
      struct uhci_ep *ep = i < 0 ? &d->ep0 : &d->ep[i];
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
ep_wait(struct uhci *x, struct uhci_ep *ep, int ms)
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
ep_acquire(struct uhci *x, struct uhci_ep *ep)
{
  while(ep->busy && !ep->dead){
    if(!x->can_sleep)
      return -1;
    sleep(ep, &x->lock);
  }
  return ep->dead ? -1 : 0;
}

static void
ep_release(struct uhci *x, struct uhci_ep *ep)
{
  ep->busy = 0;
  if(x->can_sleep)
    wakeup(ep);
}

static struct uhci_dev *
devof(struct usb_dev *u)
{
  struct uhci *x = u->hc;
  if(u->slot <= 0 || u->slot >= U_MAXDEV)
    return 0;
  struct uhci_dev *d = &x->devs[u->slot];
  return d->used ? d : 0;
}

static struct uhci_ep *
find_ep(struct uhci_dev *d, int addr)
{
  for(int i = 0; i < d->nep; i++)
    if(d->ep[i].qh && d->ep[i].addr == addr)
      return &d->ep[i];
  return 0;
}

// Lay out data packets from td[i]: one TD per max-packet. -1 if they do not fit.
static int
fill_packets(struct uhci_ep *ep, struct uhci_dev *dev, int i, int pid,
             uint32 phys, int len, int *toggle, int ntdmax, uint32 extra)
{
  int off = 0;
  do {
    int n = len - off > ep->mps ? ep->mps : len - off;
    if(i >= ntdmax)
      return -1;
    td_fill(ep, dev, i, pid, phys + off, n, *toggle, extra);
    *toggle ^= 1;
    off += n;
    i++;
  } while(off < len);
  return i;
}

static int
uhci_control(struct usb_dev *u, struct usb_setup *s, void *buf, int len)
{
  struct uhci *x = u->hc;
  struct uhci_dev *d = devof(u);
  struct uhci_ep *ep;
  int in = (s->bmRequestType & USB_DIR_IN) != 0;
  int n, rc, tog = 1;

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
  td_fill(ep, d, 0, PID_SETUP, phys32(d->setup), 8, 0, 0);
  ep->d0 = 1;
  n = 1;
  if(len > 0){
    n = fill_packets(ep, d, 1, in ? PID_IN : PID_OUT, phys32(buf), len,
                     &tog, ep->ntdmax - 1, in ? CS_SPD : 0);
    if(n < 0){
      ep_release(x, ep);
      release(&x->lock);
      cprintf("uhci: control transfer of %d bytes is too long\n", len);
      return -1;
    }
  }
  ep->d1 = n;
  td_fill(ep, d, n, (len == 0 || !in) ? PID_IN : PID_OUT, 0, 0, 1, CS_IOC);
  ep->ntd = n + 1;
  chain(ep, ep->ntd);
  ep_start(ep);

  rc = ep_wait(x, ep, 3000);
  if(rc < 0){
    if(rc == -ETIMEDOUT)
      cprintf("uhci: control transfer timed out (address %d, request 0x%x)\n",
              u->slot, s->bRequest);
    ep_quiesce(x, ep);
  } else
    rc = ep->result;
  ep_release(x, ep);
  release(&x->lock);

  if(rc == -EPIPE)
    kinfo("uhci: address %d stalled request 0x%x\n", u->slot, s->bRequest);
  else if(rc < 0 && rc != -ETIMEDOUT && rc != -ENODEV)
    cprintf("uhci: control transfer failed, %d (address %d, request 0x%x)\n",
            rc, u->slot, s->bRequest);
  return rc < 0 ? -1 : 0;
}

static int
run_xfer(struct uhci *x, struct uhci_dev *d, struct uhci_ep *ep, void *buf,
         int len, int ms, int *actual)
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
    if(chunk > ep->ntdmax * ep->mps)
      chunk = ep->ntdmax * ep->mps;
    int tog = ep->toggle;
    ep->control = 0;
    ep->in = in;
    ep->d0 = 0;
    ep->t0 = ep->toggle;
    ep->d1 = fill_packets(ep, d, 0, in ? PID_IN : PID_OUT, phys + total,
                          chunk, &tog, ep->ntdmax, in ? CS_SPD : 0);
    ep->ntd = ep->d1;
    ep->td[ep->ntd - 1].cs |= CS_IOC;
    chain(ep, ep->ntd);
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
sync_xfer(struct usb_dev *u, int ep_addr, void *buf, int len, int ms, int *actual)
{
  struct uhci *x = u->hc;
  struct uhci_dev *d = devof(u);
  struct uhci_ep *ep;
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
  rc = run_xfer(x, d, ep, buf, len, ms, actual);
  ep_release(x, ep);
  release(&x->lock);
  return rc;
}

static int
uhci_bulk(struct usb_dev *u, int ep_addr, void *buf, int len)
{
  int actual;
  int rc = sync_xfer(u, ep_addr, buf, len, 30000, &actual);
  if(rc == -ETIMEDOUT)
    cprintf("uhci: bulk transfer on ep 0x%x timed out\n", ep_addr);
  return rc < 0 ? rc : actual;
}

static int
uhci_xfer(struct usb_dev *u, int ep_addr, void *buf, int len, int *actual)
{
  return sync_xfer(u, ep_addr, buf, len, 0, actual);
}

static int
queue_in_locked(struct uhci *x, struct uhci_ep *ep)
{
  struct uhci_dev *d = devof(ep->owner);
  int tog;

  (void)x;
  if(!ep->open || ep->dead || ep->busy || ep->buf == 0 || d == 0)
    return ep->busy ? 0 : -1;
  ep->control = 0;
  ep->in = 1;
  ep->d0 = 0;
  ep->rearm = 0;
  ep->t0 = ep->toggle;
  tog = ep->toggle;
  ep->d1 = fill_packets(ep, d, 0, PID_IN, phys32(ep->buf), ep->len, &tog,
                        ep->ntdmax, CS_SPD);
  ep->ntd = ep->d1;
  ep->td[ep->ntd - 1].cs |= CS_IOC;
  chain(ep, ep->ntd);
  ep_start(ep);
  return 0;
}

static int
uhci_queue_in(struct usb_dev *u, int ep_addr, void *buf, int len)
{
  struct uhci *x = u->hc;
  struct uhci_dev *d = devof(u);
  struct uhci_ep *ep;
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
ep_alloc(struct uhci_ep *ep, int ntd)
{
  ep->qh = qh_alloc();
  ep->td = dma_alloc(sizeof(struct utd) * ntd, 32);
  ep->ntdmax = ntd;
  if(ep->qh == 0 || ep->td == 0){
    if(ep->qh) dma_free(ep->qh, sizeof(struct uqh));
    if(ep->td) dma_free(ep->td, sizeof(struct utd) * ntd);
    ep->qh = 0;
    ep->td = 0;
    return -1;
  }
  return 0;
}

static void
ep_free(struct uhci_ep *ep)
{
  if(ep->qh) dma_free(ep->qh, sizeof(struct uqh));
  if(ep->td) dma_free(ep->td, sizeof(struct utd) * ep->ntdmax);
  if(ep->buf) dma_free(ep->buf, ep->len);
  ep->qh = 0;
  ep->td = 0;
  ep->buf = 0;
  ep->open = 0;
}

static int
open_ep(struct usb_dev *u, const struct usb_endpoint_desc *epd, int sync)
{
  struct uhci *x = u->hc;
  struct uhci_dev *d = devof(u);
  int type = USB_EP_XFERTYPE(epd->bmAttributes);
  struct uhci_ep *ep, nep;
  int mps = epd->wMaxPacketSize & 0x7FF;

  if(d == 0)
    return -1;
  if(type != USB_EP_BULK && type != USB_EP_INTERRUPT){
    cprintf("uhci: endpoint 0x%x: only bulk and interrupt are supported\n",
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
  if(ep_alloc(&nep, NTD_EP) < 0)
    return -1;
  nep.addr = epd->bEndpointAddress;
  nep.type = type;
  nep.mps = mps ? (mps > 1023 ? 1023 : mps) : 8;
  nep.len = nep.mps;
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
  nep.open = 1;

  acquire(&x->lock);
  ep = 0;
  for(int i = 0; i < d->nep; i++)
    if(d->ep[i].qh == 0 && !d->ep[i].busy){ ep = &d->ep[i]; break; }
  if(ep == 0 && d->nep < U_MAXEP)
    ep = &d->ep[d->nep++];
  if(ep == 0 || !d->used){
    release(&x->lock);
    ep_free(&nep);
    return -1;
  }
  *ep = nep;
  qh_link(x, ep);
  release(&x->lock);
  return 0;
}

static int uhci_open_ep(struct usb_dev *u, const struct usb_endpoint_desc *e)
{ return open_ep(u, e, 0); }

static int uhci_claim_ep(struct usb_dev *u, const struct usb_endpoint_desc *e,
                         const uchar *c)
{ (void)c; return open_ep(u, e, 1); }

static int
uhci_cancel(struct usb_dev *u, int ep_addr)
{
  struct uhci *x = u->hc;
  struct uhci_dev *d = devof(u);
  struct uhci_ep *ep;

  if(d == 0)
    return -ENODEV;
  acquire(&x->lock);
  ep = find_ep(d, ep_addr);
  if(ep && ep->busy && !ep->done){
    ep_quiesce(x, ep);
    ep_check(ep);
    ep->result = -ENOENT;
    ep->done = 1;
    if(x->can_sleep)
      wakeup(ep);
  } else if(ep && !ep->busy)
    ep->cancel_pending = 1;
  release(&x->lock);
  return ep ? 0 : -ENODEV;
}

static int
uhci_reset_ep(struct usb_dev *u, int ep_addr)
{
  struct uhci *x = u->hc;
  struct uhci_dev *d = devof(u);
  struct uhci_ep *ep;

  if(d == 0)
    return -1;
  acquire(&x->lock);
  ep = find_ep(d, ep_addr);
  if(ep){
    if(ep->busy)
      ep_quiesce(x, ep);
    ep->qh->elem = LP_T;
    ep->toggle = 0;
    ep->cancel_pending = 0;
  }
  release(&x->lock);
  return ep ? 0 : -1;
}

static int
uhci_drop_ep(struct usb_dev *u, int ep_addr)
{
  struct uhci *x = u->hc;
  struct uhci_dev *d = devof(u);
  struct uhci_ep *ep, old;

  if(d == 0)
    return -1;
  acquire(&x->lock);
  ep = find_ep(d, ep_addr);
  if(ep == 0 || ep->busy){
    release(&x->lock);
    return ep ? -1 : 0;
  }
  qh_unlink(x, ep);
  old = *ep;
  memset(ep, 0, sizeof *ep);
  release(&x->lock);
  ep_free(&old);
  return 0;
}

static int
uhci_set_hub(struct usb_dev *u, int nports, int mtt)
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
  return uhci_control(u, &s, buf, len);
}

static int
attach_device(struct uhci *x, const struct usb_dev *proto, int parent, int pport)
{
  struct usb_device_desc *desc = 0;
  struct uhci_dev *d;
  struct usb_setup s;
  int addr, mps0 = 8;

  for(addr = 1; addr < U_MAXDEV; addr++)
    if(!x->devs[addr].used)
      break;
  if(addr == U_MAXDEV){
    cprintf("uhci: %d devices already; this one is not used\n", U_MAXDEV - 1);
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
  d->dev.ops = &uhci_ops;
  d->dev.hc = x;
  d->dev.in_use = 0;

  d->setup = dma_alloc(64, 64);
  desc = dma_alloc(64, 64);
  if(d->setup == 0 || desc == 0 || ep_alloc(&d->ep0, NTD_EP0) < 0)
    goto fail;
  d->ep0.type = USB_EP_CONTROL;
  d->ep0.addr = 0;
  d->ep0.mps = mps0;
  d->ep0.open = 1;
  d->ep0.owner = &d->dev;
  acquire(&x->lock);
  qh_link(x, &d->ep0);
  release(&x->lock);

  // The TDs carry the address, so until SET_ADDRESS they say 0 (usbaddr);
  // the ops still find the device by its slot.
  d->dev.slot = addr;
  d->usbaddr = 0;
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
  if(uhci_control(&d->dev, &s, 0, 0) < 0){
    cprintf("uhci: device on port %d would not take address %d\n",
            proto->port, addr);
    goto fail;
  }
  d->usbaddr = addr;
  microdelay(10000);
  d->ep0.mps = mps0;

  if(get_descriptor(&d->dev, USB_DT_DEVICE, desc, sizeof(*desc)) < 0)
    goto fail;

  kinfo("usb: uhci port %d%s address %d %x:%x, %s speed\n",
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
free_device(struct uhci *x, int addr)
{
  struct uhci_dev *d = &x->devs[addr];

  if(!d->used)
    return;
  for(int a = 1; a < U_MAXDEV; a++)
    if(a != addr && x->devs[a].used && x->devs[a].parent == addr)
      free_device(x, a);

  acquire(&x->lock);
  for(int i = -1; i < d->nep; i++){
    struct uhci_ep *ep = i < 0 ? &d->ep0 : &d->ep[i];
    if(!ep->qh)
      continue;
    qh_unlink(x, ep);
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
    struct uhci_ep *ep = i < 0 ? &d->ep0 : &d->ep[i];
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
uhci_attach(struct usb_dev *hub, int hub_port, int speed)
{
  struct uhci *x = hub->hc;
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
uhci_detach(struct usb_dev *hub, int hub_port)
{
  struct uhci *x = hub->hc;

  for(int a = 1; a < U_MAXDEV; a++)
    if(x->devs[a].used && x->devs[a].parent == hub->slot &&
       x->devs[a].pport == hub_port)
      free_device(x, a);
}

static void
port_write(struct uhci *x, int p, uint16 set, uint16 clear)
{
  uint16 v = rd16(x, U_PORTSC(p));
  wr16(x, U_PORTSC(p), (uint16)(((v & PS_KEEP) & ~clear) | set));
}

// Reset a root port, enable it, and bring up what is there.
static int
enumerate_port(struct uhci *x, int p)
{
  struct usb_dev proto;
  uint16 sc = rd16(x, U_PORTSC(p));
  int addr, i;

  if(!(sc & PS_CCS))
    return 0;
  port_write(x, p, PS_PR, 0);
  microdelay(50000);
  port_write(x, p, 0, PS_PR);
  microdelay(100);
  port_write(x, p, PS_CSC | PS_PEC, 0);
  for(i = 0; i < 10; i++){
    port_write(x, p, PS_PE, 0);
    microdelay(10000);
    sc = rd16(x, U_PORTSC(p));
    if(!(sc & PS_CCS))
      return 0;
    if(sc & PS_PE)
      break;
    port_write(x, p, PS_CSC | PS_PEC, 0);
  }
  if(!(sc & PS_PE)){
    cprintf("uhci: port %d would not enable\n", p);
    return -1;
  }
  microdelay(10000);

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

static void
legacy_off(struct uhci *x)
{
  struct pci_dev *d = x->pci;
  uint32 v = pci_read32(d->bus, d->slot, d->func, USBLEGSUP);
  pci_write32(d->bus, d->slot, d->func, USBLEGSUP,
              (v & 0xFFFF0000u) | USBLEGSUP_RWC);
}

static int
reset_controller(struct uhci *x)
{
  int i;

  wr16(x, U_INTR, 0);
  wr16(x, U_CMD, 0);
  wr16(x, U_CMD, CMD_GRESET);
  microdelay(50000);
  wr16(x, U_CMD, 0);
  microdelay(10000);
  wr16(x, U_CMD, CMD_HCRESET);
  for(i = 0; i < 100 && (rd16(x, U_CMD) & CMD_HCRESET); i++)
    microdelay(1000);
  if(rd16(x, U_CMD) & CMD_HCRESET){
    cprintf("uhci: controller would not reset\n");
    return -1;
  }
  return 0;
}

static void
init_schedule(struct uhci *x)
{
  x->skel_async->head = LP_T;
  x->skel_async->elem = LP_T;
  x->skel_async->sw_next = 0;
  x->skel_async->linked = 1;
  x->skel_int->head = x->skel_async->phys | LP_QH;
  x->skel_int->elem = LP_T;
  x->skel_int->sw_next = 0;
  x->skel_int->linked = 1;
  for(int i = 0; i < NFRAMES; i++)
    x->frames[i] = x->skel_int->phys | LP_QH;
}

static int
start_controller(struct uhci *x)
{
  int i;

  outl(x->io + U_FLBASE, phys32(x->frames));
  wr16(x, U_FRNUM, 0);
  outb(x->io + U_SOF, 64);
  wr16(x, U_STS, STS_ALL);
  wr16(x, U_CMD, CMD_RS | CMD_CF | CMD_MAXP);
  for(i = 0; i < 100 && (rd16(x, U_STS) & STS_HCH); i++)
    microdelay(1000);
  if(rd16(x, U_STS) & STS_HCH){
    cprintf("uhci: controller would not start\n");
    return -1;
  }
  return 0;
}

// The number of root ports: the specification says two, but a controller may
// have more, and a port register reads with bit 7 set where there is one.
static int
count_ports(struct uhci *x)
{
  int n;
  for(n = 0; n < MAXPORTS; n++){
    uint16 v = rd16(x, U_PORTSC(n + 1));
    if(!(v & 0x0080) || v == 0xFFFF)
      break;
  }
  return n < 2 ? 2 : n;
}

static void
uhci_irq(void *arg)
{
  struct uhci *x = arg;
  uint16 sts = rd16(x, U_STS);
  uint16 bits = sts & (STS_USBINT | STS_ERR | STS_RD | STS_HSE | STS_HCPE);

  if(bits == 0 || sts == 0xFFFF)
    return;
  wr16(x, U_STS, bits);
  if(bits & (STS_HSE | STS_HCPE))
    cprintf("uhci: controller error (status %x); it has stopped\n", sts);
  if(bits & STS_RD)
    x->port_event = 1;
  acquire(&x->lock);
  scan(x);
  release(&x->lock);
}

static int
uhci_probe(struct pci_dev *d)
{
  struct uhci *x;
  int bar = -1;

  if(d->prog_if != 0x00)
    return -1;
  if(nuhci >= NUHCI)
    return -1;
  // BAR 4 by the specification; any I/O BAR if a part puts it elsewhere.
  if(d->bar[4].base && d->bar[4].is_io)
    bar = 4;
  for(int i = 0; bar < 0 && i < 6; i++)
    if(d->bar[i].base && d->bar[i].is_io)
      bar = i;
  if(bar < 0)
    return -1;

  x = &uhcis[nuhci];
  memset(x, 0, sizeof *x);
  x->pci = d;
  x->io = (uint16)d->bar[bar].base;
  initlock(&x->lock, "uhci");
  pci_enable(d, PCI_CMD_IO | PCI_CMD_BUS_MASTER);

  // The firmware's keyboard emulation goes first: it traps port 60h/64h and
  // drives this controller from SMM.
  legacy_off(x);
  if(reset_controller(x) < 0)
    return -1;
  x->nports = count_ports(x);

  x->frames = dma_alloc(NFRAMES * 4, 4096);
  x->skel_int = qh_alloc();
  x->skel_async = qh_alloc();
  if(x->frames == 0 || x->skel_int == 0 || x->skel_async == 0){
    cprintf("uhci: out of DMA memory\n");
    return -1;
  }
  init_schedule(x);
  if(start_controller(x) < 0)
    return -1;
  kinfo("uhci: I/O %x, %d ports\n", x->io, x->nports);

  microdelay(100000);
  for(int p = 1; p <= x->nports; p++)
    if(enumerate_port(x, p) < 0)
      x->port_failed[p] = 1;
  for(int p = 1; p <= x->nports; p++)
    port_write(x, p, rd16(x, U_PORTSC(p)) & (PS_CSC | PS_PEC), 0);

  usb_bus_add(x, d->bus, d->slot, d->func);
  usb_bus_ports(x, x->nports);

  x->can_sleep = 1;
  if(pci_irq_attach(d, uhci_irq, x, "uhci", 0) < 0)
    kinfo("uhci: no interrupt; transfers will be polled\n");
  else {
    x->running = 1;
    wr16(x, U_STS, STS_ALL);
    wr16(x, U_INTR, INTR_TIMEOUT | INTR_IOC | INTR_SP);
  }
  usb_tick_register(uhci_hotplug_tick);
  nuhci++;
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
scan_ports(struct uhci *x)
{
  for(int p = 1; p <= x->nports; p++){
    uint16 sc = rd16(x, U_PORTSC(p));
    uint16 chg = sc & (PS_CSC | PS_PEC);
    int addr = x->root_dev[p];

    if(chg)
      port_write(x, p, chg, 0);
    if(!(sc & PS_CCS)){
      x->port_failed[p] = 0;
      if(addr){
        kinfo("usb: uhci port %d: unplugged\n", p);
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
    if(!(rd16(x, U_PORTSC(p)) & PS_CCS))
      continue;
    kinfo("usb: uhci port %d: plugged in\n", p);
    if(enumerate_port(x, p) < 0)
      x->port_failed[p] = 1;
  }
}

static void
reinit(struct uhci *x)
{
  int was_running = x->running;

  x->need_resume = 0;
  x->gone = 1;
  x->running = 0;
  for(int a = 1; a < U_MAXDEV; a++)
    if(x->devs[a].used)
      free_device(x, a);
  memset(x->root_dev, 0, sizeof x->root_dev);
  memset(x->port_failed, 0, sizeof x->port_failed);
  pci_enable(x->pci, PCI_CMD_IO | PCI_CMD_BUS_MASTER);
  legacy_off(x);
  if(reset_controller(x) < 0)
    return;
  init_schedule(x);
  if(start_controller(x) < 0)
    return;
  x->gone = 0;
  if(was_running){
    x->running = 1;
    wr16(x, U_STS, STS_ALL);
    wr16(x, U_INTR, INTR_TIMEOUT | INTR_IOC | INTR_SP);
  }
  x->port_event = 1;
}

static int
uhci_resume(struct pci_dev *d)
{
  for(int i = 0; i < nuhci; i++)
    if(uhcis[i].pci == d){
      uhcis[i].gone = 1;
      uhcis[i].need_resume = 1;
    }
  return 0;
}

static void
uhci_hotplug_tick(int due)
{
  for(int i = 0; i < nuhci; i++){
    struct uhci *x = &uhcis[i];

    if(x->need_resume)
      reinit(x);
    if(x->gone)
      continue;
    acquire(&x->lock);
    scan(x);
    for(int a = 1; a < U_MAXDEV; a++){
      struct uhci_dev *d = &x->devs[a];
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
uhci_dump(void)
{
  for(int i = 0; i < nuhci; i++){
    struct uhci *x = &uhcis[i];
    cprintf("uhci%d: io %x cmd %x sts %x frnum %x, %d devices, %s\n", i, x->io,
            rd16(x, U_CMD), rd16(x, U_STS), rd16(x, U_FRNUM), x->ndevices,
            x->running ? "interrupts" : "polled");
    for(int p = 1; p <= x->nports; p++)
      cprintf("  port %d: portsc %x, address %d\n", p, rd16(x, U_PORTSC(p)),
              x->root_dev[p]);
  }
}

static const struct usb_hc_ops uhci_ops = {
  .control   = uhci_control,
  .open_ep   = uhci_open_ep,
  .queue_in  = uhci_queue_in,
  .bulk      = uhci_bulk,
  .attach    = uhci_attach,
  .set_hub   = uhci_set_hub,
  .detach    = uhci_detach,
  .claim_ep  = uhci_claim_ep,
  .xfer      = uhci_xfer,
  .cancel    = uhci_cancel,
  .reset_ep  = uhci_reset_ep,
  .drop_ep   = uhci_drop_ep,
};

static const struct pci_match uhci_match[] = {
  { PCI_ANY, PCI_ANY, PCI_CLASS_SERIAL_BUS, 0x03 },
  { 0, 0, 0, 0 },
};

const struct pci_driver uhci_driver = {
  .name   = "uhci",
  .match  = uhci_match,
  .probe  = uhci_probe,
  .resume = uhci_resume,
};
