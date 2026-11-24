// SPDX-License-Identifier: GPL-2.0-or-later
// Delayed and immediate driver work on a native thread. Each foreign callback
// takes the driver gate while the KPI still shares Linux per-CPU storage.

#include "core/types.h"
#include "uapi/user.h"
#include "uapi/posix.h"
#include "uapi/errno.h"
#include "kpi.h"

#define KPI_NWORK 64

struct work_item {
  void *work, *queue, *running_queue;
  unsigned long due;
  uint64 pending, running;
  int cancelling;
};

static struct work_item items[KPI_NWORK];
static int driver_gate, queue_lock, changed;
static uint64 next_work;
static int worker_tid;
static void *worker_stack;

static void
wake(int *word, int count)
{
  futex(word, FUTEX_WAKE_PRIVATE, count, 0, 0, 0);
}

static void
lock(int *word)
{
  int zero = 0;
  if (__atomic_compare_exchange_n(word, &zero, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
    return;
  while (__atomic_exchange_n(word, 2, __ATOMIC_ACQUIRE))
    futex(word, FUTEX_WAIT_PRIVATE, 2, 0, 0, 0);
}

static void
unlock(int *word)
{
  if (__atomic_exchange_n(word, 0, __ATOMIC_RELEASE) == 2)
    wake(word, 1);
}

void kpi_driver_enter(void)
{
  lock(&driver_gate);
  kpi_sched_enter();
}
void kpi_driver_leave(void) { unlock(&driver_gate); }

static void
notify(void)
{
  __atomic_add_fetch(&changed, 1, __ATOMIC_RELEASE);
  wake(&changed, 0x7fffffff);
}

// Called with queue_lock held. Return with it held again. The driver gate
// may be handed to the worker while waiting for a synchronous operation.
static void
wait_change(long ms, int handoff)
{
  int seq = __atomic_load_n(&changed, __ATOMIC_ACQUIRE);
  struct timespec timeout = { 0 };
  if (ms > 0) {
    ms = kpi_jiffies_to_ms(ms);       // a jiffy count, from next_item()
    if (ms < 1) ms = 1;
    timeout.tv_sec = ms / 1000;
    timeout.tv_nsec = (ms % 1000) * 1000000;
  }
  unlock(&queue_lock);
  if (handoff)
    kpi_driver_leave();
  futex(&changed, FUTEX_WAIT_PRIVATE, seq, ms < 0 ? 0 : &timeout, 0, 0);
  if (handoff)
    kpi_driver_enter();
  lock(&queue_lock);
}

static struct work_item *
find(void *work)
{
  for (int i = 0; i < KPI_NWORK; i++)
    if (items[i].work == work)
      return &items[i];
  return 0;
}

static void
idle_slot(struct work_item *item)
{
  if (!item->pending && !item->running && !item->cancelling)
    item->work = 0;
}

long kpi_work_queued, kpi_work_dropped, kpi_work_ran;

static int
arm(void *queue, void *work, unsigned long delay, int replace)
{
  if (!work || !kpi_l.work_func)
    return 0;

  lock(&queue_lock);
  struct work_item *item = find(work);
  if (!item)
    item = find(0);
  if (!item) {
    // Every slot taken: say so, once in a while, rather than lose it quietly.
    if (kpi_work_dropped++ % 64 == 0)
      kpi_log("kpi: no free work slot; work dropped\n");
    unlock(&queue_lock);
    return 0;
  }
  kpi_work_queued++;
  if (item->cancelling || (item->pending && !replace)) {
    unlock(&queue_lock);
    return 0;
  }

  int pending = item->pending != 0;
  item->work = work;
  if (!pending)
    item->queue = queue;
  item->due = kpi_jiffies_ms() + delay;
  if (!pending)
    item->pending = ++next_work;
  notify();
  unlock(&queue_lock);
  return replace ? pending : 1;
}

int
kpi_queue_work_on(int cpu, void *queue, void *work)
{ (void)cpu; return arm(queue, work, 0, 0); }

int
kpi_queue_delayed_work_on(int cpu, void *queue, void *work, unsigned long delay)
{ (void)cpu; return arm(queue, work, delay, 0); }

int
kpi_mod_delayed_work_on(int cpu, void *queue, void *work, unsigned long delay)
{ (void)cpu; return arm(queue, work, delay, 1); }

static int
cancel(void *work, int sync)
{
  lock(&queue_lock);
  struct work_item *item = find(work);
  int pending = item && item->pending;
  if (item) {
    item->pending = 0;
    if (sync && item->running && worker_tid != kpi_thread_id()) {
      item->cancelling++;
      while (item->running)
        wait_change(-1, 1);
      item->cancelling--;
    }
    idle_slot(item);
    notify();
  }
  unlock(&queue_lock);
  return pending;
}

int kpi_cancel_work_sync(void *work) { return cancel(work, 1); }
int kpi_cancel_delayed_work_sync(void *work) { return cancel(work, 1); }
int kpi_cancel_delayed_work(void *work) { return cancel(work, 0); }

int
kpi_flush_work(void *work)
{
  lock(&queue_lock);
  struct work_item *item = find(work);
  unsigned long now = kpi_jiffies_ms();
  uint64 pending = item && (long)(item->due - now) <= 0 ? item->pending : 0;
  uint64 running = item ? item->running : 0;
  int waited = 0;
  if (worker_tid != kpi_thread_id()) {
    while (item && ((pending && (item->pending == pending || item->running == pending)) ||
                    (running && item->running == running))) {
      waited = 1;
      wait_change(-1, 1);
      item = find(work);
    }
  }
  unlock(&queue_lock);
  return waited;
}

void
kpi_flush_workqueue(void *queue)
{
  lock(&queue_lock);
  if (worker_tid == kpi_thread_id()) {
    unlock(&queue_lock);
    return;
  }
  uint64 boundary = next_work;
  unsigned long now = kpi_jiffies_ms();
  for (;;) {
    int busy = 0;
    for (int i = 0; i < KPI_NWORK; i++) {
      struct work_item *item = &items[i];
      busy |= (item->running_queue == queue && item->running && item->running <= boundary) ||
              (item->queue == queue && item->pending && item->pending <= boundary &&
               (long)(item->due - now) <= 0);
    }
    if (!busy)
      break;
    wait_change(-1, 1);
  }
  unlock(&queue_lock);
}

// Caller holds queue_lock. Choose a ready item in queue order, or the next
// timer expiry. One worker gives recursive queueing an unambiguous order.
static struct work_item *
next_item(long *delay)
{
  struct work_item *first = 0;
  unsigned long now = kpi_jiffies_ms();
  *delay = -1;

  for (int i = 0; i < KPI_NWORK; i++) {
    struct work_item *item = &items[i];
    if (!item->pending)
      continue;
    long remain = (long)(item->due - now);
    if (remain <= 0) {
      if (!first || item->pending < first->pending)
        first = item;
    } else if (*delay < 0 || remain < *delay) {
      *delay = remain;
    }
  }
  return first;
}

static void
worker(void *unused)
{
  (void)unused;
  lock(&queue_lock);
  worker_tid = kpi_thread_id();
  unlock(&queue_lock);
  for (;;) {
    long delay;
    lock(&queue_lock);
    while (!next_item(&delay))
      wait_change(delay, 0);
    unlock(&queue_lock);

    kpi_driver_enter();
    lock(&queue_lock);
    struct work_item *item = next_item(&delay);
    if (!item) {
      unlock(&queue_lock);
      kpi_driver_leave();
      continue;
    }
    void *work = item->work;
    void (*run)(void *);
    const unsigned char *f = (const unsigned char *)work + kpi_l.work_func;
    for (uint i = 0; i < sizeof(run); i++)
      ((unsigned char *)&run)[i] = f[i];
    item->running = item->pending;
    item->running_queue = item->queue;
    item->pending = 0;
    unlock(&queue_lock);

    kpi_jiffies_now();
    kpi_work_ran++;
    if (run)
      run(work);

    lock(&queue_lock);
    item->running = 0;
    idle_slot(item);
    notify();
    unlock(&queue_lock);
    kpi_driver_leave();
  }
}

int
kpi_work_start(void)
{
  if (worker_stack)
    return 0;
  if (kpi_start_thread(worker, 0, 0, &worker_stack) < 0)
    return -1;
  return 0;
}

static uint *
completion_word(void *completion)
{
  if (!completion || !kpi_l.completion_ok)
    return 0;
  return (uint *)((char *)completion + kpi_l.completion_done);
}

void
kpi_complete(void *completion)
{
  uint *done = completion_word(completion);
  if (!done)
    return;
  if (__atomic_load_n(done, __ATOMIC_RELAXED) != ~0u)
    __atomic_add_fetch(done, 1, __ATOMIC_RELEASE);
  wake((int *)done, 1);
}

void
kpi_complete_all(void *completion)
{
  uint *done = completion_word(completion);
  if (!done)
    return;
  __atomic_store_n(done, ~0u, __ATOMIC_RELEASE);
  wake((int *)done, 0x7fffffff);
}

int
kpi_completion_done(void *completion)
{
  uint *done = completion_word(completion);
  return done && __atomic_load_n(done, __ATOMIC_ACQUIRE) != 0;
}

int
kpi_try_wait_for_completion(void *completion)
{
  uint *done = completion_word(completion);
  uint count = done ? __atomic_load_n(done, __ATOMIC_ACQUIRE) : 0;
  if (count && count != ~0u)
    __atomic_sub_fetch(done, 1, __ATOMIC_RELAXED);
  return count != 0;
}

static long
wait_for_completion(void *completion, int timed, unsigned long ticks, int interruptible)
{
  uint *done = completion_word(completion);
  if (!done)
    return 0;
  unsigned long deadline = kpi_jiffies_ms() + ticks;
  for (;;) {
    long left = timed ? (long)(deadline - kpi_jiffies_ms()) : 1;
    if (kpi_try_wait_for_completion(completion))
      return left > 0 ? left : 1;
    if (left <= 0)
      return 0;
    struct timespec timeout = { left / 1000, left % 1000 * 1000000 };
    kpi_driver_leave();
    int rc = futex((int *)done, FUTEX_WAIT_PRIVATE, 0, timed ? &timeout : 0, 0, 0);
    kpi_driver_enter();
    if (interruptible && rc == -EINTR)
      return -EINTR;
  }
}

void kpi_wait_for_completion(void *c) { wait_for_completion(c, 0, 0, 0); }
int kpi_wait_for_completion_interruptible(void *c)
{
  long rc = wait_for_completion(c, 0, 0, 1);
  return rc < 0 ? (int)rc : 0;
}
unsigned long kpi_wait_for_completion_timeout(void *c, unsigned long ticks)
{ return wait_for_completion(c, 1, ticks, 0); }
long kpi_wait_for_completion_interruptible_timeout(void *c, unsigned long ticks)
{ return wait_for_completion(c, 1, ticks, 1); }
