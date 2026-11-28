// SPDX-License-Identifier: GPL-2.0-or-later
//
// System sleep: suspend-to-idle, Linux's "s2idle", and the RTC wake alarm.
//
// The interface is Linux's, so the tools and the session managers written for
// it work unchanged (docs/architecture/power.md):
//
//   /sys/power/state            "freeze mem"; write either to sleep
//   /sys/power/mem_sleep        "[s2idle]": what "mem" means here
//   /sys/power/disk             "[disabled]": no hibernation yet
//   /sys/class/rtc/rtc0/wakealarm   seconds since the epoch, "+N", or 0
//
// What sleeping is here. User processes are frozen -- each stops the next time
// it is on its way back to user mode, holding no kernel lock, as Linux's
// freezer does -- the screen is blanked, the filesystems are written out, and
// the processors idle in their deepest C-state until something wakes the
// machine: the power button, the lid opening, a key or the mouse, or the wake
// alarm. Then the processes run on and the screen is drawn again.
//
// It is the sleep modern laptops have: many, the Ryzen 7000 machines among them,
// do not offer S3 at all. What it does not do yet is put devices into low-power
// states one by one, so it saves less than Linux's s2idle; the display and the
// processors are most of it.

#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "core/pvec.h"
#include "core/spinlock.h"
#include "core/sleeplock.h"
#include "core/proc.h"
#include "fs/fs.h"
#include "uapi/errno.h"
#include "gfx/gfx.h"
#include "dev/vt.h"
#include "dev/power.h"
#include "arch/mmu.h"

extern uint ticks;
extern struct spinlock tickslock;
extern void poll_kick(void);

#include "fs/fat.h"
extern void drm_resume(void);

volatile int power_frozen;           // user processes stop at their next return
static struct proc *power_freezer;   // the one doing the suspending
static volatile int wake_reason;
static volatile int suspending;
static uint64 wake_alarm;            // seconds since the epoch; 0 none
static int last_reason;

struct sleep_scanout {
  struct pvec pixels;
  volatile uchar *hw;
  uint64 bytes;
};

// A framebuffer client may leave the scanout untouched all the way through
// sleep and wake. Preserve its frame before blanking it, keeping the aperture
// pinned until the copy has gone back. The text console has its own cell grid.
static int
save_scanout(struct sleep_scanout *frame)
{
  if (!gfx_scanout_pin())
    return 0;
  volatile uchar *hw = gfx_hw_ptr();
  uint64 bytes = gfx_fb_size();
  if (!hw || !bytes ||
      pvec_grow(&frame->pixels, (bytes + sizeof(uint64) - 1) / sizeof(uint64)) < 0) {
    pvec_free(&frame->pixels);
    gfx_scanout_unpin();
    return 0;
  }
  for (uint64 off = 0; off < bytes; off += PGSIZE) {
    uint64 n = bytes - off < PGSIZE ? bytes - off : PGSIZE;
    memmove(pvec_at(&frame->pixels, off / sizeof(uint64)), (void *)(hw + off), n);
  }
  frame->hw = hw;
  frame->bytes = bytes;
  return 1;
}

static void
restore_scanout(struct sleep_scanout *frame)
{
  if (!frame->hw)
    return;
  for (uint64 off = 0; off < frame->bytes; off += PGSIZE) {
    uint64 n = frame->bytes - off < PGSIZE ? frame->bytes - off : PGSIZE;
    memmove((void *)(frame->hw + off), pvec_at(&frame->pixels, off / sizeof(uint64)), n);
  }
  asm volatile("sfence" ::: "memory");
  gfx_scanout_unpin();
  pvec_free(&frame->pixels);
}

static const char *const reason_names[] = {
  "none", "power button", "lid", "keyboard or mouse", "wake alarm", "sleep button",
};

// Called on the way back to user mode (trap() and the syscall tail). A process
// that gets here while the system is frozen waits for the thaw, holding
// nothing: this is the safe point Linux's freezer also uses.
void
freeze_point(void)
{
  struct proc *p = myproc();
  if (!power_frozen || !p || p->kfn || p == power_freezer)
    return;
  acquire(&tickslock);
  while (power_frozen && !p->killed)
    sleep((void *)&power_frozen, &tickslock);
  release(&tickslock);
}

// Programs stop at their next return to user mode and stay there until
// power_thaw(). The caller is exempt.
void
power_freeze(void)
{
  power_freezer = myproc();
  __atomic_store_n(&power_frozen, 1, __ATOMIC_RELEASE);
}

void
power_thaw(void)
{
  acquire(&tickslock);
  power_frozen = 0;
  wakeup((void *)&power_frozen);
  release(&tickslock);
  power_freezer = 0;
}

// Something that should wake the machine has happened. From interrupt context
// too; it only records the reason and kicks the waiter.
int
power_wake(int reason)
{
  if (!suspending)
    return 0;
  if (!wake_reason)
    wake_reason = reason;
  poll_kick();
  return 1;
}

int
power_is_suspending(void)
{
  return suspending;
}

uint64
power_wake_alarm(void)
{
  return wake_alarm;
}

void
power_set_wake_alarm(uint64 epoch_sec)
{
  wake_alarm = epoch_sec;
}

const char *
power_last_wake(void)
{
  return reason_names[last_reason < 0 || last_reason > 5 ? 0 : last_reason];
}

static int
alarm_due(void)
{
  uint64 now;
  if (!wake_alarm)
    return 0;
  wallclock(&now, 0);
  return now >= wake_alarm;
}

// Suspend to idle; returns when the machine has woken. 0, or -EBUSY when a
// suspend is already under way.
int
power_suspend(void)
{
  if (__atomic_exchange_n(&suspending, 1, __ATOMIC_ACQ_REL))
    return -EBUSY;

  klog("PM: suspend entry (s2idle)\n");
  schfs_ksync_all();
  fat_ksync_all(0);

  wake_reason = 0;
  if (alarm_due())
    wake_alarm = 0;                      // already past: not a reason to sleep
  power_freeze();

  struct sleep_scanout frame = {0};
  if (vt_current()->kdmode == KD_TEXT || save_scanout(&frame)) {
    gfx_clear(0);
    gfx_flush_all();
  }

  acquire(&tickslock);
  while (!wake_reason) {
    if (alarm_due()) {
      wake_reason = WAKE_ALARM;
      wake_alarm = 0;
      break;
    }
    if (myproc() && myproc()->killed)
      break;
    sleep(&ticks, &tickslock);
  }
  int why = wake_reason;
  release(&tickslock);

  last_reason = why;
  klog("PM: resume, woken by %s\n", power_last_wake());

  restore_scanout(&frame);
  struct vt *v = vt_current();
  if (v && v->kdmode == KD_TEXT) {
    gfx_screen_reset();
    vt_repaint(v);
    gfx_flush();
  }
  drm_resume();
  power_thaw();
  __atomic_store_n(&suspending, 0, __ATOMIC_RELEASE);
  return 0;
}
