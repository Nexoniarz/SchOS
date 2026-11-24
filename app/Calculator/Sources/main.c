// SPDX-License-Identifier: GPL-2.0-or-later
//
// Calculator: Standard, Scientific, Programmer, Graphing and Units in one
// window that reshapes itself for each. See app.h for how it is put together
// and engine.h for the mathematics.
#include "app.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

struct app A;

static const char *const mode_names[NMODES] = { "Standard", "Scientific", "Programmer", "Graphing", "Units" };
static const char *const mode_short[NMODES] = { "Std", "Sci", "Prog", "Graph", "Units" };

// Each mode's own size, and the least it can be.
static const int mode_size[NMODES][2] = {
    { 340, 500 }, { 700, 500 }, { 620, 700 }, { 900, 580 }, { 720, 520 },
};
static const int mode_min[NMODES][2] = {
    { 300, 460 }, { 620, 460 }, { 560, 660 }, { 680, 460 }, { 600, 440 },
};

static int seg_xs[NMODES + 1];
static int seg_y = 10, seg_h = 28;
static int req_w, req_h, min_pending;

int
toolbar_height(void)
{
    return 48;
}

// --- things the modes share --------------------------------------------------------------

const ik_font *
fit_font(const char *s, int w)
{
    if (ik_text_w(IK_FONT_DISPLAY, s) <= w)
        return IK_FONT_DISPLAY;
    if (ik_text_w(IK_FONT_BOLD, s) <= w)
        return IK_FONT_BOLD;
    return IK_FONT_LABEL;
}

// A sentence in r: one line if it fits, two if not, then cut.
void
draw_message(ik_canvas *c, struct rect r, const char *s, ik_rgb ink, int align_right)
{
    const ik_font *f = IK_FONT_BOLD;
    int asc = ik_font_ascent(f);
    if (ik_text_w(f, s) <= r.w) {
        int x = align_right ? r.x + r.w - ik_text_w(f, s) : r.x;
        ik_text(c, f, x, r.y + r.h - 12, s, ink);
        return;
    }
    // Break at the last space that lets the first line fit.
    char a[256], b[256];
    const char *cut = 0;
    for (const char *p = s; *p; p++)
        if (*p == ' ') {
            snprintf(a, sizeof a, "%.*s", (int)(p - s), s);
            if (ik_text_w(f, a) <= r.w)
                cut = p;
        }
    if (!cut) {
        ik_fit(f, s, r.w, a, sizeof a);
        ik_text(c, f, align_right ? r.x + r.w - ik_text_w(f, a) : r.x, r.y + r.h - 12, a, ink);
        return;
    }
    snprintf(a, sizeof a, "%.*s", (int)(cut - s), s);
    char rest[256];
    snprintf(rest, sizeof rest, "%s", cut + 1);
    ik_fit(f, rest, r.w, b, sizeof b);
    int y2 = r.y + r.h - 8, y1 = y2 - asc - 5;
    ik_text(c, f, align_right ? r.x + r.w - ik_text_w(f, a) : r.x, y1, a, ink);
    ik_text(c, f, align_right ? r.x + r.w - ik_text_w(f, b) : r.x, y2, b, ink);
}

void
control_hover(ik_control *k)
{
    if (A.hover)
        ik_control_hover(A.hover, 0);
    if (k)
        ik_control_hover(k, 1);
    A.hover = k;
}

// A key the keyboard pressed: down at once, then back up.
void
flash(ik_control *k)
{
    ik_anim_set(&k->sink, 1);
    ik_anim_to(&k->sink, 0, IK_DURATION_QUICK, IK_EASE_STANDARD);
}

// --- where things are kept (XDG) -----------------------------------------------------------

static void
xdg_path(const char *var, const char *fallback, const char *name, char *out, size_t cap)
{
    const char *base = getenv(var), *home = getenv("HOME");
    char dir[512];
    if (base && *base == '/')
        snprintf(dir, sizeof dir, "%s/schos", base);
    else
        snprintf(dir, sizeof dir, "%s/%s/schos", home && *home ? home : "/tmp", fallback);
    snprintf(out, cap, "%s/%s", dir, name);
}

static void
mkdirs(const char *path)
{
    char p[512];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++)
        if (*s == '/') {
            *s = 0;
            if (mkdir(p, 0755) && errno != EEXIST)
                return;
            *s = '/';
        }
}

// The history in $XDG_STATE_HOME/schos/calculator-history, a line each:
// base (0 outside Programmer), the expression, the result, tab-separated.
static void
history_save(void)
{
    char path[512];
    xdg_path("XDG_STATE_HOME", ".local/state", "calculator-history", path, sizeof path);
    mkdirs(path);
    FILE *f = fopen(path, "w");
    if (!f)
        return;
    for (int i = 0; i < A.nhist; i++)
        fprintf(f, "%d\t%s\t%s\n", A.hist[i].programmer, A.hist[i].expr, A.hist[i].result);
    fclose(f);
}

static void
history_load(void)
{
    char path[512], line[FIELD_MAX + 200];
    xdg_path("XDG_STATE_HOME", ".local/state", "calculator-history", path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    while (fgets(line, sizeof line, f) && A.nhist < HIST_MAX) {
        line[strcspn(line, "\n")] = 0;
        char *t1 = strchr(line, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : 0;
        if (!t2)
            continue;
        *t1 = *t2 = 0;
        struct hist *h = &A.hist[A.nhist++];
        h->programmer = atoi(line);
        snprintf(h->expr, sizeof h->expr, "%s", t1 + 1);
        snprintf(h->result, sizeof h->result, "%s", t2 + 1);
    }
    fclose(f);
}

void
app_history_add(int programmer, const char *expr, const char *result)
{
    if (A.nhist == HIST_MAX) {
        memmove(A.hist, A.hist + 1, sizeof A.hist[0] * (HIST_MAX - 1));
        A.nhist--;
    }
    struct hist *h = &A.hist[A.nhist++];
    h->programmer = programmer;
    snprintf(h->expr, sizeof h->expr, "%s", expr);
    snprintf(h->result, sizeof h->result, "%s", result);
    history_save();
}

// Settings in $XDG_CONFIG_HOME/schos/calculator.conf: the mode, each mode's
// size and choices, the functions graphed and the units converted.
void
app_save(void)
{
    char path[512];
    xdg_path("XDG_CONFIG_HOME", ".config", "calculator.conf", path, sizeof path);
    mkdirs(path);
    FILE *f = fopen(path, "w");
    if (!f)
        return;
    fprintf(f, "# Calculator's settings, written when it closes.\n");
    fprintf(f, "mode=%s\n", mode_names[A.mode]);
    for (int m = 0; m < NMODES; m++)
        fprintf(f, "size.%s=%dx%d\n", mode_names[m], A.size[m][0], A.size[m][1]);
    fprintf(f, "angles=%s\ncomplex=%d\n", A.degrees ? "degrees" : "radians", A.complex_ok);
    fprintf(f, "programmer=%d %s %d\n", A.prog.bits, A.prog.is_signed ? "signed" : "unsigned", A.prog.base);
    graph_save(f);
    convert_save(f);
    fclose(f);
    history_save();
}

static void
settings_load(void)
{
    char path[512], line[512];
    xdg_path("XDG_CONFIG_HOME", ".config", "calculator.conf", path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq)
            continue;
        *eq = 0;
        const char *k = line, *v = eq + 1;
        int a, b;
        char s[16];
        if (!strcmp(k, "mode")) {
            for (int m = 0; m < NMODES; m++)
                if (!strcmp(v, mode_names[m]))
                    A.mode = m;
        } else if (!strncmp(k, "size.", 5) && sscanf(v, "%dx%d", &a, &b) == 2) {
            for (int m = 0; m < NMODES; m++)
                if (!strcmp(k + 5, mode_names[m]) && a >= mode_min[m][0] && b >= mode_min[m][1] &&
                    a < 8000 && b < 8000) {
                    A.size[m][0] = a;
                    A.size[m][1] = b;
                }
        } else if (!strcmp(k, "angles")) {
            A.degrees = !strcmp(v, "degrees");
        } else if (!strcmp(k, "complex")) {
            A.complex_ok = atoi(v) != 0;
        } else if (!strcmp(k, "programmer") && sscanf(v, "%d %15s %d", &a, s, &b) == 3) {
            if (a == 8 || a == 16 || a == 32 || a == 64)
                A.prog.bits = a;
            A.prog.is_signed = !strcmp(s, "signed");
            if (b == 2 || b == 8 || b == 10 || b == 16)
                A.prog.base = b;
        } else if (!strncmp(k, "graph.", 6)) {
            graph_load(k, v);
        } else if (!strncmp(k, "units.", 6)) {
            convert_load(k, v);
        }
    }
    fclose(f);
}

// --- the clipboard -------------------------------------------------------------------------------

static char clip[1024];
static Atom A_CLIPBOARD, A_UTF8, A_TARGETS, A_PASTE;

void
app_copy(const char *text)
{
    if (!text || !*text)
        return;
    snprintf(clip, sizeof clip, "%s", text);
    XSetSelectionOwner(A.dpy, A_CLIPBOARD, A.win->win, CurrentTime);
}

void
app_paste(void)
{
    XConvertSelection(A.dpy, A_CLIPBOARD, A_UTF8, A_PASTE, A.win->win, CurrentTime);
}

static void
answer(XSelectionRequestEvent *rq)
{
    XSelectionEvent ev = { .type = SelectionNotify, .display = rq->display, .requestor = rq->requestor,
                           .selection = rq->selection, .target = rq->target, .property = None,
                           .time = rq->time };
    Atom prop = rq->property ? rq->property : rq->target;
    if (rq->target == A_TARGETS) {
        Atom t[3] = { A_TARGETS, A_UTF8, XA_STRING };
        XChangeProperty(A.dpy, rq->requestor, prop, XA_ATOM, 32, PropModeReplace, (unsigned char *)t, 3);
        ev.property = prop;
    } else if (rq->target == A_UTF8 || rq->target == XA_STRING) {
        XChangeProperty(A.dpy, rq->requestor, prop, rq->target, 8, PropModeReplace,
                        (unsigned char *)clip, (int)strlen(clip));
        ev.property = prop;
    }
    XSendEvent(A.dpy, rq->requestor, False, 0, (XEvent *)&ev);
}

static void
pasted(XSelectionEvent *ev)
{
    if (ev->property == None)
        return;
    Atom type;
    int fmt;
    unsigned long n, left;
    unsigned char *data = 0;
    if (XGetWindowProperty(A.dpy, A.win->win, ev->property, 0, 1024, True, AnyPropertyType,
                           &type, &fmt, &n, &left, &data) != Success || !data)
        return;
    if (fmt == 8) {
        char text[FIELD_MAX];
        snprintf(text, sizeof text, "%.*s", (int)n, (char *)data);
        // A number copied from somewhere else may carry thousands separators
        // or a trailing newline; the newline goes, the rest is the engine's to read.
        if (A.mode == MODE_GRAPH)
            graph_paste(text);
        else if (A.mode == MODE_UNITS)
            convert_paste(text);
        else
            keypad_paste(text);
    }
    XFree(data);
}

// --- modes, and the window reshaping between them ------------------------------------------

void
app_set_mode(enum mode m)
{
    if (m == A.mode)
        return;
    if (A.hover)
        control_hover(0);
    A.held = 0;
    A.mode = m;
    A.hist_open = 0;
    ik_anim_set(&A.hist_slide, 0);
    ik_canvas *c = &A.win->canvas;
    A.from_w = c->w;
    A.from_h = c->h;
    A.to_w = A.size[m][0];
    A.to_h = A.size[m][1];
    // While it grows or shrinks, the window may be smaller than either mode's
    // least; the new least is said once it is there.
    int mw = mode_min[m][0] < c->w ? mode_min[m][0] : c->w;
    int mh = mode_min[m][1] < c->h ? mode_min[m][1] : c->h;
    ik_window_min_size(A.win, mw < 200 ? 200 : mw, mh < 200 ? 200 : mh);
    min_pending = 1;
    ik_anim_set(&A.morph, 0);
    ik_anim_to(&A.morph, 1, IK_DURATION_SLOW, IK_EASE_EMPHASIZED);
    ik_anim_set(&A.reveal, 0);
    ik_anim_to(&A.reveal, 1, IK_DURATION_NORMAL, IK_EASE_ENTRANCE);
    if (m == MODE_PROGRAMMER || m == MODE_STANDARD || m == MODE_SCIENTIFIC) {
        if (m == MODE_PROGRAMMER)
            keypad_prog_setup();
        // Programmer and the others read numbers differently: a mode starts
        // with a clean display rather than an expression the other wrote.
        field_clear(&A.expr);
        A.fresh = 0;
        A.result[0] = 0;
        A.shown_expr[0] = 0;
        A.result_error = 0;
        A.wrapped = 0;
        A.prog_value = 0;
        A.prog_valid = 1;
    }
}

static void
morph_step(ik_canvas *c)
{
    double t = ik_anim_value(&A.morph);
    if (ik_anim_running(&A.morph) || (min_pending && t >= 1)) {
        int w = (int)lround(A.from_w + (A.to_w - A.from_w) * t);
        int h = (int)lround(A.from_h + (A.to_h - A.from_h) * t);
        if (w != req_w || h != req_h) {
            XResizeWindow(A.dpy, A.win->win, (unsigned)w, (unsigned)h);
            req_w = w;
            req_h = h;
        }
        if (t >= 1 && min_pending) {
            ik_window_min_size(A.win, mode_min[A.mode][0], mode_min[A.mode][1]);
            min_pending = 0;
        }
    } else if (!min_pending) {
        // At rest: the size the person gives a mode is the one it comes back at.
        A.size[A.mode][0] = c->w;
        A.size[A.mode][1] = c->h;
        req_w = c->w;
        req_h = c->h;
    }
}

static void
paint(ik_canvas *c, void *state)
{
    (void)state;
    morph_step(c);
    ik_fill(c, 0, 0, c->w, c->h, IK_BODY);
    int th = toolbar_height();
    ik_toolbar(c, 0, 0, c->w, th);
    // The modes, as Icyus's tabs: the marker travels to the one chosen. Short
    // names when the window is narrow (Standard is meant to be).
    int full = 0;
    for (int m = 0; m < NMODES; m++)
        full += ik_text_w(IK_FONT_LABEL, mode_names[m]) + 24;
    const char *const *labels = full + 32 <= c->w ? mode_names : mode_short;
    int total = 0;
    for (int m = 0; m < NMODES; m++)
        total += ik_text_w(IK_FONT_LABEL, labels[m]) + 24;
    int sx = (c->w - total - 4) / 2;
    if (sx < 14)
        sx = 14;
    ik_segments_moving(c, sx, seg_y, seg_h, labels, NMODES, A.mode, &A.mode_marker, seg_xs);

    struct rect area = { 0, th, c->w, c->h - th };
    ik_clip(c, area.x, area.y, area.w, area.h);
    switch (A.mode) {
    case MODE_GRAPH: graph_paint(c, area); break;
    case MODE_UNITS: convert_paint(c, area); break;
    default: keypad_paint(c, area); break;
    }
    // A mode arriving fades up out of the window's own surface.
    double rv = ik_anim_value(&A.reveal);
    if (rv < 0.999)
        ik_rrect(c, area.x, area.y, area.w, area.h, 0, IK_BODY, IK_BODY, (int)((1 - rv) * 255));
    ik_unclip(c);
}

static int
mode_at(int x, int y)
{
    if (y < seg_y || y >= seg_y + seg_h)
        return -1;
    for (int m = 0; m < NMODES; m++)
        if (x >= seg_xs[m] && x < seg_xs[m + 1])
            return m;
    return -1;
}

static int
input(ik_window *w, XEvent *e, void *state)
{
    (void)state;
    ik_canvas *c = &w->canvas;
    switch (e->type) {
    case SelectionRequest:
        answer(&e->xselectionrequest);
        return 0;
    case SelectionNotify:
        pasted(&e->xselection);
        return 1;
    case LeaveNotify:
        if (A.hover) {
            control_hover(0);
            return 1;
        }
        return A.mode == MODE_GRAPH ? graph_motion(c, -1, -1, 0) : 0;
    case MotionNotify: {
        int x = e->xmotion.x, y = e->xmotion.y;
        if (y < toolbar_height() && !(e->xmotion.state & Button1Mask)) {
            if (A.hover) {
                control_hover(0);
                return 1;
            }
            return 0;
        }
        switch (A.mode) {
        case MODE_GRAPH: return graph_motion(c, x, y, e->xmotion.state);
        case MODE_UNITS: return convert_motion(c, x, y);
        default: return keypad_motion(c, x, y);
        }
    }
    case ButtonPress:
    case ButtonRelease: {
        int x = e->xbutton.x, y = e->xbutton.y, b = (int)e->xbutton.button, down = e->type == ButtonPress;
        if (down && b == 1) {
            int m = mode_at(x, y);
            if (m >= 0) {
                app_set_mode(m);
                return 1;
            }
        }
        if (b == 2 && down) {           // the middle button pastes, as everywhere in X
            app_paste();
            return 0;
        }
        switch (A.mode) {
        case MODE_GRAPH: return graph_press(c, x, y, b, down);
        case MODE_UNITS: return convert_press(c, x, y, b, down);
        default:
            if (b == 4 || b == 5)
                return down && keypad_wheel(x, y, b == 4 ? -1 : 1);
            return b == 1 && keypad_press(c, x, y, down);
        }
    }
    case KeyPress: {
        char text[16];
        KeySym ks;
        int n = XLookupString(&e->xkey, text, sizeof text - 1, &ks, 0);
        if (n < 0)
            n = 0;
        text[n] = 0;
        unsigned st = e->xkey.state;
        if (st & ControlMask) {
            KeySym k = XLookupKeysym(&e->xkey, 0);
            if (k >= XK_1 && k <= XK_5) {
                app_set_mode((enum mode)(k - XK_1));
                return 1;
            }
            if (k == XK_c || k == XK_x) {
                if (A.mode == MODE_GRAPH) graph_copy();
                else if (A.mode == MODE_UNITS) convert_copy();
                else keypad_copy((st & ShiftMask) != 0);
                return 0;
            }
            if (k == XK_v) {
                app_paste();
                return 0;
            }
            if (k == XK_h && A.mode <= MODE_PROGRAMMER) {
                A.hist_open = !A.hist_open;
                A.hist_scroll = 0;
                ik_anim_to(&A.hist_slide, A.hist_open, IK_DURATION_NORMAL,
                           A.hist_open ? IK_EASE_ENTRANCE : IK_EASE_EXIT);
                return 1;
            }
            if (k == XK_d && A.mode == MODE_SCIENTIFIC) {
                A.degrees = !A.degrees;
                return 1;
            }
        }
        if (ks == XK_Insert && (st & ShiftMask)) {
            app_paste();
            return 0;
        }
        switch (A.mode) {
        case MODE_GRAPH: return graph_key(ks, text, n, st);
        case MODE_UNITS: return convert_key(ks, text, n, st);
        default: return keypad_key(ks, text, n, st);
        }
    }
    }
    return 0;
}

int
main(int argc, char **argv)
{
    Display *dpy = ik_open_display("Calculator");
    if (!dpy)
        return 1;
    A.dpy = dpy;
    A.degrees = 1;
    A.prog = (struct prog_env){ .bits = 64, .is_signed = 1, .base = 10 };
    A.prog_valid = 1;
    A.expr.pretty = 1;
    for (int m = 0; m < NMODES; m++) {
        A.size[m][0] = mode_size[m][0];
        A.size[m][1] = mode_size[m][1];
    }
    settings_load();
    history_load();
    // `Calculator --mode Programmer`, or just the name: open in that mode.
    for (int i = 1; i < argc; i++)
        for (int m = 0; m < NMODES; m++)
            if (!strcasecmp(argv[i], mode_names[m]) || !strcasecmp(argv[i], mode_short[m]))
                A.mode = m;
    A_CLIPBOARD = XInternAtom(dpy, "CLIPBOARD", False);
    A_UTF8 = XInternAtom(dpy, "UTF8_STRING", False);
    A_TARGETS = XInternAtom(dpy, "TARGETS", False);
    A_PASTE = XInternAtom(dpy, "SCHOS_CALCULATOR_PASTE", False);

    A.win = ik_window_new(dpy, "Calculator", "Calculator", A.size[A.mode][0], A.size[A.mode][1]);
    ik_window_min_size(A.win, mode_min[A.mode][0], mode_min[A.mode][1]);
    ik_anim_set(&A.mode_marker, A.mode);
    ik_anim_set(&A.reveal, 1);
    ik_anim_set(&A.morph, 1);
    if (A.mode == MODE_PROGRAMMER)
        keypad_prog_setup();
    ik_window_run(A.win, &A, paint, input, 0, 0);
    app_save();
    ik_window_free(A.win);
    XCloseDisplay(dpy);
    return 0;
}
