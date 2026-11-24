// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// System sleep: kernel/core/power.c, docs/architecture/power.md.

#include "core/types.h"

#define WAKE_NONE    0
#define WAKE_POWER   1     // the power button
#define WAKE_LID     2     // the lid opened
#define WAKE_INPUT   3     // a key or the mouse
#define WAKE_ALARM   4     // /sys/class/rtc/rtc0/wakealarm
#define WAKE_SLEEP   5     // the sleep button

extern volatile int power_frozen;

void   freeze_point(void);         // on the way back to user mode
int    power_suspend(void);        // suspend to idle; returns once woken
int    power_wake(int reason);     // 1 if this woke a suspend in progress
int    power_is_suspending(void);
uint64 power_wake_alarm(void);
void   power_set_wake_alarm(uint64 epoch_sec);
const char *power_last_wake(void);
void   power_freeze(void);         // programs stop at their next return to user mode
void   power_thaw(void);

// --- hibernation: kernel/core/hibernate.c ---

// The processor, as hib_save keeps it. The offsets are hibasm.S's.
struct hib_ctx {
  uint64 rbx, rbp, r12, r13, r14, r15;  //   0
  uint64 rsp, rip, rflags;              //  48
  uint64 cr0, cr3, cr4;                 //  72
  uchar  gdtr[16];                      //  96
  uchar  idtr[16];                      // 112
  uint16 cs, ss, ds, es;                // 128
  uint64 efer, pat, fsbase, gsbase, kgsbase;   // 136
  uint64 tsc;                           // 176
  uint64 pad;                           // 184
  uchar  fx[512] __attribute__((aligned(16)));  // 192
};
extern struct hib_ctx hib_ctx;
int hib_save(struct hib_ctx *c) __attribute__((returns_twice));

int  hibernate(void);              // returns once resumed (0), or on failure
extern int hib_mode_reboot;        // /sys/power/disk: "reboot" rather than "shutdown"
extern const char *hib_last_error;
int  hib_possible(void);           // a swap area is on, and the loader can resume
