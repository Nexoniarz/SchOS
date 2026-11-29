/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SCHOS_NETBRIDGE_H
#define SCHOS_NETBRIDGE_H
/*
 * Make Linux's interface `ifindex` (brought up first) a SchOS network
 * interface through /dev/netdev, named `name` plus an index ("lkl" -> lkl0).
 * After lkl_start_kernel(). 0, or -1 with a message on stdout.
 */
int schos_netbridge_start(int ifindex, const char *name);
/* Frames moved: wire -> SchOS, SchOS -> wire. */
void schos_netbridge_stats(unsigned long *to_schos, unsigned long *to_wire);
#endif
