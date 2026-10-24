// SPDX-License-Identifier: GPL-2.0-or-later
// zstd builds with DEBUGLEVEL 0, where assert() is never expanded.
#ifndef SCFF_COMPAT_ASSERT_H
#define SCFF_COMPAT_ASSERT_H
#define assert(x) ((void)0)
#endif
