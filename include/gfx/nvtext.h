// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "nvfont.h"

typedef void (*nvtext_pixel)(void *ctx, int x, int y, unsigned rgb);

static inline unsigned
nvtext_mix(unsigned a, unsigned b, int num, int den)
{
  if (num < 0) num = 0;
  if (num > den) num = den;
  unsigned r = (((a >> 16 & 255) * (den - num)) + ((b >> 16 & 255) * num)) / den;
  unsigned g = (((a >> 8 & 255) * (den - num)) + ((b >> 8 & 255) * num)) / den;
  unsigned bl = (((a & 255) * (den - num)) + ((b & 255) * num)) / den;
  return (r << 16) | (g << 8) | bl;
}

static inline const struct nvglyph *
nvtext_glyph(const struct nvfont *f, unsigned char c)
{
  if (c < NVFONT_FIRST || c > NVFONT_LAST)
    c = '?';
  return &f->g[c - NVFONT_FIRST];
}

// Fit as much of a line as possible, preferring to break at a space.
static inline int
nvtext_fit(const struct nvfont *f, const char *s, int width)
{
  int pen = 0, space = 0, n = 0;
  for (; s[n] && s[n] != '\n'; n++) {
    if (s[n] == ' ')
      space = n;
    pen += nvtext_glyph(f, s[n])->adv;
    if (((pen + 32) >> 6) > width)
      return space ? space : n;
  }
  return n;
}

struct nvtext_ink {
  unsigned fg, top, bottom;
  int y, height;
};

// Draw up to count characters (the whole line if negative). The caller names
// the background so antialiasing never requires a framebuffer read.
static inline void
nvtext_draw(const struct nvfont *f, int x, int base, const char *s, int count,
            struct nvtext_ink ink, nvtext_pixel put, void *ctx)
{
  int pen = 0;                           // Advances are in 1/64 pixel.
  for (int i = 0; s[i] && s[i] != '\n' && (count < 0 || i < count); i++) {
    const struct nvglyph *g = nvtext_glyph(f, s[i]);
    const unsigned char *bits = f->bits + g->off;
    int gx = x + ((pen + 32) >> 6) + g->ox;

    for (int r = 0; r < g->h; r++) {
      int y = base + g->oy + r;
      unsigned bg = ink.top;
      if (ink.top != ink.bottom)
        bg = nvtext_mix(ink.top, ink.bottom, y - ink.y, ink.height > 1 ? ink.height - 1 : 1);
      for (int c = 0; c < g->w; c++) {
        unsigned a = bits[r * g->w + c];
        if (a)
          put(ctx, gx + c, y, nvtext_mix(bg, ink.fg, a, 255));
      }
    }
    pen += g->adv;
  }
}
