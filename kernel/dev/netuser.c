// SPDX-License-Identifier: GPL-2.0-or-later
//
// /dev/netdev -- a network interface whose backend is a process.
// See include/net/netuser.h.
//
// The shape is `/dev/pci`'s, deliberately, and for the same reasons. One
// device, one owner, claimed and released, and the kernel takes it back when
// the process dies -- because the process it is handed to is by assumption one
// that may crash, which is the entire argument for it being a process.
//
// What is different is the direction. `/dev/pci` hands a device *to* a
// process; this lets a process *be* a device. The kernel is the consumer here
// and the process is the driver, so the queues run the other way and the
// vtable is ours rather than theirs.

#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "core/spinlock.h"
#include "core/sleeplock.h"
#include "fs/fs.h"
#include "fs/file.h"
#include "uapi/errno.h"
#include "arch/memlayout.h"
#include "arch/mmu.h"
#include "core/proc.h"
#include "core/uaccess.h"
#include "dev/device.h"
#include "dev/netdev.h"
#include "core/sbuf.h"
#include "core/dbg.h"
#include "net/netuser.h"

struct frame {
  int   len;
  uint8 data[NETUSER_MTU];
};

// Two rings. `tx` is what the stack has handed down and the process has not
// yet read; `rx` is what the process has written and the stack has not yet
// polled. Both are single-producer/single-consumer in practice -- one process
// on one side, the network thread on the other -- but the lock is taken
// anyway, because "in practice" is not a property the scheduler guarantees.
//
// One of these per minor: /dev/netdev is 0, /dev/netdev1../dev/netdev7 the
// rest, so one process can be several interfaces -- one Linux in LKL driving
// two cards is two of them. The minor is the one piece of per-open state a
// character device sees (as /dev/dbgro uses it), so which node was opened
// *is* which interface.
struct nuslot {
  struct spinlock lock;
  struct proc    *owner;
  struct device  *dev;
  uint8           mac[6];

  struct frame    tx[NETUSER_QLEN];
  uint            tx_head, tx_tail;      // monotonic, indexed mod QLEN

  struct frame    rx[NETUSER_QLEN];
  uint            rx_head, rx_tail;

  struct netuser_stat st;
};

static struct nuslot nus[NETUSER_SLOTS];
static int nu_inited;

static struct nuslot *
slot(uint minor)
{
  return minor < NETUSER_SLOTS ? &nus[minor] : 0;
}

static void
netuser_once(void)
{
  if (!nu_inited) {
    for (int i = 0; i < NETUSER_SLOTS; i++)
      initlock(&nus[i].lock, "netuser");
    nu_inited = 1;
  }
}

// --- the vtable the kernel sees ---------------------------------------------

// Queue a frame for the process to read.
//
// Returns -1 when the ring is full, which netdev.h defines as congestion
// rather than failure -- the caller is expected to come back. That matters
// here more than it does for real hardware: the "wire" is a process that may
// not have been scheduled yet, and treating a full ring as an error would drop
// packets every time the machine was busy.
static int
netuser_transmit(struct device *d, const void *frame, int len)
{
  int rv = 0;

  struct nuslot *s = d->priv;
  if (len <= 0 || len > NETUSER_MTU)
    return -1;

  acquire(&s->lock);
  if (!s->owner) {
    release(&s->lock);
    return -1;
  }
  if (s->tx_head - s->tx_tail >= NETUSER_QLEN) {
    s->st.tx_dropped++;
    rv = -1;
  } else {
    struct frame *f = &s->tx[s->tx_head % NETUSER_QLEN];
    memmove(f->data, frame, len);
    f->len = len;
    s->tx_head++;
    s->st.tx_frames++;
    s->st.tx_bytes += len;
  }
  release(&s->lock);

  if (rv == 0) {
    wakeup(&s->tx_head);
    poll_kick();
  }
  return rv;
}

// Take a frame the process wrote, if there is one. Never blocks: net_eth_poll
// calls this in a loop and decides for itself when to stop.
static int
netuser_receive(struct device *d, void *out, int cap)
{
  int len = 0;

  struct nuslot *s = d->priv;
  acquire(&s->lock);
  if (s->rx_head != s->rx_tail) {
    struct frame *f = &s->rx[s->rx_tail % NETUSER_QLEN];
    len = f->len;
    if (len > cap)
      len = cap;
    memmove(out, f->data, len);
    s->rx_tail++;
  }
  release(&s->lock);
  return len;
}

static const unsigned char *
netuser_mac(struct device *d)
{
  struct nuslot *s = d->priv;
  return s->mac;
}

// Up exactly while somebody is holding the descriptor.
//
// This is the honest answer and it is also the useful one: a link that stays
// up after its driver died is a link that swallows every packet sent to it.
static int
netuser_link_up(struct device *d)
{
  struct nuslot *s = d->priv;
  return s->owner != 0;
}

static const struct netdev_ops netuser_ops = {
  .transmit = netuser_transmit,
  .receive  = netuser_receive,
  .mac      = netuser_mac,
  .link_up  = netuser_link_up,
};

// --- claiming and releasing --------------------------------------------------

static void
netuser_drop(struct nuslot *s)
{
  // The device stays registered. Removing it would mean unpicking it from
  // lwIP's interface list, which nothing in that stack supports -- and leaving
  // it with link_up() answering false is the same thing from the stack's point
  // of view, without inventing a teardown path nobody else has.
  s->owner   = 0;
  s->tx_head = s->tx_tail = 0;
  s->rx_head = s->rx_tail = 0;
  s->st.attached = 0;
}

static int
do_create(struct nuslot *s, uint64 argp)
{
  struct netuser_create c;
  struct device *d;
  int first = 0;

  if (copy_from_user(&c, argp, sizeof(c)) < 0)
    return -EFAULT;

  netuser_once();
  acquire(&s->lock);
  if (s->owner) {
    release(&s->lock);
    return -EBUSY;               // one interface, one process
  }
  s->owner = proc_leader(myproc());
  for (int i = 0; i < 6; i++)
    s->mac[i] = c.mac[i];
  s->tx_head = s->tx_tail = 0;
  s->rx_head = s->rx_tail = 0;
  s->st.attached = 1;
  d = s->dev;
  release(&s->lock);

  // Registered once and reused. A process that comes back after crashing gets
  // the same interface rather than a second one, which is what makes restart
  // invisible to anything above -- the same property H2 built for the GPU.
  if (!d) {
    c.name[sizeof(c.name) - 1] = 0;
    d = device_add(c.name[0] ? c.name : "eth", DEVBUS_PLATFORM, DEVCLASS_NET,
                   "netuser");
    if (!d) {
      acquire(&s->lock);
      netuser_drop(s);
      release(&s->lock);
      return -ENOSPC;
    }
    device_set_desc(d, "a process, acting as a network interface");
    d->ops  = (void *)&netuser_ops;
    d->priv = s;
    s->dev  = d;
    first   = 1;
  }

  if (first) {
    // Hand it to the stack. net_attach_late() adds it to lwIP's interface list
    // *and* starts DHCP on it, which netinit()'s boot-time walk cannot do for
    // something that did not exist yet -- an interface that only appears once
    // a program has started would otherwise come up with no address and no way
    // to ever get one.
    if (net_attach_late(d) < 0) {
      cprintf("netuser: the network stack would not take the interface\n");
      acquire(&s->lock);
      netuser_drop(s);
      release(&s->lock);
      return -ENOSPC;
    }
    cprintf("netuser: %s is a process now, %x:%x:%x:%x:%x:%x\n", d->name,
            s->mac[0], s->mac[1], s->mac[2], s->mac[3], s->mac[4], s->mac[5]);
  }
  return 0;
}

static int
do_release(struct nuslot *s)
{
  netuser_once();
  acquire(&s->lock);
  if (s->owner == proc_leader(myproc()))
    netuser_drop(s);
  release(&s->lock);
  wakeup(&s->tx_head);
  return 0;
}

// Called from exit(), beside pciuser_release_all(), and for the same reason: a
// driver that crashed must not leave an interface that claims to be up.
void
netuser_release_all(struct proc *p)
{
  netuser_once();
  for (int i = 0; i < NETUSER_SLOTS; i++) {
    struct nuslot *s = &nus[i];
    acquire(&s->lock);
    if (s->owner == p)
      netuser_drop(s);
    release(&s->lock);
    wakeup(&s->tx_head);
  }
}

int
netuser_ioctl(uint minor, uint64 request, uint64 argp)
{
  struct nuslot *s = slot(minor);

  if (!s)
    return -ENXIO;
  switch (request) {
  case NETUSERIOC_CREATE:  return do_create(s, argp);
  case NETUSERIOC_RELEASE: return do_release(s);
  case NETUSERIOC_STAT: {
    struct netuser_stat st;
    netuser_once();
    acquire(&s->lock);
    st = s->st;
    release(&s->lock);
    if (copy_to_user(argp, &st, sizeof(st)) < 0)
      return -EFAULT;
    return 0;
  }
  default:
    return -ENOTTY;
  }
}

// --- the descriptor ----------------------------------------------------------

// A frame the stack wants sent. Blocks until there is one.
int
netuser_read(struct inode *ip, uint64 off, char *dst, int n)
{
  struct nuslot *s = slot(ip->minor);
  struct frame *f;
  int len;

  if (!s)
    return -ENXIO;
  (void)off;
  netuser_once();

  if (s->owner != proc_leader(myproc()))
    return -EACCES;

  iunlock(ip);
  acquire(&s->lock);
  while (s->tx_head == s->tx_tail) {
    if (myproc()->killed || s->owner != proc_leader(myproc())) {
      release(&s->lock);
      ilock(ip);
      return -1;
    }
    sleep(&s->tx_head, &s->lock);
  }
  f   = &s->tx[s->tx_tail % NETUSER_QLEN];
  len = f->len;
  if (len > n)
    len = n;
  memmove(dst, f->data, len);
  s->tx_tail++;
  release(&s->lock);
  ilock(ip);
  return len;
}

// A frame that arrived. Handed to the stack at its next poll.
int
netuser_write(struct inode *ip, uint64 off, char *src, int n)
{
  struct nuslot *s = slot(ip->minor);
  (void)off;
  if (!s)
    return -ENXIO;
  netuser_once();

  if (s->owner != proc_leader(myproc()))
    return -EACCES;
  if (n <= 0 || n > NETUSER_MTU)
    return -EINVAL;

  acquire(&s->lock);
  if (s->rx_head - s->rx_tail >= NETUSER_QLEN) {
    // Dropped, and counted. The alternative is blocking the driver until the
    // stack catches up, which on a receive path means the driver stops reading
    // its hardware and the hardware drops it instead -- the same packet lost,
    // further from anything that can say so.
    s->st.rx_dropped++;
    release(&s->lock);
    return n;
  }
  {
    struct frame *f = &s->rx[s->rx_head % NETUSER_QLEN];
    memmove(f->data, src, n);
    f->len = n;
    s->rx_head++;
    s->st.rx_frames++;
    s->st.rx_bytes += n;
  }
  release(&s->lock);
  return n;
}

// Whether a read would return without blocking, so O_NONBLOCK and poll() work
// without the driver growing a flags argument. See struct devsw.
int
netuser_ready(struct inode *ip)
{
  struct nuslot *s = slot(ip->minor);
  int r;
  if (!s)
    return 0;
  netuser_once();
  acquire(&s->lock);
  r = (s->tx_head != s->tx_tail);
  release(&s->lock);
  return r;
}

// --- what the debugger can be told -------------------------------------------

static void
netuser_dump(struct sbuf *out, const char *arg)
{
  int any = 0;
  (void)arg;
  netuser_once();

  for (int i = 0; i < NETUSER_SLOTS; i++) {
  struct nuslot *s = &nus[i];
  acquire(&s->lock);
  if (!s->dev) {
    release(&s->lock);
    continue;
  }
  any = 1;
  sb_puts(out, "  interface ");
  sb_puts(out, s->dev->name);
  sb_puts(out, s->owner ? "  up, held by pid " : "  DOWN, nobody holds it");
  if (s->owner)
    sb_putu(out, s->owner->pid);
  sb_putc(out, '\n');

  sb_puts(out, "  mac       ");
  for (int i = 0; i < 6; i++) {
    sb_puthex(out, s->mac[i], 2);
    if (i < 5) sb_putc(out, ':');
  }
  sb_putc(out, '\n');

  sb_puts(out, "\n  tx  "); sb_putu(out, s->st.tx_frames);
  sb_puts(out, " frames, ");  sb_putu(out, s->st.tx_bytes);
  sb_puts(out, " bytes, ");   sb_putu(out, s->st.tx_dropped);
  sb_puts(out, " dropped, "); sb_putu(out, s->tx_head - s->tx_tail);
  sb_puts(out, " waiting to be read\n");

  sb_puts(out, "  rx  "); sb_putu(out, s->st.rx_frames);
  sb_puts(out, " frames, ");  sb_putu(out, s->st.rx_bytes);
  sb_puts(out, " bytes, ");   sb_putu(out, s->st.rx_dropped);
  sb_puts(out, " dropped, "); sb_putu(out, s->rx_head - s->rx_tail);
  sb_puts(out, " waiting for the stack\n");
  release(&s->lock);
  }
  if (!any)
    sb_puts(out, "  (no process has ever claimed /dev/netdev)\n");
}

void
netuser_init(void)
{
  netuser_once();
  dbg_register("netuser", netuser_dump,
               "the interface backed by a process, and what has moved");
}
