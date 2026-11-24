#pragma once

// Glacial Block S, drawn from the coverage mask in include/gfx/logo.h.
//
// docs/branding/schos-mark.svg is the mark as art: a block of ice with the S
// engraved into it, lit from the upper left. Nothing that draws before a
// filesystem exists can carry an SVG renderer, so this rebuilds the same object
// from the flat silhouette (schos-mark-mask.svg) at whatever size it is asked
// for. The mask is the cap with the S cut out of it, and every lighting effect
// here is a question asked of that mask:
//
//   - the cap's outline is the span of ink in each row and column, so a pixel
//     with no ink *inside* that span is the floor of the engraving;
//   - the wall under the cap is the cap's outline swept down by its thickness;
//   - an edge faces the light when the pixel up and to the left of it is not
//     cap, and faces away when the one down and to the right is not;
//   - the floor is in the rim's shadow when there is face up and to the left
//     of it, and a wall of the cut catches the light when there is face down
//     and to the right.
//
// The palette follows the SVG. Used by boot/common/ui.c (the loader splash and
// the boot manager) and cmd/vgpud. Include include/gfx/logo.h first.
//
// No allocation and no framebuffer reads: the caller names the ground colour
// and gets every pixel back through `put`, already blended against it.

// Ice: Icyus's accent through the block, lit from the upper left.
#define MARK_FACE_LIT   0xF0FAFFu   // the face, where the light lands
#define MARK_FACE       0x9AD3EEu   // ice through the block
#define MARK_FACE_DARK  0x3F86ABu   // the far corner
#define MARK_WALL_LIT   0x4A90B5u   // the wall under the cap
#define MARK_WALL_DARK  0x245A78u
#define MARK_FLOOR_TOP  0x0D2A3Au   // the engraving, in shade at the top
#define MARK_FLOOR_BOT  0x1C4A62u
#define MARK_LIP        0xE2F6FFu   // the cut's lit wall
#define MARK_RIM        0x5FA6C9u   // the dark line round the cap

typedef void (*mark_put_fn)(void *ctx, int x, int y, unsigned rgb);

static unsigned
mark_mix(unsigned a, unsigned b, int num, int den)
{
    if (den <= 0) return a;
    if (num < 0) num = 0;
    if (num > den) num = den;
    unsigned r  = (((a >> 16) & 0xFF) * (unsigned)(den - num) + ((b >> 16) & 0xFF) * (unsigned)num) / (unsigned)den;
    unsigned g  = (((a >>  8) & 0xFF) * (unsigned)(den - num) + ((b >>  8) & 0xFF) * (unsigned)num) / (unsigned)den;
    unsigned bl = (((a      ) & 0xFF) * (unsigned)(den - num) + ((b      ) & 0xFF) * (unsigned)num) / (unsigned)den;
    return (r << 16) | (g << 8) | bl;
}

// Ink at destination pixel (dx, dy) of an f x f rendering, 0..255: the mask
// box-filtered down, so thin strokes keep their shape at small sizes.
static int
mark_ink(int f, int dx, int dy)
{
    if (dx < 0 || dy < 0 || dx >= f || dy >= f)
        return 0;
    int sy0 = (dy * LOGO_H) / f, sy1 = ((dy + 1) * LOGO_H) / f;
    int sx0 = (dx * LOGO_W) / f, sx1 = ((dx + 1) * LOGO_W) / f;
    if (sy1 <= sy0) sy1 = sy0 + 1;
    if (sx1 <= sx0) sx1 = sx0 + 1;
    unsigned sum = 0, n = 0;
    for (int sy = sy0; sy < sy1; sy++)
        for (int sx = sx0; sx < sx1; sx++) {
            sum += LOGO_INK(sy * LOGO_W + sx);
            n++;
        }
    return n ? (int)(sum / n) : 0;
}

struct mark_spans {
    int f;
    short rlo[LOGO_H], rhi[LOGO_H];     // ink span of each row
    short clo[LOGO_W], chi[LOGO_W];     // and of each column
};

// Coverage of the cap's *outline*, 0..255: ink where there is ink, solid
// inside the outline where there is none (the engraving), and the mask's own
// soft edge at the ends of a span.
static int
mark_cap(const struct mark_spans *s, int dx, int dy)
{
    if (dx < 0 || dy < 0 || dx >= s->f || dy >= s->f)
        return 0;
    if (dx < s->rlo[dy] || dx > s->rhi[dy] || dy < s->clo[dx] || dy > s->chi[dx])
        return 0;
    if (dx == s->rlo[dy] || dx == s->rhi[dy] || dy == s->clo[dx] || dy == s->chi[dx])
        return mark_ink(s->f, dx, dy);
    return 255;
}

// Draw the mark in a w x w box at (x0, y0) on a ground of colour `ground`.
// The cap is 7/8 of the box; its wall and contact shadow fill the rest.
static void
mark_draw(int x0, int y0, int w, unsigned ground, mark_put_fn put, void *ctx)
{
    if (w > LOGO_W * 8 / 7)
        w = LOGO_W * 8 / 7;             // the cap is never upscaled
    int f = w * 7 / 8;
    if (f < 8)
        return;
    int t  = f / 30 > 1 ? f / 30 : 1;   // the cap's thickness
    int k  = f / 64 > 1 ? f / 64 : 1;   // how far light and shade reach
    int ox = x0 + (w - f) / 2;

    static struct mark_spans s;         // static: the loader's stack is small
    s.f = f;
    for (int i = 0; i < f; i++) {
        s.rlo[i] = s.clo[i] = (short)f;
        s.rhi[i] = s.chi[i] = -1;
    }
    for (int dy = 0; dy < f; dy++)
        for (int dx = 0; dx < f; dx++)
            if (mark_ink(f, dx, dy)) {
                if (dx < s.rlo[dy]) s.rlo[dy] = (short)dx;
                if (dx > s.rhi[dy]) s.rhi[dy] = (short)dx;
                if (dy < s.clo[dx]) s.clo[dx] = (short)dy;
                if (dy > s.chi[dx]) s.chi[dx] = (short)dy;
            }

    for (int dy = 0; dy < f + 2 * t; dy++) {
        for (int dx = 0; dx < f; dx++) {
            unsigned c = ground;
            int touched = 0;

            // The contact shadow: the cap's outline a little further down,
            // fading with distance.
            int sh = 0;
            for (int j = t + 1; j <= 2 * t; j++) {
                int a = mark_cap(&s, dx - 1, dy - j) * (2 * t + 1 - j) / (t + 1);
                if (a > sh) sh = a;
            }
            if (sh) { c = mark_mix(c, 0x000000u, sh * 45 / 100, 255); touched = 1; }

            // The wall: the outline swept down by the thickness.
            int wl = 0;
            for (int j = 1; j <= t; j++) {
                int a = mark_cap(&s, dx, dy - j);
                if (a > wl) wl = a;
            }
            if (wl) {
                unsigned wc = mark_mix(MARK_WALL_LIT, MARK_WALL_DARK, dx, f);
                if (mark_cap(&s, dx, dy + 1) == 0 && mark_cap(&s, dx, dy - t - 1) == 0)
                    wc = mark_mix(wc, 0x000000u, 30, 100);       // its lower edge
                c = mark_mix(c, wc, wl, 255);
                touched = 1;
            }

            int cap = mark_cap(&s, dx, dy);
            if (cap) {
                int ink = mark_ink(f, dx, dy) * 255 / cap;

                // The face and its upper-left reflection.
                int d = dx + dy, dmax = 2 * f;
                unsigned face = d < dmax / 2
                    ? mark_mix(MARK_FACE_LIT, MARK_FACE, d, dmax / 2)
                    : mark_mix(MARK_FACE, MARK_FACE_DARK, d - dmax / 2, dmax / 2);
                if (d < f)
                    face = mark_mix(face, 0xFFFFFFu, 18 * (f - d) / f, 100);
                if (mark_cap(&s, dx - k, dy - k) < 255)
                    face = mark_mix(face, 0xFFFFFFu, 45, 100);   // the specular rim
                else if (mark_cap(&s, dx + k, dy + k) < 255)
                    face = mark_mix(face, MARK_RIM, 28, 100);    // the edge in shade

                // The floor of the engraving.
                unsigned floor = mark_mix(MARK_FLOOR_TOP, MARK_FLOOR_BOT, dy, f);
                if (mark_ink(f, dx - k, dy - 2 * k) || mark_ink(f, dx, dy - 2 * k))
                    floor = mark_mix(floor, 0x0E0838u, 70, 100); // the rim's shadow
                if (mark_ink(f, dx + k, dy + k))
                    floor = mark_mix(floor, MARK_LIP, 50, 100);  // the lit wall

                c = mark_mix(c, mark_mix(floor, face, ink, 255), cap, 255);
                touched = 1;
            }

            if (touched)
                put(ctx, ox + dx, y0 + dy, c);
        }
    }
}
