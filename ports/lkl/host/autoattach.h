/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SCHOS_AUTOATTACH_H
#define SCHOS_AUTOATTACH_H
/*
 * Match the PCI devices no SchOS driver has against `aliasfile`
 * (modules.alias lines), with modprobe.d's options and blacklist, and list
 * the result. With `start`, run `self` (this binary) as a bridged driver on
 * each one SchOS can use, and supervise them. An exit status for main.
 */
int schos_auto(int start, const char *aliasfile, const char *self);
#endif
