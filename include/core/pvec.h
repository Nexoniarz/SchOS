// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// A large array of 64-bit words in pages that need not be adjacent: a page of
// pointers to pages of pointers to pages of words, so 512^3 words at most and
// no allocation bigger than a page. kmalloc() stops at a page, and a swap
// area's slot map or hibernation's copy list is far larger than that.
// kernel/core/pvec.c.

#include "core/types.h"

struct pvec {
  uint64   n;          // words available
  uint64 **l1;         // page of pointers to pages of pointers
};

int     pvec_grow(struct pvec *v, uint64 n);   // 0, or -1 out of memory; new words are zero
void    pvec_free(struct pvec *v);
uint64 *pvec_at(struct pvec *v, uint64 i);     // i < v->n
// Every page the vector occupies, to fn: hibernation leaves them out of an image.
void    pvec_pages(struct pvec *v, void (*fn)(void *ctx, uint64 pa), void *ctx);
