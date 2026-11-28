// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "theme.h"
#include "logo.h"
#include "mark.h"
#include "nvtext.h"

// The UEFI loader and kernel render the same composition without reading
// the framebuffer. Only the status and the light across the facets change.
#define SPLASH_GROUND   0x091821u
#define SPLASH_STATUS   0xA7C2D0u
#define SPLASH_STEPS    4

struct splash_facet {
  unsigned char top, bottom;             // Percent of the artwork height.
};

static const struct splash_facet splash_facets[] = {
  { 64, 93 }, { 58, 97 }, { 50, 100 }, { 43, 98 }, { 36, 94 },
  { 43, 89 }, { 35, 85 }, { 24, 81 }, { 13, 75 }, { 0, 69 },
  { 8, 62 }, { 17, 54 }, { 25, 47 }, { 32, 41 },
};

#define SPLASH_FACETS   ((int)(sizeof(splash_facets) / sizeof(splash_facets[0])))
#define SPLASH_COMPLETE (SPLASH_FACETS * SPLASH_STEPS)

struct splash_layout {
  int width, height, scale;
  int text_x, mark_y, status_y, status_w;
  int art_x, art_y, art_w, art_h;
};

struct splash_painter {
  void (*fill)(int x, int y, int w, int h, unsigned rgb);
  nvtext_pixel pixel;
};

static inline struct splash_layout
splash_layout(int width, int height)
{
  struct splash_layout s;
  int stacked = width < 560 || width * 10 < height * 11;

  s.width = width;
  s.height = height;
  s.scale = (width >= 1200 && height >= 720) ? 2 : 1;
  s.text_x = width / 9;
  s.mark_y = (stacked ? height / 5 : height / 2) - 30 * s.scale;
  s.status_y = s.mark_y + 59 * s.scale;
  s.art_x = stacked ? s.text_x : width * 43 / 100;
  s.art_w = width - s.art_x - width / 10;
  s.art_y = stacked ? height * 54 / 100 : height * 23 / 100;
  s.art_h = height * (stacked ? 32 : 53) / 100;
  s.status_w = (stacked ? width - width / 10 : s.art_x) -
               s.text_x - 20 * s.scale;
  return s;
}

static inline void
splash_status(const struct splash_layout *s, const struct splash_painter *p,
              const char *label)
{
  const struct nvfont *font = s->scale == 2 ? &nvfont_small2 : &nvfont_small1;
  int line_h = font->ascent + font->descent + 3 * s->scale;
  int x = s->text_x + 12 * s->scale;
  int base = s->status_y + font->ascent;
  struct nvtext_ink ink = { SPLASH_STATUS, SPLASH_GROUND, SPLASH_GROUND, 0, 1 };

  p->fill(s->text_x, s->status_y, s->status_w + 12 * s->scale,
          2 * line_h, SPLASH_GROUND);
  int dot = 4 * s->scale;
  p->fill(s->text_x + 2 * s->scale, base - 7 * s->scale, dot, dot, SCH_ACCENT);
  for (int line = 0; line < 2 && *label; line++) {
    int n = nvtext_fit(font, label, s->status_w);
    if (n == 0)
      break;
    nvtext_draw(font, x, base, label, n, ink, p->pixel, 0);
    label += n;
    while (*label == ' ' || *label == '\n')
      label++;
    base += line_h;
  }
}

// A slanted row of facets reads as one shape. Give each facet two faces and
// bevel its ends, then repaint it only when its illumination changes.
static inline void
splash_draw_facet(const struct splash_layout *s, const struct splash_painter *p,
                  int index, int light)
{
  int lean = s->art_w * 34 / 100;
  int pitch = (s->art_w - lean) / SPLASH_FACETS;
  int gap = pitch / 5 + 1;
  int w = pitch - gap;
  int top = s->art_h * splash_facets[index].top / 100;
  int bottom = s->art_h * splash_facets[index].bottom / 100;
  int bevel = w / 3;
  unsigned face = nvtext_mix(0x1C3947u, 0x66A8C8u, light, 2 * SPLASH_STEPS);
  unsigned edge = nvtext_mix(0x295066u, SCH_ACCENT_TEXT, light, 2 * SPLASH_STEPS);

  if (w < 2)
    return;
  for (int y = top; y < bottom; y++) {
    int shift = (int)(16LL * lean * (s->art_h - y) / s->art_h);
    int x = s->art_x + index * pitch + shift / 16;
    int subpixel = shift % 16;
    int left = bottom - y < bevel ? bevel - (bottom - y) : 0;
    int right = y - top < bevel ? bevel - (y - top) : 0;
    int split = w * 2 / 3;
    int side_w = w - split - right;
    int py = s->art_y + y;
    unsigned front = nvtext_mix(face, SPLASH_GROUND, y, 2 * s->art_h);
    unsigned side = nvtext_mix(edge, face, y, s->art_h);

    p->pixel(0, x + left, py, nvtext_mix(SPLASH_GROUND, front, 16 - subpixel, 16));
    p->fill(x + left + 1, py, split - left - 1, 1, front);
    p->fill(x + split, py, side_w, 1, side);
    if (subpixel)
      p->pixel(0, x + w - right, py,
               nvtext_mix(SPLASH_GROUND, side_w ? side : front, subpixel, 16));
  }
}

static inline int
splash_facet_light(int progress, int index)
{
  int level = progress - index * SPLASH_STEPS;
  if (level < 0)
    return 0;
  if (level > SPLASH_STEPS)
    return SPLASH_STEPS;
  return level;
}

static inline void
splash_progress(const struct splash_layout *s, const struct splash_painter *p,
                int previous, int current)
{
  for (int i = 0; i < SPLASH_FACETS; i++) {
    int light = splash_facet_light(current, i);
    if (previous < 0 || light != splash_facet_light(previous, i))
      splash_draw_facet(s, p, i, light);
  }
}

static inline void
splash_draw(const struct splash_layout *s, const struct splash_painter *p,
            const char *label, int progress)
{
  const struct nvfont *font = s->scale == 2 ? &nvfont_title2 : &nvfont_title1;
  int mark = 44 * s->scale;
  int base = s->mark_y + (mark + font->ascent - font->descent) / 2;
  struct nvtext_ink ink = { SCH_FG, SPLASH_GROUND, SPLASH_GROUND, 0, 1 };

  p->fill(0, 0, s->width, s->height, SPLASH_GROUND);
  mark_draw(s->text_x - 2 * s->scale, s->mark_y, mark, SPLASH_GROUND, p->pixel, 0);
  nvtext_draw(font, s->text_x + mark + 9 * s->scale, base, "SchOS", -1,
              ink, p->pixel, 0);
  splash_status(s, p, label);
  splash_progress(s, p, -1, progress);
}
