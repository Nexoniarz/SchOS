// SPDX-License-Identifier: GPL-2.0-or-later
//
// IcyusKit -- the look of SchOS, as one library every application draws
// through (docs/plan/nextstep.md §4). It is Icyus, the design system
// (docs/Website/icyus), drawn natively: blue-black canvases and slate
// surfaces, crystal corners, keys with a bevel and a sheen that lift under
// the pointer and sink when pressed, wells cut into the surface, the one ice
// accent, and Icyus's motion -- its durations and its curves -- for everything
// that changes. When the design changes it changes here, and the applications
// follow without being rebuilt. It replaces NiveusKit, Icyus's predecessor.
//
// Installed as /System/Library/Frameworks/IcyusKit.framework/IcyusKit, a
// framework in macOS's shape; an application links it with that folder as its
// rpath.
//
// What it is: a canvas of 32-bit pixels and the things drawn on it, a window
// that shows a canvas, Icyus's colours as named tokens, and animations. What
// it is not (yet): a toolkit with widgets that keep state. An application owns
// its event loop and its layout; IcyusKit owns how everything looks and moves.
//
//     ik_window *w = ik_window_new(dpy, "Files", "Files", 900, 560);
//     ik_canvas *c = &w->canvas;
//     ik_fill(c, 0, 0, c->w, c->h, IK_BODY);
//     ik_key(c, 12, 10, 80, 28, IK_RAISED);
//     ik_text(c, IK_FONT_LABEL, 24, 29, "Back", IK_TEXT);
//     ik_window_present(w);

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <X11/Xlib.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t ik_rgb;            // 0xRRGGBB

// --- the tokens ----------------------------------------------------------------
// Icyus's dark appearance, derived at run time from one brand colour exactly as
// Icyus's CSS derives it (icyus/themes/dark.css: OKLCH lightness and chroma
// steps at the brand's hue, mixed with 2% of the brand). Named by role, never
// by colour: an application that says IK_ACCENT follows whatever the person
// using it chose.
//
// The choice is a file, found the XDG way: $XDG_CONFIG_HOME/icyus/theme.conf
// (~/.config/icyus/theme.conf), then icyus/theme.conf in each of
// $XDG_CONFIG_DIRS (/etc/xdg/schos, /etc/xdg). Lines of key=value:
//
//     brand=#80C0DF          the colour everything is derived from
//     geometry=crystal       crystal (3 px panels) or glacial (10 px)
//     motion=full            full, or reduced: animations finish at once
//
// IK_BRAND in the environment overrides brand=, for a quick look.

typedef struct ik_theme {
    ik_rgb brand;
    ik_rgb canvas, body, surface, elevated, hover, active, inset;
    ik_rgb border, border_subtle, border_strong, outline, highlight, lowlight;
    ik_rgb text, text2, text3, text_disabled;
    ik_rgb accent, accent_hover, accent_active, accent_subtle, accent_text, on_accent;
    ik_rgb danger, success, warning;
    ik_rgb bar_top, well_top;
    int radius_sm, radius_md, radius_lg;
    int reduced_motion;
} ik_theme;

const ik_theme *ik_current_theme(void);
// Derive a theme from a brand colour, without installing it.
void ik_theme_derive(ik_theme *t, ik_rgb brand, int glacial);
// Read the configuration again (a settings program changed it).
void ik_theme_reload(void);

#define IK_T             (ik_current_theme())
#define IK_CANVAS        (IK_T->canvas)          // background: behind everything
#define IK_BODY          (IK_T->body)            // surface: a window's own
#define IK_SURFACE       (IK_T->surface)         // background-subtle: a list, a column
#define IK_ELEVATED      (IK_T->elevated)        // surface-elevated: a key, a card
#define IK_HOVER         (IK_T->hover)
#define IK_ACTIVE        (IK_T->active)          // pressed
#define IK_INSET         (IK_T->inset)           // fields, wells, tracks
#define IK_BORDER        (IK_T->border)
#define IK_BORDER_SUBTLE (IK_T->border_subtle)   // dividers
#define IK_BORDER_STRONG (IK_T->border_strong)
#define IK_OUTLINE       (IK_T->outline)         // the contact line under a raised thing
#define IK_HIGHLIGHT     (IK_T->highlight)       // the lit top edge
#define IK_LOWLIGHT      (IK_T->lowlight)        // its shaded bottom edge
#define IK_TEXT          (IK_T->text)
#define IK_TEXT_2        (IK_T->text2)
#define IK_TEXT_3        (IK_T->text3)
#define IK_TEXT_DISABLED (IK_T->text_disabled)
#define IK_ACCENT        (IK_T->accent)
#define IK_ACCENT_HOVER  (IK_T->accent_hover)
#define IK_ACCENT_ACTIVE (IK_T->accent_active)
#define IK_ACCENT_SUBTLE (IK_T->accent_subtle)
#define IK_ACCENT_TEXT   (IK_T->accent_text)
#define IK_ON_ACCENT     (IK_T->on_accent)
#define IK_DANGER        (IK_T->danger)
#define IK_SUCCESS       (IK_T->success)
#define IK_WARNING       (IK_T->warning)

// The names NiveusKit's applications used, kept so they still mean something.
#define IK_BAR_TOP       (IK_T->bar_top)
#define IK_BAR_BOTTOM    IK_BODY
#define IK_EDGE          IK_OUTLINE
#define IK_KEY_TOP       IK_HOVER
#define IK_KEY_BOTTOM    IK_ELEVATED
#define IK_KEY_EDGE      IK_OUTLINE
#define IK_WELL_TOP      (IK_T->well_top)
#define IK_WELL_BOTTOM   IK_INSET
#define IK_WELL_LIP      IK_HIGHLIGHT
#define IK_SEPARATOR     IK_BORDER_SUBTLE

// Corners: Icyus's geometry -- crystal, the panel 3 px and the controls in it
// less, or glacial, 10 px -- as the theme says.
#define IK_RADIUS_SM     (IK_T->radius_sm)
#define IK_RADIUS_MD     (IK_T->radius_md)
#define IK_RADIUS_LG     (IK_T->radius_lg)

// --- the canvas ------------------------------------------------------------------

typedef struct ik_canvas {
    uint32_t *px;                   // w * h pixels, 0x00RRGGBB
    int w, h;
    int clip_x0, clip_y0, clip_x1, clip_y1;   // drawing stays inside this
} ik_canvas;

void   ik_clip(ik_canvas *c, int x, int y, int w, int h);   // intersected with the canvas
void   ik_unclip(ik_canvas *c);

ik_rgb ik_mix(ik_rgb a, ik_rgb b, int num, int den);         // a..b, num/den of the way
void   ik_fill(ik_canvas *c, int x, int y, int w, int h, ik_rgb col);
void   ik_blend(ik_canvas *c, int x, int y, ik_rgb col, int alpha);   // alpha 0..255
void   ik_gradient(ik_canvas *c, int x, int y, int w, int h, ik_rgb top, ik_rgb bottom);
// A rounded rectangle, anti-aliased, a vertical gradient, blended at alpha.
void   ik_rrect(ik_canvas *c, int x, int y, int w, int h, int r,
                ik_rgb top, ik_rgb bottom, int alpha);

// --- materials --------------------------------------------------------------------

enum ik_key_state {
    IK_RAISED,                      // at rest
    IK_PRESSED,                     // held down: sunk into an inset, compressed
    IK_SELECTED,                    // on, or primary: the ice accent, lit
    IK_DISABLED,
    IK_HOVERED,                     // under the pointer: lighter, lifted a pixel
};

void ik_key(ik_canvas *c, int x, int y, int w, int h, enum ik_key_state s);
// A key between two states, t of the way (0..1000) from `from` to `to`: what
// ik_anim drives when the pointer arrives or a key is pressed.
void ik_key_between(ik_canvas *c, int x, int y, int w, int h,
                    enum ik_key_state from, enum ik_key_state to, int t);
// A label key the same way.
void ik_label_key_between(ik_canvas *c, int x, int y, int w, int h, const char *label,
                          enum ik_key_state from, enum ik_key_state to, int t);
// The 3 px ring of focus round a control, in the accent.
void ik_focus_ring(ik_canvas *c, int x, int y, int w, int h, int r);
// A soft shadow under a raised thing: Icyus's elevation 1..5.
void ik_elevation(ik_canvas *c, int x, int y, int w, int h, int r, int level);
void ik_label_key(ik_canvas *c, int x, int y, int w, int h, const char *label, enum ik_key_state s);
void ik_well(ik_canvas *c, int x, int y, int w, int h);              // a field, a track
// .nv-card: a panel resting on the window -- surface, a hairline border, the
// lit top edge, elevation 1. `lit` gives it Icyus's lit top edge in the accent
// (.nv-card--lit), for the one that is on.
void ik_card(ik_canvas *c, int x, int y, int w, int h, int lit);
void ik_meter(ik_canvas *c, int x, int y, int w, int h, double fraction);
void ik_toolbar(ik_canvas *c, int x, int y, int w, int h);           // the strip along a window's top
void ik_statusbar(ik_canvas *c, int x, int y, int w, int h);         // ...and along its bottom
void ik_separator(ik_canvas *c, int x, int y, int len, int vertical);
// The selection behind a row or an item: the accent when the view has the
// keyboard, a quiet grey when it does not, so the eye finds the active one.
void ik_selection(ik_canvas *c, int x, int y, int w, int h, int r, int active);
// A scroll bar's thumb along the given track: `total` units of content, of
// which `visible` show, starting at `offset`.
int  ik_scrollbar_thumb(int len, int total, int visible, int offset, int *start);
void ik_scrollbar(ik_canvas *c, int x, int y, int len, int vertical,
                  int total, int visible, int offset);
void ik_checkbox(ik_canvas *c, int x, int y, int on, int enabled);   // 16 x 16
void ik_chevron(ik_canvas *c, int x, int y, ik_rgb col);             // ">" in 8 x 8, for a folder row
// A segmented control: n labels in one track, `on` lifted out of it. The
// x of each segment's start is written to xs (n + 1 entries) when given.
void ik_segments(ik_canvas *c, int x, int y, int h, const char *const *labels,
                 int n, int on, int *xs);

// --- type ---------------------------------------------------------------------------
// Instrument Sans, rasterised at build time, Latin as well as ASCII (U+0020..
// U+017F). Text is UTF-8; what the faces do not hold is drawn as "?".

typedef struct ik_font ik_font;
extern const ik_font *const IK_FONT_LABEL;   // 13 px, the UI's
extern const ik_font *const IK_FONT_SMALL;   // 11 px, captions and status
extern const ik_font *const IK_FONT_BOLD;    // 14 px semibold, titles
extern const ik_font *const IK_FONT_DISPLAY; // 30 px, a figure read at a glance (a result)
extern const ik_font *const IK_FONT_MONO;    // JetBrains Mono, 12 px: code, columns of digits

int      ik_font_ascent(const ik_font *f);
int      ik_font_height(const ik_font *f);
unsigned ik_utf8_next(const char **s);       // the next code point, advancing *s
int      ik_text_w(const ik_font *f, const char *s);
void     ik_text(ik_canvas *c, const ik_font *f, int x, int baseline, const char *s, ik_rgb col);
// s cut to fit w pixels with an ellipsis, on a UTF-8 boundary.
void     ik_fit(const ik_font *f, const char *s, int w, char *out, size_t cap);
// The byte offset in s nearest to pixel x from its start: where a click lands in a field.
size_t   ik_text_hit(const ik_font *f, const char *s, int x);

// --- images ---------------------------------------------------------------------------

typedef struct ik_image {
    int w, h;
    uint32_t *px;
    uint8_t *alpha;
} ik_image;

// A PNG scaled to fit size x size, filtered down, and kept: the same file at
// the same size is decoded once. 0 when it cannot be read.
ik_image *ik_image_load(const char *path, int size);
void      ik_image_draw(ik_canvas *c, const ik_image *im, int x, int y, int alpha);

// --- windows ---------------------------------------------------------------------------

typedef struct ik_window {
    Display *dpy;
    Window win;
    GC gc;
    XImage *img;
    ik_canvas canvas;
    Atom wm_delete;                 // a ClientMessage carrying this is the close button
    void *shm;                      // the canvas in memory the X server shares, when it can
} ik_window;

// 0 and a sentence on stderr when there is no display, or it is not 24-bit.
Display   *ik_open_display(const char *app);
// A top-level window; `class` names it to the window manager (WM_CLASS).
ik_window *ik_window_new(Display *dpy, const char *title, const char *class, int w, int h);
// An undecorated window above everything, for a menu: placed at x, y on the root.
ik_window *ik_popup_new(Display *dpy, int x, int y, int w, int h);
void       ik_window_min_size(ik_window *w, int width, int height);
void       ik_window_title(ik_window *w, const char *title);
void       ik_window_resize(ik_window *w, int width, int height);   // the canvas follows
void       ik_window_present(ik_window *w);                         // the canvas to the screen
void       ik_window_free(ik_window *w);
// A single-window event loop. Input returns nonzero to repaint. If tick is
// given, it runs before the first paint and every interval_ms thereafter.
void ik_window_run(ik_window *w, void *state, void (*paint)(ik_canvas *, void *),
                   int (*input)(ik_window *, XEvent *, void *), int interval_ms, void (*tick)(void *));

// --- motion --------------------------------------------------------------------------
// Icyus's durations and curves (icyus/tokens/motion.css). An animation is a
// value going from one number to another over a duration along a curve; the
// application keeps one wherever something changes -- a selection travelling,
// a key under the pointer, a meter settling -- asks it for its value when it
// paints, and ik_window_run keeps painting at the display's pace while any is
// still moving. With IK_REDUCED_MOTION set in the environment, or
// ik_reduced_motion(1), every animation finishes the moment it starts.

#define IK_DURATION_FAST     110    // hover, press, colour change
#define IK_DURATION_QUICK    155    // small elements entering
#define IK_DURATION_NORMAL   235    // popovers, menus, expansion
#define IK_DURATION_SLOW     295    // dialogs, large surfaces
#define IK_DURATION_TRAVEL   245    // emphasis moving from one element to another
#define IK_DURATION_REVEAL   370
#define IK_DURATION_BUSY     760

enum ik_ease {
    IK_EASE_STANDARD,               // cubic-bezier(0.22, 0.65, 0.30, 1)
    IK_EASE_ENTRANCE,               // (0.16, 0.82, 0.24, 1)
    IK_EASE_EXIT,                   // (0.55, 0, 0.82, 0.35)
    IK_EASE_SPRING,                 // (0.22, 1.12, 0.36, 1): a little past, then back
    IK_EASE_EMPHASIZED,             // (0.24, 0.76, 0.26, 1)
    IK_EASE_LINEAR,
};

typedef struct ik_anim {
    double from, to;
    int64_t start_ms;
    int duration_ms;
    enum ik_ease ease;
} ik_anim;

int64_t ik_now_ms(void);
void    ik_reduced_motion(int on);
// Start going to `to` from wherever it is now -- an animation interrupted
// half-way carries on from there rather than jumping.
void    ik_anim_to(ik_anim *a, double to, int duration_ms, enum ik_ease ease);
void    ik_anim_set(ik_anim *a, double value);      // there now, no motion
double  ik_anim_value(ik_anim *a);                   // and keeps ik_window_run painting
int     ik_anim_running(const ik_anim *a);
double  ik_ease(enum ik_ease e, double t);           // 0..1 to 0..1
// Whether anything has asked for another frame since the last paint.
int     ik_wants_frame(void);
// For a program with its own event loop: call at the start of each paint, then
// ik_wants_frame() after it says whether to paint again in a sixtieth.
void    ik_frame_begin(void);

// --- controls that move ------------------------------------------------------------
// A button that keeps its own motion: lifted while the pointer is over it,
// sunk while it is held, each change eased on Icyus's curves. The application
// says where the pointer is and whether the button is down; the control
// animates between the states (ik_key_between) on its own.

typedef struct ik_control {
    ik_anim lift, sink;
    int over, down;
} ik_control;

void ik_control_hover(ik_control *k, int over);
void ik_control_press(ik_control *k, int down);
// A key with a label, as the control is now. `selected` draws it lit (the
// primary action, or a toggle that is on).
void ik_control_key(ik_canvas *c, ik_control *k, int x, int y, int w, int h,
                    const char *label, int disabled, int selected);

// A segmented switch whose raised marker travels to the chosen segment rather
// than jumping (Icyus's tabs). `marker` is the application's; it is started
// here when `on` changes.
void ik_segments_moving(ik_canvas *c, int x, int y, int h, const char *const *labels,
                        int n, int on, ik_anim *marker, int *xs);

#ifdef __cplusplus
}
#endif
