// The IPv4 routing table.
//
// lwIP routes in three steps (ip4_route): an interface whose own subnet holds
// the destination, then LWIP_HOOK_IP4_ROUTE_SRC, then the default interface;
// and for a destination off the interface's subnet it asks
// LWIP_HOOK_ETHARP_GET_GW which gateway to hand the frame to, falling back to
// the interface's own (DHCP's). This file is those two hooks and the table
// behind them. What lwIP already knows -- the connected subnets and DHCP's
// default route -- is not copied in here; it is *shown* alongside the table,
// so `route` and `ip route` see the whole picture and there is one source of
// truth for each kind of route.
//
//   route add -net 192.168.7.0 netmask 255.255.255.0 gw 10.0.2.2
//   ip route add 192.168.7.0/24 via 10.0.2.2 dev eth0
//   route del default
//
// Read: /proc/net/route (Linux's format) and RTM_GETROUTE. Written by
// SIOCADDRT/SIOCDELRT and RTM_NEWROUTE/RTM_DELROUTE, by root only.
//
// Addresses here are in network byte order throughout, as lwIP keeps them and
// as /proc/net/route prints them.

#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "core/sbuf.h"
#include "arch/mmu.h"
#include "core/proc.h"
#include "core/uaccess.h"
#include "uapi/errno.h"
#include "dev/device.h"
#include "dev/netdev.h"
#include "net/route.h"

#include "lwip/netif.h"
#include "lwip/ip4_addr.h"

void lwip_sys_lock(void);
void lwip_sys_unlock(void);

#define NROUTE 32

struct route {
  int        used;
  uint32     dst, mask;        // network order
  ip4_addr_t gw;               // 0: on-link through ifi
  int        ifi;              // eth index, or -1: whichever reaches gw
  int        metric;
};

static struct route rt[NROUTE];

static int
masklen(uint32 mask)
{
  uint32 m = ntohl_u32(mask);
  int n = 0;
  while (m & 0x80000000u) { n++; m <<= 1; }
  return n;
}

static int
usable(struct netif *n)
{
  return n && netif_is_up(n) && netif_is_link_up(n) && netif_addr4(n) != 0;
}

// The interface a route leaves by: its own, or the one whose subnet holds its
// gateway.
static struct netif *
route_netif(const struct route *r)
{
  if (r->ifi >= 0)
    return net_eth_netif(r->ifi);
  uint32 g = ip4_addr_get_u32(&r->gw);
  for (int i = 0; i < net_eth_count(); i++) {
    struct netif *n = net_eth_netif(i);
    if (usable(n) && ((g ^ netif_addr4(n)) & netif_mask4(n)) == 0)
      return n;
  }
  return 0;
}

// Longest prefix, then lowest metric, among routes whose interface is usable.
static struct route *
best(uint32 dest, struct netif *only)
{
  struct route *b = 0;
  for (int i = 0; i < NROUTE; i++) {
    struct route *r = &rt[i];
    if (!r->used || ((dest ^ r->dst) & r->mask) != 0)
      continue;
    struct netif *n = route_netif(r);
    if (!usable(n) || (only && n != only))
      continue;
    if (!b || masklen(r->mask) > masklen(b->mask) ||
        (r->mask == b->mask && r->metric < b->metric))
      b = r;
  }
  return b;
}

// LWIP_HOOK_IP4_ROUTE_SRC. Called with lwIP's lock held. NULL hands the
// decision back to lwIP: its connected subnets, then the default interface.
//
// lwIP calls this from two places, and in ip4_route_src() it is asked
// *before* the connected subnets are checked. So the table must never
// overrule a directly attached network here: a user default route (0/0
// matches everything) once sent 127.0.0.1 out of eth0, and every loopback
// connection on the machine hung. Loopback and connected subnets answer NULL.
struct netif *
schos_route_netif(const ip4_addr_t *dest)
{
  uint32 d = ip4_addr_get_u32(dest);
  if ((ntohl_u32(d) >> 24) == 127)
    return 0;
  struct netif *n;
  NETIF_FOREACH(n)
    if (usable(n) &&
        ((d ^ netif_addr4(n)) & netif_mask4(n)) == 0)
      return 0;
  struct route *r = best(d, 0);
  return r ? route_netif(r) : 0;
}

// LWIP_HOOK_ETHARP_GET_GW: the next hop for a destination off `netif`'s
// subnet. NULL means the interface's own gateway.
const ip4_addr_t *
schos_route_gw(struct netif *netif, const ip4_addr_t *dest)
{
  struct route *r = best(ip4_addr_get_u32(dest), netif);
  if (r && ip4_addr_get_u32(&r->gw) != 0)
    return &r->gw;
  return 0;
}

// --- changing it ------------------------------------------------------------

static int
may_change(void)
{
  struct proc *p = myproc();
  return p && p->euid == 0;
}

int
route_add(uint32 dst, uint32 mask, uint32 gw, int ifi, int metric)
{
  if (!may_change())
    return -EPERM;
  if ((dst & ~mask) != 0)
    return -EINVAL;                       // host bits set under the mask
  if (gw == 0 && ifi < 0)
    return -EINVAL;                       // nowhere to send it
  if (ifi >= net_eth_count())
    return -ENODEV;

  int r = -ENOBUFS;
  lwip_sys_lock();
  for (int i = 0; i < NROUTE; i++)
    if (rt[i].used && rt[i].dst == dst && rt[i].mask == mask &&
        rt[i].metric == metric) {
      r = -EEXIST;
      goto out;
    }
  for (int i = 0; i < NROUTE; i++)
    if (!rt[i].used) {
      rt[i].used = 1;
      rt[i].dst = dst;
      rt[i].mask = mask;
      ip4_addr_set_u32(&rt[i].gw, gw);
      rt[i].ifi = ifi;
      rt[i].metric = metric;
      // A default route the user set is the default: lwIP's own falls back
      // behind it, and comes back if it is deleted.
      if (mask == 0) {
        struct netif *n = route_netif(&rt[i]);
        if (n)
          netif_set_default(n);
      }
      r = 0;
      break;
    }
out:
  lwip_sys_unlock();
  return r;
}

int
route_del(uint32 dst, uint32 mask, uint32 gw, int ifi)
{
  if (!may_change())
    return -EPERM;

  int r = -ESRCH;
  lwip_sys_lock();
  for (int i = 0; i < NROUTE; i++) {
    struct route *e = &rt[i];
    if (!e->used || e->dst != dst || e->mask != mask)
      continue;
    if (gw && ip4_addr_get_u32(&e->gw) != gw)
      continue;
    if (ifi >= 0 && e->ifi >= 0 && e->ifi != ifi)
      continue;
    e->used = 0;
    r = 0;
    break;
  }
  // `route del default` with no default of the user's: the one lwIP made from
  // DHCP. Taking it away is what the command asks for, so there is then no
  // default route until one is added or the interface comes up again.
  if (r == -ESRCH && dst == 0 && mask == 0 && netif_default) {
    netif_set_default(NULL);
    r = 0;
  }
  lwip_sys_unlock();
  return r;
}

// --- reading it -------------------------------------------------------------

// The n'th route, connected subnets first, then lwIP's default, then the
// table. Returns 0 and fills *v, or -1 past the end.
int
route_nth(int n, struct route_view *v)
{
  int k = 0;
  memset(v, 0, sizeof *v);

  for (int i = 0; i < net_eth_count(); i++) {
    struct netif *nif = net_eth_netif(i);
    if (!usable(nif))
      continue;
    if (k++ == n) {
      v->dst = netif_addr4(nif) & netif_mask4(nif);
      v->mask = netif_mask4(nif);
      v->ifi = i;
      v->proto = ROUTE_KERNEL;
      return 0;
    }
  }

  int user_default = 0;
  for (int i = 0; i < NROUTE; i++)
    if (rt[i].used && rt[i].mask == 0)
      user_default = 1;

  for (int i = 0; i < net_eth_count(); i++) {
    struct netif *nif = net_eth_netif(i);
    if (user_default || nif != netif_default || !usable(nif) ||
        ip4_addr_get_u32(netif_ip4_gw(nif)) == 0)
      continue;
    if (k++ == n) {
      v->gw = ip4_addr_get_u32(netif_ip4_gw(nif));
      v->ifi = i;
      v->proto = ROUTE_DHCP;
      return 0;
    }
  }

  for (int i = 0; i < NROUTE; i++) {
    if (!rt[i].used)
      continue;
    if (k++ == n) {
      struct netif *nif = route_netif(&rt[i]);
      v->dst = rt[i].dst;
      v->mask = rt[i].mask;
      v->gw = ip4_addr_get_u32(&rt[i].gw);
      v->metric = rt[i].metric;
      v->ifi = -1;
      for (int j = 0; j < net_eth_count(); j++)
        if (net_eth_netif(j) == nif)
          v->ifi = j;
      v->proto = ROUTE_STATIC;
      return 0;
    }
  }
  return -1;
}

const char *
route_ifname(int ifi)
{
  struct device *d = ifi >= 0 ? netdev_at(ifi) : 0;
  return d ? d->name : "*";
}

// /proc/net/route, as Linux writes it: hex in network order, so 10.0.2.0
// reads 0002000A on a little-endian machine. busybox `route -n` and every
// script that finds the default gateway parse exactly this.
int
route_proc(char *buf, int cap)
{
  struct sbuf sb = { buf, 0, cap };
  struct route_view v;

  sb_puts(&sb, "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n");
  for (int n = 0; route_nth(n, &v) == 0; n++) {
    int flags = 1 | (v.gw ? 2 : 0) | (v.mask == 0xffffffffu ? 4 : 0);
    sb_puts(&sb, route_ifname(v.ifi));
    sb_putc(&sb, '\t');
    sb_puthex(&sb, v.dst, 8);
    sb_putc(&sb, '\t');
    sb_puthex(&sb, v.gw, 8);
    sb_putc(&sb, '\t');
    sb_puthex(&sb, (uint64)flags, 4);
    sb_puts(&sb, "\t0\t0\t");
    sb_putu(&sb, (uint64)v.metric);
    sb_putc(&sb, '\t');
    sb_puthex(&sb, v.mask, 8);
    sb_puts(&sb, "\t0\t0\t0\n");
  }
  return sb.len;
}

// --- SIOCADDRT / SIOCDELRT --------------------------------------------------

// Linux's struct rtentry on x86-64, by offset: three sockaddrs from 8, flags
// at 56, metric at 80 (stored +1, as route(8) sends it), the device name
// pointer at 88.
struct rtentry_linux {
  uint64 pad1;
  struct { uint16 family, port; uint32 addr; char zero[8]; } dst, gw, mask;
  uint16 flags;
  int16  pad2;
  uint64 pad3;
  uint64 pad4;
  int16  metric;
  int16  pad5[3];
  uint64 dev;
  uint64 mtu, window;
  uint16 irtt;
};

// SIOCGIFINDEX / SIOCGIFNAME: a struct ifreq, the name in the first 16
// bytes and the index at 16. if_nametoindex() is this, and `ip ... dev eth0`
// cannot name a device without it. Indices are netlink's: lo 1, eth from 2.
static int
ifreq_ioctl(uint64 request, void *argp)
{
  struct { char name[16]; int index; char pad[20]; } r;
  if (copy_from_user(&r, (addr_t)argp, sizeof r) < 0)
    return -EFAULT;
  r.name[15] = 0;
  if (request == SIOCGIFINDEX) {
    if (strncmp(r.name, "lo", 3) == 0)
      r.index = 1;
    else {
      r.index = 0;
      for (int i = 0; i < netdev_count(); i++)
        if (strncmp(route_ifname(i), r.name, sizeof r.name) == 0)
          r.index = 2 + i;
      if (!r.index)
        return -ENODEV;
    }
  } else {
    if (r.index == 1)
      safestrcpy(r.name, "lo", sizeof r.name);
    else if (r.index >= 2 && r.index - 2 < netdev_count())
      safestrcpy(r.name, (char *)route_ifname(r.index - 2), sizeof r.name);
    else
      return -ENODEV;
  }
  return copy_to_user((addr_t)argp, &r, sizeof r) < 0 ? -EFAULT : 0;
}

int
route_ioctl(uint64 request, void *argp)
{
  struct rtentry_linux e;

  if (request == SIOCGIFINDEX || request == SIOCGIFNAME)
    return ifreq_ioctl(request, argp);
  char name[16];
  int ifi = -1;

  if (copy_from_user(&e, (addr_t)argp, sizeof e) < 0)
    return -EFAULT;
  if (e.dev) {
    long len = strlen_user((addr_t)e.dev);
    if (len < 0)
      return -EFAULT;
    if (len >= (long)sizeof name)
      return -ENODEV;
    if (copy_from_user(name, (addr_t)e.dev, (uint64)len + 1) < 0)
      return -EFAULT;
    for (int i = 0; i < net_eth_count(); i++)
      if (strncmp(route_ifname(i), name, sizeof name) == 0)
        ifi = i;
    if (ifi < 0)
      return -ENODEV;
  }
  uint32 mask = (e.flags & 4) ? 0xffffffffu : e.mask.addr;    // RTF_HOST
  uint32 gw = (e.flags & 2) ? e.gw.addr : 0;                  // RTF_GATEWAY
  int metric = e.metric > 0 ? e.metric - 1 : 0;

  if (request == SIOCADDRT)
    return route_add(e.dst.addr & mask, mask, gw, ifi, metric);
  return route_del(e.dst.addr & mask, mask, gw, ifi);
}
