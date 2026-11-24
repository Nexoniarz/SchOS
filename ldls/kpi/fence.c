// SPDX-License-Identifier: GPL-2.0-or-later
//
// dma-fence, dma-resv and ww_mutex: how a GPU driver says "this work will be
// done" and "this buffer is busy until then". See ldls/kpi/kpi.h, and rule 3:
// every offset below is the kernel's own, read from BTF; the signalling,
// waiting and reservation logic is written here from what each export
// promises its callers.
//
// A fence is signalled once, when the hardware has finished. Its callbacks run
// then, in order, with the fence's lock held, and are taken off the list
// before they run -- a callback may free its own dma_fence_cb. The list shares
// its storage with the timestamp, which is written only after the callbacks
// have been detached. Waiting polls the fence, giving the driver gate up while
// it does, because the thing that signals it runs under the same gate.
//
// dma-buf and sync files are logging stubs until buffers are shared between
// processes; nothing on the way to a mode set needs them.

#include "core/types.h"
#include "uapi/user.h"
#include "uapi/posix.h"
#include "uapi/errno.h"
#include "btf.h"
#include "kpi.h"

extern void *kpi_kmalloc(unsigned long n, unsigned int flags);
extern void  kpi_kfree(void *p);
extern void  kpi_thread_yield(void);
extern unsigned long long kpi_ktime_get(void);

#define ERR_PTR(e) ((void *)(long)(e))
#ifndef EALREADY
#define EALREADY 114               // Linux's number, which the module tests for
#endif

static struct {
  unsigned f_lock, f_ops, f_cb_list, f_context, f_seqno, f_flags, f_ref, f_error, f_size;
  unsigned o_driver, o_timeline, o_enable, o_signaled, o_wait, o_release, o_deadline, o_size;
  unsigned cb_func;
  unsigned r_lock, r_fences, ww_ctx;
  unsigned rl_num, rl_max, rl_table;
  int ok;
} L;

static unsigned
moff(struct btf *b, const char *type, const char *member, int *bad)
{
  int id = btf_find(b, type, BTF_KIND_STRUCT);
  unsigned o, s;
  if (!id) { *bad = 1; return 0; }
  if (!member) return btf_type_size(b, id);
  if (btf_member_off(b, id, member, &o, &s) < 0) { *bad = 1; return 0; }
  return o;
}

int
kpi_fence_layout(struct btf *b)
{
  int bad = 0;
  L.f_lock     = moff(b, "dma_fence", "lock", &bad);
  L.f_ops      = moff(b, "dma_fence", "ops", &bad);
  L.f_cb_list  = moff(b, "dma_fence", "cb_list", &bad);
  L.f_context  = moff(b, "dma_fence", "context", &bad);
  L.f_seqno    = moff(b, "dma_fence", "seqno", &bad);
  L.f_flags    = moff(b, "dma_fence", "flags", &bad);
  L.f_ref      = moff(b, "dma_fence", "refcount", &bad);
  L.f_error    = moff(b, "dma_fence", "error", &bad);
  L.f_size     = moff(b, "dma_fence", 0, &bad);
  L.o_driver   = moff(b, "dma_fence_ops", "get_driver_name", &bad);
  L.o_timeline = moff(b, "dma_fence_ops", "get_timeline_name", &bad);
  L.o_enable   = moff(b, "dma_fence_ops", "enable_signaling", &bad);
  L.o_signaled = moff(b, "dma_fence_ops", "signaled", &bad);
  L.o_wait     = moff(b, "dma_fence_ops", "wait", &bad);
  L.o_release  = moff(b, "dma_fence_ops", "release", &bad);
  L.o_deadline = moff(b, "dma_fence_ops", "set_deadline", &bad);
  L.o_size     = moff(b, "dma_fence_ops", 0, &bad);
  L.cb_func    = moff(b, "dma_fence_cb", "func", &bad);
  L.r_lock     = moff(b, "dma_resv", "lock", &bad);
  L.r_fences   = moff(b, "dma_resv", "fences", &bad);
  L.ww_ctx     = moff(b, "ww_mutex", "ctx", &bad);
  L.rl_num     = moff(b, "dma_resv_list", "num_fences", &bad);
  L.rl_max     = moff(b, "dma_resv_list", "max_fences", &bad);
  L.rl_table   = moff(b, "dma_resv_list", "table", &bad);
  L.ok = !bad;
  return L.ok ? 0 : -1;
}

static uint64 rd64(const void *p, unsigned o) { uint64 v; __builtin_memcpy(&v, (const char *)p + o, 8); return v; }
static uint   rd32(const void *p, unsigned o) { uint v; __builtin_memcpy(&v, (const char *)p + o, 4); return v; }
static void   wr64(void *p, unsigned o, uint64 v) { __builtin_memcpy((char *)p + o, &v, 8); }
static void   wr32(void *p, unsigned o, uint v) { __builtin_memcpy((char *)p + o, &v, 4); }

#define SIGNALED  0
#define TIMESTAMP 1
#define ENABLED   2

struct lh { struct lh *next, *prev; };
static void lh_init(struct lh *h) { h->next = h->prev = h; }
static int  lh_empty(struct lh *h) { return h->next == h; }
static void lh_del_init(struct lh *e) { e->prev->next = e->next; e->next->prev = e->prev; lh_init(e); }
static void lh_add_tail(struct lh *e, struct lh *h) { e->prev = h->prev; e->next = h; h->prev->next = e; h->prev = e; }

static unsigned long *flags_of(void *f) { return (unsigned long *)((char *)f + L.f_flags); }
static void *ops_of(void *f) { return (void *)rd64(f, L.f_ops); }
static void *op(void *f, unsigned o) { void *ops = ops_of(f); return ops ? (void *)rd64(ops, o) : 0; }

// The fence's spinlock, through the KPI's own spinlock functions.
static unsigned long
flock(void *f)
{
  unsigned long (*lk)(void *) = (unsigned long (*)(void *))kpi_find("_raw_spin_lock_irqsave");
  return lk((void *)rd64(f, L.f_lock));
}
static void
funlock(void *f, unsigned long fl)
{
  void (*ul)(void *, unsigned long) = (void (*)(void *, unsigned long))kpi_find("_raw_spin_unlock_irqrestore");
  ul((void *)rd64(f, L.f_lock), fl);
}

static unsigned long long context_next = 1;

unsigned long long
kpi_dma_fence_context_alloc(unsigned int num)
{
  return __atomic_fetch_add(&context_next, num, __ATOMIC_RELAXED);
}

void
kpi_dma_fence_init(void *f, void *ops, void *lock, unsigned long long context,
                   unsigned long long seqno)
{
  wr64(f, L.f_ops, (uint64)ops);
  wr64(f, L.f_lock, (uint64)lock);
  lh_init((struct lh *)((char *)f + L.f_cb_list));
  wr64(f, L.f_context, context);
  wr64(f, L.f_seqno, seqno);
  *flags_of(f) = 0;
  wr32(f, L.f_ref, 1);
  wr32(f, L.f_error, 0);
}

// Caller holds the fence's lock.
int
kpi_dma_fence_signal_timestamp_locked(void *f, long long ts)
{
  if (!f)
    return -EINVAL;
  if (__atomic_fetch_or(flags_of(f), 1UL << SIGNALED, __ATOMIC_ACQ_REL) & (1UL << SIGNALED))
    return -EINVAL;
  struct lh *h = (struct lh *)((char *)f + L.f_cb_list), list;
  // Detach the callbacks, then the storage becomes the timestamp.
  if (lh_empty(h)) {
    lh_init(&list);
  } else {
    list.next = h->next; list.prev = h->prev;
    list.next->prev = &list; list.prev->next = &list;
  }
  wr64(f, L.f_cb_list, (uint64)ts);
  __atomic_fetch_or(flags_of(f), 1UL << TIMESTAMP, __ATOMIC_RELEASE);
  while (!lh_empty(&list)) {
    struct lh *cb = list.next;
    lh_del_init(cb);
    void (*fn)(void *, void *) = (void (*)(void *, void *))rd64(cb, L.cb_func);
    if (fn) fn(f, cb);
  }
  return 0;
}

int kpi_dma_fence_signal_locked(void *f) { return kpi_dma_fence_signal_timestamp_locked(f, (long long)kpi_ktime_get()); }

int
kpi_dma_fence_signal_timestamp(void *f, long long ts)
{
  if (!f) return -EINVAL;
  unsigned long fl = flock(f);
  int r = kpi_dma_fence_signal_timestamp_locked(f, ts);
  funlock(f, fl);
  return r;
}

int kpi_dma_fence_signal(void *f) { return kpi_dma_fence_signal_timestamp(f, (long long)kpi_ktime_get()); }

static int
is_signaled(void *f)
{
  if (*flags_of(f) & (1UL << SIGNALED))
    return 1;
  int (*sig)(void *) = (int (*)(void *))op(f, L.o_signaled);
  if (sig && sig(f)) {
    kpi_dma_fence_signal(f);
    return 1;
  }
  return 0;
}

// Caller holds the lock. Ask the driver to start signalling, once; a driver
// that says it cannot is signalling now.
static void
enable_signaling_locked(void *f)
{
  if (__atomic_fetch_or(flags_of(f), 1UL << ENABLED, __ATOMIC_ACQ_REL) & (1UL << ENABLED))
    return;
  if (*flags_of(f) & (1UL << SIGNALED))
    return;
  int (*en)(void *) = (int (*)(void *))op(f, L.o_enable);
  if (en && !en(f))
    kpi_dma_fence_signal_locked(f);
}

void
kpi_dma_fence_enable_sw_signaling(void *f)
{
  unsigned long fl = flock(f);
  enable_signaling_locked(f);
  funlock(f, fl);
}

int
kpi_dma_fence_add_callback(void *f, struct lh *cb, void *func)
{
  if (!f || !func) return -EINVAL;
  if (*flags_of(f) & (1UL << SIGNALED)) {
    lh_init(cb);
    return -ENOENT;
  }
  unsigned long fl = flock(f);
  enable_signaling_locked(f);
  int r;
  if (*flags_of(f) & (1UL << SIGNALED)) {
    lh_init(cb);
    r = -ENOENT;
  } else {
    wr64(cb, L.cb_func, (uint64)func);
    lh_add_tail(cb, (struct lh *)((char *)f + L.f_cb_list));
    r = 0;
  }
  funlock(f, fl);
  return r;
}

int
kpi_dma_fence_remove_callback(void *f, struct lh *cb)
{
  unsigned long fl = flock(f);
  int was = !lh_empty(cb);
  if (was) lh_del_init(cb);
  funlock(f, fl);
  return was;
}

// The kref's release: the fence's own, or a plain free.
void
kpi_dma_fence_release(void *kref)
{
  void *f = (char *)kref - L.f_ref;
  void (*rel)(void *) = (void (*)(void *))op(f, L.o_release);
  if (rel) rel(f);
  else kpi_kfree(f);
}

void kpi_dma_fence_free(void *f) { kpi_kfree(f); }

// Poll until signalled or out of time; the gate goes to whoever signals.
static long
default_wait(void *f, int intr, long timeout)
{
  (void)intr;
  if (is_signaled(f))
    return timeout > 0 ? timeout : 1;
  if (timeout == 0)
    return 0;
  kpi_dma_fence_enable_sw_signaling(f);
  unsigned long end = kpi_jiffies_ms() + (unsigned long)timeout;
  int forever = timeout == (long)(~0UL >> 1);
  for (;;) {
    if (is_signaled(f)) {
      long left = (long)(end - kpi_jiffies_ms());
      return forever ? timeout : left > 0 ? left : 1;
    }
    if (!forever && (long)(end - kpi_jiffies_ms()) <= 0)
      return 0;
    kpi_driver_leave();
    struct timespec ts = { 0, 500000 };
    static int never;
    futex(&never, FUTEX_WAIT_PRIVATE, 0, &ts, 0, 0);
    kpi_driver_enter();
  }
}

long
kpi_dma_fence_wait_timeout(void *f, int intr, long timeout)
{
  if (timeout < 0) return -EINVAL;
  long (*w)(void *, int, long) = (long (*)(void *, int, long))op(f, L.o_wait);
  return w ? w(f, intr, timeout) : default_wait(f, intr, timeout);
}

long kpi_dma_fence_default_wait(void *f, int intr, long timeout) { return default_wait(f, intr, timeout); }

void
kpi_dma_fence_set_deadline(void *f, long long deadline)
{
  void (*d)(void *, long long) = (void (*)(void *, long long))op(f, L.o_deadline);
  if (d && !(*flags_of(f) & (1UL << SIGNALED))) d(f, deadline);
}

int kpi_dma_fence_match_context(void *f, unsigned long long ctx) { return rd64(f, L.f_context) == ctx; }

// The stub: a fence that is already signalled, for "no dependency".
static const char *stub_name(void *f) { (void)f; return "stub"; }
static unsigned char stub_ops[256];
static int stub_lock;
static void *stub_fence;

void *
kpi_dma_fence_allocate_private_stub(long long ts)
{
  void *f = kpi_kmalloc(L.f_size, 0);
  if (!f) return 0;
  wr64(stub_ops, L.o_driver, (uint64)stub_name);
  wr64(stub_ops, L.o_timeline, (uint64)stub_name);
  kpi_dma_fence_init(f, stub_ops, &stub_lock, 0, 0);
  *flags_of(f) |= 1UL << ENABLED;
  kpi_dma_fence_signal_timestamp(f, ts);
  return f;
}

void *
kpi_dma_fence_get_stub(void)
{
  if (!stub_fence)
    stub_fence = kpi_dma_fence_allocate_private_stub((long long)kpi_ktime_get());
  __atomic_add_fetch((int *)((char *)stub_fence + L.f_ref), 1, __ATOMIC_RELAXED);
  return stub_fence;
}

// --- dma-resv ---------------------------------------------------------------------
//
// The fences on a buffer, each with a usage -- kernel, write, read,
// bookkeeping, in that order -- kept in a dma_resv_list with the usage in the
// low two bits of each pointer. Asking about a usage means that usage and
// every one before it.

static void *
rlist(void *obj) { return (void *)rd64(obj, L.r_fences); }

static void *
rl_entry(void *l, uint i, uint *usage)
{
  uint64 v = rd64(l, L.rl_table + 8 * i);
  if (usage) *usage = (uint)(v & 3);
  return (void *)(v & ~3UL);
}

void
kpi_dma_resv_init(void *obj)
{
  void (*mi)(void *, const char *, void *) = (void (*)(void *, const char *, void *))kpi_find("__mutex_init");
  mi((char *)obj + L.r_lock, "dma_resv", 0);
  wr64(obj, L.r_lock + L.ww_ctx, 0);
  wr64(obj, L.r_fences, 0);
}

void
kpi_dma_resv_fini(void *obj)
{
  void *l = rlist(obj);
  void (*put)(void *) = (void (*)(void *))kpi_dma_fence_release;
  if (!l) return;
  for (uint i = 0; i < rd32(l, L.rl_num); i++) {
    void *f = rl_entry(l, i, 0);
    if (__atomic_sub_fetch((int *)((char *)f + L.f_ref), 1, __ATOMIC_ACQ_REL) == 0)
      put((char *)f + L.f_ref);
  }
  kpi_kfree(l);
  wr64(obj, L.r_fences, 0);
}

int
kpi_dma_resv_reserve_fences(void *obj, uint num)
{
  void *l = rlist(obj);
  uint have = l ? rd32(l, L.rl_num) : 0, max = l ? rd32(l, L.rl_max) : 0;
  if (have + num <= max) return 0;
  uint nmax = (have + num) * 2 < 4 ? 4 : (have + num) * 2;
  void *nl = kpi_kmalloc(L.rl_table + 8UL * nmax, 0);
  if (!nl) return -ENOMEM;
  for (uint i = 0; i < have; i++) wr64(nl, L.rl_table + 8 * i, rd64(l, L.rl_table + 8 * i));
  wr32(nl, L.rl_num, have);
  wr32(nl, L.rl_max, nmax);
  if (l) kpi_kfree(l);
  wr64(obj, L.r_fences, (uint64)nl);
  return 0;
}

void
kpi_dma_resv_add_fence(void *obj, void *f, uint usage)
{
  __atomic_add_fetch((int *)((char *)f + L.f_ref), 1, __ATOMIC_RELAXED);
  void *l = rlist(obj);
  if (!l || rd32(l, L.rl_num) >= rd32(l, L.rl_max)) {
    if (kpi_dma_resv_reserve_fences(obj, 1) < 0) return;
    l = rlist(obj);
  }
  uint n = rd32(l, L.rl_num);
  // A newer fence from the same context replaces the older one.
  for (uint i = 0; i < n; i++) {
    uint u;
    void *old = rl_entry(l, i, &u);
    if (rd64(old, L.f_context) == rd64(f, L.f_context) && u <= usage) {
      wr64(l, L.rl_table + 8 * i, (uint64)f | usage);
      if (__atomic_sub_fetch((int *)((char *)old + L.f_ref), 1, __ATOMIC_ACQ_REL) == 0)
        kpi_dma_fence_release((char *)old + L.f_ref);
      return;
    }
  }
  wr64(l, L.rl_table + 8 * n, (uint64)f | usage);
  wr32(l, L.rl_num, n + 1);
}

int
kpi_dma_resv_test_signaled(void *obj, uint usage)
{
  void *l = rlist(obj);
  for (uint i = 0; l && i < rd32(l, L.rl_num); i++) {
    uint u;
    void *f = rl_entry(l, i, &u);
    if (u <= usage && !is_signaled(f)) return 0;
  }
  return 1;
}

long
kpi_dma_resv_wait_timeout(void *obj, uint usage, int intr, unsigned long timeout)
{
  long left = (long)timeout;
  void *l = rlist(obj);
  for (uint i = 0; l && i < rd32(l, L.rl_num); i++) {
    uint u;
    void *f = rl_entry(l, i, &u);
    if (u > usage) continue;
    long r = kpi_dma_fence_wait_timeout(f, intr, left);
    if (r <= 0) return r;
    left = r;
  }
  return left > 0 ? left : 1;
}

// The one fence that stands for all of them. With more than one unsignalled,
// Linux builds a fence array; until that exists, the newest is the honest
// approximation and is said to be one.
int
kpi_dma_resv_get_singleton(void *obj, uint usage, void **out)
{
  void *l = rlist(obj), *pick = 0;
  int count = 0;
  for (uint i = 0; l && i < rd32(l, L.rl_num); i++) {
    uint u;
    void *f = rl_entry(l, i, &u);
    if (u <= usage && !is_signaled(f)) { pick = f; count++; }
  }
  if (count > 1) kpi_log("kpi: dma_resv_get_singleton chose one of several fences\n");
  if (pick) __atomic_add_fetch((int *)((char *)pick + L.f_ref), 1, __ATOMIC_RELAXED);
  *out = pick;
  return 0;
}

// --- ww_mutex ---------------------------------------------------------------------
//
// A mutex with an acquire context, for locking several buffers in any order
// without deadlock. With driver callbacks serialised there is no second
// locker to back off from, so it is the mutex and the context is recorded.

// Locking it again in the context that already holds it is not a deadlock but
// -EALREADY, which the DRM's modeset locking relies on: it takes the same
// lock more than once under one acquire context and treats this as success.
int
kpi_ww_mutex_lock(void *lock, void *ctx)
{
  void (*ml)(void *) = (void (*)(void *))kpi_find("mutex_lock");
  if (ctx && rd64(lock, L.ww_ctx) == (uint64)ctx)
    return -EALREADY;
  ml(lock);
  wr64(lock, L.ww_ctx, (uint64)ctx);
  return 0;
}

int
kpi_ww_mutex_trylock(void *lock, void *ctx)
{
  int (*mt)(void *) = (int (*)(void *))kpi_find("mutex_trylock");
  if (ctx && rd64(lock, L.ww_ctx) == (uint64)ctx)
    return -EALREADY;
  if (!mt(lock)) return 0;
  wr64(lock, L.ww_ctx, (uint64)ctx);
  return 1;
}

void
kpi_ww_mutex_unlock(void *lock)
{
  void (*mu)(void *) = (void (*)(void *))kpi_find("mutex_unlock");
  wr64(lock, L.ww_ctx, 0);
  mu(lock);
}

const struct kpi_sym kpi_fence_table[] = {
  { "dma_fence_context_alloc",        (void *)kpi_dma_fence_context_alloc },
  { "dma_fence_init",                 (void *)kpi_dma_fence_init },
  { "dma_fence_signal",               (void *)kpi_dma_fence_signal },
  { "dma_fence_signal_locked",        (void *)kpi_dma_fence_signal_locked },
  { "dma_fence_signal_timestamp",     (void *)kpi_dma_fence_signal_timestamp },
  { "dma_fence_signal_timestamp_locked", (void *)kpi_dma_fence_signal_timestamp_locked },
  { "dma_fence_enable_sw_signaling",  (void *)kpi_dma_fence_enable_sw_signaling },
  { "dma_fence_add_callback",         (void *)kpi_dma_fence_add_callback },
  { "dma_fence_remove_callback",      (void *)kpi_dma_fence_remove_callback },
  { "dma_fence_release",              (void *)kpi_dma_fence_release },
  { "dma_fence_free",                 (void *)kpi_dma_fence_free },
  { "dma_fence_wait_timeout",         (void *)kpi_dma_fence_wait_timeout },
  { "dma_fence_default_wait",         (void *)kpi_dma_fence_default_wait },
  { "dma_fence_set_deadline",         (void *)kpi_dma_fence_set_deadline },
  { "dma_fence_match_context",        (void *)kpi_dma_fence_match_context },
  { "dma_fence_get_stub",             (void *)kpi_dma_fence_get_stub },
  { "dma_fence_allocate_private_stub", (void *)kpi_dma_fence_allocate_private_stub },
  { "dma_resv_init",                  (void *)kpi_dma_resv_init },
  { "dma_resv_fini",                  (void *)kpi_dma_resv_fini },
  { "dma_resv_reserve_fences",        (void *)kpi_dma_resv_reserve_fences },
  { "dma_resv_add_fence",             (void *)kpi_dma_resv_add_fence },
  { "dma_resv_test_signaled",         (void *)kpi_dma_resv_test_signaled },
  { "dma_resv_wait_timeout",          (void *)kpi_dma_resv_wait_timeout },
  { "dma_resv_get_singleton",         (void *)kpi_dma_resv_get_singleton },
  { "ww_mutex_lock",                  (void *)kpi_ww_mutex_lock },
  { "ww_mutex_lock_interruptible",    (void *)kpi_ww_mutex_lock },
  { "ww_mutex_trylock",               (void *)kpi_ww_mutex_trylock },
  { "ww_mutex_unlock",                (void *)kpi_ww_mutex_unlock },
};
const int kpi_fence_count = (int)(sizeof(kpi_fence_table) / sizeof(kpi_fence_table[0]));
