// SPDX-License-Identifier: GPL-2.0-or-later
//
// lkl-pci -- run Linux's driver for one PCI device, in this process.
//
//     lkl-pci -l                    list the PCI devices
//     lkl-pci -a [-T ALIASES]       which unclaimed devices Linux has a driver for
//     lkl-pci -S [-T ALIASES]       ... and run the ones SchOS can use (boot job)
//     lkl-pci -A                    print this LKL's modules.alias (build time)
//     lkl-pci [-m MB] [-b] [-t SECONDS] [-F DIR] [-V | -R ROM] [-N]
//             [-n IP/LEN,GATEWAY[,PING]] [-f FIRMWARE] DEVICE [LINUX-ARGS...]
//
// DEVICE is a PCI address (00:03.0) or vendor:device (8086:10d3), or several,
// comma-separated: one Linux drives them all, each on a bus of its own. The
// devices are claimed from the SchOS kernel, Linux (LKL, built with its
// drivers in) boots on them with MB megabytes of RAM in all (default 256),
// and Linux's own log comes out on stdout as it probes. -b claims the boot display
// (PCIIOC_CLAIM_BOOT_DISPLAY), for the GPU the firmware framebuffer is on.
// LINUX-ARGS go on Linux's command line: amdgpu.dc=1, r8169.aspm=0.
//
// Firmware is SchOS's own /lib/firmware, read when the driver asks for it, so
// a distribution's firmware package (apk add linux-firmware-rtl_nic) is all a
// driver needs. -F DIR is looked in first, as if it were /lib/firmware.
//
// -V gives the device an expansion ROM from the ACPI VFCT table, where the
// firmware leaves a GPU's VBIOS; -R FILE from a file. amdgpu needs one of
// them in LKL, which has no ACPI of its own.
//
// -N makes every card a SchOS network interface (lkl0, lkl1, ...): SchOS's
// stack runs on them, DHCP and all; Linux only drives the hardware. -n instead gives
// Linux's own stack a static address and, with a third field, pings: the
// test that the driver moves frames. -f asks Linux's test_firmware for a file
// once it is up. -t is how long to keep running (default 10 s; 0 for as long
// as the process lives); the device goes back to the kernel's hands when the
// process exits.
//
// Exits 0 when the run finished (and the ping, if asked for, was answered),
// 1 otherwise.

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <lkl.h>
#include <lkl_host.h>
#include <lkl/linux/icmp.h>
#include <lkl/linux/ip.h>

#include "autoattach.h"
#include "firmware.h"
#include "netbridge.h"
#include "schos_pci.h"

#define ALIASES "/usr/lib/lkl/modules.alias"

static unsigned short cksum(const void *p, int n)
{
	const unsigned short *w = p;
	unsigned long s = 0;

	for (; n > 1; n -= 2)
		s += *w++;
	if (n)
		s += *(const unsigned char *)w;
	s = (s >> 16) + (s & 0xFFFF);
	s += s >> 16;
	return ~s;
}

static int ping(unsigned int dst)
{
	struct lkl_sockaddr_in sa;
	int sock, got = 0;

	sock = lkl_sys_socket(LKL_AF_INET, LKL_SOCK_RAW, LKL_IPPROTO_ICMP);
	if (sock < 0) {
		printf("lkl-pci: socket: %s\n", lkl_strerror(sock));
		return 0;
	}
	memset(&sa, 0, sizeof sa);
	sa.sin_family = LKL_AF_INET;
	sa.sin_addr.lkl_s_addr = dst;
	for (int i = 0; i < 5; i++) {
		struct lkl_icmphdr icmp = { .type = LKL_ICMP_ECHO };
		struct lkl_pollfd pfd = { .fd = sock, .events = LKL_POLLIN };
		char buf[128];

		icmp.un.echo.id = htons(0x5c05);
		icmp.un.echo.sequence = htons(i);
		icmp.checksum = cksum(&icmp, sizeof icmp);
		lkl_sys_sendto(sock, &icmp, sizeof icmp, 0,
			       (struct lkl_sockaddr *)&sa, sizeof sa);
		if (lkl_sys_poll(&pfd, 1, 1000) <= 0) {
			printf("lkl-pci: ping %d: no answer\n", i);
			continue;
		}
		if (lkl_sys_recv(sock, buf, sizeof buf, LKL_MSG_DONTWAIT) > 0) {
			struct lkl_iphdr *ip = (struct lkl_iphdr *)buf;
			struct lkl_icmphdr *r = (struct lkl_icmphdr *)(buf + ip->ihl * 4);
			if (r->type == LKL_ICMP_ECHOREPLY) {
				printf("lkl-pci: ping %d: reply from %s\n", i,
				       inet_ntoa(*(struct in_addr *)&ip->saddr));
				got++;
			}
		}
	}
	lkl_sys_close(sock);
	return got;
}

// The n-th Ethernet interface Linux made (eth0, eth1, ...), or -1.
static int nth_ether(int n)
{
	char name[16];

	snprintf(name, sizeof name, "eth%d", n);
	int idx = lkl_ifname_to_ifindex(name);
	return idx > 0 ? idx : -1;
}

// Linux, booted on no device at all: its built-in drivers' PCI IDs.
static int dump_aliases(void)
{
	char buf[4096];
	long n;
	int fd;

	if (lkl_init(&lkl_host_ops) < 0 ||
	    lkl_start_kernel("mem=64M loglevel=0") < 0) {
		fprintf(stderr, "lkl-pci: Linux did not start\n");
		return 1;
	}
	lkl_mount_fs("proc");
	fd = lkl_sys_open("/proc/lkl_pci_aliases", LKL_O_RDONLY, 0);
	if (fd < 0) {
		fprintf(stderr, "lkl-pci: /proc/lkl_pci_aliases: %s\n",
			lkl_strerror(fd));
		return 1;
	}
	printf("# PCI IDs of the drivers built into this LKL (lkl-pci -A),\n"
	       "# in modules.alias format. lkl-pci -a and -S match devices here.\n");
	while ((n = lkl_sys_read(fd, buf, sizeof buf)) > 0)
		fwrite(buf, 1, n, stdout);
	fflush(stdout);
	_exit(n < 0);
}

// Linux's test_firmware: request_firmware(name), as a driver would, for each
// of a comma-separated list.
static int request_fw(const char *names)
{
	const char *p = "/sysfs/devices/virtual/misc/test_firmware/trigger_request";
	char list[512], *name;
	int rc = 0;

	lkl_mount_fs("sysfs");
	snprintf(list, sizeof list, "%s", names);
	for (name = strtok(list, ","); name; name = strtok(NULL, ",")) {
		int fd = lkl_sys_open(p, LKL_O_WRONLY, 0), e;
		if (fd < 0) {
			printf("lkl-pci: no test_firmware in this LKL: %s\n",
			       lkl_strerror(fd));
			return -1;
		}
		e = lkl_sys_write(fd, name, strlen(name));
		lkl_sys_close(fd);
		printf("lkl-pci: request_firmware(%s): %s\n", name,
		       e < 0 ? lkl_strerror(e) : "ok");
		if (e < 0)
			rc = -1;
	}
	return rc;
}

static void usage(void)
{
	fprintf(stderr,
		"usage: lkl-pci -l | -a [-T ALIASES] | -S [-T ALIASES] | -A\n"
		"       lkl-pci [-m MB] [-b] [-t SECONDS] [-F DIR] [-V | -R ROM] [-N]\n"
		"               [-n IP/LEN,GATEWAY[,PING]] [-f FIRMWARE] DEVICE "
		"[LINUX-ARGS...]\n");
	exit(2);
}

int main(int argc, char **argv)
{
	unsigned long mb = 256;
	int boot_display = 0, seconds = 10, c, rc = 0, vfct = 0, bridge = 0;
	int autolist = 0, autostart = 0;
	char *net = NULL, *fwdir = NULL, *romfile = NULL, *fwreq = NULL;
	const char *aliases = ALIASES;
	char name[32], names[512] = "", cmd[2048];
	struct schos_pci_stats st;

	while ((c = getopt(argc, argv, "laSAT:m:bt:n:NF:f:VR:")) != -1) {
		switch (c) {
		case 'l': return schos_pci_list() < 0;
		case 'a': autolist = 1; break;
		case 'S': autostart = 1; break;
		case 'A': return dump_aliases();
		case 'T': aliases = optarg; break;
		case 'm': mb = strtoul(optarg, NULL, 0); break;
		case 'b': boot_display = 1; break;
		case 't': seconds = atoi(optarg); break;
		case 'n': net = optarg; break;
		case 'N': bridge = 1; break;
		case 'F': fwdir = optarg; break;
		case 'f': fwreq = optarg; break;
		case 'V': vfct = 1; break;
		case 'R': romfile = optarg; break;
		default: usage();
		}
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (autolist || autostart) {
		// The drivers are this binary again: by the path it was run as,
		// else found in $PATH the way the shell found it.
		static char self[512];
		const char *path = getenv("PATH");
		snprintf(self, sizeof self, "/usr/bin/lkl-pci");
		if (strchr(argv[0], '/')) {
			snprintf(self, sizeof self, "%s", argv[0]);
		} else if (path) {
			char dirs[1024], *d;
			snprintf(dirs, sizeof dirs, "%s", path);
			for (d = strtok(dirs, ":"); d; d = strtok(NULL, ":")) {
				char c[512];
				snprintf(c, sizeof c, "%s/%s", d, argv[0]);
				if (access(c, X_OK) == 0) {
					snprintf(self, sizeof self, "%s", c);
					break;
				}
			}
		}
		return schos_auto(autostart, aliases, self);
	}
	if (optind >= argc)
		usage();

	{
		char list[512], *sel;
		int vbios = 0;
		snprintf(list, sizeof list, "%s", argv[optind]);
		for (sel = strtok(list, ","); sel; sel = strtok(NULL, ",")) {
			if (schos_pci_attach(sel, mb << 20, boot_display, name,
					     sizeof name) < 0)
				return 1;
			size_t l = strlen(names);
			snprintf(names + l, sizeof names - l, "%s%s", l ? "," : "", name);
			if (vfct && schos_pci_rom_from_vfct() == 0)
				vbios++;
		}
		if (vfct && !vbios)
			printf("lkl-pci: no VBIOS for these devices in the ACPI VFCT table\n");
	}
	schos_firmware_install(fwdir);

	if (romfile) {
		FILE *f = fopen(romfile, "rb");
		static unsigned char img[4 << 20];
		size_t len = f ? fread(img, 1, sizeof img, f) : 0;
		if (f)
			fclose(f);
		if (!len || schos_pci_set_rom(img, len) < 0) {
			fprintf(stderr, "lkl-pci: cannot use %s as the ROM\n", romfile);
			return 1;
		}
	}

	int n = snprintf(cmd, sizeof cmd, "mem=%luM loglevel=8 lkl_pci=%s", mb, names);
	if (bridge)          // Linux's stack keeps quiet on the wire SchOS uses
		n += snprintf(cmd + n, sizeof cmd - n, " ipv6.disable=1");
	for (int i = optind + 1; i < argc && n < (int)sizeof cmd - 2; i++)
		n += snprintf(cmd + n, sizeof cmd - n, " %s", argv[i]);

	if (lkl_init(&lkl_host_ops) < 0) {
		fprintf(stderr, "lkl-pci: lkl_init failed\n");
		return 1;
	}
	if (lkl_start_kernel(cmd) < 0) {
		fprintf(stderr, "lkl-pci: Linux did not start\n");
		return 1;
	}
	printf("lkl-pci: Linux is up; the driver has had its probe\n");
	if (fwreq && request_fw(fwreq) < 0)
		rc = 1;

	if (net || bridge) {
		int idx = nth_ether(0);
		if (idx < 0) {
			printf("lkl-pci: the driver made no Ethernet interface\n");
			rc = 1;
		}
		for (int k = 0; (idx = nth_ether(k)) > 0; k++) {
			int e = lkl_if_up(idx);
			if (e < 0)
				printf("lkl-pci: if up: %s\n", lkl_strerror(e));
			if (bridge && schos_netbridge_start(idx, "lkl") < 0)
				rc = 1;
			if (!bridge)
				break;           // -n: Linux's own stack, on the first
		}
		idx = nth_ether(0);
		if (net && idx > 0) {
			char ip[32], gw[32], dst[32];
			unsigned int len = 24;
			int k = sscanf(net, "%31[^/]/%u,%31[^,],%31s", ip, &len, gw, dst);
			if (k < 3)
				usage();
			lkl_if_set_ipv4(idx, inet_addr(ip), len);
			lkl_set_ipv4_gateway(inet_addr(gw));
			sleep(3);        // carrier, ARP
			if (k == 4 && ping(inet_addr(dst)) == 0)
				rc = 1;
		}
	}

	if (seconds == 0 && rc == 0)
		for (;;)
			pause();
	sleep(seconds);
	schos_pci_stats(&st);
	printf("lkl-pci: %lu interrupts, %lu config writes refused, "
	       "%lu DMA mappings outside RAM\n", st.irqs, st.cfg_refused,
	       st.dma_misses);
	if (bridge) {
		unsigned long in, out;
		schos_netbridge_stats(&in, &out);
		printf("lkl-pci: bridge: %lu frames to SchOS, %lu to the wire\n",
		       in, out);
	}
	printf("lkl-pci: %s\n", rc ? "FAILED" : "done");
	fflush(stdout);
	// The device goes back to the kernel with the process; Linux's
	// shutdown would stop the driver first, but halting is not needed.
	_exit(rc);
}
