// SPDX-License-Identifier: GPL-2.0-or-later
//
// IcyusKit -- see IcyusKit.h. Icyus's CSS (docs/Website/icyus/icyus) drawn
// with pixels: every recipe below names the rule it follows -- the button's
// bevel, sheen and outline, the well's inset and ledge, the elevation scale,
// the motion curves -- so the two can be read side by side. The boot manager
// (boot/common/ui.c) draws the same material with its own copy, because the
// loader runs before anything can be loaded.

#include "IcyusKit.h"

#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/extensions/XShm.h>
#include <X11/keysym.h>
#include <errno.h>
#include <poll.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include <ctype.h>

#include "gfx/uifont.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_NO_STDIO_WARNINGS
#include "stb_image.h"

// --- the theme ----------------------------------------------------------------------
//
// Icyus derives every colour from one brand colour in OKLCH (icyus/themes/
// dark.css): a lightness and a chroma cap for each role, at the brand's hue,
// mixed with 2% of the brand itself. These are those formulas.

static double
srgb_lin(int c)
{
    double v = c / 255.0;
    return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}

static int
lin_srgb(double v)
{
    if (v < 0) v = 0;
    if (v > 1) v = 1;
    v = v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1 / 2.4) - 0.055;
    int r = (int)(v * 255 + 0.5);
    return r < 0 ? 0 : r > 255 ? 255 : r;
}

static void
rgb_lab(ik_rgb c, double *L, double *a, double *b)
{
    double r = srgb_lin((c >> 16) & 255), g = srgb_lin((c >> 8) & 255), bl = srgb_lin(c & 255);
    double l = cbrt(0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * bl);
    double m = cbrt(0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * bl);
    double s = cbrt(0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * bl);
    *L = 0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s;
    *a = 1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s;
    *b = 0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s;
}

static ik_rgb
lab_rgb(double L, double a, double b)
{
    double l = L + 0.3963377774 * a + 0.2158037573 * b;
    double m = L - 0.1055613458 * a - 0.0638541728 * b;
    double s = L - 0.0894841775 * a - 1.2914855480 * b;
    l = l * l * l; m = m * m * m; s = s * s * s;
    int r = lin_srgb(4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s);
    int g = lin_srgb(-1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s);
    int bl = lin_srgb(-0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s);
    return (ik_rgb)(r << 16 | g << 8 | bl);
}

static ik_rgb
lch(double L, double C, double H)
{
    return lab_rgb(L, C * cos(H * M_PI / 180), C * sin(H * M_PI / 180));
}

// color-mix(in oklab, x, brand t)
static ik_rgb
mix_lab(ik_rgb x, ik_rgb y, double t)
{
    double L1, a1, b1, L2, a2, b2;
    rgb_lab(x, &L1, &a1, &b1);
    rgb_lab(y, &L2, &a2, &b2);
    return lab_rgb(L1 + (L2 - L1) * t, a1 + (a2 - a1) * t, b1 + (b2 - b1) * t);
}

// The contrast rule Icyus applies to a fill: out of the mid-tones until its
// label clears 4.5:1 -- below the pivot, no lighter than 0.53; above it, no
// darker than 0.78.
static double
contrast_l(double l)
{
    return l < 0.7 ? (l < 0.53 ? l : 0.53) : (l > 0.78 ? l : 0.78);
}

static ik_rgb
status_colour(ik_rgb base, ik_rgb brand)
{
    double L, a, b;
    rgb_lab(mix_lab(base, brand, 0.08), &L, &a, &b);
    double C = hypot(a, b), H = atan2(b, a) * 180 / M_PI;
    if (C < 0.02) C = 0.02;
    if (C > 0.25) C = 0.25;
    return lch(contrast_l(L), C, H);
}

void
ik_theme_derive(ik_theme *t, ik_rgb brand, int glacial)
{
    double BL, Ba, Bb;
    rgb_lab(brand, &BL, &Ba, &Bb);
    double BC = hypot(Ba, Bb), BH = atan2(Bb, Ba) * 180 / M_PI;
#define N(L, cmax) mix_lab(lch((L), BC < (cmax) ? BC : (cmax), BH), brand, 0.02)
#define T(L, cmax) lch((L), BC < (cmax) ? BC : (cmax), BH)
    memset(t, 0, sizeof *t);
    t->brand = brand;
    t->canvas   = N(0.206, 0.030);
    t->surface  = N(0.235, 0.034);
    t->body     = N(0.268, 0.036);
    t->elevated = N(0.319, 0.042);
    t->hover    = N(0.341, 0.045);
    t->active   = N(0.375, 0.046);
    t->inset    = N(0.210, 0.030);
    t->text          = T(0.970, 0.010);
    t->text2         = T(0.869, 0.028);
    t->text3         = T(0.720, 0.036);
    t->text_disabled = T(0.540, 0.032);
    ik_rgb edge = T(0.865, 0.059);
    t->border        = ik_mix(t->body, edge, 17, 100);
    t->border_subtle = ik_mix(t->body, edge, 9, 100);
    t->border_strong = ik_mix(t->body, edge, 38, 100);
    t->outline   = T(0.150, 0.020);
    t->highlight = ik_mix(t->body, 0xFFFFFFu, 15, 100);
    t->lowlight  = ik_mix(t->body, 0x000000u, 50, 100);

    double aL = contrast_l(BL), aC = BC < 0.02 ? 0.02 : BC > 0.25 ? 0.25 : BC;
    t->accent        = lch(aL, aC, BH);
    t->accent_hover  = lch(aL + 0.05, aC, BH);
    t->accent_active = lch(aL + 0.09, aC, BH);
    double tl = aL + 0.2;
    t->accent_text   = lch(tl < 0.74 ? 0.74 : tl > 0.9 ? 0.9 : tl, aC * 0.9, BH);
    double k = (0.68 - aL) * 100;
    k = k < 0 ? 0 : k > 1 ? 1 : k;
    t->on_accent     = lch(0.14 + k * 0.84, aC * 0.2, BH);
    t->accent_subtle = ik_mix(t->body, t->accent, 20, 100);

    t->success = status_colour(0x189A60u, brand);
    t->warning = status_colour(0xEDA520u, brand);
    t->danger  = status_colour(0xE2334Au, brand);

    t->bar_top  = ik_mix(t->body, t->elevated, 45, 100);
    t->well_top = ik_mix(t->inset, 0x000000u, 30, 100);

    // icyus/tokens/radius.css: the panel's radius, and the controls' a step
    // or two below it.
    int panel = glacial ? 10 : 3;
    t->radius_lg = panel;
    t->radius_md = panel - 2 > 2 ? panel - 2 : 2;
    t->radius_sm = panel - 3 > 1 ? panel - 3 : 1;
#undef N
#undef T
}

static ik_theme current;
static int have_theme;

static int
parse_hex(const char *v, ik_rgb *out)
{
    while (*v == ' ' || *v == '#') v++;
    unsigned x = 0;
    int n = 0;
    for (; isxdigit((unsigned char)*v) && n < 6; v++, n++)
        x = x * 16 + (unsigned)(isdigit((unsigned char)*v) ? *v - '0' : (tolower((unsigned char)*v) - 'a' + 10));
    if (n != 6)
        return -1;
    *out = x;
    return 0;
}

// One theme.conf: what it sets, over what is there already.
static void
read_conf(const char *path, ik_rgb *brand, int *glacial, int *reduced)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *k = line;
        while (*k == ' ' || *k == '\t') k++;
        if (*k == '#' || *k == ';' || *k == '[' || *k == '\n')
            continue;
        char *eq = strchr(k, '=');
        if (!eq)
            continue;
        *eq = 0;
        char *v = eq + 1, *e = k + strlen(k);
        while (e > k && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
        while (*v == ' ' || *v == '\t') v++;
        e = v + strlen(v);
        while (e > v && (e[-1] == '\n' || e[-1] == ' ' || e[-1] == '\r')) *--e = 0;
        if (!strcmp(k, "brand") || !strcmp(k, "accent"))
            parse_hex(v, brand);
        else if (!strcmp(k, "geometry"))
            *glacial = !strcmp(v, "glacial");
        else if (!strcmp(k, "motion"))
            *reduced = !strcmp(v, "reduced");
    }
    fclose(f);
}

void
ik_theme_reload(void)
{
    ik_rgb brand = 0x80C0DFu;          // Icyus's own
    int glacial = 0, reduced = 0;
    // XDG: the system's directories, least important first, then the user's.
    const char *dirs = getenv("XDG_CONFIG_DIRS");
    char buf[1024], path[1200];
    snprintf(buf, sizeof buf, "%s", dirs && *dirs ? dirs : "/etc/xdg/schos:/etc/xdg");
    char *list[16];
    int n = 0;
    for (char *p = strtok(buf, ":"); p && n < 16; p = strtok(0, ":"))
        list[n++] = p;
    while (n-- > 0) {
        snprintf(path, sizeof path, "%s/icyus/theme.conf", list[n]);
        read_conf(path, &brand, &glacial, &reduced);
    }
    const char *home = getenv("XDG_CONFIG_HOME");
    if (home && *home)
        snprintf(path, sizeof path, "%s/icyus/theme.conf", home);
    else
        snprintf(path, sizeof path, "%s/.config/icyus/theme.conf", getenv("HOME") ? getenv("HOME") : "/");
    read_conf(path, &brand, &glacial, &reduced);
    const char *env = getenv("IK_BRAND");
    if (env)
        parse_hex(env, &brand);
    ik_theme_derive(&current, brand, glacial);
    current.reduced_motion = reduced || getenv("IK_REDUCED_MOTION") != 0;
    have_theme = 1;
}

const ik_theme *
ik_current_theme(void)
{
    if (!have_theme)
        ik_theme_reload();
    return &current;
}

// --- the canvas -------------------------------------------------------------------

void
ik_unclip(ik_canvas *c)
{
    c->clip_x0 = 0;
    c->clip_y0 = 0;
    c->clip_x1 = c->w;
    c->clip_y1 = c->h;
}

void
ik_clip(ik_canvas *c, int x, int y, int w, int h)
{
    c->clip_x0 = x < 0 ? 0 : x;
    c->clip_y0 = y < 0 ? 0 : y;
    c->clip_x1 = x + w > c->w ? c->w : x + w;
    c->clip_y1 = y + h > c->h ? c->h : y + h;
}

ik_rgb
ik_mix(ik_rgb a, ik_rgb b, int num, int den)
{
    if (den <= 0 || num <= 0) return a;
    if (num >= den) return b;
    ik_rgb r = (((a >> 16) & 255) * (den - num) + ((b >> 16) & 255) * num) / den;
    ik_rgb g = (((a >> 8) & 255) * (den - num) + ((b >> 8) & 255) * num) / den;
    ik_rgb l = ((a & 255) * (den - num) + (b & 255) * num) / den;
    return (r << 16) | (g << 8) | l;
}

static inline int
inside(ik_canvas *c, int x, int y)
{
    return x >= c->clip_x0 && y >= c->clip_y0 && x < c->clip_x1 && y < c->clip_y1;
}

void
ik_blend(ik_canvas *c, int x, int y, ik_rgb col, int a)
{
    if (a <= 0 || !inside(c, x, y))
        return;
    uint32_t *p = &c->px[y * c->w + x];
    *p = a >= 255 ? col : ik_mix(*p, col, a, 255);
}

void
ik_fill(ik_canvas *c, int x, int y, int w, int h, ik_rgb col)
{
    int x0 = x < c->clip_x0 ? c->clip_x0 : x, x1 = x + w > c->clip_x1 ? c->clip_x1 : x + w;
    int y0 = y < c->clip_y0 ? c->clip_y0 : y, y1 = y + h > c->clip_y1 ? c->clip_y1 : y + h;
    for (int j = y0; j < y1; j++)
        for (int i = x0; i < x1; i++)
            c->px[j * c->w + i] = col;
}

void
ik_gradient(ik_canvas *c, int x, int y, int w, int h, ik_rgb top, ik_rgb bottom)
{
    for (int j = 0; j < h; j++)
        ik_fill(c, x, y + j, w, 1, ik_mix(top, bottom, j, h > 1 ? h - 1 : 1));
}

void
ik_rrect(ik_canvas *c, int x, int y, int w, int h, int r, ik_rgb top, ik_rgb bot, int alpha)
{
    if (w <= 0 || h <= 0)
        return;
    if (r * 2 > h) r = h / 2;
    if (r * 2 > w) r = w / 2;
    for (int j = 0; j < h; j++) {
        if (y + j < c->clip_y0 || y + j >= c->clip_y1)
            continue;
        ik_rgb col = ik_mix(top, bot, j, h > 1 ? h - 1 : 1);
        for (int i = 0; i < w; i++) {
            int cov = 16;
            int cx = i < r ? r : i >= w - r ? w - r - 1 : -1;
            int cy = j < r ? r : j >= h - r ? h - r - 1 : -1;
            if (cx >= 0 && cy >= 0) {
                cov = 0;
                for (int s = 0; s < 4; s++)
                    for (int t = 0; t < 4; t++) {
                        float dx = i + (s + 0.5f) / 4 - (cx + 0.5f);
                        float dy = j + (t + 0.5f) / 4 - (cy + 0.5f);
                        if (dx * dx + dy * dy <= (float)r * r)
                            cov++;
                    }
            }
            if (cov)
                ik_blend(c, x + i, y + j, col, cov * alpha / 16);
        }
    }
}

// --- materials ---------------------------------------------------------------------

#define WHITE 0xFFFFFFu
#define BLACK 0x000000u

// icyus/tokens/elevation.css, --nv-elevation-1..5: an ambient line, a
// penumbra and a long soft umbra, each offset down. Drawn as stacked rings of
// shadow, faintest outermost, blended over whatever is already there.
void
ik_elevation(ik_canvas *c, int x, int y, int w, int h, int r, int level)
{
    static const struct { int dy, blur, alpha; } e[6] = {
        {0, 0, 0}, {2, 6, 70}, {3, 10, 85}, {6, 16, 95}, {10, 24, 105}, {16, 34, 115},
    };
    if (level < 1)
        return;
    if (level > 5)
        level = 5;
    int blur = e[level].blur, dy = e[level].dy;
    for (int i = blur; i > 0; i--) {
        int t = blur - i + 1;
        int a = e[level].alpha * t * t / (blur * blur) / 6;
        if (a > 0)
            ik_rrect(c, x - i / 2, y + dy - i / 2, w + i, h + i, r + i / 2, BLACK, BLACK, a);
    }
    ik_rrect(c, x, y + 1, w, h, r, BLACK, BLACK, 90);          // the ambient line
}

void
ik_focus_ring(ik_canvas *c, int x, int y, int w, int h, int r)
{
    // --nv-focus-ring: a 1 px contrast ring, then 3 px of accent.
    for (int k = 4; k >= 2; k--)
        ik_rrect(c, x - k, y - k, w + 2 * k, h + 2 * k, r + k, IK_ACCENT, IK_ACCENT, 200);
    ik_rrect(c, x - 1, y - 1, w + 2, h + 2, r + 1, IK_CANVAS, IK_CANVAS, 255);
}

// What a key looks like in each state: its face (a vertical sheen), its
// border, the bevel's two lines, where it sits and how far it is lifted.
struct keylook {
    ik_rgb top, bot, border, hi, lo, ink;
    int dy;                 // pixels down: -1 lifted, +1 pressed
    int squash;             // thousandths of its height taken off by a press
    int elev;               // elevation, in steps of 100 per level
    int glow;               // the accent's light below it, 0..255
};

static struct keylook
look_of(enum ik_key_state s)
{
    struct keylook k;
    switch (s) {
    case IK_SELECTED:
        // .nv-button--primary: the accent, --nv-sheen-filled, a coloured glow.
        k.top = ik_mix(IK_ACCENT, WHITE, 26, 100);
        k.bot = ik_mix(IK_ACCENT, BLACK, 16, 100);
        k.border = ik_mix(IK_ACCENT, BLACK, 42, 100);
        k.hi = ik_mix(k.top, WHITE, 40, 100);
        k.lo = ik_mix(k.bot, BLACK, 30, 100);
        k.ink = IK_ON_ACCENT;
        k.dy = 0; k.squash = 0; k.elev = 200; k.glow = 150;
        break;
    case IK_HOVERED:
        // :hover -- surface-hover, elevation 3, lifted a pixel.
        k.top = ik_mix(IK_HOVER, 0xD7EEF8u, 9, 100);
        k.bot = ik_mix(IK_HOVER, BLACK, 16, 100);
        k.border = IK_BORDER_STRONG;
        k.hi = ik_mix(k.top, WHITE, 16, 100);
        k.lo = ik_mix(k.bot, BLACK, 50, 100);
        k.ink = IK_TEXT;
        k.dy = -1; k.squash = 0; k.elev = 300; k.glow = 0;
        break;
    case IK_PRESSED:
        // :active -- surface-active, no sheen, an inset, pressed and squashed.
        k.top = ik_mix(IK_ACTIVE, BLACK, 22, 100);
        k.bot = IK_ACTIVE;
        k.border = IK_BORDER;
        k.hi = k.top;
        k.lo = IK_ACTIVE;
        k.ink = IK_TEXT;
        k.dy = 1; k.squash = 35; k.elev = 0; k.glow = 0;
        break;
    case IK_DISABLED:
        k.top = k.bot = IK_INSET;
        k.border = IK_BORDER_SUBTLE;
        k.hi = k.lo = IK_INSET;
        k.ink = IK_TEXT_DISABLED;
        k.dy = 0; k.squash = 0; k.elev = 0; k.glow = 0;
        break;
    default:
        // .nv-button: surface-elevated, --nv-sheen-raised, the bevel, an
        // outline, elevation 2.
        k.top = ik_mix(IK_ELEVATED, 0xD7EEF8u, 8, 100);
        k.bot = ik_mix(IK_ELEVATED, BLACK, 18, 100);
        k.border = IK_BORDER;
        k.hi = ik_mix(k.top, WHITE, 15, 100);
        k.lo = ik_mix(k.bot, BLACK, 50, 100);
        k.ink = IK_TEXT;
        k.dy = 0; k.squash = 0; k.elev = 200; k.glow = 0;
        break;
    }
    return k;
}

static struct keylook
look_between(enum ik_key_state from, enum ik_key_state to, int t)
{
    struct keylook a = look_of(from), b = look_of(to), k;
    if (t <= 0) return a;
    if (t >= 1000) return b;
    k.top = ik_mix(a.top, b.top, t, 1000);
    k.bot = ik_mix(a.bot, b.bot, t, 1000);
    k.border = ik_mix(a.border, b.border, t, 1000);
    k.hi = ik_mix(a.hi, b.hi, t, 1000);
    k.lo = ik_mix(a.lo, b.lo, t, 1000);
    k.ink = ik_mix(a.ink, b.ink, t, 1000);
    k.dy = (a.dy * (1000 - t) + b.dy * t + (b.dy > a.dy ? 500 : -500)) / 1000;
    k.squash = (a.squash * (1000 - t) + b.squash * t) / 1000;
    k.elev = (a.elev * (1000 - t) + b.elev * t) / 1000;
    k.glow = (a.glow * (1000 - t) + b.glow * t) / 1000;
    return k;
}

static void
draw_key(ik_canvas *c, int x, int y, int w, int h, const struct keylook *k)
{
    int r = IK_RADIUS_MD;
    int sq = h * k->squash / 1000;
    y += k->dy + sq / 2;
    h -= sq;
    if (k->elev > 0)
        ik_elevation(c, x, y, w, h, r, (k->elev + 50) / 100);
    if (k->glow > 0)
        // 0 6px 16px -8px of the accent: the light a lit key throws on the
        // surface round its lower half, fading out within a few pixels.
        for (int i = 6; i > 0; i--)
            ik_rrect(c, x - i, y + h / 3 - i + 2, w + 2 * i, h * 2 / 3 + 2 * i, r + i,
                     IK_ACCENT, IK_ACCENT, k->glow * (7 - i) * (7 - i) / 400);
    ik_rrect(c, x - 1, y - 1, w + 2, h + 2, r + 1, IK_OUTLINE, IK_OUTLINE, 150);   // contact line
    ik_rrect(c, x, y, w, h, r, k->border, k->border, 255);
    ik_rrect(c, x + 1, y + 1, w - 2, h - 2, r > 1 ? r - 1 : r, k->top, k->bot, 255);
    ik_fill(c, x + 1, y + 1, w - 2, 1, k->hi);                 // the bevel: light in...
    ik_fill(c, x + 1, y + h - 2, w - 2, 1, k->lo);             // ...and shade out
}

void
ik_key_between(ik_canvas *c, int x, int y, int w, int h,
               enum ik_key_state from, enum ik_key_state to, int t)
{
    struct keylook k = look_between(from, to, t);
    draw_key(c, x, y, w, h, &k);
}

void
ik_key(ik_canvas *c, int x, int y, int w, int h, enum ik_key_state s)
{
    ik_key_between(c, x, y, w, h, s, s, 1000);
}

void
ik_label_key_between(ik_canvas *c, int x, int y, int w, int h, const char *label,
                     enum ik_key_state from, enum ik_key_state to, int t)
{
    struct keylook k = look_between(from, to, t);
    draw_key(c, x, y, w, h, &k);
    const ik_font *f = (from == IK_SELECTED || to == IK_SELECTED) ? IK_FONT_BOLD : IK_FONT_LABEL;
    int baseline = y + k.dy + (h - ik_font_height(f)) / 2 + ik_font_ascent(f);
    ik_text(c, f, x + (w - ik_text_w(f, label)) / 2, baseline, label, k.ink);
}

void
ik_label_key(ik_canvas *c, int x, int y, int w, int h, const char *label, enum ik_key_state s)
{
    ik_label_key_between(c, x, y, w, h, label, s, s, 1000);
}

// .nv-input: surface-inset, a border, an inset shadow along the top, and the
// ledge -- a line of light on its lower lip, the edge that faces the viewer.
void
ik_well(ik_canvas *c, int x, int y, int w, int h)
{
    int r = IK_RADIUS_MD;
    ik_fill(c, x + 1, y + h, w - 2, 1, ik_mix(IK_HIGHLIGHT, IK_BODY, 40, 100));   // the ledge
    ik_rrect(c, x, y, w, h, r, IK_BORDER, IK_BORDER, 255);
    ik_rrect(c, x + 1, y + 1, w - 2, h - 2, r > 1 ? r - 1 : r, IK_WELL_TOP, IK_INSET, 255);
    ik_fill(c, x + 1, y + 1, w - 2, 1, ik_mix(IK_INSET, BLACK, 55, 100));         // inset-sm
    ik_fill(c, x + 1, y + 2, w - 2, 1, ik_mix(IK_INSET, BLACK, 25, 100));
}

void
ik_card(ik_canvas *c, int x, int y, int w, int h, int lit)
{
    int r = IK_RADIUS_LG;
    ik_elevation(c, x, y, w, h, r, 1);
    ik_rrect(c, x - 1, y - 1, w + 2, h + 2, r + 1, IK_OUTLINE, IK_OUTLINE, 120);
    ik_rrect(c, x, y, w, h, r, IK_BORDER_SUBTLE, IK_BORDER_SUBTLE, 255);
    ik_rrect(c, x + 1, y + 1, w - 2, h - 2, r - 1, ik_mix(IK_BODY, 0xD7EEF8u, 4, 100), IK_BODY, 255);
    ik_fill(c, x + 2, y + 1, w - 4, 1, lit ? IK_ACCENT : ik_mix(IK_BODY, WHITE, 14, 100));
    if (lit)
        for (int g = 1; g <= 6; g++)
            ik_fill(c, x + 2, y + 1 + g, w - 4, 1, ik_mix(IK_BODY, IK_ACCENT, 18 / g, 100));
}

void
ik_meter(ik_canvas *c, int x, int y, int w, int h, double fraction)
{
    ik_well(c, x, y, w, h);
    if (fraction <= 0 || w < 5 || h < 5)
        return;
    if (fraction > 1)
        fraction = 1;
    int fill = (int)((w - 4) * fraction + 0.5);
    if (fill < 2)
        return;
    ik_rrect(c, x + 2, y + 2, fill, h - 4, IK_RADIUS_SM,
             ik_mix(IK_ACCENT, WHITE, 26, 100), ik_mix(IK_ACCENT, BLACK, 12, 100), 255);
    ik_fill(c, x + 3, y + 2, fill - 2, 1, ik_mix(IK_ACCENT, WHITE, 55, 100));
    // The lit head.
    for (int g = 1; g <= 3; g++)
        ik_fill(c, x + 2 + fill - g, y + 2, 1, h - 4, ik_mix(IK_ACCENT_ACTIVE, WHITE, 12 * (4 - g), 100));
}

// Frost Ice, the toolbar material: a cool tint lit at its top edge, a hairline
// border below.
void
ik_toolbar(ik_canvas *c, int x, int y, int w, int h)
{
    ik_gradient(c, x, y, w, h, IK_BAR_TOP, IK_BODY);
    ik_fill(c, x, y, w, 1, ik_mix(IK_BAR_TOP, WHITE, 12, 100));
    ik_fill(c, x, y + h - 1, w, 1, IK_BORDER_SUBTLE);
}

void
ik_statusbar(ik_canvas *c, int x, int y, int w, int h)
{
    ik_fill(c, x, y, w, 1, IK_BORDER_SUBTLE);
    ik_fill(c, x, y + 1, w, h - 1, IK_SURFACE);
}

void
ik_separator(ik_canvas *c, int x, int y, int len, int vertical)
{
    if (vertical)
        ik_fill(c, x, y, 1, len, IK_BORDER_SUBTLE);
    else
        ik_fill(c, x, y, len, 1, IK_BORDER_SUBTLE);
}

// A list's selection: accent-subtle with an accent hairline while the view has
// the keyboard, the quiet hover surface when it does not.
void
ik_selection(ik_canvas *c, int x, int y, int w, int h, int r, int active)
{
    if (r > IK_RADIUS_MD)
        r = IK_RADIUS_MD;
    if (active) {
        ik_rrect(c, x, y, w, h, r, ik_mix(IK_ACCENT, BLACK, 30, 100), ik_mix(IK_ACCENT, BLACK, 30, 100), 120);
        ik_rrect(c, x + 1, y + 1, w - 2, h - 2, r, IK_ACCENT, IK_ACCENT, 62);
        ik_fill(c, x + 1, y + 1, w - 2, 1, ik_mix(IK_ACCENT, WHITE, 20, 100));
    } else {
        ik_rrect(c, x, y, w, h, r, IK_HOVER, IK_HOVER, 255);
    }
}

int
ik_scrollbar_thumb(int len, int total, int visible, int offset, int *start)
{
    *start = 0;
    if (total <= visible || visible <= 0 || len <= 0)
        return 0;
    int t = (int)((int64_t)len * visible / total);
    if (t < 24) t = 24;
    if (t > len) t = len;
    int span = total - visible;
    if (offset < 0) offset = 0;
    if (offset > span) offset = span;
    *start = (int)((int64_t)(len - t) * offset / span);
    return t;
}

// .nv-scroller: a thin thumb, the tertiary text colour at most of its strength.
void
ik_scrollbar(ik_canvas *c, int x, int y, int len, int vertical, int total, int visible, int offset)
{
    int at;
    int t = ik_scrollbar_thumb(len, total, visible, offset, &at);
    if (!t)
        return;
    if (vertical)
        ik_rrect(c, x + 1, y + at + 2, 5, t - 4, 2, IK_TEXT_3, IK_TEXT_3, 150);
    else
        ik_rrect(c, x + at + 2, y + 1, t - 4, 5, 2, IK_TEXT_3, IK_TEXT_3, 150);
}

void
ik_checkbox(ik_canvas *c, int x, int y, int on, int enabled)
{
    if (on) {
        ik_rrect(c, x - 1, y - 1, 18, 18, 3, IK_OUTLINE, IK_OUTLINE, 150);
        ik_rrect(c, x, y, 16, 16, IK_RADIUS_MD,
                 enabled ? ik_mix(IK_ACCENT, WHITE, 26, 100) : IK_INSET,
                 enabled ? ik_mix(IK_ACCENT, BLACK, 16, 100) : IK_INSET, 255);
        ik_rgb ink = enabled ? IK_ON_ACCENT : IK_TEXT_DISABLED;
        static const signed char pts[][2] = {
            {4,8},{5,9},{6,10},{7,11},{8,10},{9,9},{10,8},{11,7},{12,6},
        };
        for (size_t k = 0; k < sizeof pts / sizeof pts[0]; k++) {
            ik_fill(c, x + pts[k][0], y + pts[k][1] - 1, 1, 2, ink);
            ik_blend(c, x + pts[k][0], y + pts[k][1] + 1, ink, 90);
        }
    } else {
        ik_rrect(c, x, y, 16, 16, IK_RADIUS_MD, IK_BORDER, IK_BORDER, enabled ? 255 : 140);
        ik_rrect(c, x + 1, y + 1, 14, 14, 1, IK_WELL_TOP, IK_INSET, 255);
        ik_fill(c, x + 1, y + 1, 14, 1, ik_mix(IK_INSET, BLACK, 50, 100));
    }
}

void
ik_chevron(ik_canvas *c, int x, int y, ik_rgb col)
{
    for (int k = 0; k < 4; k++) {
        ik_fill(c, x + 2 + k, y + k, 2, 1, col);
        ik_fill(c, x + 2 + k, y + 7 - k, 2, 1, col);
    }
}

// .nv-segmented: an inset track and the chosen segment raised out of it.
void
ik_segments(ik_canvas *c, int x, int y, int h, const char *const *labels, int n, int on, int *xs)
{
    int total = 0, wd[16];
    if (n > 16) n = 16;
    for (int k = 0; k < n; k++) {
        wd[k] = ik_text_w(IK_FONT_LABEL, labels[k]) + 24;
        total += wd[k];
    }
    ik_well(c, x, y, total + 4, h);
    int sx = x + 2;
    for (int k = 0; k < n; k++) {
        if (xs) xs[k] = sx;
        if (k == on)
            ik_key(c, sx, y + 2, wd[k], h - 4, IK_RAISED);
        int tw = ik_text_w(IK_FONT_LABEL, labels[k]);
        ik_text(c, IK_FONT_LABEL, sx + (wd[k] - tw) / 2, y + h / 2 + 5, labels[k],
                k == on ? IK_TEXT : IK_TEXT_3);
        sx += wd[k];
    }
    if (xs) xs[n] = sx;
}

void
ik_segments_moving(ik_canvas *c, int x, int y, int h, const char *const *labels,
                   int n, int on, ik_anim *marker, int *xs)
{
    int wd[16], sx[17];
    if (n > 16) n = 16;
    int total = 0;
    for (int k = 0; k < n; k++) {
        wd[k] = ik_text_w(IK_FONT_LABEL, labels[k]) + 24;
        total += wd[k];
    }
    ik_well(c, x, y, total + 4, h);
    sx[0] = x + 2;
    for (int k = 0; k < n; k++)
        sx[k + 1] = sx[k] + wd[k];
    if (xs)
        for (int k = 0; k <= n; k++)
            xs[k] = sx[k];
    // The first time, the marker is simply there; after that it travels.
    if (marker->start_ms == 0 && marker->duration_ms == 0) {
        ik_anim_set(marker, on);
        marker->start_ms = 1;
    } else if (marker->to != on) {
        ik_anim_to(marker, on, IK_DURATION_TRAVEL, IK_EASE_EMPHASIZED);
    }
    double at = ik_anim_value(marker);
    if (at < 0) at = 0;
    if (at > n - 1) at = n - 1;
    int k0 = (int)at, k1 = k0 + 1 < n ? k0 + 1 : k0;
    double f = at - k0;
    int mx = (int)(sx[k0] + (sx[k1] - sx[k0]) * f + 0.5);
    int mw = (int)(wd[k0] + (wd[k1] - wd[k0]) * f + 0.5);
    ik_key(c, mx, y + 2, mw, h - 4, IK_RAISED);
    for (int k = 0; k < n; k++) {
        int tw = ik_text_w(IK_FONT_LABEL, labels[k]);
        // The label the marker is over is the text colour; the others recede.
        double d = at - k;
        if (d < 0) d = -d;
        int near = d >= 1 ? 0 : (int)((1 - d) * 100);
        ik_text(c, IK_FONT_LABEL, sx[k] + (wd[k] - tw) / 2, y + h / 2 + 5, labels[k],
                ik_mix(IK_TEXT_3, IK_TEXT, near, 100));
    }
}

void
ik_control_hover(ik_control *k, int over)
{
    if (over == k->over)
        return;
    k->over = over;
    ik_anim_to(&k->lift, over ? 1 : 0, IK_DURATION_FAST, IK_EASE_STANDARD);
}

void
ik_control_press(ik_control *k, int down)
{
    if (down == k->down)
        return;
    k->down = down;
    // Down at once, as a press is felt; up on the standard curve.
    ik_anim_to(&k->sink, down ? 1 : 0, down ? IK_DURATION_FAST / 2 : IK_DURATION_QUICK,
               IK_EASE_STANDARD);
}

void
ik_control_key(ik_canvas *c, ik_control *k, int x, int y, int w, int h,
               const char *label, int disabled, int selected)
{
    if (disabled) {
        ik_label_key(c, x, y, w, h, label, IK_DISABLED);
        return;
    }
    int sink = (int)(ik_anim_value(&k->sink) * 1000);
    int lift = (int)(ik_anim_value(&k->lift) * 1000);
    enum ik_key_state base = selected ? IK_SELECTED : IK_RAISED;
    if (sink > 0)
        ik_label_key_between(c, x, y, w, h, label, selected ? IK_SELECTED : IK_HOVERED, IK_PRESSED, sink);
    else if (!selected)
        ik_label_key_between(c, x, y, w, h, label, base, IK_HOVERED, lift);
    else
        ik_label_key(c, x, y, w, h, label, base);
}

// --- motion -------------------------------------------------------------------------

static int reduced = -1;
static int frame_wanted;

void
ik_reduced_motion(int on)
{
    reduced = on;
}

static int
motion_reduced(void)
{
    if (reduced < 0)
        return IK_T->reduced_motion;
    return reduced;
}

// A CSS cubic-bezier(x1, y1, x2, y2) at progress x: solve for the curve's
// parameter by Newton's method, falling back to bisection, then read y.
static double
bezier(double x1, double y1, double x2, double y2, double x)
{
    double t = x;
    for (int i = 0; i < 8; i++) {
        double cx = 3 * x1 * t * (1 - t) * (1 - t) + 3 * x2 * t * t * (1 - t) + t * t * t - x;
        double dx = 3 * x1 * (1 - t) * (1 - t) + 6 * (x2 - x1) * t * (1 - t) + 3 * (1 - x2) * t * t;
        if (cx < 1e-6 && cx > -1e-6)
            break;
        if (dx < 1e-6 && dx > -1e-6) {
            double lo = 0, hi = 1;
            t = x;
            for (int j = 0; j < 30; j++) {
                double v = 3 * x1 * t * (1 - t) * (1 - t) + 3 * x2 * t * t * (1 - t) + t * t * t;
                if (v < x) lo = t; else hi = t;
                t = (lo + hi) / 2;
            }
            break;
        }
        t -= cx / dx;
        if (t < 0) t = 0;
        if (t > 1) t = 1;
    }
    return 3 * y1 * t * (1 - t) * (1 - t) + 3 * y2 * t * t * (1 - t) + t * t * t;
}

double
ik_ease(enum ik_ease e, double t)
{
    if (t <= 0) return 0;
    if (t >= 1) return 1;
    switch (e) {
    case IK_EASE_STANDARD:   return bezier(0.22, 0.65, 0.30, 1, t);
    case IK_EASE_ENTRANCE:   return bezier(0.16, 0.82, 0.24, 1, t);
    case IK_EASE_EXIT:       return bezier(0.55, 0, 0.82, 0.35, t);
    case IK_EASE_SPRING:     return bezier(0.22, 1.12, 0.36, 1, t);
    case IK_EASE_EMPHASIZED: return bezier(0.24, 0.76, 0.26, 1, t);
    default:                 return t;
    }
}

int64_t ik_now_ms(void);

static double
anim_at(const ik_anim *a, int64_t now)
{
    if (a->duration_ms <= 0 || now >= a->start_ms + a->duration_ms)
        return a->to;
    double t = (double)(now - a->start_ms) / a->duration_ms;
    return a->from + (a->to - a->from) * ik_ease(a->ease, t);
}

void
ik_anim_set(ik_anim *a, double value)
{
    a->from = a->to = value;
    a->duration_ms = 0;
    a->start_ms = 0;
}

void
ik_anim_to(ik_anim *a, double to, int duration_ms, enum ik_ease ease)
{
    int64_t now = ik_now_ms();
    if (to == a->to && ik_anim_running(a))
        return;
    a->from = anim_at(a, now);
    a->to = to;
    a->start_ms = now;
    a->duration_ms = motion_reduced() ? 0 : duration_ms;
    a->ease = ease;
    frame_wanted = 1;
}

int
ik_anim_running(const ik_anim *a)
{
    return a->duration_ms > 0 && ik_now_ms() < a->start_ms + a->duration_ms;
}

double
ik_anim_value(ik_anim *a)
{
    int64_t now = ik_now_ms();
    if (a->duration_ms > 0 && now < a->start_ms + a->duration_ms)
        frame_wanted = 1;
    return anim_at(a, now);
}

int
ik_wants_frame(void)
{
    return frame_wanted;
}

void
ik_frame_begin(void)
{
    frame_wanted = 0;
}

// --- type ---------------------------------------------------------------------------

struct ik_font { struct nvfont f; };

const ik_font *const IK_FONT_LABEL = (const ik_font *)&uifont_label;
const ik_font *const IK_FONT_SMALL = (const ik_font *)&uifont_small;
const ik_font *const IK_FONT_BOLD  = (const ik_font *)&uifont_bold;
const ik_font *const IK_FONT_DISPLAY = (const ik_font *)&uifont_display;
const ik_font *const IK_FONT_MONO    = (const ik_font *)&uifont_mono;

int ik_font_ascent(const ik_font *f) { return f->f.ascent; }
int ik_font_height(const ik_font *f) { return f->f.ascent + f->f.descent; }

unsigned
ik_utf8_next(const char **s)
{
    const unsigned char *p = (const unsigned char *)*s;
    unsigned c = *p++, n = 0;
    if (c >= 0xF0) { c &= 7; n = 3; }
    else if (c >= 0xE0) { c &= 15; n = 2; }
    else if (c >= 0xC0) { c &= 31; n = 1; }
    else if (c >= 0x80) { *s = (const char *)p; return 0xFFFD; }
    while (n--) {
        if ((*p & 0xC0) != 0x80) { *s = (const char *)p; return 0xFFFD; }
        c = (c << 6) | (*p++ & 63);
    }
    *s = (const char *)p;
    return c;
}

static const struct nvglyph *
glyph(const ik_font *f, unsigned c)
{
    if (c < UIFONT_FIRST || c > UIFONT_LAST)
        c = '?';
    return &f->f.g[c - UIFONT_FIRST];
}

int
ik_text_w(const ik_font *f, const char *s)
{
    int w = 0;
    while (*s)
        w += glyph(f, ik_utf8_next(&s))->adv;
    return (w + 63) / 64;
}

void
ik_text(ik_canvas *c, const ik_font *f, int x, int base, const char *s, ik_rgb col)
{
    int pen = x * 64;
    while (*s) {
        const struct nvglyph *g = glyph(f, ik_utf8_next(&s));
        int gx = pen / 64 + g->ox, gy = base + g->oy;
        const unsigned char *b = f->f.bits + g->off;
        for (int j = 0; j < g->h; j++)
            for (int i = 0; i < g->w; i++)
                if (b[j * g->w + i])
                    ik_blend(c, gx + i, gy + j, col, b[j * g->w + i]);
        pen += g->adv;
    }
}

void
ik_fit(const ik_font *f, const char *s, int w, char *out, size_t cap)
{
    if (!cap)
        return;
    int dots = 3 * glyph(f, '.')->adv;
    int64_t limit = (int64_t)w * 64, width = 0;
    const char *p = s, *prefix = s;
    while (*p) {
        const char *next = p;
        width += glyph(f, ik_utf8_next(&next))->adv;
        if (width > limit || (size_t)(next - s) >= cap)
            break;
        p = next;
        if (width + dots <= limit && (size_t)(p - s) + 3 < cap)
            prefix = p;
    }
    int ellipsis = *p && dots <= limit && cap >= 4;
    size_t n = (size_t)((ellipsis ? prefix : p) - s);
    memmove(out, s, n);
    if (ellipsis)
        memcpy(out + n, "...", 4);
    else
        out[n] = 0;
}

size_t
ik_text_hit(const ik_font *f, const char *s, int x)
{
    const char *p = s;
    int pen = 0;
    while (*p) {
        const char *q = p;
        int adv = glyph(f, ik_utf8_next(&q))->adv;
        if ((pen + adv / 2) / 64 >= x)
            break;
        pen += adv;
        p = q;
    }
    return (size_t)(p - s);
}

// --- images ------------------------------------------------------------------------------

struct cached { char *path; int size; ik_image *im; };
static struct cached *cache;
static int ncache, capcache;

ik_image *
ik_image_load(const char *path, int size)
{
    for (int i = 0; i < ncache; i++)
        if (cache[i].size == size && strcmp(cache[i].path, path) == 0)
            return cache[i].im;
    if (ncache == capcache) {
        capcache = capcache ? capcache * 2 : 64;
        cache = realloc(cache, sizeof *cache * capcache);
    }
    struct cached *e = &cache[ncache++];
    e->path = strdup(path);
    e->size = size;
    e->im = 0;

    int w, h, n;
    unsigned char *src = stbi_load(path, &w, &h, &n, 4);
    if (!src)
        return 0;
    int tw = size, th = size;
    if (w > h) th = size * h / w; else tw = size * w / h;
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;
    ik_image *im = malloc(sizeof *im);
    im->px = malloc(sizeof(uint32_t) * tw * th);
    im->alpha = malloc((size_t)tw * th);
    im->w = tw;
    im->h = th;
    for (int y = 0; y < th; y++)
        for (int x = 0; x < tw; x++) {
            int x0 = x * w / tw, x1 = (x + 1) * w / tw, y0 = y * h / th, y1 = (y + 1) * h / th;
            if (x1 <= x0) x1 = x0 + 1;
            if (y1 <= y0) y1 = y0 + 1;
            unsigned long r = 0, g = 0, b = 0, a = 0, cnt = 0;
            for (int j = y0; j < y1; j++)
                for (int i = x0; i < x1; i++) {
                    unsigned char *p = src + 4 * (j * w + i);
                    // Weighted by alpha, so a transparent edge does not darken.
                    r += p[0] * p[3]; g += p[1] * p[3]; b += p[2] * p[3];
                    a += p[3]; cnt++;
                }
            im->px[y * tw + x] = a ? (uint32_t)((r / a) << 16 | (g / a) << 8 | (b / a)) : 0;
            im->alpha[y * tw + x] = (uint8_t)(a / cnt);
        }
    stbi_image_free(src);
    e->im = im;
    return im;
}

void
ik_image_draw(ik_canvas *c, const ik_image *im, int x, int y, int alpha)
{
    if (!im)
        return;
    for (int j = 0; j < im->h; j++)
        for (int i = 0; i < im->w; i++) {
            int a = im->alpha[j * im->w + i];
            if (a)
                ik_blend(c, x + i, y + j, im->px[j * im->w + i], a * alpha / 255);
        }
}

// --- windows ---------------------------------------------------------------------------------

Display *
ik_open_display(const char *app)
{
    Display *dpy = XOpenDisplay(0);
    if (!dpy) {
        fprintf(stderr, "%s opens a window, and this session has no graphical desktop.\n", app);
        return 0;
    }
    if (DefaultDepth(dpy, DefaultScreen(dpy)) < 24) {
        fprintf(stderr, "%s needs a display with 24-bit colour.\n", app);
        XCloseDisplay(dpy);
        return 0;
    }
    return dpy;
}

// The canvas, shared with the X server where it can be (MIT-SHM): presenting
// it is then one short request, not the whole picture through the socket --
// a 960 x 560 window is 2 MB a frame. Over a network, or if the server says
// no, it is ordinary memory sent with XPutImage.
struct shm { XShmSegmentInfo info; };

static int shm_failed;

static int
shm_error(Display *d, XErrorEvent *e)
{
    (void)d; (void)e;
    shm_failed = 1;
    return 0;
}

static void
free_image(ik_window *w)
{
    if (w->img) {
        if (w->shm) {
            struct shm *sh = w->shm;
            XShmDetach(w->dpy, &sh->info);
            XSync(w->dpy, False);
            shmdt(sh->info.shmaddr);
        } else
            free(w->canvas.px);
        w->img->data = 0;                // freed above, not by Xlib
        XDestroyImage(w->img);
        w->img = 0;
    }
    w->canvas.px = 0;
}

static int
make_shm_image(ik_window *w, int width, int height)
{
    static int checked, usable;
    if (!checked) {
        checked = 1;
        usable = XShmQueryExtension(w->dpy) && !getenv("IK_NO_SHM");
    }
    if (!usable)
        return 0;
    struct shm *sh = w->shm ? w->shm : calloc(1, sizeof *sh);
    w->shm = sh;
    int scr = DefaultScreen(w->dpy);
    XImage *img = XShmCreateImage(w->dpy, DefaultVisual(w->dpy, scr), 24, ZPixmap, 0,
                                  &sh->info, width, height);
    if (!img)
        goto no;
    sh->info.shmid = shmget(IPC_PRIVATE, (size_t)img->bytes_per_line * height, IPC_CREAT | 0600);
    if (sh->info.shmid < 0) {
        XDestroyImage(img);
        goto no;
    }
    sh->info.shmaddr = img->data = shmat(sh->info.shmid, 0, 0);
    sh->info.readOnly = False;
    if (sh->info.shmaddr == (char *)-1) {
        shmctl(sh->info.shmid, IPC_RMID, 0);
        img->data = 0;
        XDestroyImage(img);
        goto no;
    }
    // The server says whether it can attach only by an error, later: wait for it.
    shm_failed = 0;
    XErrorHandler old = XSetErrorHandler(shm_error);
    XShmAttach(w->dpy, &sh->info);
    XSync(w->dpy, False);
    XSetErrorHandler(old);
    // Removed now, freed when both sides have let go of it.
    shmctl(sh->info.shmid, IPC_RMID, 0);
    if (shm_failed) {
        shmdt(sh->info.shmaddr);
        img->data = 0;
        XDestroyImage(img);
        usable = 0;
        goto no;
    }
    w->img = img;
    w->canvas.px = (uint32_t *)img->data;
    if (getenv("IK_DEBUG"))
        fprintf(stderr, "IcyusKit: %dx%d canvas in shared memory\n", width, height);
    return 1;
no:
    if (getenv("IK_DEBUG"))
        fprintf(stderr, "IcyusKit: no shared memory (extension %d, failed %d)\n", usable, shm_failed);
    free(w->shm);
    w->shm = 0;
    return 0;
}

static void
make_image(ik_window *w, int width, int height)
{
    free_image(w);
    w->canvas.w = width;
    w->canvas.h = height;
    if (!make_shm_image(w, width, height)) {
        w->canvas.px = calloc((size_t)width * height, sizeof(uint32_t));
        int scr = DefaultScreen(w->dpy);
        w->img = XCreateImage(w->dpy, DefaultVisual(w->dpy, scr), 24, ZPixmap, 0,
                              (char *)w->canvas.px, width, height, 32, 0);
    }
    memset(w->canvas.px, 0, (size_t)w->img->bytes_per_line * height);
    ik_unclip(&w->canvas);
}

ik_window *
ik_window_new(Display *dpy, const char *title, const char *class, int width, int height)
{
    ik_window *w = calloc(1, sizeof *w);
    int scr = DefaultScreen(dpy);
    w->dpy = dpy;
    w->win = XCreateSimpleWindow(dpy, RootWindow(dpy, scr), 80, 80, width, height, 0, 0, IK_BODY);
    XClassHint ch = { (char *)class, (char *)class };
    XSetClassHint(dpy, w->win, &ch);
    w->wm_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(dpy, w->win, &w->wm_delete, 1);
    w->gc = XCreateGC(dpy, w->win, 0, 0);
    ik_window_title(w, title);
    make_image(w, width, height);
    return w;
}

ik_window *
ik_popup_new(Display *dpy, int x, int y, int width, int height)
{
    ik_window *w = calloc(1, sizeof *w);
    int scr = DefaultScreen(dpy);
    // Kept on the screen: a menu opened at the right edge opens leftwards.
    int sw = DisplayWidth(dpy, scr), sh = DisplayHeight(dpy, scr);
    if (x + width > sw) x = sw - width;
    if (y + height > sh) y = sh - height;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    XSetWindowAttributes a = { 0 };
    a.override_redirect = True;
    a.background_pixel = IK_BODY;
    w->dpy = dpy;
    w->win = XCreateWindow(dpy, RootWindow(dpy, scr), x, y, width, height, 0,
                           CopyFromParent, InputOutput, CopyFromParent,
                           CWOverrideRedirect | CWBackPixel, &a);
    w->gc = XCreateGC(dpy, w->win, 0, 0);
    make_image(w, width, height);
    return w;
}

void
ik_window_min_size(ik_window *w, int width, int height)
{
    XSizeHints hints = { 0 };
    hints.flags = PMinSize;
    hints.min_width = width;
    hints.min_height = height;
    XSetWMNormalHints(w->dpy, w->win, &hints);
}

void
ik_window_title(ik_window *w, const char *title)
{
    Atom utf8 = XInternAtom(w->dpy, "UTF8_STRING", False);
    XChangeProperty(w->dpy, w->win, XInternAtom(w->dpy, "_NET_WM_NAME", False), utf8, 8,
                    PropModeReplace, (const unsigned char *)title, (int)strlen(title));
    XStoreName(w->dpy, w->win, title);
}

void
ik_window_resize(ik_window *w, int width, int height)
{
    if (width == w->canvas.w && height == w->canvas.h && w->img)
        return;
    make_image(w, width, height);
}

void
ik_window_present(ik_window *w)
{
    if (w->shm) {
        XShmPutImage(w->dpy, w->win, w->gc, w->img, 0, 0, 0, 0, w->canvas.w, w->canvas.h, False);
        // The server reads the canvas when it gets to the request; the next
        // frame must not be drawn into it before then.
        XSync(w->dpy, False);
    } else
        XPutImage(w->dpy, w->win, w->gc, w->img, 0, 0, 0, 0, w->canvas.w, w->canvas.h);
}

void
ik_window_free(ik_window *w)
{
    if (!w)
        return;
    free_image(w);
    free(w->shm);
    XFreeGC(w->dpy, w->gc);
    XDestroyWindow(w->dpy, w->win);
    free(w);
}

int64_t
ik_now_ms(void)
{
    struct timespec ts = { 0 };
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        timespec_get(&ts, TIME_UTC);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void
ik_window_run(ik_window *w, void *state, void (*paint)(ik_canvas *, void *),
              int (*input)(ik_window *, XEvent *, void *), int interval_ms, void (*tick)(void *))
{
    Display *dpy = w->dpy;
    Atom protocols = XInternAtom(dpy, "WM_PROTOCOLS", False);
    XSelectInput(dpy, w->win, ExposureMask | StructureNotifyMask | KeyPressMask |
                 ButtonPressMask | ButtonReleaseMask | PointerMotionMask | LeaveWindowMask);
    XMapWindow(dpy, w->win);
    int redraw = 1;
    int64_t next_frame = 0;
    int64_t due = ik_now_ms();
    for (;;) {
        int64_t now = ik_now_ms();
        if (tick && now >= due) {
            tick(state);
            due = now + interval_ms;
            redraw = 1;
        }
        if (redraw) {
            frame_wanted = 0;
            paint(&w->canvas, state);
            ik_window_present(w);
            redraw = 0;
            // Something is still moving: the next frame in a sixtieth.
            if (frame_wanted)
                next_frame = ik_now_ms() + 16;
        }
        if (!XPending(dpy)) {
            struct pollfd fd = { ConnectionNumber(dpy), POLLIN, 0 };
            int wait = tick ? (int)(due - ik_now_ms()) : -1;
            if (tick && wait < 0)
                wait = 0;
            if (next_frame) {
                int fw = (int)(next_frame - ik_now_ms());
                if (fw < 0) fw = 0;
                if (wait < 0 || fw < wait)
                    wait = fw;
            }
            int ready = poll(&fd, 1, wait);
            if (ready < 0 && errno != EINTR)
                return;
            if (fd.revents & (POLLERR | POLLHUP | POLLNVAL))
                return;
            if (next_frame && ik_now_ms() >= next_frame) {
                next_frame = 0;
                redraw = 1;
            }
            continue;
        }
        XEvent e;
        XNextEvent(dpy, &e);
        switch (e.type) {
        case ClientMessage:
            if (e.xclient.message_type == protocols && (Atom)e.xclient.data.l[0] == w->wm_delete)
                return;
            break;
        case Expose:
            redraw = !e.xexpose.count;
            break;
        case ConfigureNotify:
            if (w->canvas.w != e.xconfigure.width || w->canvas.h != e.xconfigure.height) {
                ik_window_resize(w, e.xconfigure.width, e.xconfigure.height);
                redraw = 1;
            }
            break;
        case KeyPress: {
            KeySym key = XLookupKeysym(&e.xkey, 0);
            if ((e.xkey.state & ControlMask) && (key == XK_w || key == XK_q))
                return;
            // The application handles its other keys.
        }
            /* fall through */
        default:
            if (input && input(w, &e, state))
                redraw = 1;
            break;
        }
    }
}
