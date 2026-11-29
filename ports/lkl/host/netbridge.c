// SPDX-License-Identifier: GPL-2.0-or-later
//
// A Linux network interface in LKL, as a SchOS one (lkl-pci -N).
//
// Linux's driver runs the card; SchOS's stack (lwIP, DHCP, routes) runs the
// network. Between them is a raw AF_PACKET socket bound to the interface
// inside Linux and /dev/netdev outside it (include/net/netuser.h):
//
//   wire -> driver -> packet socket -> write(/dev/netdev) -> SchOS stack
//   SchOS stack -> read(/dev/netdev) -> packet socket -> driver -> wire
//
// The SchOS interface has the card's MAC. Linux's own stack sees the same
// frames but has no address on the interface and IPv6 is off (lkl-pci passes
// ipv6.disable=1), so it answers nothing: only SchOS talks on the wire.

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <lkl.h>
#include <lkl_host.h>
#include <lkl/linux/if.h>
#include <lkl/linux/sockios.h>

#include "netbridge.h"

#define NETUSER_MTU        1536
#define NETUSERIOC_CREATE  0x4e01
#define NETUSER_SLOTS      8      // /dev/netdev, /dev/netdev1 ... 7

struct netuser_create {
	unsigned char mac[6];
	unsigned char pad[2];
	char name[16];
};

// <linux/if_packet.h>, which LKL does not export.
struct sockaddr_ll {
	unsigned short sll_family;
	unsigned short sll_protocol;
	int            sll_ifindex;
	unsigned short sll_hatype;
	unsigned char  sll_pkttype;
	unsigned char  sll_halen;
	unsigned char  sll_addr[8];
};
#define AF_PACKET_          17
#define SOL_PACKET_         263
#define PACKET_IGNORE_OUTGOING_ 23
#define PACKET_OUTGOING_    4

// <linux/ethtool.h>, which LKL does not export either: GRO off. With it on,
// Linux merges a TCP stream's segments into one packet of up to 64 KB before
// the packet socket sees it, and a frame that big is not a frame SchOS can
// take -- small packets (DHCP, ping) pass and every download stalls.
struct ethtool_value_ {
	unsigned int cmd, data;
};
#define ETHTOOL_SGRO_       0x0000002c

// One per Linux interface: each card is a SchOS interface of its own.
struct bridge {
	int sock, netfd, ifindex;
	unsigned long to_schos, to_wire, too_big;
};
#define MAXBRIDGE 16
static struct bridge bridges[MAXBRIDGE];
static int nbridge;

static unsigned short be16(unsigned short v)
{
	return (unsigned short)((v << 8) | (v >> 8));
}

// Frames from the wire, to SchOS.
static void *rx(void *arg)
{
	struct bridge *b = arg;
	unsigned char f[NETUSER_MTU];

	for (;;) {
		struct sockaddr_ll from;
		int fl = sizeof from;
		long n = lkl_sys_recvfrom(b->sock, f, sizeof f, LKL_MSG_TRUNC,
					  (struct lkl_sockaddr *)&from, &fl);
		if (n == -LKL_EINTR)
			continue;
		if (n < 0) {
			printf("lkl-pci: bridge: recv: %s\n", lkl_strerror(n));
			return NULL;
		}
		if (from.sll_pkttype == PACKET_OUTGOING_)
			continue;          // ours, going out
		if (n > (long)sizeof f) {
			// Cut short, so not worth sending on; said once, counted.
			if (!b->too_big++)
				printf("lkl-pci: bridge: a %ld-byte frame, more than "
				       "SchOS takes; dropped\n", n);
			continue;
		}
		if (write(b->netfd, f, n) == n)
			b->to_schos++;
	}
}

// Frames SchOS wants sent, to the wire.
static void *tx(void *arg)
{
	struct bridge *b = arg;
	unsigned char f[NETUSER_MTU];
	struct sockaddr_ll to = { .sll_family = AF_PACKET_ };
	to.sll_ifindex = b->ifindex;
	to.sll_halen = 6;

	for (;;) {
		ssize_t n = read(b->netfd, f, sizeof f);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			printf("lkl-pci: bridge: /dev/netdev: %s\n",
			       n < 0 ? strerror(errno) : "closed");
			return NULL;
		}
		memcpy(to.sll_addr, f, 6);
		if (lkl_sys_sendto(b->sock, f, n, 0, (struct lkl_sockaddr *)&to,
				   sizeof to) == n)
			b->to_wire++;
	}
}

int schos_netbridge_start(int ifindex, const char *name)
{
	struct bridge *b;
	int sock, netfd;
	struct lkl_ifreq ifr;
	struct sockaddr_ll sll = { .sll_family = AF_PACKET_ };
	struct netuser_create nc;
	pthread_t t;
	int one = 1, e;

	if (nbridge == MAXBRIDGE)
		return -1;
	b = &bridges[nbridge];
	b->ifindex = ifindex;
	sock = lkl_sys_socket(AF_PACKET_, LKL_SOCK_RAW, be16(LKL_ETH_P_ALL));
	if (sock < 0) {
		printf("lkl-pci: bridge: packet socket: %s\n", lkl_strerror(sock));
		return -1;
	}
	sll.sll_protocol = be16(LKL_ETH_P_ALL);
	sll.sll_ifindex = ifindex;
	if ((e = lkl_sys_bind(sock, (struct lkl_sockaddr *)&sll, sizeof sll)) < 0) {
		printf("lkl-pci: bridge: bind: %s\n", lkl_strerror(e));
		return -1;
	}
	lkl_sys_setsockopt(sock, SOL_PACKET_, PACKET_IGNORE_OUTGOING_,
			   (char *)&one, sizeof one);

	memset(&ifr, 0, sizeof ifr);
	ifr.lkl_ifr_ifindex = ifindex;
	lkl_sys_ioctl(sock, LKL_SIOCGIFNAME, (long)&ifr);   // for the log, and
							    // SIOCGIFHWADDR's key
	if ((e = lkl_sys_ioctl(sock, LKL_SIOCGIFHWADDR, (long)&ifr)) < 0) {
		printf("lkl-pci: bridge: no MAC: %s\n", lkl_strerror(e));
		return -1;
	}

	// /dev/netdev, /dev/netdev1 ... are one SchOS interface each: the first
	// that nobody holds. A restarted Linux gets the ones it had back, in the
	// same order, so lkl0 stays the same card.
	{
		struct ethtool_value_ ev = { ETHTOOL_SGRO_, 0 };
		struct lkl_ifreq er;
		memset(&er, 0, sizeof er);
		memcpy(er.lkl_ifr_name, ifr.lkl_ifr_name, sizeof er.lkl_ifr_name);
		er.lkl_ifr_data = (void *)&ev;
		if ((e = lkl_sys_ioctl(sock, LKL_SIOCETHTOOL, (long)&er)) < 0)
			printf("lkl-pci: bridge: %s: GRO stays on (%s); large "
			       "frames will be dropped\n", ifr.lkl_ifr_name,
			       lkl_strerror(e));
	}

	memset(&nc, 0, sizeof nc);
	memcpy(nc.mac, ifr.lkl_ifr_hwaddr.sa_data, 6);
	snprintf(nc.name, sizeof nc.name, "%s", name && *name ? name : "lkl");
	netfd = -1;
	for (int i = 0; i < NETUSER_SLOTS && netfd < 0; i++) {
		char node[32];
		if (i)
			snprintf(node, sizeof node, "/dev/netdev%d", i);
		else
			snprintf(node, sizeof node, "/dev/netdev");
		netfd = open(node, O_RDWR | O_CLOEXEC);
		if (netfd < 0) {
			e = errno;
			if (e == ENOENT)
				break;     // an older kernel: just the one
			continue;
		}
		if (ioctl(netfd, NETUSERIOC_CREATE, &nc) < 0) {
			e = errno;
			close(netfd);
			netfd = -1;
			if (e != EBUSY)
				break;
		}
	}
	if (netfd < 0) {
		printf("lkl-pci: bridge: becoming a SchOS interface: %s\n",
		       strerror(e));
		return -1;
	}
	b->sock = sock;
	b->netfd = netfd;
	nbridge++;
	if (pthread_create(&t, NULL, rx, b) || pthread_create(&t, NULL, tx, b))
		return -1;
	printf("lkl-pci: %s is a SchOS network interface now "
	       "(%02x:%02x:%02x:%02x:%02x:%02x); SchOS asks DHCP for its address\n",
	       ifr.lkl_ifr_name, nc.mac[0], nc.mac[1], nc.mac[2], nc.mac[3],
	       nc.mac[4], nc.mac[5]);
	return 0;
}

void schos_netbridge_stats(unsigned long *in, unsigned long *out)
{
	*in = *out = 0;
	for (int i = 0; i < nbridge; i++) {
		*in += bridges[i].to_schos;
		*out += bridges[i].to_wire;
	}
}
