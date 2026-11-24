// SPDX-License-Identifier: GPL-2.0-or-later
//
// The boot splash, from the kernel's first instruction until something wants
// the screen.
//
// The loader draws the splash and fills its track while it reads the system
// (boot/common/ui.c). On a quiet boot the kernel keeps it -- the same pixels,
// from the same description (include/gfx/splash.h), so the hand-over cannot be
// seen -- and turns the track into a glint that sweeps along it while the
// kernel and the first programs start. Linux calls this Plymouth.
//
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
#include "gfx/theme.h"
#include "gfx/splash.h"
#include "gfx/logo.h"
#include "gfx/mark.h"
#include "dev/vt.h"

extern int boot_verbose;
extern int cons_serial_only;
extern uint ticks;
extern struct spinlock tickslock;

static volatile int active;            // the splash owns the screen
static volatile int want_end;          // ...and has been asked to give it up
static volatile int want_console;      // ...to the console
static volatile int thread_running;
static int W, H, MX, MY, MW, TX, TY, TW, TH, R, CX, CY;

static void
put(void *ctx, int x, int y, unsigned rgb)
{
  (void)ctx;
  gfx_draw_pixel(x, y, rgb);
}

// The whole splash, as the loader drew it.
static void
draw_all(void)
{
  for (int y = 0; y < H; y++)
    gfx_fill_rect(0, y, W, 1, splash_bg(y, H));
  for (int yy = CY - R; yy < CY + R; yy++) {
    if (yy < 0 || yy >= H)
      continue;
    unsigned g = splash_bg(yy, H);
    for (int xx = CX - R; xx < CX + R; xx++) {
      int dx = xx - CX, dy = yy - CY;
      if (dx * dx + dy * dy < R * R)
        gfx_draw_pixel(xx, yy, splash_halo(g, dx, dy, R));
    }
  }
  mark_draw(MX, MY, MW, splash_halo(splash_bg(CY, H), 0, 0, R), put, 0);
}

// The track at phase t (0..999): a dim line with a glint crossing it, eased
// in and out, and a little light spilling above and below where it is.
static void
draw_track(int t)
{
  unsigned bg = splash_bg(TY + TH / 2, H);
  unsigned track = splash_mix(bg, SPLASH_ACC, 14, 100);
  // Ease in-out on the phase, then map to a position that starts and ends
  // off the track, so the glint enters and leaves rather than popping.
  int e = t < 500 ? 2 * t * t / 1000 : 1000 - 2 * (1000 - t) * (1000 - t) / 1000;
  int gw = TW / 3;
  int gx = TX - gw + (TW + gw) * e / 1000;

  for (int g = 1; g <= 3 * TH / 3 + 2; g++) {
    gfx_fill_rect(TX - 12, TY - g, TW + 24, 1, splash_bg(TY - g, H));
    gfx_fill_rect(TX - 12, TY + TH + g - 1, TW + 24, 1, splash_bg(TY + TH + g - 1, H));
  }
  for (int x = 0; x < TW; x++) {
    int d = TX + x - (gx + gw / 2);
    if (d < 0) d = -d;
    int k = d >= gw / 2 ? 0 : 1000 - 2000 * d / gw;      // 1000 at the centre
    k = k * k / 1000;
    unsigned c = splash_mix(track, SPLASH_ACC_HI, k, 1000);
    for (int y = 0; y < TH; y++)
      gfx_draw_pixel(TX + x, TY + y, c);
    if (k > 0) {
      for (int g = 1; g <= 2; g++) {
        gfx_draw_pixel(TX + x, TY - g, splash_mix(splash_bg(TY - g, H), SPLASH_ACC, k * 18 / g, 100000));
        gfx_draw_pixel(TX + x, TY + TH + g - 1,
                       splash_mix(splash_bg(TY + TH + g - 1, H), SPLASH_ACC, k * 18 / g, 100000));
      }
    }
  }
  // The ends, rounded by a half-covered pixel.
  for (int y = 0; y < TH; y++) {
    gfx_draw_pixel(TX - 1, TY + y, splash_mix(bg, track, 1, 2));
    gfx_draw_pixel(TX + TW, TY + y, splash_mix(bg, track, 1, 2));
  }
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
  int frame = 0;
  draw_all();
  gfx_flush();
  while (!want_end) {
    // 1.6 s a sweep at about 30 frames a second.
    draw_track((frame * 1000 / 48) % 1000);
    gfx_flush();
    frame++;
    acquire(&tickslock);
    uint until = ticks + (HZ / 30 > 0 ? HZ / 30 : 1);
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

// kmain, as soon as the loader's framebuffer is attached: keep the splash
// rather than clearing it. 0 when there is none (a verbose boot, no screen).
int
bootsplash_begin(void)
{
  if (boot_verbose || !gfx_ready())
    return 0;
  W = (int)gfx_width();
  H = (int)gfx_height();
  splash_geometry(W, H, LOGO_W, LOGO_H, &MX, &MY, &MW, &TX, &TY, &TW, &TH);
  CX = W / 2;
  CY = MY + LOGO_H * MW / LOGO_W / 2;
  R = MW * 3 / 2;
  active = 1;
  cons_serial_only = 1;
  draw_all();
  draw_track(0);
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
  draw_track(0);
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
