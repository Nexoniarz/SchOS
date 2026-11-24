#pragma once
// The IPv4 routing table. See kernel/net/route.c.

#define SIOCADDRT 0x890B
#define SIOCDELRT 0x890C
#define SIOCGIFNAME  0x8910
#define SIOCGIFINDEX 0x8933

enum { ROUTE_KERNEL, ROUTE_DHCP, ROUTE_STATIC };

// One route as `route` shows it, network byte order. ifi is an eth index,
// -1 for none.
struct route_view {
  uint32 dst, mask, gw;
  int    ifi, metric, proto;
};

int         route_add(uint32 dst, uint32 mask, uint32 gw, int ifi, int metric);
int         route_del(uint32 dst, uint32 mask, uint32 gw, int ifi);
int         route_nth(int n, struct route_view *v);
const char *route_ifname(int ifi);
int         route_proc(char *buf, int cap);
int         route_ioctl(uint64 request, void *argp);
