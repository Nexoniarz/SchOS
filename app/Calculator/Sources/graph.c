// SPDX-License-Identifier: GPL-2.0-or-later
//
// Graphing: up to five functions of x on one plane. Drag to pan, the wheel
// (or + and -) to zoom about the pointer, the pointer to trace every curve at
// its x; where curves cross is found and listed.
//
// Each function is compiled once (calc_compile) and run for every column of
// pixels. Angles are in radians here, whatever Scientific is set to: a plane's
// x is a length, and sin(x) should have its period at 2pi.
#include "app.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NFUNC 5
#define MAXCROSS 24

static struct gfn {
    struct field f;
    struct calc_program prog;
    int ok;                     // compiles, and mentions something to draw
    char err[128];
} fns[NFUNC];

static int focus;               // the function being typed in
static ik_anim vx, vy, vlog;    // the view: centre, and log2 of pixels per unit
static struct rect r_plot, r_rows[NFUNC], r_fields[NFUNC], r_zoom_in, r_zoom_out, r_fit;
static int over_plot, mouse_x, mouse_y, dragging, drag_x, drag_y;
static double drag_cx, drag_cy;

static struct cross { double x, y; int a, b; } cross[MAXCROSS];
static int ncross;
static char cross_key[1024];    // what they were found for

static ik_rgb
fn_colour(int i)
{
    // From the theme: the accent and the status colours, so a person's
    // brand colour leads, and nothing is fixed here.
    switch (i) {
    case 0: return IK_ACCENT;
    case 1: return IK_SUCCESS;
    case 2: return IK_WARNING;
    case 3: return IK_DANGER;
    default: return ik_mix(IK_ACCENT, IK_DANGER, 1, 2);
    }
}

static void
compile(int i)
{
    struct gfn *g = &fns[i];
    struct calc_status st;
    g->ok = 0;
    g->err[0] = 0;
    if (!g->f.len)
        return;
    if (calc_compile(g->f.buf, 1, &g->prog, &st)) {
        char msg[160];
        calc_message(&st, msg, sizeof msg);
        snprintf(g->err, sizeof g->err, "%s", msg);
        return;
    }
    g->ok = 1;
}

void
graph_init(void)
{
    static int done;
    if (done)
        return;
    done = 1;
    for (int i = 0; i < NFUNC; i++)
        fns[i].f.pretty = 1;
    if (!fns[0].f.len && !fns[1].f.len) {
        field_set(&fns[0].f, "sin(x)");
        field_set(&fns[1].f, "x^2/4 - 1");
    }
    for (int i = 0; i < NFUNC; i++)
        compile(i);
    if (vlog.start_ms == 0 && vlog.to == 0)
        ik_anim_set(&vlog, 5.3);        // about 40 pixels to a unit
}

static double scale(void) { return exp2(ik_anim_value(&vlog)); }
static double x_at(int px) { return ik_anim_value(&vx) + (px - (r_plot.x + r_plot.w / 2.0)) / scale(); }
static double px_of(double x) { return r_plot.x + r_plot.w / 2.0 + (x - ik_anim_value(&vx)) * scale(); }
static double py_of(double y) { return r_plot.y + r_plot.h / 2.0 - (y - ik_anim_value(&vy)) * scale(); }

static int
eval_at(int i, double x, double *y)
{
    struct calc_env e = { .degrees = 0, .complex_ok = 0, .ans = A.ans, .x = x };
    struct calc_status st;
    calc_num v;
    if (calc_run(&fns[i].prog, &e, &v, &st))
        return 0;
    *y = creal(v);
    return isfinite(*y);
}

// --- crossings ---------------------------------------------------------------------------

static int
diff_at(int a, int b, double x, double *d)
{
    double ya, yb = 0;
    if (!eval_at(a, x, &ya) || (b >= 0 && !eval_at(b, x, &yb)))
        return 0;
    *d = ya - yb;
    return 1;
}

// Where two curves (or a curve and the x axis, b < 0) meet in the visible
// range: a change of sign between samples, closed in on by bisection, and
// kept only if the curves really meet there -- a pole also changes sign.
static void
find_crossings(int a, int b, double x0, double x1, int samples)
{
    double step = (x1 - x0) / samples, pd = 0, px = 0;
    int have = 0;
    for (int k = 0; k <= samples && ncross < MAXCROSS; k++) {
        double x = x0 + k * step, d;
        if (!diff_at(a, b, x, &d)) {
            have = 0;
            continue;
        }
        if (d == 0) {
            double y;
            eval_at(a, x, &y);
            cross[ncross++] = (struct cross){ x, y, a, b };
            have = 0;
            continue;
        }
        if (have && (pd < 0) != (d < 0)) {
            double lo = px, hi = x, dlo = pd;
            for (int it = 0; it < 80; it++) {
                double mid = (lo + hi) / 2, dm;
                if (!diff_at(a, b, mid, &dm))
                    break;
                if ((dm < 0) == (dlo < 0)) {
                    lo = mid;
                    dlo = dm;
                } else
                    hi = mid;
            }
            double xm = (lo + hi) / 2, dm, y;
            if (diff_at(a, b, xm, &dm) && eval_at(a, xm, &y) &&
                fabs(dm) < 1e-7 * fmax(1, fabs(y))) {
                // A crossing exactly on a sample was found above already.
                int dup = 0;
                for (int c = 0; c < ncross; c++)
                    if (cross[c].a == a && cross[c].b == b && fabs(cross[c].x - xm) < step / 2)
                        dup = 1;
                if (!dup)
                    cross[ncross++] = (struct cross){ xm, y, a, b };
            }
        }
        pd = d;
        px = x;
        have = 1;
    }
}

static void
update_crossings(void)
{
    char key[1024];
    int n = snprintf(key, sizeof key, "%.6g %.6g %.4g|", vx.to, vy.to, vlog.to);
    for (int i = 0; i < NFUNC && n < (int)sizeof key - 1; i++)
        n += snprintf(key + n, sizeof key - n, "%s|", fns[i].ok ? fns[i].f.buf : "");
    if (!strcmp(key, cross_key))
        return;
    snprintf(cross_key, sizeof cross_key, "%s", key);
    ncross = 0;
    double half = r_plot.w / 2.0 / exp2(vlog.to);
    double x0 = vx.to - half, x1 = vx.to + half;
    int samples = r_plot.w > 0 ? r_plot.w : 400;
    for (int a = 0; a < NFUNC; a++)
        for (int b = a + 1; b < NFUNC; b++)
            if (fns[a].ok && fns[b].ok)
                find_crossings(a, b, x0, x1, samples);
}

// --- drawing ------------------------------------------------------------------------------

static double
nice_step(double min_units)
{
    double base = pow(10, floor(log10(min_units)));
    for (int m = 1; m <= 10; m *= 2) {
        if (m == 4)
            m = 5;
        if (base * m >= min_units)
            return base * m;
    }
    return base * 10;
}

static void
grid(ik_canvas *c)
{
    struct rect p = r_plot;
    double s = scale(), step = nice_step(70 / s);
    double xmin = x_at(p.x), xmax = x_at(p.x + p.w);
    double ymax = ik_anim_value(&vy) + p.h / 2.0 / s, ymin = ik_anim_value(&vy) - p.h / 2.0 / s;
    // Minor lines at a fifth of a step, then the steps, then the axes.
    for (int pass = 0; pass < 2; pass++) {
        double st = pass ? step : step / 5;
        ik_rgb col = pass ? IK_BORDER : ik_mix(IK_BORDER_SUBTLE, IK_INSET, 1, 2);
        for (double k = ceil(xmin / st); k <= floor(xmax / st) && k - ceil(xmin / st) < 2000; k++) {
            int x = (int)lround(px_of(k * st));
            ik_fill(c, x, p.y, 1, p.h, col);
        }
        for (double k = ceil(ymin / st); k <= floor(ymax / st) && k - ceil(ymin / st) < 2000; k++) {
            int y = (int)lround(py_of(k * st));
            ik_fill(c, p.x, y, p.w, 1, col);
        }
    }
    int ax = (int)lround(px_of(0)), ay = (int)lround(py_of(0));
    if (ax >= p.x && ax < p.x + p.w)
        ik_fill(c, ax, p.y, 1, p.h, IK_BORDER_STRONG);
    if (ay >= p.y && ay < p.y + p.h)
        ik_fill(c, p.x, ay, p.w, 1, IK_BORDER_STRONG);
    // Numbers along the axes, or along the edge when an axis is out of view.
    int ly = ay < p.y + 4 ? p.y + 14 : ay > p.y + p.h - 18 ? p.y + p.h - 6 : ay + 14;
    for (double k = ceil(xmin / step); k <= floor(xmax / step) && k - ceil(xmin / step) < 400; k++) {
        if (k == 0)
            continue;
        char t[32];
        calc_format_real(k * step, 6, t, sizeof t);
        int x = (int)lround(px_of(k * step));
        ik_text(c, IK_FONT_SMALL, x + 3, ly, t, IK_TEXT_3);
    }
    int lx = ax < p.x + 4 ? p.x + 4 : ax > p.x + p.w - 40 ? p.x + p.w - 40 : ax + 4;
    for (double k = ceil(ymin / step); k <= floor(ymax / step) && k - ceil(ymin / step) < 400; k++) {
        if (k == 0)
            continue;
        char t[32];
        calc_format_real(k * step, 6, t, sizeof t);
        int y = (int)lround(py_of(k * step));
        ik_text(c, IK_FONT_SMALL, lx, y - 3, t, IK_TEXT_3);
    }
}

static void
curve(ik_canvas *c, int i)
{
    struct rect p = r_plot;
    ik_rgb col = fn_colour(i);
    double last = 0;
    int have = 0;
    for (int px = p.x; px < p.x + p.w; px++) {
        double y;
        if (!eval_at(i, x_at(px), &y)) {
            have = 0;
            continue;
        }
        double py = py_of(y);
        if (have) {
            int join = 1;
            // A jump of more than half the plot: a steep curve, or a pole?
            // The point half-way tells -- a curve passes between, a pole does not.
            if (fabs(py - last) > p.h / 2.0) {
                double ym;
                join = eval_at(i, x_at(px) - 0.5 / scale(), &ym);
                if (join) {
                    double pm = py_of(ym);
                    join = (pm - last) * (py - pm) >= 0;
                }
            }
            if (join) {
                double a = fmin(last, py), b = fmax(last, py);
                if (b >= p.y - 2 && a <= p.y + p.h + 2) {
                    a = fmax(a, p.y - 2);
                    b = fmin(b, p.y + p.h + 2);
                    int y0 = (int)floor(a), y1 = (int)ceil(b);
                    ik_fill(c, px - 1, y0, 2, y1 - y0 + 1, col);
                    // soft edges either side
                    for (int yy = y0; yy <= y1; yy++) {
                        ik_blend(c, px - 2, yy, col, 70);
                        ik_blend(c, px + 1, yy, col, 70);
                    }
                }
            }
        }
        last = py;
        have = 1;
    }
}

static void
dot(ik_canvas *c, int x, int y, ik_rgb col, int ring)
{
    ik_rrect(c, x - 5, y - 5, 11, 11, 5, ring ? IK_TEXT : col, ring ? IK_TEXT : col, 255);
    ik_rrect(c, x - 3, y - 3, 7, 7, 3, ring ? IK_INSET : col, ring ? IK_INSET : col, 255);
}

static void
coord(char *out, size_t cap, double x, double y)
{
    char a[32], b[32];
    calc_format_real(fabs(x) < 1e-12 ? 0 : x, 6, a, sizeof a);
    calc_format_real(fabs(y) < 1e-12 ? 0 : y, 6, b, sizeof b);
    snprintf(out, cap, "(%s, %s)", a, b);
}

static void
draw_panel(ik_canvas *c, struct rect area)
{
    int pw = 268;
    ik_fill(c, area.x, area.y, pw, area.h, IK_SURFACE);
    ik_fill(c, area.x + pw - 1, area.y, 1, area.h, IK_BORDER_SUBTLE);
    int y = area.y + 14;
    ik_text(c, IK_FONT_SMALL, area.x + 16, y + 6, "FUNCTIONS", IK_TEXT_3);
    y += 16;
    for (int i = 0; i < NFUNC; i++) {
        struct rect row = { area.x + 12, y, pw - 24, 48 };
        r_rows[i] = row;
        ik_rgb col = fn_colour(i);
        ik_rrect(c, row.x + 2, row.y + 10, 10, 10, IK_RADIUS_SM, col, col, fns[i].ok ? 255 : 90);
        char lab[8];
        snprintf(lab, sizeof lab, "y%d", i + 1);
        ik_text(c, IK_FONT_SMALL, row.x + 18, row.y + 19, lab, IK_TEXT_3);
        struct rect well = { row.x + 38, row.y + 1, row.w - 38, 28 };
        ik_well(c, well.x, well.y, well.w, well.h);
        if (focus == i)
            ik_focus_ring(c, well.x, well.y, well.w, well.h, IK_RADIUS_MD);
        r_fields[i] = (struct rect){ well.x + 8, well.y + 2, well.w - 16, well.h - 4 };
        field_draw(c, &fns[i].f, r_fields[i], IK_FONT_LABEL, IK_TEXT, focus == i, 0);
        if (fns[i].err[0]) {
            char fit[128];
            ik_fit(IK_FONT_SMALL, fns[i].err, well.w, fit, sizeof fit);
            ik_text(c, IK_FONT_SMALL, well.x, row.y + 42, fit, IK_DANGER);
        }
        y += 50;
    }
    y += 6;
    ik_separator(c, area.x + 16, y, pw - 32, 0);
    y += 18;
    // Trace: every curve at the pointer's x.
    ik_text(c, IK_FONT_SMALL, area.x + 16, y, "TRACE", IK_TEXT_3);
    y += 18;
    if (over_plot) {
        double x = x_at(mouse_x);
        char t[64], v[32];
        calc_format_real(fabs(x) < 1e-12 ? 0 : x, 8, v, sizeof v);
        snprintf(t, sizeof t, "x = %s", v);
        ik_text(c, IK_FONT_MONO, area.x + 16, y, t, IK_TEXT);
        y += 17;
        for (int i = 0; i < NFUNC; i++) {
            if (!fns[i].ok)
                continue;
            double fy;
            if (eval_at(i, x, &fy))
                calc_format_real(fabs(fy) < 1e-12 ? 0 : fy, 8, v, sizeof v);
            else
                snprintf(v, sizeof v, "undefined");
            snprintf(t, sizeof t, "y%d = %s", i + 1, v);
            ik_text(c, IK_FONT_MONO, area.x + 16, y, t, fn_colour(i));
            y += 17;
        }
    } else {
        ik_text(c, IK_FONT_SMALL, area.x + 16, y, "Point at the graph", IK_TEXT_3);
        y += 17;
    }
    y += 10;
    if (y < area.y + area.h - 40) {
        ik_text(c, IK_FONT_SMALL, area.x + 16, y, "INTERSECTIONS", IK_TEXT_3);
        y += 18;
        if (!ncross)
            ik_text(c, IK_FONT_SMALL, area.x + 16, y, "None in view", IK_TEXT_3);
        for (int k = 0; k < ncross && y < area.y + area.h - 8; k++) {
            char t[80], p[64];
            coord(p, sizeof p, cross[k].x, cross[k].y);
            snprintf(t, sizeof t, "y%d \xc3\x97 y%d  %s", cross[k].a + 1, cross[k].b + 1, p);
            char fit[80];
            ik_fit(IK_FONT_MONO, t, pw - 32, fit, sizeof fit);
            ik_text(c, IK_FONT_MONO, area.x + 16, y, fit, IK_TEXT_2);
            y += 17;
        }
    }
}

void
graph_paint(ik_canvas *c, struct rect area)
{
    graph_init();
    draw_panel(c, area);
    r_plot = (struct rect){ area.x + 268, area.y, area.w - 268, area.h };
    struct rect p = r_plot;
    ik_fill(c, p.x, p.y, p.w, p.h, IK_INSET);
    ik_clip(c, p.x, p.y, p.w, p.h);
    grid(c);
    for (int i = 0; i < NFUNC; i++)
        if (fns[i].ok)
            curve(c, i);
    update_crossings();
    for (int k = 0; k < ncross; k++)
        dot(c, (int)lround(px_of(cross[k].x)), (int)lround(py_of(cross[k].y)), IK_TEXT, 1);
    // The trace: a hairline at the pointer, a dot on every curve, and the
    // coordinates of the one nearest the pointer beside it.
    if (over_plot && !dragging) {
        ik_fill(c, mouse_x, p.y, 1, p.h, ik_mix(IK_BORDER_STRONG, IK_INSET, 1, 3));
        double x = x_at(mouse_x);
        int best = -1;
        double bestd = 1e9, besty = 0;
        for (int i = 0; i < NFUNC; i++) {
            double y;
            if (!fns[i].ok || !eval_at(i, x, &y))
                continue;
            double py = py_of(y);
            if (py < p.y - 6 || py > p.y + p.h + 6)
                continue;
            dot(c, mouse_x, (int)lround(py), fn_colour(i), 0);
            if (fabs(py - mouse_y) < bestd) {
                bestd = fabs(py - mouse_y);
                best = i;
                besty = y;
            }
        }
        if (best >= 0) {
            char t[64];
            coord(t, sizeof t, x, besty);
            int tw = ik_text_w(IK_FONT_SMALL, t) + 14, ty = (int)lround(py_of(besty)) - 30;
            int tx = mouse_x + 10 + tw > p.x + p.w ? mouse_x - 10 - tw : mouse_x + 10;
            if (ty < p.y + 4)
                ty = (int)lround(py_of(besty)) + 12;
            ik_elevation(c, tx, ty, tw, 20, IK_RADIUS_MD, 2);
            ik_rrect(c, tx, ty, tw, 20, IK_RADIUS_MD, IK_ELEVATED, IK_ELEVATED, 255);
            ik_text(c, IK_FONT_SMALL, tx + 7, ty + 14, t, IK_TEXT);
        }
    }
    ik_unclip(c);
    // Zoom and fit, floating at the plot's corner.
    int bx = p.x + p.w - 12;
    r_fit = (struct rect){ bx - 44, p.y + 12, 44, 28 };
    r_zoom_in = (struct rect){ bx - 44 - 6 - 30, p.y + 12, 30, 28 };
    r_zoom_out = (struct rect){ r_zoom_in.x - 6 - 30, p.y + 12, 30, 28 };
    ik_control_key(c, &A.opt[1], r_zoom_out.x, r_zoom_out.y, r_zoom_out.w, r_zoom_out.h, "-", 0, 0);
    ik_control_key(c, &A.opt[2], r_zoom_in.x, r_zoom_in.y, r_zoom_in.w, r_zoom_in.h, "+", 0, 0);
    ik_control_key(c, &A.opt[3], r_fit.x, r_fit.y, r_fit.w, r_fit.h, "Fit", 0, 0);
}

// --- the view moving ----------------------------------------------------------------------------

static void
zoom_about(double factor, int px, int py)
{
    double s0 = exp2(vlog.to), s1 = s0 * factor;
    double l = log2(s1);
    if (l < -20 || l > 40)
        return;
    // The point under the pointer stays under it.
    double cx = vx.to, cy = vy.to;
    double ux = cx + (px - (r_plot.x + r_plot.w / 2.0)) / s0;
    double uy = cy - (py - (r_plot.y + r_plot.h / 2.0)) / s0;
    ik_anim_to(&vx, ux + (cx - ux) * s0 / s1, IK_DURATION_NORMAL, IK_EASE_STANDARD);
    ik_anim_to(&vy, uy + (cy - uy) * s0 / s1, IK_DURATION_NORMAL, IK_EASE_STANDARD);
    ik_anim_to(&vlog, l, IK_DURATION_NORMAL, IK_EASE_STANDARD);
}

static void
fit_view(void)
{
    ik_anim_to(&vx, 0, IK_DURATION_SLOW, IK_EASE_EMPHASIZED);
    ik_anim_to(&vy, 0, IK_DURATION_SLOW, IK_EASE_EMPHASIZED);
    ik_anim_to(&vlog, 5.3, IK_DURATION_SLOW, IK_EASE_EMPHASIZED);
}

int
graph_motion(ik_canvas *c, int x, int y, unsigned state)
{
    (void)c;
    mouse_x = x;
    mouse_y = y;
    if (dragging && (state & Button1Mask)) {
        double s = scale();
        ik_anim_set(&vx, drag_cx - (x - drag_x) / s);
        ik_anim_set(&vy, drag_cy + (y - drag_y) / s);
        return 1;
    }
    int was = over_plot;
    over_plot = in_rect(r_plot, x, y) && !in_rect(r_fit, x, y) && !in_rect(r_zoom_in, x, y) &&
                !in_rect(r_zoom_out, x, y);
    ik_control *over = in_rect(r_fit, x, y) ? &A.opt[3] : in_rect(r_zoom_in, x, y) ? &A.opt[2]
                     : in_rect(r_zoom_out, x, y) ? &A.opt[1] : 0;
    if (over != A.hover)
        control_hover(over);
    (void)was;
    return 1;                   // the trace follows the pointer
}

int
graph_press(ik_canvas *c, int x, int y, int button, int down)
{
    (void)c;
    if (button == 4 || button == 5) {
        if (down && in_rect(r_plot, x, y))
            zoom_about(button == 4 ? 1.25 : 0.8, x, y);
        return down;
    }
    if (button != 1)
        return 0;
    if (!down) {
        dragging = 0;
        if (A.held) {
            ik_control_press(A.held, 0);
            A.held = 0;
        }
        return 1;
    }
    for (int i = 0; i < NFUNC; i++)
        if (in_rect(r_rows[i], x, y)) {
            focus = i;
            if (in_rect(r_fields[i], x, y))
                field_click(&fns[i].f, r_fields[i], IK_FONT_LABEL, x, 0);
            return 1;
        }
    struct rect cx = { r_plot.x + r_plot.w / 2, r_plot.y + r_plot.h / 2, 0, 0 };
    if (in_rect(r_fit, x, y)) {
        A.held = &A.opt[3];
        ik_control_press(A.held, 1);
        fit_view();
        return 1;
    }
    if (in_rect(r_zoom_in, x, y) || in_rect(r_zoom_out, x, y)) {
        int in = in_rect(r_zoom_in, x, y);
        A.held = &A.opt[in ? 2 : 1];
        ik_control_press(A.held, 1);
        zoom_about(in ? 1.5 : 1 / 1.5, cx.x, cx.y);
        return 1;
    }
    if (in_rect(r_plot, x, y)) {
        dragging = 1;
        drag_x = x;
        drag_y = y;
        drag_cx = ik_anim_value(&vx);
        drag_cy = ik_anim_value(&vy);
        ik_anim_set(&vx, drag_cx);
        ik_anim_set(&vy, drag_cy);
        ik_anim_set(&vlog, ik_anim_value(&vlog));
        return 1;
    }
    return 0;
}

int
graph_key(KeySym ks, const char *text, int n, unsigned state)
{
    if (state & ControlMask)
        return 0;
    if (ks == XK_Up || ks == XK_Down || ks == XK_Tab || ks == XK_ISO_Left_Tab ||
        ks == XK_Return || ks == XK_KP_Enter) {
        int back = ks == XK_Up || ks == XK_ISO_Left_Tab || ((state & ShiftMask) && ks == XK_Tab);
        focus = (focus + (back ? NFUNC - 1 : 1)) % NFUNC;
        return 1;
    }
    if (ks == XK_Escape) {
        field_clear(&fns[focus].f);
        compile(focus);
        return 1;
    }
    // + and - zoom when there is nothing being typed in to take them.
    if (field_key(&fns[focus].f, ks, text, n, state)) {
        compile(focus);
        return 1;
    }
    return 0;
}

void
graph_paste(const char *text)
{
    field_insert(&fns[focus].f, text);
    compile(focus);
}

void
graph_copy(void)
{
    app_copy(fns[focus].f.buf);
}

void
graph_save(FILE *f)
{
    for (int i = 0; i < NFUNC; i++)
        fprintf(f, "graph.y%d=%s\n", i + 1, fns[i].f.buf);
    fprintf(f, "graph.view=%.17g %.17g %.17g\n", vx.to, vy.to, vlog.to);
}

void
graph_load(const char *key, const char *value)
{
    int i;
    double a, b, l;
    if (sscanf(key, "graph.y%d", &i) == 1 && i >= 1 && i <= NFUNC) {
        fns[i - 1].f.pretty = 1;
        field_set(&fns[i - 1].f, value);
    } else if (!strcmp(key, "graph.view") && sscanf(value, "%lf %lf %lf", &a, &b, &l) == 3 &&
               isfinite(a) && isfinite(b) && l > -20 && l < 40) {
        ik_anim_set(&vx, a);
        ik_anim_set(&vy, b);
        ik_anim_set(&vlog, l);
    }
}
