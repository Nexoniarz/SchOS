/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The loader's user interface. */

#include "ui.h"
#include "../../include/gfx/font.h"
#include "../../include/gfx/splash.h"

/* "Draw the glyph, leave the background alone." Not a colour anyone can mean:
 * the palette is 24-bit, so the high byte is free for a sentinel. */
#define SCH_BG_NONE 0xFF000000u

static struct ui_fb FB;
static int          ACTIVE;

/* The boot manager's scale and faces. 2 on a screen big enough that a 15 px
 * face would be a speck; the faces are rasterised at both sizes, not doubled. */
static int SC = 1;
static const struct nvfont *F_BODY, *F_SMALL, *F_TITLE;
static int CUR_ON;                      /* the pointer is drawn right now */

static void
ui_set_scale(void)
{
    SC = (FB.height >= 1400 || FB.width >= 2400) ? 2 : 1;
    F_BODY  = SC == 2 ? &nvfont_body2  : &nvfont_body1;
    F_SMALL = SC == 2 ? &nvfont_small2 : &nvfont_small1;
    F_TITLE = SC == 2 ? &nvfont_title2 : &nvfont_title1;
    CUR_ON = 0;                         /* a new framebuffer holds no pointer */
}

static struct splash_layout SPLASH;
static int SPLASH_READY, PROG_ACTIVE, PROG_STEP;
static ui_u32 PROG_TOTAL;

#define GLYPH_W 8
#define GLYPH_H 16

void
ui_init(const struct ui_fb *fb)
{
    ACTIVE = 0;
    SPLASH_READY = PROG_ACTIVE = 0;
    if (!fb || !fb->base || !fb->width || !fb->height)
        return;
    FB = *fb;
    if (!FB.stride)
        FB.stride = FB.width * 4;
    ACTIVE = 1;
    ui_set_scale();
}

int    ui_active(void) { return ACTIVE; }
ui_u32 ui_width(void)  { return ACTIVE ? FB.width  : 0; }
ui_u32 ui_height(void) { return ACTIVE ? FB.height : 0; }

static void
put(int x, int y, ui_u32 colour)
{
    if (!ACTIVE || x < 0 || y < 0 || (ui_u32)x >= FB.width || (ui_u32)y >= FB.height)
        return;
    *(ui_u32 *)(FB.base + (ui_u64)y * FB.stride + (ui_u64)x * 4) = colour;
}

void
ui_fill_rect(int x, int y, int w, int h, ui_u32 colour)
{
    if (!ACTIVE)
        return;
    for (int r = 0; r < h; r++) {
        int yy = y + r;
        if (yy < 0 || (ui_u32)yy >= FB.height)
            continue;
        /* One row at a time through a row pointer: put() per pixel costs a
         * bounds check and a multiply for every one of them, and this is used
         * to clear a whole screen. */
        ui_u32 *row = (ui_u32 *)(FB.base + (ui_u64)yy * FB.stride);
        for (int c = 0; c < w; c++) {
            int xx = x + c;
            if (xx >= 0 && (ui_u32)xx < FB.width)
                row[xx] = colour;
        }
    }
}

void
ui_clear(void)
{
    ui_fill_rect(0, 0, (int)FB.width, (int)FB.height, SCH_BG);
}

static void
glyph(int x, int y, ui_u8 c, ui_u32 colour, ui_u32 bg)
{
    for (int row = 0; row < GLYPH_H; row++) {
        ui_u8 bits = font_data[c][row];
        for (int col = 0; col < GLYPH_W; col++) {
            if (bits & (0x80 >> col))
                put(x + col, y + row, colour);
            else if (bg != SCH_BG_NONE)
                put(x + col, y + row, bg);
        }
    }
}

void
ui_text(int x, int y, const char *s, ui_u32 colour, ui_u32 bg)
{
    if (!ACTIVE || !s)
        return;
    for (int i = 0; s[i]; i++)
        glyph(x + i * GLYPH_W, y, (ui_u8)s[i], colour, bg);
}

static int
slen(const char *s)
{
    int n = 0;
    while (s && s[n])
        n++;
    return n;
}

void
ui_text_centered(int y, const char *s, ui_u32 colour)
{
    if (!ACTIVE)
        return;
    int w = slen(s) * GLYPH_W;
    ui_text(((int)FB.width - w) / 2, y, s, colour, SCH_BG_NONE);
}

static void
ui_pixel(void *ctx, int x, int y, unsigned rgb)
{
    (void)ctx;
    put(x, y, rgb);
}

static const struct splash_painter SPLASH_PAINTER = { ui_fill_rect, ui_pixel };

void
ui_splash(const char *label)
{
    if (!ACTIVE)
        return;

    SPLASH = splash_layout((int)FB.width, (int)FB.height);
    splash_draw(&SPLASH, &SPLASH_PAINTER, label, 0);
    SPLASH_READY = 1;
    PROG_ACTIVE = 0;
    PROG_STEP = 0;
}

/* --- Icyus -------------------------------------------------------------------
 *
 * The boot manager is drawn in the language of the rest of the system, Icyus
 * (docs/Website/icyus): a blue-black ground, a slate panel with crystal
 * corners, a hairline ice border and a lit top edge -- Icyus's Deep Ice
 * dialog -- rows that sit flush until one is chosen and lights up in the ice
 * accent, and wells cut into the surface for anything read rather than chosen.
 *
 * Every shape here is a rounded rectangle with a vertical gradient, which is
 * all that skeuomorphism needs at this size. Corners are anti-aliased by
 * supersampling the corner pixels only, and the AA blends against a colour the
 * caller *names*, never against what is in the framebuffer: reading the
 * framebuffer back is uncached on real hardware and ruinously slow.
 *
 * The typeface is Instrument Sans, rasterised at build time (nvfont.h).
 */

/* Icyus, dark (docs/Website/icyus, themes/dark.css), as sRGB: the values its
 * OKLCH formulas give for the brand colour #80C0DF. */
#define NV_BG_TOP     0x0D2530u     /* the ground: the canvas, lit at the top */
#define NV_BG_BOT     0x040B0Fu
#define NV_WIN_BODY   0x132C37u     /* surface */
#define NV_WIN_BODY2  0x10262Fu     /* ...settling at the bottom */
#define NV_WIN_EDGE   0x2B4A58u     /* the border: ice at a quarter, over the surface */
#define NV_WIN_OUTER  0x02070Au     /* the outline outside it, against the ground */
#define NV_HILITE     0x3A5866u     /* the lit top edge */
#define NV_ELEV       0x1C3947u     /* surface-elevated */
#define NV_HOVER      0x1F3F4Eu
#define NV_INSET      0x0A1E26u     /* surface-inset: wells, tracks, keycaps */
#define NV_INSET_EDGE 0x203D4Bu
#define NV_SUBTLE     0x1E3A47u     /* border-subtle: dividers inside a surface */
#define NV_TXT        0xEFF7FBu     /* text-primary */
#define NV_TXT2       0xC2D8E3u     /* text-secondary */
#define NV_TXT3       0x7E99A8u     /* text-tertiary, toned for the dark ground */
#define NV_ACC        0x81C1E0u     /* accent */
#define NV_ACC_HI     0x9EDFFEu     /* accent, lit */
#define NV_ON_ACC     0x04131Bu     /* text cut into the accent */
#define NV_ON_ACC2    0x1D4458u
/* What older code here still names. */
#define NV_KEY_TOP    NV_ELEV
#define NV_KEY_BOT    NV_WIN_BODY
#define NV_WELL_TOP   NV_INSET
#define NV_WELL_BOT   NV_INSET

#define S(n) ((n) * SC)
#define WHITE 0xFFFFFFu
#define BLACK 0x000000u

static ui_u32
bg_at(int y)
{
    return nvtext_mix(NV_BG_TOP, NV_BG_BOT, y, FB.height > 1 ? (int)FB.height - 1 : 1);
}

static void
nv_backdrop(void)
{
    for (int y = 0; y < (int)FB.height; y++)
        ui_fill_rect(0, y, (int)FB.width, 1, bg_at(y));
}

static int
nv_width(const struct nvfont *f, const char *s)
{
    int w = 0;
    for (; *s && *s != '\n'; s++)
        w += nvtext_glyph(f, (ui_u8)*s)->adv;
    return (w + 32) >> 6;
}

static int
nv_height(const struct nvfont *f)
{
    return f->ascent + f->descent;
}

/* Draw `s` (up to a newline) with its origin on baseline `base`. The colour
 * under it is a vertical gradient from bgtop at row y0 to bgbot at y0+h. */
static void
nv_text(const struct nvfont *f, int x, int base, const char *s, ui_u32 fg,
        ui_u32 bgtop, ui_u32 bgbot, int y0, int h)
{
    struct nvtext_ink ink = { fg, bgtop, bgbot, y0, h };
    nvtext_draw(f, x, base, s, -1, ink, ui_pixel, 0);
}

/* How much of the pixel at (dx,dy) from a corner's centre lies inside a circle
 * of radius r, in sixteenths. */
static int
corner_cov(int dx, int dy, int r)
{
    int n = 0, R = r * 8;
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 4; i++) {
            int sx = dx * 8 + 2 * i + 1, sy = dy * 8 + 2 * j + 1;
            if (sx * sx + sy * sy <= R * R)
                n++;
        }
    return n;
}

static void
rrect(int x, int y, int w, int h, int r, ui_u32 top, ui_u32 bot,
      ui_u32 bgtop, ui_u32 bgbot, int bgy, int bgh)
{
    if (w <= 0 || h <= 0)
        return;
    if (r * 2 > h) r = h / 2;
    if (r * 2 > w) r = w / 2;

    for (int rr = 0; rr < h; rr++) {
        int yy = y + rr;
        ui_u32 col = nvtext_mix(top, bot, rr, h > 1 ? h - 1 : 1);
        int cy, corner = 1;
        if (rr < r)            cy = y + r;
        else if (rr >= h - r)  cy = y + h - r;
        else                   corner = 0;

        if (!corner) {
            ui_fill_rect(x, yy, w, 1, col);
            continue;
        }
        ui_u32 bg = nvtext_mix(bgtop, bgbot, yy - bgy, bgh > 1 ? bgh - 1 : 1);
        ui_fill_rect(x + r, yy, w - 2 * r, 1, col);
        for (int k = 0; k < r; k++) {
            int dy = yy - cy;
            int cl = corner_cov(k - r, dy, r);
            int cr = corner_cov(k, dy, r);
            if (cl) put(x + k, yy, nvtext_mix(bg, col, cl, 16));
            if (cr) put(x + w - r + k, yy, nvtext_mix(bg, col, cr, 16));
        }
    }
}

/* A raised object: an edge, a gradient face, and a bright line just inside the
 * top where the light lands. */
static void
bevel(int x, int y, int w, int h, int r, ui_u32 top, ui_u32 bot, ui_u32 edge,
      ui_u32 hi, ui_u32 bgtop, ui_u32 bgbot, int bgy, int bgh)
{
    rrect(x, y, w, h, r, edge, edge, bgtop, bgbot, bgy, bgh);
    rrect(x + SC, y + SC, w - 2 * SC, h - 2 * SC, r > SC ? r - SC : r,
          top, bot, edge, edge, 0, 1);
    if (hi)
        ui_fill_rect(x + r, y + SC, w - 2 * r, SC, hi);
}

static void
well(int x, int y, int w, int h, ui_u32 bgcol)
{
    int r = S(2);
    rrect(x, y, w, h, r, NV_INSET_EDGE, NV_INSET_EDGE, bgcol, bgcol, 0, 1);
    rrect(x + SC, y + SC, w - 2 * SC, h - 2 * SC, r, 0x061519u, NV_INSET,
          NV_INSET_EDGE, NV_INSET_EDGE, 0, 1);
}

static void
shadow(int x, int y, int w, int h, int r)
{
    /* Elevation 4: a long, soft penumbra below and a tight umbra at the edge. */
    int spread = S(28), dy = S(14);
    for (int i = spread; i > 0; i -= SC) {
        int t = spread - i;
        int a = 72 * t * t / (spread * spread);              /* percent black */
        int ty = y - i + dy, th = h + 2 * i - dy / 2;
        ui_u32 top = nvtext_mix(bg_at(ty), BLACK, a, 100);
        ui_u32 bot = nvtext_mix(bg_at(ty + th), BLACK, a, 100);
        rrect(x - i, ty, w + 2 * i, th, r + i, top, bot,
              bg_at(ty), bg_at(ty + th), ty, th);
    }
}

/* --- the pointer ----------------------------------------------------------- */

#define CUR_W 12
#define CUR_H 19
static const char *const CUR_SHAPE[CUR_H] = {
    "X           ",
    "XX          ",
    "X.X         ",
    "X..X        ",
    "X...X       ",
    "X....X      ",
    "X.....X     ",
    "X......X    ",
    "X.......X   ",
    "X........X  ",
    "X.........X ",
    "X......XXXXX",
    "X...X..X    ",
    "X..X X..X   ",
    "X.X  X..X   ",
    "XX    X..X  ",
    "X     X..X  ",
    "       X..X ",
    "       XXX  ",
};
static ui_u32 CUR_SAVE[CUR_W * 2 * CUR_H * 2];
static int    CUR_X, CUR_Y, CUR_WANT;

static void
cursor_hide(void)
{
    if (!CUR_ON || !ACTIVE)
        return;
    int w = CUR_W * SC, h = CUR_H * SC;
    for (int r = 0; r < h; r++)
        for (int c = 0; c < w; c++) {
            int px = CUR_X + c, py = CUR_Y + r;
            if (px >= 0 && py >= 0 && (ui_u32)px < FB.width && (ui_u32)py < FB.height)
                *(ui_u32 *)(FB.base + (ui_u64)py * FB.stride + (ui_u64)px * 4) =
                    CUR_SAVE[r * w + c];
        }
    CUR_ON = 0;
}

static void
cursor_show(void)
{
    if (!CUR_WANT || CUR_ON || !ACTIVE)
        return;
    int w = CUR_W * SC, h = CUR_H * SC;
    for (int r = 0; r < h; r++)
        for (int c = 0; c < w; c++) {
            int px = CUR_X + c, py = CUR_Y + r;
            if (px < 0 || py < 0 || (ui_u32)px >= FB.width || (ui_u32)py >= FB.height)
                continue;
            ui_u32 *p = (ui_u32 *)(FB.base + (ui_u64)py * FB.stride + (ui_u64)px * 4);
            CUR_SAVE[r * w + c] = *p;
            char ch = CUR_SHAPE[r / SC][c / SC];
            if (ch == 'X') *p = BLACK;
            else if (ch == '.') *p = WHITE;
        }
    CUR_ON = 1;
}

void
ui_cursor(int x, int y, int show)
{
    cursor_hide();
    CUR_X = x; CUR_Y = y; CUR_WANT = show;
    cursor_show();
}

/* --- window chrome --------------------------------------------------------- */

#define TB_H      S(56)
#define BODY_PAD  S(16)
#define HINT_H    S(40)

static void
window(int x, int y, int w, int h, const char *title)
{
    int r = S(3), tb = TB_H;

    shadow(x, y, w, h, r);
    /* Outline, border, then the surface, lit at its top edge. */
    rrect(x - SC, y - SC, w + 2 * SC, h + 2 * SC, r + SC, NV_WIN_OUTER, NV_WIN_OUTER,
          bg_at(y), bg_at(y + h), y, h);
    rrect(x, y, w, h, r, NV_HILITE, NV_WIN_EDGE, NV_WIN_OUTER, NV_WIN_OUTER, 0, 1);
    rrect(x + SC, y + SC, w - 2 * SC, h - 2 * SC, r > SC ? r - SC : r,
          NV_WIN_BODY, NV_WIN_BODY, NV_WIN_EDGE, NV_WIN_EDGE, 0, 1);
    ui_fill_rect(x + r, y + SC, w - 2 * r, SC, nvtext_mix(NV_WIN_BODY, WHITE, 9, 100));

    /* The header: the mark, the product, and what this screen is, engraved. */
    int my = y + SC + (tb - S(24)) / 2;
    if (ACTIVE)
        mark_draw(x + S(20), my, S(24), NV_WIN_BODY, ui_pixel, 0);
    int base = y + SC + (tb - nv_height(F_TITLE)) / 2 + F_TITLE->ascent;
    nv_text(F_TITLE, x + S(54), base, "SchOS", NV_TXT, NV_WIN_BODY, NV_WIN_BODY, y, tb);
    if (title) {
        /* Engraved, as Icyus labels are: capitals, spaced, quiet. The product
         * name is already beside the mark. */
        char cap[64];
        const char *t = title;
        if (t[0] == 'S' && t[1] == 'c' && t[2] == 'h' && t[3] == 'O' && t[4] == 'S' && t[5] == ' ')
            t += 6;
        int n = 0;
        for (; *t && n < (int)sizeof cap - 2; t++) {
            char c = *t;
            cap[n++] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
        }
        cap[n] = 0;
        int tw = nv_width(F_SMALL, cap) + (n > 1 ? (n - 1) * SC : 0);
        int b2 = y + SC + (tb - nv_height(F_SMALL)) / 2 + F_SMALL->ascent;
        int cx = x + w - S(20) - tw;
        for (int k = 0; k < n; k++) {
            char one[2] = { cap[k], 0 };
            nv_text(F_SMALL, cx, b2, one, NV_TXT3, NV_WIN_BODY, NV_WIN_BODY, y, tb);
            cx += nv_width(F_SMALL, one) + SC;
        }
    }
    ui_fill_rect(x + SC, y + SC + tb - SC, w - 2 * SC, SC, NV_SUBTLE);
}

static void
footer(int x, int y, int w, int h, const char *hint)
{
    if (!hint)
        return;
    int fy = y + h - HINT_H;
    ui_fill_rect(x + SC, fy, w - 2 * SC, SC, NV_SUBTLE);
    ui_fill_rect(x + SC, fy + SC, w - 2 * SC, HINT_H - 2 * SC, NV_WIN_BODY2);
    int tw = nv_width(F_SMALL, hint);
    int base = fy + (HINT_H - nv_height(F_SMALL)) / 2 + F_SMALL->ascent;
    nv_text(F_SMALL, x + (w - tw) / 2, base, hint, NV_TXT3,
            NV_WIN_BODY2, NV_WIN_BODY2, fy, HINT_H);
}

/* --- keys ------------------------------------------------------------------ */

#define MAXKEYS 40

static struct { int x, y, w, h; } KEY[MAXKEYS];

static struct {
    const char *title, *hint;
    const char *const *items;
    int n, sel, scroll, vis, kind;      /* kind: 0 a list of keys, 1 a panel */
    int has_detail, kh, gap, logo;
    int wx, wy, ww, wh;
    int lx, ly, lw;                     /* the list's box */
    int ypos[MAXKEYS];
} M;

static int
has_nl(const char *s)
{
    for (; *s; s++)
        if (*s == '\n')
            return 1;
    return 0;
}

static const char *
label_of(const char *s)
{
    return s[0] == 1 ? s + 1 : s;
}

static const char *
detail_of(const char *s)
{
    for (; *s; s++)
        if (*s == '\n')
            return s + 1;
    return 0;
}

static void
paint_key(int i, int sel)
{
    if (i < M.scroll || i >= M.scroll + M.vis || i >= MAXKEYS)
        return;

    int x = KEY[i].x, y = KEY[i].y, w = KEY[i].w, h = KEY[i].h, r = S(2);
    const char *item = M.items[i];
    const char *label = label_of(item), *detail = detail_of(item);
    ui_u32 ground = M.kind == 1 ? NV_WIN_BODY : NV_WIN_BODY;

    /* Wipe what a previous state left -- the glow reaches past the row. */
    ui_fill_rect(x - S(6), y - S(6), w + S(12), h + S(12), ground);

    ui_u32 top, bot, fg, fg2, keycap, keytxt;
    if (sel) {
        /* Lit: the accent's glow, then the key itself with its sheen. */
        for (int g = S(6); g > 0; g -= SC) {
            int a = 22 * (S(6) - g + SC) / S(6);
            ui_u32 c = nvtext_mix(ground, NV_ACC, a, 100);
            rrect(x - g, y - g, w + 2 * g, h + 2 * g, r + g, c, c, ground, ground, 0, 1);
        }
        top = NV_ACC_HI; bot = NV_ACC;
        rrect(x, y, w, h, r, top, bot, ground, ground, 0, 1);
        ui_fill_rect(x + r, y, w - 2 * r, SC, nvtext_mix(top, WHITE, 45, 100));
        ui_fill_rect(x + r, y + h - SC, w - 2 * r, SC, nvtext_mix(bot, BLACK, 18, 100));
        fg = NV_ON_ACC; fg2 = NV_ON_ACC2;
        keycap = nvtext_mix(bot, NV_ON_ACC, 22, 100); keytxt = NV_ON_ACC;
    } else {
        /* At rest: flush with the panel, a hairline below to keep the rhythm. */
        top = bot = ground;
        fg = NV_TXT; fg2 = NV_TXT3;
        keycap = NV_INSET; keytxt = NV_TXT3;
    }

    int ty0 = y, th = h, tx = x + S(16);
    if (detail) {
        int lh = nv_height(F_BODY), dh = nv_height(F_SMALL);
        int total = lh + S(3) + dh;
        int t = y + (h - total) / 2;
        nv_text(F_BODY, tx, t + F_BODY->ascent, label, fg, top, bot, ty0, th);
        nv_text(F_SMALL, tx, t + lh + S(3) + F_SMALL->ascent, detail, fg2,
                top, bot, ty0, th);
    } else {
        int base = y + (h - nv_height(F_BODY)) / 2 + F_BODY->ascent;
        if (M.kind == 1) {
            int lw = nv_width(F_BODY, label);
            tx = x + (w - lw) / 2;
        }
        nv_text(F_BODY, tx, base, label, fg, top, bot, ty0, th);
    }

    /* The number that jumps to it, on a small inset keycap. */
    if (M.kind == 0 && M.n <= 9 && M.vis == M.n) {
        char num[2] = { (char)('1' + i), 0 };
        int kc = S(20), kx = x + w - S(14) - kc, ky = y + (h - kc) / 2;
        rrect(kx, ky, kc, kc, S(2), keycap, keycap, top, bot, y, h);
        int nw = nv_width(F_SMALL, num);
        int base = ky + (kc - nv_height(F_SMALL)) / 2 + F_SMALL->ascent;
        nv_text(F_SMALL, kx + (kc - nw) / 2, base, num, keytxt, keycap, keycap, ky, kc);
    }
}

static void
menu_layout(void)
{
    int n = M.n > MAXKEYS ? MAXKEYS : M.n;
    M.n = n;
    M.has_detail = 0;
    for (int i = 0; i < n; i++)
        if (has_nl(M.items[i]))
            M.has_detail = 1;
    M.gap = S(4);
    M.kh  = M.has_detail ? S(52) : S(38);
    M.ww  = S(560);
    if (M.ww > (int)FB.width - S(24))
        M.ww = (int)FB.width - S(24);

    int maxh   = (int)FB.height - S(24);
    int chrome = TB_H + BODY_PAD * 2 + HINT_H + 2 * SC;
    int logoh  = 0;                     /* the mark is in the header now */
    int full;

    for (int pass = 0; pass < 2; pass++) {
        int y = 0;
        for (int i = 0; i < n; i++) {
            if (pass == 0 && i && M.items[i][0] == 1)
                y += S(17);
            M.ypos[i] = y;
            y += M.kh + M.gap;
        }
        full = n ? y - M.gap : 0;
        if (pass == 0 && chrome + full <= maxh)
            break;
        if (pass == 0 && chrome + logoh + full <= maxh)
            break;
    }

    M.logo = 1;
    M.vis = n;
    int list_h = full;
    if (chrome + logoh + full > maxh)
        M.logo = 0;
    if (chrome + full > maxh) {
        int avail = maxh - chrome;
        M.vis = (avail + M.gap) / (M.kh + M.gap);
        if (M.vis < 1) M.vis = 1;
        if (M.vis > n) M.vis = n;
        list_h = M.vis * M.kh + (M.vis - 1) * M.gap;
    }
    M.wh = chrome + (M.logo ? logoh : 0) + list_h;
    M.wx = ((int)FB.width - M.ww) / 2;
    M.wy = ((int)FB.height - M.wh) / 2;
    if (M.wy < 0) M.wy = 0;
    M.lx = M.wx + S(20);
    M.lw = M.ww - S(40) - (M.vis < n ? S(14) : 0);
    M.ly = M.wy + SC + TB_H + BODY_PAD + (M.logo ? logoh : 0);

    if (M.sel < M.scroll) M.scroll = M.sel;
    if (M.sel >= M.scroll + M.vis) M.scroll = M.sel - M.vis + 1;
    if (M.scroll < 0) M.scroll = 0;
    if (M.scroll > n - M.vis) M.scroll = n - M.vis;
    if (M.scroll < 0) M.scroll = 0;

    for (int i = 0; i < n; i++) {
        KEY[i].x = M.lx;
        KEY[i].w = M.lw;
        KEY[i].h = M.kh;
        KEY[i].y = M.ly + M.ypos[i] - M.ypos[M.scroll];
    }
}

static void
menu_paint(void)
{
    cursor_hide();
    nv_backdrop();
    window(M.wx, M.wy, M.ww, M.wh, M.title);

    /* Groups are set apart by a hairline in the gap above them. */
    for (int i = M.scroll + 1; i < M.scroll + M.vis && i < M.n; i++)
        if (M.items[i][0] == 1)
            ui_fill_rect(M.lx + S(8), KEY[i].y - S(10), M.lw - S(16), SC, NV_SUBTLE);

    for (int i = M.scroll; i < M.scroll + M.vis && i < M.n; i++)
        paint_key(i, i == M.sel);

    if (M.vis < M.n) {
        int tx = M.lx + M.lw + S(8), tw = S(3);
        int th = M.vis * M.kh + (M.vis - 1) * M.gap;
        rrect(tx, M.ly, tw, th, SC, NV_INSET, NV_INSET, NV_WIN_BODY, NV_WIN_BODY, 0, 1);
        int thumb = th * M.vis / M.n;
        if (thumb < S(16)) thumb = S(16);
        int ty = M.ly + (th - thumb) * M.scroll / (M.n - M.vis);
        rrect(tx, ty, tw, thumb, SC, NV_TXT3, NV_TXT3, NV_INSET, NV_INSET, 0, 1);
    }

    footer(M.wx, M.wy, M.ww, M.wh, M.hint);
    cursor_show();
}

void
ui_menu(const char *title, const char *const *items, int n, int selected,
        const char *hint)
{
    if (!ACTIVE)
        return;
    M.title = title; M.items = items; M.n = n; M.sel = selected; M.hint = hint;
    M.scroll = 0; M.kind = 0;
    menu_layout();
    menu_paint();
}

void
ui_menu_select(int selected)
{
    if (!ACTIVE || M.kind != 0 || selected < 0 || selected >= M.n || selected == M.sel)
        return;
    int old = M.sel;
    M.sel = selected;
    if (selected < M.scroll || selected >= M.scroll + M.vis) {
        menu_layout();
        menu_paint();
        return;
    }
    cursor_hide();
    paint_key(old, 0);
    paint_key(selected, 1);
    cursor_show();
}

int
ui_menu_hit(int x, int y)
{
    if (!ACTIVE)
        return -1;
    for (int i = M.scroll; i < M.scroll + M.vis && i < M.n; i++)
        if (x >= KEY[i].x && x < KEY[i].x + KEY[i].w &&
            y >= KEY[i].y && y < KEY[i].y + KEY[i].h)
            return i;
    return -1;
}

/* A panel: label/value rows in a well, and one button underneath. With no
 * values, the labels are a message and are centred. */
static void
box(const char *title, const char *const *labels, const char *const *values,
    int n, const char *button, const char *hint)
{
    if (!ACTIVE)
        return;
    int rowh = S(28), wpad = S(12);
    int well_h = n * rowh + 2 * wpad;
    int btn_h = S(34), btn_w = S(180);

    M.title = title; M.hint = hint; M.kind = 1;
    M.items = &button; M.n = 1; M.sel = 0; M.scroll = 0; M.vis = 1;
    M.ww = S(560);
    if (M.ww > (int)FB.width - S(24))
        M.ww = (int)FB.width - S(24);
    M.wh = TB_H + 2 * SC + BODY_PAD + well_h + S(18) + btn_h + BODY_PAD + HINT_H;
    M.wx = ((int)FB.width - M.ww) / 2;
    M.wy = ((int)FB.height - M.wh) / 2;
    if (M.wy < 0) M.wy = 0;

    cursor_hide();
    nv_backdrop();
    window(M.wx, M.wy, M.ww, M.wh, title);

    int wx = M.wx + S(20), ww = M.ww - S(40);
    int wy = M.wy + SC + TB_H + BODY_PAD;
    well(wx, wy, ww, well_h, NV_WIN_BODY);

    for (int i = 0; i < n; i++) {
        int ry = wy + wpad + i * rowh;
        int base = ry + (rowh - nv_height(F_BODY)) / 2 + F_BODY->ascent;
        if (i)
            ui_fill_rect(wx + S(14), ry, ww - S(28), SC, NV_INSET_EDGE);
        if (values) {
            nv_text(F_BODY, wx + S(16), base, labels[i], NV_TXT2,
                    NV_WELL_TOP, NV_WELL_BOT, wy, well_h);
            int vw = nv_width(F_BODY, values[i]);
            nv_text(F_BODY, wx + ww - S(16) - vw, base, values[i], NV_TXT,
                    NV_WELL_TOP, NV_WELL_BOT, wy, well_h);
        } else {
            int lw = nv_width(F_BODY, labels[i]);
            nv_text(F_BODY, wx + (ww - lw) / 2, base, labels[i], NV_TXT,
                    NV_WELL_TOP, NV_WELL_BOT, wy, well_h);
        }
    }

    KEY[0].w = btn_w; KEY[0].h = btn_h;
    KEY[0].x = M.wx + (M.ww - btn_w) / 2;
    KEY[0].y = wy + well_h + S(18);
    M.has_detail = 0;
    paint_key(0, 1);
    footer(M.wx, M.wy, M.ww, M.wh, hint);
    cursor_show();
}

void
ui_panel(const char *title, const char *const *labels,
         const char *const *values, int n, const char *hint)
{
    box(title, labels, values, n, "Back", hint);
}

void
ui_notice(const char *title, const char *const *lines, int n,
          const char *button, const char *hint)
{
    box(title, lines, 0, n, button, hint);
}

void
ui_progress_begin(const char *label, ui_u32 total)
{
    if (!SPLASH_READY)
        return;

    splash_progress(&SPLASH, &SPLASH_PAINTER, PROG_STEP, 0);
    PROG_TOTAL = total ? total : 1;
    PROG_STEP = 0;
    PROG_ACTIVE = 1;
    ui_progress_label(label);
}

void
ui_progress_label(const char *label)
{
    if (SPLASH_READY && label)
        splash_status(&SPLASH, &SPLASH_PAINTER, label);
}

void
ui_progress_tick(ui_u32 done)
{
    if (!PROG_ACTIVE)
        return;

    if (done > PROG_TOTAL)
        done = PROG_TOTAL;
    int step = (int)((ui_u64)done * SPLASH_COMPLETE / PROG_TOTAL);
    if (step > PROG_STEP) {
        splash_progress(&SPLASH, &SPLASH_PAINTER, PROG_STEP, step);
        PROG_STEP = step;
    }
}

void
ui_progress_end(void)
{
    if (!PROG_ACTIVE)
        return;
    ui_progress_tick(PROG_TOTAL);
    PROG_ACTIVE = 0;
}
