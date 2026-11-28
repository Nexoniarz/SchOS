// SPDX-License-Identifier: GPL-2.0-or-later
//
// The boot splash, from the kernel's first instruction until something wants
// the screen.
//
// The loader lights the facets as it reads the system. The kernel uses the
// same layout and sends a highlight across the completed facets while starting.
// It ends, and the screen becomes the console, when:
//   - a program writes to a terminal (the welcome screen, a login prompt);
//   - something takes the display (a KMS client, a VT in graphics mode);
//   - the kernel prints a warning or an error -- cprintf, not kinfo -- so a
//     machine in trouble still says so on its screen;
//   - a key is pressed, the way Esc shows the log under Plymouth.
// A verbose boot (F8) never has one: the log is the point of that.

#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "core/spinlock.h"
#include "core/proc.h"
#include "arch/mmu.h"
#include "gfx/gfx.h"
#include "gfx/splash.h"
#include "dev/vt.h"

extern int boot_verbose;
extern int cons_serial_only;
extern uint ticks;
extern struct spinlock tickslock;

static volatile int active;            // the splash owns the screen
static volatile int want_end;          // ...and has been asked to give it up
static volatile int want_console;      // ...to the console
static volatile int thread_running;
static struct splash_layout layout;
static const char status[] = "Starting the system";

static void
put(void *ctx, int x, int y, unsigned rgb)
{
  (void)ctx;
  gfx_draw_pixel(x, y, rgb);
}

static const struct splash_painter painter = { gfx_fill_rect, put };

static void
draw_all(void)
{
  splash_draw(&layout, &painter, status, SPLASH_COMPLETE);
}

// Give the screen to the console: clear it, show what the terminal holds.
static void
reveal_console(void)
{
  cons_serial_only = 0;
  gfx_screen_reset();
  struct vt *v = vt_current();
  if (v)
    vt_repaint(v);
  gfx_flush();
}

static void
splash_thread(void)
{
  int previous = -1;
  int facet = 0;
  while (!want_end) {
    if (previous >= 0)
      splash_draw_facet(&layout, &painter, previous, SPLASH_STEPS);
    splash_draw_facet(&layout, &painter, facet, 2 * SPLASH_STEPS);
    gfx_flush();
    previous = facet;
    facet = (facet + 1) % SPLASH_FACETS;

    acquire(&tickslock);
    uint until = ticks + (HZ / 12 > 0 ? HZ / 12 : 1);
    while (ticks < until && !want_end)
      sleep(&ticks, &tickslock);
    release(&tickslock);
  }
  if (want_console)
    reveal_console();
  active = 0;
  thread_running = 0;
  for (;;) {                       // kernel threads do not return
    acquire(&tickslock);
    sleep((void *)&thread_running, &tickslock);
    release(&tickslock);
  }
}

// Keep the artwork on scanout when the loader already drew this revision.
// Returns 0 on a verbose boot or when there is no screen.
int
bootsplash_begin(int preserve)
{
  if (boot_verbose || !gfx_ready())
    return 0;
  layout = splash_layout((int)gfx_width(), (int)gfx_height());
  active = 1;
  cons_serial_only = 1;
  if (preserve) {
    // Remove kmain's early entry marker without erasing the artwork.
    gfx_fill_rect(0, 0, layout.width, 8, SPLASH_GROUND);
    splash_status(&layout, &painter, status);
  } else {
    draw_all();
  }
  gfx_flush();
  return 1;
}

// The screen's memory changed under the splash (gfx_accelerate): draw it again.
void
bootsplash_redraw(void)
{
  if (!active)
    return;
  draw_all();
}

// Once kernel threads can run: the animation.
void
bootsplash_start_thread(void)
{
  if (!active)
    return;
  thread_running = 1;
  if (kthread_create(splash_thread, "bootsplash") < 0) {
    thread_running = 0;
    active = 0;
    reveal_console();
  }
}

int
bootsplash_active(void)
{
  return active;
}

// Asked to end. From anywhere -- interrupt handlers and cprintf included:
// this only records it, and the splash's own thread does the rest.
void
bootsplash_request_end(int console)
{
  if (!active)
    return;
  if (console)
    want_console = 1;
  want_end = 1;
}

// The same, from a process that is about to draw: returns once the screen is
// the console's.
void
bootsplash_end(int console)
{
  if (!active)
    return;
  bootsplash_request_end(console);
  if (!thread_running) {
    active = 0;
    if (console)
      reveal_console();
    return;
  }
  wakeup(&ticks);
  for (int i = 0; i < 2000 && active; i++)
    yield();
}

// A panic is taking the screen: stop drawing on it, now, and say nothing.
void
bootsplash_panic(void)
{
  want_console = 0;
  want_end = 1;
  active = 0;
}
