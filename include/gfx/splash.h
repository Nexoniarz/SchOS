// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// The boot splash, shared by the two things that draw it: the UEFI loader
// (boot/common/ui.c), from power-on until the kernel starts, and the kernel
// (kernel/dev/bootsplash.c), from then until the first program wants the
// screen. Both compute the same pixels from these, so the hand-over between
// them cannot be seen.
//
// The look is Icyus (docs/Website/icyus): the blue-black canvas, the ice mark
// with a faint halo of light coming through it, and a hairline track under it
// -- filled by the loader as it reads the system, then a moving glint while
// the kernel brings it up.
//
// Plain #defines and static inline functions, no types: the loader is
// freestanding and the kernel is the kernel. Include theme.h first.

#define SPLASH_TOP   0x0D2530u          // the ground, lit at the top...
#define SPLASH_BOT   0x040B0Fu          // ...falling into the dark
#define SPLASH_ACC   SCH_ACCENT
#define SPLASH_ACC_HI 0x9EDFFEu         // the accent, lit

#define SPLASH_MARK_MIN 72
#define SPLASH_MARK_MAX 128
#define SPLASH_GAP      48              // mark to track, at scale 1
#define SPLASH_TRACK_W  168
#define SPLASH_TRACK_H  3

static inline unsigned
splash_mix(unsigned a, unsigned b, int num, int den)
{
  if (den <= 0) return a;
  if (num < 0) num = 0;
  if (num > den) num = den;
  unsigned r = ((((a >> 16) & 0xFF) * (den - num)) + (((b >> 16) & 0xFF) * num)) / den;
  unsigned g = ((((a >>  8) & 0xFF) * (den - num)) + (((b >>  8) & 0xFF) * num)) / den;
  unsigned bl = ((((a      ) & 0xFF) * (den - num)) + (((b      ) & 0xFF) * num)) / den;
  return (r << 16) | (g << 8) | bl;
}

static inline int
splash_scale(int fbw, int fbh)
{
  return (fbh >= 1400 || fbw >= 2400) ? 2 : 1;
}

static inline unsigned
splash_bg(int y, int fbh)
{
  return splash_mix(SPLASH_TOP, SPLASH_BOT, y, fbh > 1 ? fbh - 1 : 1);
}

// Where everything goes. The mark's width w, its top y, and the track.
static inline void
splash_geometry(int fbw, int fbh, int logo_w, int logo_h,
                int *mark_x, int *mark_y, int *mark_w,
                int *tx, int *ty, int *tw, int *th)
{
  int sc = splash_scale(fbw, fbh);
  int w = fbw / 8;
  if (w < SPLASH_MARK_MIN) w = SPLASH_MARK_MIN;
  if (w > SPLASH_MARK_MAX) w = SPLASH_MARK_MAX;
  w *= sc;
  if (w > logo_w) w = logo_w;
  int mh = logo_h * w / logo_w;
  *tw = SPLASH_TRACK_W * sc;
  *th = SPLASH_TRACK_H * sc;
  int group = mh + SPLASH_GAP * sc + *th;
  int top = (fbh - group) / 2;
  *mark_x = (fbw - w) / 2;
  *mark_y = top;
  *mark_w = w;
  *tx = (fbw - *tw) / 2;
  *ty = top + mh + SPLASH_GAP * sc;
}

// The halo's colour at (x, y): the ground with up to 9% of the accent, falling
// off with the square of the distance from the mark's centre.
static inline unsigned
splash_halo(unsigned ground, int dx, int dy, int R)
{
  int d2 = dx * dx + dy * dy;
  if (d2 >= R * R)
    return ground;
  int f = 1000 - 1000 * d2 / (R * R);
  return splash_mix(ground, SPLASH_ACC, (f * f / 1000) * 9 / 100, 1000);
}
