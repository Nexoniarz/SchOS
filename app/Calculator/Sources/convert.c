// SPDX-License-Identifier: GPL-2.0-or-later
//
// The unit converter: a category, a value in one unit, the same in another.
// The value is an expression (5*12, 1/3, 2^10), worked out by the engine.
#include "app.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXCAT 16

static int cat, from[MAXCAT], to[MAXCAT], inited;
static struct field value;
static ik_anim cat_marker, from_marker, to_marker;
static int scroll[2];
static struct rect r_cats[MAXCAT], r_lists[2], r_value, r_swap;
static int row_hover = -1, list_hover = -1, cat_hover = -1;

#define CAT_W 184
#define ROW_H 28

// Each category's first pair, before the settings say otherwise.
static void
defaults(void)
{
    static int done;
    if (done)
        return;
    done = 1;
    for (int i = 0; i < unit_ncategories && i < MAXCAT; i++) {
        from[i] = unit_categories[i].from;
        to[i] = unit_categories[i].to;
    }
}

static void
init(void)
{
    if (inited)
        return;
    inited = 1;
    defaults();
    if (!value.len)
        field_set(&value, "1");
    ik_anim_set(&cat_marker, cat);
    ik_anim_set(&from_marker, from[cat]);
    ik_anim_set(&to_marker, to[cat]);
}

static const struct unit_category *
category(void)
{
    return &unit_categories[cat];
}

// The answer, or why there is none, as text.
static int
convert(char *out, size_t cap, double *in_value)
{
    struct calc_env e = { .degrees = 0, .complex_ok = 0, .ans = A.ans };
    struct calc_status st;
    calc_num v;
    char msg[160];
    if (calc_eval(value.buf, &e, &v, &st)) {
        snprintf(out, cap, "%s", st.error == CALC_EMPTY ? "" : calc_message(&st, msg, sizeof msg));
        return st.error == CALC_EMPTY ? 0 : -1;
    }
    double r;
    *in_value = creal(v);
    if (unit_convert(category(), from[cat], to[cat], creal(v), &r, &st)) {
        snprintf(out, cap, "%s", calc_message(&st, msg, sizeof msg));
        return -1;
    }
    // 12 significant digits: the factors themselves are not known better.
    calc_format_real(r, 12, out, cap);
    return 1;
}

static void
draw_list(ik_canvas *c, int which, struct rect r)
{
    const struct unit_category *k = category();
    ik_well(c, r.x, r.y, r.w, r.h);
    r_lists[which] = r;
    int sel = which ? to[cat] : from[cat];
    ik_anim *m = which ? &to_marker : &from_marker;
    if (m->to != sel)
        ik_anim_to(m, sel, IK_DURATION_TRAVEL, IK_EASE_EMPHASIZED);
    int total = k->n * ROW_H, visible = r.h - 8;
    if (scroll[which] > total - visible)
        scroll[which] = total - visible;
    if (scroll[which] < 0)
        scroll[which] = 0;
    ik_clip(c, r.x + 2, r.y + 2, r.w - 4, r.h - 4);
    int y0 = r.y + 4 - scroll[which];
    // The selection travels between rows rather than jumping.
    int my = y0 + (int)(ik_anim_value(m) * ROW_H);
    ik_selection(c, r.x + 4, my, r.w - 8 - (total > visible ? 10 : 0), ROW_H, IK_RADIUS_MD, 1);
    for (int i = 0; i < k->n; i++) {
        int y = y0 + i * ROW_H;
        if (y + ROW_H < r.y || y > r.y + r.h)
            continue;
        if (list_hover == which && row_hover == i && i != sel)
            ik_rrect(c, r.x + 4, y, r.w - 8, ROW_H, IK_RADIUS_MD, IK_HOVER, IK_HOVER, 160);
        ik_text(c, IK_FONT_LABEL, r.x + 14, y + 19, k->units[i].name, i == sel ? IK_TEXT : IK_TEXT_2);
        const char *sym = k->units[i].symbol;
        int right = r.x + r.w - 14 - (total > visible ? 10 : 0);
        ik_text(c, IK_FONT_SMALL, right - ik_text_w(IK_FONT_SMALL, sym), y + 18, sym,
                i == sel ? IK_ACCENT_TEXT : IK_TEXT_3);
    }
    ik_unclip(c);
    if (total > visible)
        ik_scrollbar(c, r.x + r.w - 10, r.y + 4, r.h - 8, 1, total, visible, scroll[which]);
}

void
convert_paint(ik_canvas *c, struct rect area)
{
    init();
    // The categories, down the left.
    ik_fill(c, area.x, area.y, CAT_W, area.h, IK_SURFACE);
    ik_fill(c, area.x + CAT_W - 1, area.y, 1, area.h, IK_BORDER_SUBTLE);
    if (cat_marker.to != cat)
        ik_anim_to(&cat_marker, cat, IK_DURATION_TRAVEL, IK_EASE_EMPHASIZED);
    int cy = area.y + 12;
    ik_selection(c, area.x + 8, cy + (int)(ik_anim_value(&cat_marker) * 32), CAT_W - 16, 30, IK_RADIUS_MD, 1);
    for (int i = 0; i < unit_ncategories && i < MAXCAT; i++) {
        r_cats[i] = (struct rect){ area.x + 8, cy + i * 32, CAT_W - 16, 30 };
        if (cat_hover == i && i != cat)
            ik_rrect(c, r_cats[i].x, r_cats[i].y, r_cats[i].w, r_cats[i].h, IK_RADIUS_MD, IK_HOVER, IK_HOVER, 160);
        ik_text(c, IK_FONT_LABEL, r_cats[i].x + 12, r_cats[i].y + 20, unit_categories[i].name,
                i == cat ? IK_TEXT : IK_TEXT_2);
    }

    const struct unit_category *k = category();
    int x = area.x + CAT_W + 16, w = area.w - CAT_W - 32, y = area.y + 14;
    int half = (w - 12) / 2;
    // From: the value typed, its unit beside it.
    ik_text(c, IK_FONT_SMALL, x, y + 8, "FROM", IK_TEXT_3);
    ik_text(c, IK_FONT_SMALL, x + half + 12, y + 8, "TO", IK_TEXT_3);
    y += 16;
    struct rect in = { x, y, half, 56 };
    ik_well(c, in.x, in.y, in.w, in.h);
    ik_focus_ring(c, in.x, in.y, in.w, in.h, IK_RADIUS_MD);
    const char *fsym = k->units[from[cat]].symbol;
    int sw = ik_text_w(IK_FONT_LABEL, fsym);
    r_value = (struct rect){ in.x + 12, in.y + 10, in.w - 30 - sw, 36 };
    field_draw(c, &value, r_value, IK_FONT_BOLD, IK_TEXT, 1, 0);
    ik_text(c, IK_FONT_LABEL, in.x + in.w - 12 - sw, in.y + 33, fsym, IK_TEXT_3);

    // To: the answer, large, with its unit -- or what is wrong.
    struct rect out = { x + half + 12, y, w - half - 12, 56 };
    ik_well(c, out.x, out.y, out.w, out.h);
    char res[160];
    double v = 0;
    int ok = convert(res, sizeof res, &v);
    const char *tsym = k->units[to[cat]].symbol;
    int tw = ik_text_w(IK_FONT_LABEL, tsym);
    if (ok < 0) {
        draw_message(c, (struct rect){ out.x + 12, out.y + 6, out.w - 24, out.h - 12 }, res, IK_DANGER, 0);
    } else {
        const ik_font *f = fit_font(res, out.w - 34 - tw);
        char fit[160];
        ik_fit(f, res, out.w - 34 - tw, fit, sizeof fit);
        ik_text(c, f, out.x + 12, out.y + 38 + (f == IK_FONT_DISPLAY ? 4 : 0), fit, IK_TEXT);
        ik_text(c, IK_FONT_LABEL, out.x + out.w - 12 - tw, out.y + 33, tsym, IK_TEXT_3);
    }
    y += 66;
    // The pair, said once in words, and the swap.
    r_swap = (struct rect){ x + w - 70, y, 70, 28 };
    ik_control_key(c, &A.opt[4], r_swap.x, r_swap.y, r_swap.w, r_swap.h, "Swap", 0, 0);
    char one[64], line[200];
    double unit_value;
    struct calc_status st;
    if (!unit_convert(k, from[cat], to[cat], 1, &unit_value, &st)) {
        calc_format_real(unit_value, 10, one, sizeof one);
        snprintf(line, sizeof line, "1 %s = %s %s", fsym, one, tsym);
        char fit[200];
        ik_fit(IK_FONT_LABEL, line, w - 90, fit, sizeof fit);
        ik_text(c, IK_FONT_LABEL, x, y + 19, fit, IK_TEXT_2);
    }
    y += 40;
    int lh = area.y + area.h - 14 - y;
    draw_list(c, 0, (struct rect){ x, y, half, lh });
    draw_list(c, 1, (struct rect){ x + half + 12, y, w - half - 12, lh });
}

static int
list_row(int which, int x, int y)
{
    struct rect r = r_lists[which];
    if (!in_rect(r, x, y))
        return -1;
    int i = (y - r.y - 4 + scroll[which]) / ROW_H;
    return i >= 0 && i < category()->n ? i : -1;
}

int
convert_motion(ik_canvas *c, int x, int y)
{
    (void)c;
    int ch = -1, lh = -1, rh = -1;
    for (int i = 0; i < unit_ncategories && i < MAXCAT; i++)
        if (in_rect(r_cats[i], x, y))
            ch = i;
    for (int w = 0; w < 2; w++) {
        int r = list_row(w, x, y);
        if (r >= 0) {
            lh = w;
            rh = r;
        }
    }
    int changed = ch != cat_hover || lh != list_hover || rh != row_hover;
    cat_hover = ch;
    list_hover = lh;
    row_hover = rh;
    ik_control *over = in_rect(r_swap, x, y) ? &A.opt[4] : 0;
    if (over != A.hover) {
        control_hover(over);
        changed = 1;
    }
    return changed;
}

int
convert_press(ik_canvas *c, int x, int y, int button, int down)
{
    (void)c;
    if (button == 4 || button == 5) {
        for (int w = 0; w < 2; w++)
            if (down && in_rect(r_lists[w], x, y)) {
                scroll[w] += button == 4 ? -ROW_H * 2 : ROW_H * 2;
                return 1;
            }
        return 0;
    }
    if (button != 1)
        return 0;
    if (!down) {
        if (A.held) {
            ik_control_press(A.held, 0);
            A.held = 0;
        }
        return 1;
    }
    for (int i = 0; i < unit_ncategories && i < MAXCAT; i++)
        if (in_rect(r_cats[i], x, y)) {
            if (i != cat) {
                cat = i;
                scroll[0] = scroll[1] = 0;
                ik_anim_set(&from_marker, from[cat]);
                ik_anim_set(&to_marker, to[cat]);
            }
            return 1;
        }
    for (int w = 0; w < 2; w++) {
        int r = list_row(w, x, y);
        if (r >= 0) {
            if (w)
                to[cat] = r;
            else
                from[cat] = r;
            return 1;
        }
    }
    if (in_rect(r_swap, x, y)) {
        A.held = &A.opt[4];
        ik_control_press(A.held, 1);
        // The answer becomes the value, so swapping twice comes back.
        char res[160];
        double v;
        if (convert(res, sizeof res, &v) > 0)
            field_set(&value, res);
        int t = from[cat];
        from[cat] = to[cat];
        to[cat] = t;
        return 1;
    }
    if (in_rect(r_value, x, y)) {
        field_click(&value, r_value, IK_FONT_BOLD, x, 0);
        return 1;
    }
    return 0;
}

int
convert_key(KeySym ks, const char *text, int n, unsigned state)
{
    if (state & ControlMask)
        return 0;
    // Up and down move the "to" unit; with Shift, the "from" one.
    if (ks == XK_Up || ks == XK_Down) {
        int *sel = (state & ShiftMask) ? &from[cat] : &to[cat];
        int d = ks == XK_Up ? -1 : 1;
        if (*sel + d >= 0 && *sel + d < category()->n)
            *sel += d;
        return 1;
    }
    if (ks == XK_Page_Up || ks == XK_Page_Down) {
        int d = ks == XK_Page_Up ? -1 : 1;
        if (cat + d >= 0 && cat + d < unit_ncategories) {
            cat += d;
            scroll[0] = scroll[1] = 0;
        }
        return 1;
    }
    if (ks == XK_Escape) {
        field_set(&value, "");
        return 1;
    }
    return field_key(&value, ks, text, n, state);
}

void
convert_paste(const char *text)
{
    field_insert(&value, text);
}

void
convert_copy(void)
{
    char res[160];
    double v;
    if (convert(res, sizeof res, &v) > 0)
        app_copy(res);
}

void
convert_save(FILE *f)
{
    fprintf(f, "units.category=%s\n", unit_categories[cat].name);
    for (int i = 0; i < unit_ncategories && i < MAXCAT; i++)
        fprintf(f, "units.%d=%s|%s\n", i, unit_categories[i].units[from[i]].symbol,
                unit_categories[i].units[to[i]].symbol);
    fprintf(f, "units.value=%s\n", value.buf);
}

static int
unit_index(int c, const char *sym)
{
    for (int i = 0; i < unit_categories[c].n; i++)
        if (!strcmp(unit_categories[c].units[i].symbol, sym))
            return i;
    return -1;
}

void
convert_load(const char *key, const char *v)
{
    int i;
    defaults();
    if (!strcmp(key, "units.category")) {
        for (int k = 0; k < unit_ncategories; k++)
            if (!strcmp(unit_categories[k].name, v))
                cat = k;
    } else if (!strcmp(key, "units.value")) {
        field_set(&value, v);
    } else if (sscanf(key, "units.%d", &i) == 1 && i >= 0 && i < unit_ncategories && i < MAXCAT) {
        char a[32], b[32];
        const char *bar = strchr(v, '|');
        if (!bar)
            return;
        snprintf(a, sizeof a, "%.*s", (int)(bar - v), v);
        snprintf(b, sizeof b, "%s", bar + 1);
        int fa = unit_index(i, a), fb = unit_index(i, b);
        if (fa >= 0)
            from[i] = fa;
        if (fb >= 0)
            to[i] = fb;
    }
}
