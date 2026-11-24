// SPDX-License-Identifier: GPL-2.0-or-later
//
// Calculator's window: what its parts share. The mathematics is engine.c
// and units.c; this side draws, takes input and remembers.
//
//   main.c     the window, the mode switch and its morph, history, the
//              clipboard, settings
//   field.c    a line of text being typed in
//   keypad.c   Standard, Scientific and Programmer: a display over keys
//   graph.c    Graphing
//   convert.c  the unit converter
//
// Every colour, radius and duration comes from IcyusKit's running theme
// (IK_*), so a person's brand colour, corner style and reduced motion apply.
#ifndef CALC_APP_H
#define CALC_APP_H

#include <IcyusKit.h>
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <stdio.h>

#include "engine.h"
#include "units.h"

enum mode { MODE_STANDARD, MODE_SCIENTIFIC, MODE_PROGRAMMER, MODE_GRAPH, MODE_UNITS, NMODES };

struct rect { int x, y, w, h; };

static inline int
in_rect(struct rect r, int x, int y)
{
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

// --- a line of text (field.c) ---------------------------------------------------------

#define FIELD_MAX 256

struct field {
    char buf[FIELD_MAX];
    int len, caret;
    int scroll;                 // pixels of it scrolled out at the left
    int pretty;                 // show * and / as the signs on the keys
};

void field_set(struct field *f, const char *s);
void field_insert(struct field *f, const char *s);
void field_clear(struct field *f);
// A key for the field: editing and moving. 1 if it took it.
int  field_key(struct field *f, KeySym ks, const char *text, int n, unsigned state);
// Drawn in r: its text, and the caret when focused. align_right: a
// calculator's display, which grows from the right.
void field_draw(ik_canvas *c, struct field *f, struct rect r, const ik_font *font, ik_rgb ink,
                int focused, int align_right);
// A click at x in a field drawn at r: the caret goes there.
void field_click(struct field *f, struct rect r, const ik_font *font, int x, int align_right);
// The text as displayed: * as ×, / as ÷.
void pretty(const char *s, int n, char *out, size_t cap);

// --- keys -----------------------------------------------------------------------------------

// A key of a keypad: where it is in the grid, what it is called, what it does.
struct key {
    const char *label;
    const char *insert;         // text it types, or 0 for an action
    int action;
    unsigned char row, col, span;
};

enum {
    A_NONE, A_EVAL, A_CLEAR, A_BACK, A_SIGN, A_MC, A_MR, A_MPLUS, A_MMINUS,
};

#define MAXKEYS 64

// --- history (main.c) -----------------------------------------------------------------

#define HIST_MAX 100

struct hist {
    int programmer;
    char expr[FIELD_MAX], result[96];
};

// --- the application ------------------------------------------------------------------

struct app {
    ik_window *win;
    Display *dpy;
    enum mode mode;
    ik_anim mode_marker, morph, reveal;
    int from_w, from_h, to_w, to_h;
    int size[NMODES][2];        // each mode's size, as the person left it
    ik_control *hover;          // the control under the pointer
    ik_control *held;           // pressed, waiting for the release
    int held_id;

    // Standard, Scientific, Programmer
    struct field expr;
    int fresh;                  // a result is showing: typing starts anew
    char shown_expr[FIELD_MAX]; // what was calculated, over the result
    char result[128];           // the result as text, or the error
    int result_error, wrapped;
    calc_num ans, memory;
    int have_memory;
    ik_anim arrive;
    ik_control keys[MAXKEYS], hist_button, opt[8];
    int degrees, complex_ok;
    // Programmer
    struct prog_env prog;
    uint64_t prog_value;        // what the display shows
    int prog_valid;
    ik_anim base_marker;
    // history
    struct hist hist[HIST_MAX];
    int nhist, hist_open, hist_scroll;
    ik_anim hist_slide;

    // Graphing and the converter keep their own (graph.c, convert.c).
    int focus;                  // which field has the keyboard, per mode's meaning
};

extern struct app A;

// main.c
void app_copy(const char *text);
void app_paste(void);
void app_set_mode(enum mode m);
void app_history_add(int programmer, const char *expr, const char *result);
void app_save(void);
const ik_font *fit_font(const char *s, int w);
void draw_message(ik_canvas *c, struct rect r, const char *s, ik_rgb ink, int align_right);
void control_hover(ik_control *k);
void flash(ik_control *k);
int  toolbar_height(void);

// keypad.c
void keypad_paint(ik_canvas *c, struct rect area);
int  keypad_press(ik_canvas *c, int x, int y, int down);
int  keypad_motion(ik_canvas *c, int x, int y);
int  keypad_key(KeySym ks, const char *text, int n, unsigned state);
int  keypad_wheel(int x, int y, int dir);
void keypad_paste(const char *text);
void keypad_copy(int expression);
void keypad_prog_setup(void);

// graph.c
void graph_init(void);
void graph_paint(ik_canvas *c, struct rect area);
int  graph_press(ik_canvas *c, int x, int y, int button, int down);
int  graph_motion(ik_canvas *c, int x, int y, unsigned state);
int  graph_key(KeySym ks, const char *text, int n, unsigned state);
void graph_paste(const char *text);
void graph_copy(void);
void graph_save(FILE *f);
void graph_load(const char *key, const char *value);

// convert.c
void convert_paint(ik_canvas *c, struct rect area);
int  convert_press(ik_canvas *c, int x, int y, int button, int down);
int  convert_motion(ik_canvas *c, int x, int y);
int  convert_key(KeySym ks, const char *text, int n, unsigned state);
void convert_paste(const char *text);
void convert_copy(void);
void convert_save(FILE *f);
void convert_load(const char *key, const char *value);

#endif
