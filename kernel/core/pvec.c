// SPDX-License-Identifier: GPL-2.0-or-later
// See include/core/pvec.h.

#include "core/types.h"
#include "core/defs.h"
#include "arch/memlayout.h"
#include "arch/mmu.h"
#include "core/pvec.h"

#define PER 512ULL

static void *
zpage(void)
{
  char *p = kalloc();
  if (p)
    memset(p, 0, PGSIZE);
  return p;
}

int
pvec_grow(struct pvec *v, uint64 n)
{
  if (n <= v->n)
    return 0;
  if (n > PER * PER * PER)
    return -1;
  if (!v->l1 && !(v->l1 = zpage()))
    return -1;
  uint64 have = v->n;
  // Whole data pages: n rounded up.
  uint64 want = (n + PER - 1) / PER * PER;
  for (uint64 i = (have + PER - 1) / PER * PER; i < want; i += PER) {
    uint64 a = i / (PER * PER), b = (i / PER) % PER;
    if (!v->l1[a] && !(v->l1[a] = zpage()))
      return -1;
    uint64 **l2 = (uint64 **)v->l1[a];
    if (!l2[b] && !(l2[b] = zpage()))
      return -1;
    v->n = i + PER;
  }
  if (v->n < want)
    v->n = want;
  return 0;
}

uint64 *
pvec_at(struct pvec *v, uint64 i)
{
  uint64 **l2 = (uint64 **)v->l1[i / (PER * PER)];
  return &l2[(i / PER) % PER][i % PER];
}

void
pvec_pages(struct pvec *v, void (*fn)(void *ctx, uint64 pa), void *ctx)
{
  if (!v->l1)
    return;
  fn(ctx, V2P(v->l1));
  for (uint64 a = 0; a < PER; a++) {
    uint64 **l2 = (uint64 **)v->l1[a];
    if (!l2)
      continue;
    fn(ctx, V2P(l2));
    for (uint64 b = 0; b < PER; b++)
      if (l2[b])
        fn(ctx, V2P(l2[b]));
  }
}

void
pvec_free(struct pvec *v)
{
  if (!v->l1)
    return;
  for (uint64 a = 0; a < PER; a++) {
    uint64 **l2 = (uint64 **)v->l1[a];
    if (!l2)
      continue;
    for (uint64 b = 0; b < PER; b++)
      if (l2[b])
        kfree((char *)l2[b]);
    kfree((char *)l2);
  }
  kfree((char *)v->l1);
  v->l1 = 0;
  v->n = 0;
}
