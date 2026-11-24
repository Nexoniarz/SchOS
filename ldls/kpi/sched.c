// SPDX-License-Identifier: GPL-2.0-or-later
// Linux task and waitqueue operations for the serialized driver callbacks.

#include "core/types.h"
#include "uapi/user.h"
#include "uapi/posix.h"
#include "uapi/errno.h"
#include "btf.h"
#include "kpi.h"

#define THREAD_STACK (256 * 1024)
#define GUARD_SIZE 4096
#define CLONE_FILES 0x00000400
#define CLONE_CHILD_CLEARTID 0x00200000

#define TASK_RUNNING 0
#define TASK_INTERRUPTIBLE 1
#define TASK_UNINTERRUPTIBLE 2
#define TASK_NORMAL (TASK_INTERRUPTIBLE | TASK_UNINTERRUPTIBLE)
#define MAX_SCHEDULE_TIMEOUT ((long)(~0UL >> 1))
#define WQ_FLAG_EXCLUSIVE 1

struct link {
  struct link *next, *prev;
};

struct task {
  struct task *next;
  void *stack;
  int (*run)(void *);
  void *arg;
  int tid, clear_tid, started, stopping, finished, result, wake;
  uint64 linux_task[];
};

// The driver gate protects both the task list and the Linux waitqueue lists.
// The native wake word and the kernel's clear-tid word are also read off-gate.
static struct task *tasks;
static void **current_slots[3];
static int ncurrent;
static unsigned int task_size, state_off;
static unsigned int head_off, entry_off, flags_off, private_off, fn_off;
static int waitqueue_ok;
static unsigned int worker_size, worker_flags, worker_task, worker_current;
static unsigned int worker_pending, worker_delayed;
static unsigned int work_size, work_node, work_function, work_owner, work_cancelling;
static int worker_ok;
static unsigned int mutex_owner, mutex_list;
static int mutex_ok;

extern int kpi_spawn_worker(uint64, void *, void (*)(void *), void *, int *);
extern void kpi_thread_yield(void);

int
kpi_start_thread(void (*run)(void *), void *arg, int *clear_tid, void **stack)
{
  void *mem = mmap(0, THREAD_STACK, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if ((long)mem <= 0)
    return -ENOMEM;
  int tid = -ENOMEM;
  if (mprotect(mem, GUARD_SIZE, PROT_NONE) == 0) {
    uint64 flags = CLONE_VM | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD;
    if (clear_tid)
      flags |= CLONE_CHILD_CLEARTID;
    tid = kpi_spawn_worker(flags, (char *)mem + THREAD_STACK, run, arg, clear_tid);
  }
  if (tid < 0) {
    munmap(mem, THREAD_STACK);
    return tid;
  }
  *stack = mem;
  return tid;
}

static int
member(struct btf *b, int type, const char *name, unsigned int want, unsigned int *off)
{
  unsigned int size;
  return type > 0 && btf_member_off(b, type, name, off, &size) == 0 &&
         size == want;
}

void
kpi_sched_layout(struct btf *b)
{
  int t = btf_find(b, "task_struct", BTF_KIND_STRUCT);
  int h = btf_find(b, "wait_queue_head", BTF_KIND_STRUCT);
  int e = btf_find(b, "wait_queue_entry", BTF_KIND_STRUCT);
  int w = btf_find(b, "kthread_worker", BTF_KIND_STRUCT);
  int job = btf_find(b, "kthread_work", BTF_KIND_STRUCT);
  int m = btf_find(b, "mutex", BTF_KIND_STRUCT);
  unsigned int size = t > 0 ? btf_type_size(b, t) : 0;
  if (size && (member(b, t, "__state", sizeof(uint), &state_off) ||
               member(b, t, "state", sizeof(uint), &state_off)) &&
      state_off <= size && sizeof(uint) <= size - state_off)
    task_size = size;
  waitqueue_ok = member(b, h, "head", sizeof(struct link), &head_off) &&
                 member(b, e, "entry", sizeof(struct link), &entry_off) &&
                 member(b, e, "flags", sizeof(uint), &flags_off) &&
                 member(b, e, "private", sizeof(void *), &private_off) &&
                 member(b, e, "func", sizeof(void *), &fn_off);
  worker_size = w > 0 ? btf_type_size(b, w) : 0;
  work_size = job > 0 ? btf_type_size(b, job) : 0;
  worker_ok = worker_size && work_size &&
              member(b, w, "flags", sizeof(uint), &worker_flags) &&
              member(b, w, "task", sizeof(void *), &worker_task) &&
              member(b, w, "current_work", sizeof(void *), &worker_current) &&
              member(b, w, "work_list", sizeof(struct link), &worker_pending) &&
              member(b, w, "delayed_work_list", sizeof(struct link), &worker_delayed) &&
              member(b, job, "node", sizeof(struct link), &work_node) &&
              member(b, job, "func", sizeof(void *), &work_function) &&
              member(b, job, "worker", sizeof(void *), &work_owner) &&
              member(b, job, "canceling", sizeof(int), &work_cancelling);
  mutex_ok = member(b, m, "owner", sizeof(unsigned long), &mutex_owner) &&
             member(b, m, "wait_list", sizeof(struct link), &mutex_list);
}

static struct task *
new_task(int tid)
{
  if (!task_size)
    return 0;
  unsigned long size = sizeof(struct task) + (unsigned long)task_size;
  struct task *task = mmap(0, size, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if ((long)task <= 0)
    return 0;
  task->tid = tid;
  task->next = tasks;
  tasks = task;
  return task;
}

static void
free_task(struct task *task)
{
  struct task **p = &tasks;
  while (*p != task)
    p = &(*p)->next;
  *p = task->next;
  if (task->stack)
    munmap(task->stack, THREAD_STACK);
  munmap(task, sizeof(*task) + (unsigned long)task_size);
}

static struct task *
current(void)
{
  int tid = kpi_thread_id();
  for (struct task *task = tasks; task; task = task->next)
    if (task->tid == tid)
      return task;
  return new_task(tid);
}

static struct task *
find_task(const void *ptr)
{
  for (struct task *task = tasks; task; task = task->next)
    if (ptr == task->linux_task)
      return task;
  return 0;
}

static uint *
state(struct task *task)
{
  return (uint *)((char *)task->linux_task + state_off);
}

void
kpi_sched_enter(void)
{
  if (!ncurrent)
    return;
  struct task *task = current();
  if (task)
    for (int i = 0; i < ncurrent; i++)
      *current_slots[i] = task->linux_task;
}

void
kpi_sched_bind_current(void **place)
{
  if (!task_size || ncurrent == sizeof(current_slots) / sizeof(current_slots[0]))
    return;
  current_slots[ncurrent++] = place;
  kpi_sched_enter();
}

// Caller holds the driver gate. Setting the wake word before releasing the
// gate makes the test and futex sleep safe even if the wake arrives first.
static int
wake_task(struct task *task, uint mode)
{
  if (!task || task->finished || !(*state(task) & mode))
    return 0;
  *state(task) = TASK_RUNNING;
  task->started = 1;
  __atomic_add_fetch(&task->wake, 1, __ATOMIC_RELEASE);
  futex(&task->wake, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0);
  return 1;
}

static int
sleep_task(struct task *task, struct timespec *timeout)
{
  int seq = __atomic_load_n(&task->wake, __ATOMIC_ACQUIRE);
  kpi_driver_leave();
  int rc = futex(&task->wake, FUTEX_WAIT_PRIVATE, seq, timeout, 0, 0);
  kpi_driver_enter();
  return rc;
}

static long
schedule_timeout(long timeout)
{
  struct task *task = current();
  if (!task || timeout <= 0) {
    if (task)
      *state(task) = TASK_RUNNING;
    return 0;
  }

  int forever = timeout == MAX_SCHEDULE_TIMEOUT;
  unsigned long deadline = kpi_jiffies_ms() + (unsigned long)timeout;
  if (*state(task) == TASK_RUNNING) {
    kpi_driver_leave();
    // A runnable Linux caller yields without waiting for a wakeup.
    kpi_thread_yield();
    kpi_driver_enter();
  } else if (forever) {
    sleep_task(task, 0);
  } else {
    // The native futex timer counts scheduler tick boundaries. If it expires
    // before the monotonic deadline, wait out the remaining fraction.
    long left;
    while ((left = (long)(deadline - kpi_jiffies_ms())) > 0) {
      long ms = kpi_jiffies_to_ms(left);
      if (ms < 1) ms = 1;
      struct timespec ts = { ms / 1000, ms % 1000 * 1000000 };
      if (sleep_task(task, &ts) != -ETIMEDOUT)
        break;
    }
  }
  *state(task) = TASK_RUNNING;
  if (forever)
    return timeout;
  long left = (long)(deadline - kpi_jiffies_ms());
  return left > 0 ? left : 0;
}

static void schedule(void) { schedule_timeout(MAX_SCHEDULE_TIMEOUT); }

static long
schedule_timeout_state(long timeout, uint task_state)
{
  struct task *task = current();
  if (task)
    *state(task) = task_state;
  return schedule_timeout(timeout);
}

static long schedule_timeout_interruptible(long t) { return schedule_timeout_state(t, TASK_INTERRUPTIBLE); }
static long schedule_timeout_uninterruptible(long t) { return schedule_timeout_state(t, TASK_UNINTERRUPTIBLE); }

static void
thread_main(void *arg)
{
  struct task *task = arg;
  kpi_driver_enter();
  while (!task->started) {
    *state(task) = TASK_UNINTERRUPTIBLE;
    sleep_task(task, 0);
  }
  task->result = task->stopping ? -EINTR : task->run(task->arg);
  task->finished = 1;
  kpi_driver_leave();
}

static void *
kthread_create_on_node(int (*fn)(void *), void *arg, int node, const char *format, ...)
{
  (void)node;
  (void)format;
  if (!task_size)
    return (void *)(long)-ENOSYS;
  struct task *task = new_task(0);
  if (!task)
    return (void *)(long)-ENOMEM;
  task->run = fn;
  task->arg = arg;
  task->clear_tid = 1;
  *state(task) = TASK_UNINTERRUPTIBLE;
  int tid = kpi_start_thread(thread_main, task, &task->clear_tid, &task->stack);
  if (tid < 0) {
    free_task(task);
    return (void *)(long)tid;
  }
  task->tid = tid;
  return task->linux_task;
}

static int wake_up_process(void *p) { return wake_task(find_task(p), TASK_NORMAL); }

static int
kthread_should_stop(void)
{
  struct task *task = current();
  return task && task->stopping;
}

static int
kthread_stop(void *p)
{
  struct task *task = find_task(p);
  if (!task || !task->run || task->stopping)
    return -EINVAL;
  if (task == current())
    return -EDEADLK;
  task->stopping = 1;
  wake_up_process(p);
  // Wait for SYS_exit itself. Completion of the callback alone is too early
  // to unmap the child's stack or the word the kernel clears.
  kpi_driver_leave();
  int tid;
  while ((tid = __atomic_load_n(&task->clear_tid, __ATOMIC_ACQUIRE)) != 0)
    futex(&task->clear_tid, FUTEX_WAIT, tid, 0, 0, 0);
  kpi_driver_enter();
  int ret = task->result;
  free_task(task);
  return ret;
}

typedef int (*wake_fn)(void *, unsigned int, int, void *);

static struct link *link_at(void *p, unsigned off) { return (struct link *)((char *)p + off); }
static uint *flags_at(void *p) { return (uint *)((char *)p + flags_off); }
static void **private_at(void *p) { return (void **)((char *)p + private_off); }
static wake_fn *fn_at(void *p) { return (wake_fn *)((char *)p + fn_off); }

static void
link_init(struct link *node)
{
  node->next = node->prev = node;
}

static void
link_remove(struct link *node)
{
  node->prev->next = node->next;
  node->next->prev = node->prev;
  link_init(node);
}

static void
link_after(struct link *prev, struct link *entry)
{
  entry->prev = prev;
  entry->next = prev->next;
  entry->next->prev = entry;
  prev->next = entry;
}

static void
init_waitqueue_head(void *head, const char *name, void *key)
{
  (void)name;
  (void)key;
  if (waitqueue_ok)
    link_init(link_at(head, head_off));
}

static int
default_wake_function(void *entry, unsigned int mode, int flags, void *key)
{
  (void)flags;
  (void)key;
  return waitqueue_ok ? wake_task(find_task(*private_at(entry)), mode) : 0;
}

static int
autoremove_wake_function(void *entry, unsigned int mode, int flags, void *key)
{
  int woke = default_wake_function(entry, mode, flags, key);
  if (woke)
    link_remove(link_at(entry, entry_off));
  return woke;
}

static void
init_wait_entry(void *entry, int flags)
{
  struct task *task = current();
  if (!waitqueue_ok)
    return;
  *flags_at(entry) = flags;
  *private_at(entry) = task ? task->linux_task : 0;
  *fn_at(entry) = autoremove_wake_function;
  link_init(link_at(entry, entry_off));
}

static long
prepare_to_wait_event(void *head, void *entry, int mode)
{
  struct task *task = current();
  if (!task || !waitqueue_ok)
    return -ENOSYS;
  struct link *list = link_at(head, head_off);
  struct link *node = link_at(entry, entry_off);
  if (node->next == node)
    link_after(*flags_at(entry) & WQ_FLAG_EXCLUSIVE ? list->prev : list, node);
  *state(task) = mode;
  return 0;
}

static void
finish_wait(void *head, void *entry)
{
  (void)head;
  struct task *task = current();
  if (task)
    *state(task) = TASK_RUNNING;
  if (waitqueue_ok)
    link_remove(link_at(entry, entry_off));
}

static int
wake_up(void *head, unsigned int mode, int exclusive, void *key)
{
  if (!waitqueue_ok)
    return 0;
  struct link *list = link_at(head, head_off);
  int count = 0;
  for (struct link *n = list->next, *next; n != list; n = next) {
    next = n->next;
    void *entry = (char *)n - entry_off;
    uint flags = *flags_at(entry);
    int woke = (*fn_at(entry))(entry, mode, 0, key);
    if (woke < 0)
      break;
    if (woke && (flags & WQ_FLAG_EXCLUSIVE) && ++count == exclusive)
      break;
  }
  return count;
}

static void wake_up_locked(void *head, unsigned int mode, int count) { wake_up(head, mode, count, 0); }
static void wake_up_locked_key(void *head, unsigned int mode, void *key) { wake_up(head, mode, 1, key); }

typedef void (*work_fn)(void *);

static void **ptr_at(void *object, uint off) { return (void **)((char *)object + off); }
static work_fn *work_func(void *work) { return (work_fn *)((char *)work + work_function); }
static int *cancelling(void *work) { return (int *)((char *)work + work_cancelling); }

static int
worker_main(void *worker)
{
  struct task *task = current();
  struct link *pending = link_at(worker, worker_pending);
  void **running = ptr_at(worker, worker_current);
  while (!task->stopping) {
    if (pending->next == pending) {
      *state(task) = TASK_INTERRUPTIBLE;
      schedule();
      continue;
    }
    struct link *node = pending->next;
    void *work = (char *)node - work_node;
    link_remove(node);
    *running = work;
    kpi_jiffies_now();
    (*work_func(work))(work);
    *running = 0;
  }
  return 0;
}

static void *
kthread_create_worker(unsigned int flags, const char *name, ...)
{
  if (!worker_ok)
    return (void *)(long)-ENOSYS;
  void *worker = mmap(0, worker_size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if ((long)worker <= 0)
    return (void *)(long)-ENOMEM;
  *(uint *)((char *)worker + worker_flags) = flags;
  link_init(link_at(worker, worker_pending));
  link_init(link_at(worker, worker_delayed));
  void *task = kthread_create_on_node(worker_main, worker, -1, name);
  if ((unsigned long)task >= (unsigned long)-4095) {
    munmap(worker, worker_size);
    return task;
  }
  *ptr_at(worker, worker_task) = task;
  wake_up_process(task);
  return worker;
}

static int
kthread_queue_work(void *worker, void *work)
{
  if (!worker_ok)
    return 0;
  struct link *node = link_at(work, work_node);
  void **owner = ptr_at(work, work_owner);
  if (node->next != node || *cancelling(work) || (*owner && *owner != worker))
    return 0;
  *owner = worker;
  link_after(link_at(worker, worker_pending)->prev, node);
  if (!*ptr_at(worker, worker_current))
    wake_up_process(*ptr_at(worker, worker_task));
  return 1;
}

struct flush_work {
  int done;
  uint64 work[];
};

static void
flush_complete(void *work)
{
  struct flush_work *flush = (void *)((char *)work - __builtin_offsetof(struct flush_work, work));
  __atomic_store_n(&flush->done, 1, __ATOMIC_RELEASE);
  futex(&flush->done, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0);
}

static void
worker_barrier(void *worker, struct link *after)
{
  if (*ptr_at(worker, worker_task) == current()->linux_task)
    return;
  struct flush_work *flush = __builtin_alloca(sizeof(*flush) + work_size);
  flush->done = 0;
  *work_func(flush->work) = flush_complete;
  link_after(after, link_at(flush->work, work_node));
  wake_up_process(*ptr_at(worker, worker_task));

  kpi_driver_leave();
  while (!__atomic_load_n(&flush->done, __ATOMIC_ACQUIRE))
    futex(&flush->done, FUTEX_WAIT_PRIVATE, 0, 0, 0, 0);
  kpi_driver_enter();
}

static void
kthread_flush_worker(void *worker)
{
  if (worker_ok)
    worker_barrier(worker, link_at(worker, worker_pending)->prev);
}

static void
kthread_flush_work(void *work)
{
  if (!worker_ok)
    return;
  void *worker = *ptr_at(work, work_owner);
  if (!worker)
    return;
  struct link *node = link_at(work, work_node);
  if (node->next != node)
    worker_barrier(worker, node);
  else if (*ptr_at(worker, worker_current) == work)
    worker_barrier(worker, link_at(worker, worker_pending));
}

static int
kthread_cancel_work_sync(void *work)
{
  if (!worker_ok)
    return 0;
  void *worker = *ptr_at(work, work_owner);
  if (!worker)
    return 0;
  struct link *node = link_at(work, work_node);
  int pending = node->next != node;
  if (pending)
    link_remove(node);
  if (*ptr_at(worker, worker_current) == work) {
    ++*cancelling(work);
    worker_barrier(worker, link_at(worker, worker_pending));
    --*cancelling(work);
  }
  return pending;
}

static void
kthread_destroy_worker(void *worker)
{
  if (!worker_ok)
    return;
  kthread_flush_worker(worker);
  if (kthread_stop(*ptr_at(worker, worker_task)) == 0)
    munmap(worker, worker_size);
}

static unsigned long *owner_at(void *lock) { return (unsigned long *)((char *)lock + mutex_owner); }

static void
mutex_init(void *lock, const char *name, void *key)
{
  (void)name;
  (void)key;
  if (mutex_ok) {
    *owner_at(lock) = 0;
    link_init(link_at(lock, mutex_list));
  }
}

static int mutex_is_locked(void *lock) { return mutex_ok && *owner_at(lock) != 0; }

static int
mutex_trylock(void *lock)
{
  struct task *task = current();
  if (!mutex_ok || !task || mutex_is_locked(lock))
    return 0;
  *owner_at(lock) = (unsigned long)task->linux_task;
  return 1;
}

static int
mutex_acquire(void *lock, int interruptible)
{
  if (!mutex_ok || !current())
    return -ENOSYS;
  while (!mutex_trylock(lock)) {
    unsigned long owner = *owner_at(lock);
    kpi_driver_leave();
    int rc = futex((int *)owner_at(lock), FUTEX_WAIT_PRIVATE, (int)owner, 0, 0, 0);
    kpi_driver_enter();
    if (interruptible && rc == -EINTR)
      return rc;
  }
  return 0;
}

static void mutex_lock(void *lock) { mutex_acquire(lock, 0); }
static int mutex_lock_interruptible(void *lock) { return mutex_acquire(lock, 1); }

static void
mutex_unlock(void *lock)
{
  if (mutex_ok) {
    *owner_at(lock) = 0;
    futex((int *)owner_at(lock), FUTEX_WAKE_PRIVATE, 1, 0, 0, 0);
  }
}

const struct kpi_sym kpi_sched_table[] = {
  { "kthread_create_on_node", kthread_create_on_node },
  { "kthread_should_stop", kthread_should_stop },
  { "kthread_stop", kthread_stop },
  { "kthread_create_worker", kthread_create_worker },
  { "kthread_queue_work", kthread_queue_work },
  { "kthread_flush_worker", kthread_flush_worker },
  { "kthread_flush_work", kthread_flush_work },
  { "kthread_cancel_work_sync", kthread_cancel_work_sync },
  { "kthread_destroy_worker", kthread_destroy_worker },
  { "wake_up_process", wake_up_process },
  { "schedule", schedule },
  { "schedule_timeout", schedule_timeout },
  { "schedule_timeout_interruptible", schedule_timeout_interruptible },
  { "schedule_timeout_uninterruptible", schedule_timeout_uninterruptible },
  { "__init_waitqueue_head", init_waitqueue_head },
  { "init_wait_entry", init_wait_entry },
  { "prepare_to_wait_event", prepare_to_wait_event },
  { "finish_wait", finish_wait },
  { "default_wake_function", default_wake_function },
  { "autoremove_wake_function", autoremove_wake_function },
  { "__wake_up", wake_up },
  { "__wake_up_locked", wake_up_locked },
  { "__wake_up_locked_key", wake_up_locked_key },
  { "__mutex_init", mutex_init },
  { "mutex_is_locked", mutex_is_locked },
  { "mutex_trylock", mutex_trylock },
  { "mutex_lock", mutex_lock },
  { "mutex_lock_interruptible", mutex_lock_interruptible },
  { "mutex_lock_killable", mutex_lock_interruptible },
  { "mutex_unlock", mutex_unlock },
};
const int kpi_sched_count = sizeof(kpi_sched_table) / sizeof(kpi_sched_table[0]);
