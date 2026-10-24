// SPDX-License-Identifier: GPL-2.0-or-later
// What zstd asks of <string.h>, from the kernel's own (kernel/core/string.c).
// zstd calls __builtin_memcpy and friends where it can, so these are the
// fallbacks for the sizes the compiler does not open-code.
#ifndef SCFF_COMPAT_STRING_H
#define SCFF_COMPAT_STRING_H
#include <stddef.h>
void *memcpy(void *, const void *, unsigned int);
void *memmove(void *, const void *, unsigned long);
void *memset(void *, int, unsigned long);
#endif
