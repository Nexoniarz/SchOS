// SPDX-License-Identifier: GPL-2.0-or-later
// <inttypes.h> for lwIP, shadowing the host's.
//
// Empty on purpose. Everything lwIP would take from this header is supplied by
// arch/cc.h instead -- see the LWIP_NO_*_H switches there -- and the file exists
// only so the #include resolves to something harmless rather than to the host's
// copy, which declares types the kernel already has and pulls half of glibc in
// behind them. See shim/string.h for the full reasoning.
#ifndef LWIP_SHIM_inttypes_H
#define LWIP_SHIM_inttypes_H
#endif
