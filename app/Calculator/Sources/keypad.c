// SPDX-License-Identifier: GPL-2.0-or-later
//
// Standard, Scientific and Programmer: an expression typed by keys or the
// keyboard, the result under it as it is typed, and = to keep it.
//
// Standard is the compact one. Scientific adds a block of functions to its
// left; Programmer has its own keys, the word in every base and its bits.
#include "app.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// --- the keys -----------------------------------------------------------------------------

static const struct key strip_keys[] = {
    { "MC", 0, A_MC, 0, 0, 1 },  { "MR", 0, A_MR, 0, 1, 1 },  { "M+", 0, A_MPLUS, 0, 2, 1 },
    { "M-", 0, A_MMINUS, 0, 3, 1 }, { "(", "(", 0, 0, 4, 1 }, { ")", ")", 0, 0, 5, 1 },
};

static const struct key std_keys[] = {
    { "AC", 0, A_CLEAR, 0, 0, 1 }, { "Del", 0, A_BACK, 0, 1, 1 }, { "%", "%", 0, 0, 2, 1 },
    { "\xc3\xb7", "/", 0, 0, 3, 1 },
    { "7", "7", 0, 1, 0, 1 }, { "8", "8", 0, 1, 1, 1 }, { "9", "9", 0, 1, 2, 1 },
    { "\xc3\x97", "*", 0, 1, 3, 1 },
    { "4", "4", 0, 2, 0, 1 }, { "5", "5", 0, 2, 1, 1 }, { "6", "6", 0, 2, 2, 1 }, { "-", "-", 0, 2, 3, 1 },
    { "1", "1", 0, 3, 0, 1 }, { "2", "2", 0, 3, 1, 1 }, { "3", "3", 0, 3, 2, 1 }, { "+", "+", 0, 3, 3, 1 },
    { "+/-", 0, A_SIGN, 4, 0, 1 }, { "0", "0", 0, 4, 1, 1 }, { ".", ".", 0, 4, 2, 1 },
    { "=", 0, A_EVAL, 4, 3, 1 },
};

static const struct key sci_keys[] = {
    { "sin", "sin(", 0, 0, 0, 1 },   { "cos", "cos(", 0, 0, 1, 1 },   { "tan", "tan(", 0, 0, 2, 1 },
    { "x^y", "^", 0, 0, 3, 1 },      { "x^2", "^2", 0, 0, 4, 1 }, { "sqrt", "sqrt(", 0, 0, 5, 1 },
    { "asin", "asin(", 0, 1, 0, 1 }, { "acos", "acos(", 0, 1, 1, 1 }, { "atan", "atan(", 0, 1, 2, 1 },
    { "1/x", "^(-1)", 0, 1, 3, 1 },  { "root", "root(", 0, 1, 4, 1 }, { "cbrt", "cbrt(", 0, 1, 5, 1 },
    { "sinh", "sinh(", 0, 2, 0, 1 }, { "cosh", "cosh(", 0, 2, 1, 1 }, { "tanh", "tanh(", 0, 2, 2, 1 },
    { "ln", "ln(", 0, 2, 3, 1 },     { "log", "log(", 0, 2, 4, 1 },   { "log2", "log2(", 0, 2, 5, 1 },
    { "e^x", "e^", 0, 3, 0, 1 },     { "10^x", "10^", 0, 3, 1, 1 },   { "n!", "!", 0, 3, 2, 1 },
    { "|x|", "abs(", 0, 3, 3, 1 },   { "nCr", "ncr(", 0, 3, 4, 1 },   { "mod", " mod ", 0, 3, 5, 1 },
    { "pi", "pi", 0, 4, 0, 1 },      { "e", "e", 0, 4, 1, 1 },        { "i", "i", 0, 4, 2, 1 },
    { "EE", "E", 0, 4, 3, 1 },       { "Ans", "ans", 0, 4, 4, 1 },    { ",", ", ", 0, 4, 5, 1 },
};

static const struct key prog_keys[] = {
    { "AND", "&", 0, 0, 0, 1 },  { "OR", "|", 0, 0, 1, 1 },   { "XOR", "^", 0, 0, 2, 1 },
    { "NOT", "~", 0, 0, 3, 1 },  { "<<", "<<", 0, 0, 4, 1 },  { ">>", ">>", 0, 0, 5, 1 },
    { "A", "A", 0, 1, 0, 1 },    { "B", "B", 0, 1, 1, 1 },    { "(", "(", 0, 1, 2, 1 },
    { ")", ")", 0, 1, 3, 1 },    { "AC", 0, A_CLEAR, 1, 4, 1 }, { "\xc3\xb7", "/", 0, 1, 5, 1 },
    { "C", "C", 0, 2, 0, 1 },    { "D", "D", 0, 2, 1, 1 },    { "7", "7", 0, 2, 2, 1 },
    { "8", "8", 0, 2, 3, 1 },    { "9", "9", 0, 2, 4, 1 },    { "\xc3\x97", "*", 0, 2, 5, 1 },
    { "E", "E", 0, 3, 0, 1 },    { "F", "F", 0, 3, 1, 1 },    { "4", "4", 0, 3, 2, 1 },
    { "5", "5", 0, 3, 3, 1 },    { "6", "6", 0, 3, 4, 1 },    { "-", "-", 0, 3, 5, 1 },
    { "mod", "%", 0, 4, 0, 1 },  { "+/-", 0, A_SIGN, 4, 1, 1 }, { "1", "1", 0, 4, 2, 1 },
    { "2", "2", 0, 4, 3, 1 },    { "3", "3", 0, 4, 4, 1 },    { "+", "+", 0, 4, 5, 1 },
    { "ROL", " rol ", 0, 5, 0, 1 }, { "ROR", " ror ", 0, 5, 1, 1 }, { "0", "0", 0, 5, 2, 2 },
    { "Del", 0, A_BACK, 5, 4, 1 }, { "=", 0, A_EVAL, 5, 5, 1 },
};

#define N(a) (int)(sizeof a / sizeof a[0])

// What the last paint put where, for the pointer.
static struct placed {
    struct rect r;
    const struct key *k;
    int id, disabled, lit;
} placed[MAXKEYS];
static int nplaced;
static struct rect r_well, r_field, r_hist_button, r_hist_panel, r_hist_clear;
static struct rect r_hist_rows[HIST_MAX];
static int hist_row_index[HIST_MAX], nhist_rows;
static int xs_angle[3], xs_word[5], xs_sign[3];
static int y_angle, y_word, h_seg = 28;
static struct rect r_base_rows[4], r_bits[64];
static ik_anim angle_marker, word_marker, sign_marker;
static int hist_hover = -1;

static int
prog_mode(void)
{
    return A.mode == MODE_PROGRAMMER;
}

// --- evaluating ---------------------------------------------------------------------------

static struct calc_env
calc_env(void)
{
    return (struct calc_env){ .degrees = A.degrees, .complex_ok = A.complex_ok, .ans = A.ans };
}

static void
format_prog(uint64_t v, int base, int group, int prefix, char *out, size_t cap)
{
    char digits[96];
    prog_format(v, &A.prog, base, group, digits, sizeof digits);
    const char *p = !prefix || base == 10 ? "" : base == 16 ? "0x" : base == 2 ? "0b" : "0o";
    snprintf(out, cap, "%s%s", p, digits);
}

// The result under the expression as it is typed, quietly: nothing when it
// does not make sense yet.
static void
preview(void)
{
    if (A.fresh)
        return;
    A.result_error = 0;
    A.wrapped = 0;
    A.result[0] = 0;
    struct calc_status st;
    if (prog_mode()) {
        struct prog_env e = A.prog;
        e.ans = (uint64_t)creal(A.ans);
        struct prog_result r;
        if (A.expr.len == 0) {
            A.prog_value = 0;
            A.prog_valid = 1;
        } else if (!prog_eval(A.expr.buf, &e, &r, &st)) {
            A.prog_value = r.value;
            A.prog_valid = 1;
            A.wrapped = r.wrapped;
            format_prog(r.value, A.prog.base, 0, 0, A.result, sizeof A.result);
        } else {
            A.prog_valid = 0;
        }
        return;
    }
    struct calc_env e = calc_env();
    calc_num v;
    if (A.expr.len && !calc_eval(A.expr.buf, &e, &v, &st))
        calc_format(v, 15, A.result, sizeof A.result);
}

static void
evaluate(void)
{
    if (A.fresh || A.expr.len == 0)
        return;
    struct calc_status st;
    char msg[160];
    snprintf(A.shown_expr, sizeof A.shown_expr, "%s", A.expr.buf);
    if (prog_mode()) {
        struct prog_env e = A.prog;
        e.ans = (uint64_t)creal(A.ans);
        struct prog_result r;
        if (prog_eval(A.expr.buf, &e, &r, &st)) {
            snprintf(A.result, sizeof A.result, "%s", calc_message(&st, msg, sizeof msg));
            A.result_error = 1;
            A.prog_valid = 0;
            if (st.pos >= 0 && st.pos <= A.expr.len)
                A.expr.caret = st.pos;
        } else {
            A.prog_value = r.value;
            A.prog_valid = 1;
            A.wrapped = r.wrapped;
            A.ans = (double)r.value;
            A.prog.ans = r.value;
            A.result_error = 0;
            format_prog(r.value, A.prog.base, 0, 0, A.result, sizeof A.result);
            char kept[96];
            format_prog(r.value, A.prog.base, 0, 1, kept, sizeof kept);
            app_history_add(A.prog.base, A.expr.buf, kept);
            A.fresh = 1;
        }
    } else {
        struct calc_env e = calc_env();
        calc_num v;
        if (calc_eval(A.expr.buf, &e, &v, &st)) {
            snprintf(A.result, sizeof A.result, "%s", calc_message(&st, msg, sizeof msg));
            A.result_error = 1;
            // The caret goes where the trouble is.
            if (st.pos >= 0 && st.pos <= A.expr.len)
                A.expr.caret = st.pos;
        } else {
            A.ans = v;
            A.result_error = 0;
            calc_format(v, 15, A.result, sizeof A.result);
            app_history_add(0, A.expr.buf, A.result);
            A.fresh = 1;
        }
    }
    ik_anim_set(&A.arrive, 1);
    ik_anim_to(&A.arrive, 0, IK_DURATION_TRAVEL, IK_EASE_ENTRANCE);
}

// Typing after a result: an operator carries on from it ("ans + ..."),
// anything else starts afresh.
static void
type(const char *t)
{
    // After an error, new typing is a new calculation (as after a result);
    // the arrows and Backspace are how the failed one is mended instead.
    if (A.result_error && !A.fresh) {
        A.fresh = 1;
        snprintf(A.shown_expr, sizeof A.shown_expr, "%s", A.expr.buf);
    }
    if (A.fresh) {
        const char *p = t;
        while (*p == ' ')
            p++;
        int carries = (*p && strchr("+-*/^!%&|<>,)", *p)) ||
                      !strncmp(p, "mod", 3) || !strncmp(p, "rol", 3) || !strncmp(p, "ror", 3) ||
                      !strncmp(p, "\xc3\x97", 2) || !strncmp(p, "\xc3\xb7", 2);
        field_set(&A.expr, carries ? "ans" : "");
        A.fresh = 0;
        A.shown_expr[0] = 0;
    }
    field_insert(&A.expr, t);
    A.result_error = 0;
    preview();
}

static void
clear_all(void)
{
    field_clear(&A.expr);
    A.fresh = 0;
    A.shown_expr[0] = 0;
    A.result[0] = 0;
    A.result_error = 0;
    A.wrapped = 0;
    A.prog_value = 0;
    A.prog_valid = 1;
}

// +/-: the number being typed changes sign -- 12+5 becomes 12+(-5) and back.
static void
toggle_sign(void)
{
    if (A.fresh) {
        char t[128];
        if (prog_mode()) {
            uint64_t v = prog_mask(0 - A.prog_value, A.prog.bits);
            format_prog(v, A.prog.base, 0, 0, t, sizeof t);
        } else {
            calc_format(-A.ans, 15, t, sizeof t);
        }
        A.fresh = 0;
        A.shown_expr[0] = 0;
        field_set(&A.expr, t);
        preview();
        return;
    }
    struct field *f = &A.expr;
    char *b = f->buf;
    int end = f->len;
    // (-n) at the end: unwrap.
    if (end >= 4 && b[end - 1] == ')') {
        int s = end - 2;
        while (s > 0 && (isalnum((unsigned char)b[s]) || b[s] == '.' || b[s] == '_'))
            s--;
        if (s >= 1 && b[s] == '-' && b[s - 1] == '(' && s + 1 < end - 1) {
            char inner[FIELD_MAX];
            snprintf(inner, sizeof inner, "%.*s", end - 1 - (s + 1), b + s + 1);
            b[s - 1] = 0;
            char t[FIELD_MAX];
            snprintf(t, sizeof t, "%s%s", b, inner);
            field_set(f, t);
            preview();
            return;
        }
    }
    int s = end;
    while (s > 0 && (isalnum((unsigned char)b[s - 1]) || b[s - 1] == '.' || b[s - 1] == '_'))
        s--;
    char t[FIELD_MAX];
    if (s == end) {                         // nothing to negate yet: start a negative number
        field_insert(f, "-");
    } else if (s == 1 && b[0] == '-') {     // -n at the very start
        snprintf(t, sizeof t, "%s", b + 1);
        field_set(f, t);
    } else if (s == 0) {
        snprintf(t, sizeof t, "-%s", b);
        field_set(f, t);
    } else {
        snprintf(t, sizeof t, "%.*s(-%s)", s, b, b + s);
        field_set(f, t);
    }
    preview();
}

// The value now showing: a result, or what is typed, if it makes sense.
static int
current_value(calc_num *v)
{
    if (A.fresh) {
        *v = A.ans;
        return 1;
    }
    struct calc_status st;
    struct calc_env e = calc_env();
    if (!A.expr.len || calc_eval(A.expr.buf, &e, v, &st)) {
        if (A.expr.len) {
            char msg[160];
            snprintf(A.result, sizeof A.result, "%s", calc_message(&st, msg, sizeof msg));
            A.result_error = 1;
        }
        return 0;
    }
    return 1;
}

static void
act(const struct key *k)
{
    if (k->insert) {
        type(k->insert);
        return;
    }
    calc_num v;
    switch (k->action) {
    case A_EVAL: evaluate(); break;
    case A_CLEAR: clear_all(); break;
    case A_BACK:
        if (A.fresh) {
            clear_all();
        } else {
            field_key(&A.expr, XK_BackSpace, "", 0, 0);
            preview();
        }
        break;
    case A_SIGN: toggle_sign(); break;
    case A_MC: A.memory = 0; A.have_memory = 0; break;
    case A_MR:
        if (A.have_memory) {
            char t[128], w[140];
            calc_format(A.memory, 15, t, sizeof t);
            snprintf(w, sizeof w, cimag(A.memory) != 0 || creal(A.memory) < 0 ? "(%s)" : "%s", t);
            type(w);
        }
        break;
    case A_MPLUS: case A_MMINUS:
        if (current_value(&v)) {
            A.memory += k->action == A_MPLUS ? v : -v;
            A.have_memory = 1;
        }
        break;
    }
}

// --- programmer's settings --------------------------------------------------------------------

// The word, the base or the signedness changing: what is showing stays the
// same bits, written again as the new settings read them.
static void
prog_rewrite(void (*change)(int), int arg)
{
    uint64_t v = A.prog_value;
    int valid = A.prog_valid || A.fresh;
    change(arg);
    if (!valid)
        return;
    char t[128];
    v = prog_mask(v, A.prog.bits);
    format_prog(v, A.prog.base, 0, 0, t, sizeof t);
    field_set(&A.expr, t);
    A.fresh = 0;
    A.shown_expr[0] = 0;
    A.prog_value = v;
    preview();
}

static void set_bits(int b) { A.prog.bits = b; }
static void set_base(int b) { A.prog.base = b; }
static void set_signed(int s) { A.prog.is_signed = s; }

void
keypad_prog_setup(void)
{
    if (!A.prog.bits)
        A.prog = (struct prog_env){ .bits = 64, .is_signed = 1, .base = 10 };
    preview();
}

// --- drawing ------------------------------------------------------------------------------------

static int
key_disabled(const struct key *k)
{
    if (!prog_mode() || !k->insert || k->insert[1])
        return 0;
    int d = isdigit((unsigned char)k->insert[0]) ? k->insert[0] - '0'
          : k->insert[0] >= 'A' && k->insert[0] <= 'F' ? k->insert[0] - 'A' + 10 : -1;
    return d >= A.prog.base;
}

static void
place(const struct key *keys, int n, struct rect grid, int cols, int rows, int id0, int gap)
{
    for (int i = 0; i < n && nplaced < MAXKEYS; i++) {
        const struct key *k = &keys[i];
        int x0 = grid.x + grid.w * k->col / cols, x1 = grid.x + grid.w * (k->col + k->span) / cols;
        int y0 = grid.y + grid.h * k->row / rows, y1 = grid.y + grid.h * (k->row + 1) / rows;
        placed[nplaced++] = (struct placed){ { x0, y0, x1 - x0 - gap, y1 - y0 - gap }, k, id0 + i,
                                             key_disabled(k), k->action == A_EVAL };
    }
}

static void
draw_keys(ik_canvas *c, double reveal)
{
    for (int i = 0; i < nplaced; i++) {
        struct placed *p = &placed[i];
        // Keys settle into place as a mode arrives, row by row.
        int rise = (int)((1 - reveal) * (8 + p->k->row * 3));
        ik_control_key(c, &A.keys[p->id], p->r.x, p->r.y + rise, p->r.w, p->r.h, p->k->label,
                       p->disabled, p->lit);
    }
}

static void
draw_display(ik_canvas *c)
{
    struct rect w = r_well;
    ik_well(c, w.x, w.y, w.w, w.h);
    int pad = 12;
    // The small row along the top: the history button, the settings in force.
    const char *hl = A.hist_open ? "Keypad" : "History";
    int hw = ik_text_w(IK_FONT_SMALL, hl);
    r_hist_button = (struct rect){ w.x + 6, w.y + 5, hw + 12, 18 };
    int lift = (int)(ik_anim_value(&A.hist_button.lift) * 100);
    ik_text(c, IK_FONT_SMALL, w.x + 12, w.y + 18, hl, ik_mix(IK_TEXT_3, IK_ACCENT_TEXT, lift, 100));
    char flags[64] = "";
    if (A.mode == MODE_SCIENTIFIC)
        snprintf(flags, sizeof flags, "%s%s", A.degrees ? "DEG" : "RAD", A.complex_ok ? "  CPLX" : "");
    else if (prog_mode())
        snprintf(flags, sizeof flags, "%s%d  %s", A.prog.is_signed ? "INT" : "UINT", A.prog.bits,
                 A.prog.base == 16 ? "HEX" : A.prog.base == 8 ? "OCT" : A.prog.base == 2 ? "BIN" : "DEC");
    if (A.have_memory && !prog_mode())
        snprintf(flags + strlen(flags), sizeof flags - strlen(flags), "%sM", flags[0] ? "  " : "");
    ik_text(c, IK_FONT_SMALL, w.x + w.w - pad - ik_text_w(IK_FONT_SMALL, flags), w.y + 18, flags, IK_TEXT_3);
    if (A.wrapped && prog_mode()) {
        char note[48];
        snprintf(note, sizeof note, "Overflow: wrapped to %d bits", A.prog.bits);
        ik_text(c, IK_FONT_SMALL, w.x + hw + 30, w.y + 18, note, IK_WARNING);
    }

    // The expression, or what was calculated over its result.
    r_field = (struct rect){ w.x + pad, w.y + 26, w.w - 2 * pad, 22 };
    if (A.fresh) {
        char shown[FIELD_MAX * 2], line[FIELD_MAX * 2 + 4], fit[FIELD_MAX * 2 + 4];
        pretty(A.shown_expr, (int)strlen(A.shown_expr), shown, sizeof shown);
        snprintf(line, sizeof line, "%s =", shown);
        ik_fit(IK_FONT_LABEL, line, r_field.w, fit, sizeof fit);
        ik_text(c, IK_FONT_LABEL, r_field.x + r_field.w - ik_text_w(IK_FONT_LABEL, fit),
                r_field.y + 16, fit, IK_TEXT_2);
    } else {
        field_draw(c, &A.expr, r_field, IK_FONT_LABEL, IK_TEXT, 1, 1);
    }

    // The result: a preview, quiet, while typing; the answer, arriving, after =.
    struct rect rr = { w.x + pad, w.y + 50, w.w - 2 * pad, 46 };
    double arrive = ik_anim_value(&A.arrive);
    int off = (int)(arrive * 10);
    if (A.result_error) {
        draw_message(c, (struct rect){ rr.x, rr.y + off, rr.w, rr.h }, A.result,
                     ik_mix(IK_DANGER, IK_INSET, (int)(arrive * 100), 100), 1);
    } else {
        char text[160];
        if (prog_mode() && A.prog_valid) {
            format_prog(A.prog_value, A.prog.base, 1, 0, text, sizeof text);
            if (!A.expr.len && !A.fresh)
                snprintf(text, sizeof text, "0");
        } else {
            snprintf(text, sizeof text, "%s", A.result[0] ? A.result : A.expr.len ? "" : "0");
        }
        ik_rgb ink = A.fresh || (!A.expr.len) ? IK_TEXT : IK_TEXT_3;
        const ik_font *f = fit_font(text, rr.w);
        char fit[160];
        ik_fit(f, text, rr.w, fit, sizeof fit);
        int base = rr.y + rr.h - 10 + off;
        ik_clip(c, w.x + 2, w.y + 2, w.w - 4, w.h - 4);
        ik_text(c, f, rr.x + rr.w - ik_text_w(f, fit), base, fit,
                ik_mix(ink, IK_INSET, (int)(arrive * 100), 100));
        ik_unclip(c);
    }
}

// Programmer: the word in every base, and its bits, under the result.
static void
draw_word(ik_canvas *c, int y)
{
    static const int bases[4] = { 16, 10, 8, 2 };
    static const char *names[4] = { "HEX", "DEC", "OCT", "BIN" };
    struct rect w = r_well;
    int on = 0;
    for (int k = 0; k < 4; k++)
        if (bases[k] == A.prog.base)
            on = k;
    if (A.base_marker.start_ms == 0)
        ik_anim_set(&A.base_marker, on);
    else if (A.base_marker.to != on)
        ik_anim_to(&A.base_marker, on, IK_DURATION_TRAVEL, IK_EASE_EMPHASIZED);
    double m = ik_anim_value(&A.base_marker);
    int rowh = 22;
    // The marker travels to the base being typed in.
    int my = y + (int)(m * rowh);
    ik_rrect(c, w.x + 6, my + 1, w.w - 12, rowh - 2, IK_RADIUS_SM, IK_ACCENT_SUBTLE, IK_ACCENT_SUBTLE, 255);
    ik_fill(c, w.x + 6, my + 4, 2, rowh - 8, IK_ACCENT);
    for (int k = 0; k < 4; k++) {
        int ry = y + k * rowh;
        r_base_rows[k] = (struct rect){ w.x + 6, ry, w.w - 12, rowh };
        ik_text(c, IK_FONT_SMALL, w.x + 16, ry + 15, names[k], k == on ? IK_ACCENT_TEXT : IK_TEXT_3);
        char v[128] = "";
        if (A.prog_valid || A.fresh)
            prog_format(A.prog_value, &A.prog, bases[k], 1, v, sizeof v);
        // The whole word when it fits; otherwise from the first nibble (or
        // octal digit) that is not zero -- the bits themselves are below.
        char *vs = v;
        while (ik_text_w(IK_FONT_MONO, vs) > w.w - 80 && vs[0] == '0' && vs[1] && strchr(vs, ' ')) {
            char *sp = strchr(vs, ' ');
            int zero = 1;
            for (char *q = vs; q < sp; q++)
                zero &= *q == '0';
            if (!zero)
                break;
            vs = sp + 1;
        }
        char fit[128];
        ik_fit(IK_FONT_MONO, vs, w.w - 80, fit, sizeof fit);
        ik_text(c, IK_FONT_MONO, w.x + 62, ry + 15, fit, k == on ? IK_TEXT : IK_TEXT_2);
    }
    // The bits, 32 to a row, most significant first, a nibble at a time:
    // click one to flip it.
    int bits = A.prog.bits, per = bits > 32 ? 32 : bits;
    int rows = (bits + per - 1) / per;
    int gx = w.x + 16, gw = w.w - 32;
    int cell = (gw - (per / 4 - 1) * 6) / per;
    if (cell > 14)
        cell = 14;
    int by = y + 4 * rowh + 8;
    memset(r_bits, 0, sizeof r_bits);
    for (int r = 0; r < rows; r++) {
        int top = bits - 1 - r * per;
        int x = gx + (gw - (per * cell + (per / 4 - 1) * 6)) / 2;
        for (int k = 0; k < per; k++) {
            int bit = top - k;
            int set = (A.prog_valid || A.fresh) && ((A.prog_value >> bit) & 1);
            struct rect cr = { x, by + r * 30, cell - 2, 14 };
            r_bits[bit] = cr;
            // A set bit is lit; a clear one is an outlined socket for it.
            if (set) {
                ik_rrect(c, cr.x, cr.y, cr.w, cr.h, IK_RADIUS_SM, IK_ACCENT, IK_ACCENT_ACTIVE, 255);
            } else {
                ik_rrect(c, cr.x, cr.y, cr.w, cr.h, IK_RADIUS_SM, IK_BORDER, IK_BORDER, 255);
                ik_rrect(c, cr.x + 1, cr.y + 1, cr.w - 2, cr.h - 2, IK_RADIUS_SM, IK_SURFACE, IK_SURFACE, 255);
            }
            if (bit % 4 == 0) {
                char lab[4];
                snprintf(lab, sizeof lab, "%d", bit);
                ik_text(c, IK_FONT_SMALL, cr.x + cr.w - ik_text_w(IK_FONT_SMALL, lab), cr.y + 26, lab, IK_TEXT_3);
            }
            x += cell + (bit % 4 == 0 ? 6 : 0);
        }
    }
}

static int
word_rows(void)
{
    return A.prog.bits > 32 ? 2 : 1;
}

static void
draw_history(ik_canvas *c, struct rect area)
{
    double t = ik_anim_value(&A.hist_slide);
    if (t <= 0.001)
        return;
    int dy = (int)((1 - t) * area.h);
    struct rect p = { area.x, area.y + dy, area.w, area.h - dy };
    r_hist_panel = p;
    ik_card(c, p.x, p.y, p.w, area.h, 0);
    ik_clip(c, p.x + 1, p.y + 1, p.w - 2, p.h - 2);
    int y = p.y + 10 - A.hist_scroll, n = 0, wanted = prog_mode() ? 1 : 0;
    nhist_rows = 0;
    for (int i = A.nhist - 1; i >= 0; i--) {
        struct hist *h = &A.hist[i];
        if ((h->programmer != 0) != wanted)
            continue;
        n++;
        struct rect row = { p.x + 6, y, p.w - 12, 46 };
        if (nhist_rows < HIST_MAX) {
            r_hist_rows[nhist_rows] = row;
            hist_row_index[nhist_rows++] = i;
        }
        if (row.y + row.h > p.y && row.y < p.y + p.h) {
            if (hist_hover == i)
                ik_rrect(c, row.x, row.y, row.w, row.h, IK_RADIUS_MD, IK_HOVER, IK_HOVER, 255);
            char shown[FIELD_MAX * 2], fit[FIELD_MAX * 2];
            pretty(h->expr, (int)strlen(h->expr), shown, sizeof shown);
            snprintf(shown + strlen(shown), sizeof shown - strlen(shown), " =");
            ik_fit(IK_FONT_SMALL, shown, row.w - 20, fit, sizeof fit);
            ik_text(c, IK_FONT_SMALL, row.x + row.w - 10 - ik_text_w(IK_FONT_SMALL, fit), row.y + 17, fit, IK_TEXT_2);
            ik_fit(IK_FONT_BOLD, h->result, row.w - 20, fit, sizeof fit);
            ik_text(c, IK_FONT_BOLD, row.x + row.w - 10 - ik_text_w(IK_FONT_BOLD, fit), row.y + 37, fit, IK_TEXT);
        }
        y += 48;
    }
    if (!n) {
        const char *e = "No calculations yet";
        ik_text(c, IK_FONT_LABEL, p.x + (p.w - ik_text_w(IK_FONT_LABEL, e)) / 2, p.y + p.h / 2, e, IK_TEXT_3);
    }
    ik_unclip(c);
    if (n) {
        r_hist_clear = (struct rect){ p.x + p.w - 90, p.y + p.h - 38, 80, 28 };
        ik_control_key(c, &A.opt[7], r_hist_clear.x, r_hist_clear.y, r_hist_clear.w, r_hist_clear.h,
                       "Clear", 0, 0);
    } else {
        r_hist_clear = (struct rect){ 0 };
    }
}

void
keypad_paint(ik_canvas *c, struct rect area)
{
    int pad = 14;
    double reveal = ik_anim_value(&A.reveal);
    nplaced = 0;
    int prog = prog_mode(), sci = A.mode == MODE_SCIENTIFIC;
    int well_h = prog ? 112 + 4 * 22 + 8 + word_rows() * 30 : 108;
    r_well = (struct rect){ area.x + pad, area.y + 12, area.w - 2 * pad, well_h };
    draw_display(c);
    if (prog)
        draw_word(c, r_well.y + 104);

    int strip_y = r_well.y + r_well.h + 10;
    struct rect grid = { area.x + pad, strip_y + h_seg + 10, area.w - 2 * pad + 6,
                         area.y + area.h - pad + 6 - (strip_y + h_seg + 10) };
    if (prog) {
        // The word: 8, 16, 32 or 64 bits; signed or not.
        static const char *words[4] = { "8", "16", "32", "64" };
        static const char *signs[2] = { "Signed", "Unsigned" };
        int on = A.prog.bits == 8 ? 0 : A.prog.bits == 16 ? 1 : A.prog.bits == 32 ? 2 : 3;
        y_word = strip_y;
        ik_text(c, IK_FONT_SMALL, area.x + pad, strip_y + 18, "Word", IK_TEXT_3);
        ik_segments_moving(c, area.x + pad + 38, strip_y, h_seg, words, 4, on, &word_marker, xs_word);
        int sx = xs_word[4] + 18;
        ik_segments_moving(c, sx, strip_y, h_seg, signs, 2, !A.prog.is_signed, &sign_marker, xs_sign);
        place(prog_keys, N(prog_keys), grid, 6, 6, 0, 6);
    } else {
        struct rect std = grid, sblock = grid;
        if (sci) {
            int colw = (grid.w - 12) / 10;
            sblock.w = colw * 6;
            std.x = grid.x + sblock.w + 12;
            std.w = grid.w - sblock.w - 12;
            static const char *angles[2] = { "Deg", "Rad" };
            y_angle = strip_y;
            ik_segments_moving(c, sblock.x, strip_y, h_seg, angles, 2, !A.degrees, &angle_marker, xs_angle);
            int cx = xs_angle[2] + 10;
            ik_control_key(c, &A.opt[0], cx, strip_y, 86, h_seg, "Complex", 0, A.complex_ok);
            place(sci_keys, N(sci_keys), sblock, 6, 5, N(std_keys) + N(strip_keys), 6);
        }
        place(strip_keys, N(strip_keys), (struct rect){ std.x, strip_y, std.w, h_seg + 6 }, 6, 1,
              N(std_keys), 6);
        place(std_keys, N(std_keys), std, 4, 5, 0, 6);
    }
    struct rect keys_area = { area.x + pad, strip_y, area.w - 2 * pad, area.y + area.h - pad - strip_y };
    if (ik_anim_value(&A.hist_slide) < 0.999)
        draw_keys(c, reveal);
    draw_history(c, keys_area);
}

// --- the pointer --------------------------------------------------------------------------------

static int
placed_at(int x, int y)
{
    if (A.hist_open)
        return -1;
    for (int i = 0; i < nplaced; i++)
        if (in_rect(placed[i].r, x, y) && !placed[i].disabled)
            return i;
    return -1;
}

static int
segment_at(const int *xs, int n, int y0, int x, int y)
{
    if (y < y0 || y >= y0 + h_seg)
        return -1;
    for (int k = 0; k < n; k++)
        if (x >= xs[k] && x < xs[k + 1])
            return k;
    return -1;
}

int
keypad_motion(ik_canvas *c, int x, int y)
{
    (void)c;
    ik_control *over = 0;
    int i = placed_at(x, y);
    if (i >= 0)
        over = &A.keys[placed[i].id];
    else if (in_rect(r_hist_button, x, y))
        over = &A.hist_button;
    else if (A.mode == MODE_SCIENTIFIC && !A.hist_open && x >= xs_angle[2] + 10 && x < xs_angle[2] + 96 &&
             y >= y_angle && y < y_angle + h_seg)
        over = &A.opt[0];
    else if (A.hist_open && in_rect(r_hist_clear, x, y))
        over = &A.opt[7];
    int hh = -1;
    if (A.hist_open && in_rect(r_hist_panel, x, y))
        for (int k = 0; k < nhist_rows; k++)
            if (in_rect(r_hist_rows[k], x, y))
                hh = hist_row_index[k];
    int changed = hh != hist_hover;
    hist_hover = hh;
    if (over != A.hover) {
        control_hover(over);
        changed = 1;
    }
    return changed;
}

int
keypad_press(ik_canvas *c, int x, int y, int down)
{
    (void)c;
    if (down) {
        if (in_rect(r_hist_button, x, y)) {
            A.hist_open = !A.hist_open;
            A.hist_scroll = 0;
            ik_anim_to(&A.hist_slide, A.hist_open, IK_DURATION_NORMAL,
                       A.hist_open ? IK_EASE_ENTRANCE : IK_EASE_EXIT);
            return 1;
        }
        if (A.hist_open) {
            if (in_rect(r_hist_clear, x, y)) {
                int wanted = prog_mode() ? 1 : 0, k = 0;
                for (int i = 0; i < A.nhist; i++)
                    if ((A.hist[i].programmer != 0) != wanted)
                        A.hist[k++] = A.hist[i];
                A.nhist = k;
                flash(&A.opt[7]);
                app_save();
                return 1;
            }
            // A calculation from the history comes back to be used again.
            for (int k = 0; k < nhist_rows; k++) {
                if (!in_rect(r_hist_rows[k], x, y) || !in_rect(r_hist_panel, x, y))
                    continue;
                struct hist *h = &A.hist[hist_row_index[k]];
                if (h->programmer)
                    A.prog.base = h->programmer;
                field_set(&A.expr, h->expr);
                A.fresh = 0;
                A.shown_expr[0] = 0;
                preview();
                A.hist_open = 0;
                ik_anim_to(&A.hist_slide, 0, IK_DURATION_NORMAL, IK_EASE_EXIT);
                return 1;
            }
            return 0;
        }
        if (in_rect(r_field, x, y) && !A.fresh) {
            field_click(&A.expr, r_field, IK_FONT_LABEL, x, 1);
            return 1;
        }
        if (A.mode == MODE_SCIENTIFIC) {
            int s = segment_at(xs_angle, 2, y_angle, x, y);
            if (s >= 0) {
                A.degrees = s == 0;
                preview();
                return 1;
            }
            if (x >= xs_angle[2] + 10 && x < xs_angle[2] + 96 && y >= y_angle && y < y_angle + h_seg) {
                A.complex_ok = !A.complex_ok;
                flash(&A.opt[0]);
                preview();
                return 1;
            }
        }
        if (prog_mode()) {
            int s = segment_at(xs_word, 4, y_word, x, y);
            if (s >= 0) {
                prog_rewrite(set_bits, 8 << s);
                return 1;
            }
            s = segment_at(xs_sign, 2, y_word, x, y);
            if (s >= 0) {
                prog_rewrite(set_signed, s == 0);
                return 1;
            }
            static const int bases[4] = { 16, 10, 8, 2 };
            for (int k = 0; k < 4; k++)
                if (in_rect(r_base_rows[k], x, y)) {
                    prog_rewrite(set_base, bases[k]);
                    return 1;
                }
            for (int b = 0; b < A.prog.bits; b++)
                if (r_bits[b].w && in_rect((struct rect){ r_bits[b].x - 1, r_bits[b].y - 2, r_bits[b].w + 3, 18 }, x, y)) {
                    uint64_t v = (A.prog_valid || A.fresh ? A.prog_value : 0) ^ (1ULL << b);
                    char t[128];
                    format_prog(v, A.prog.base, 0, 0, t, sizeof t);
                    field_set(&A.expr, t);
                    A.fresh = 0;
                    A.shown_expr[0] = 0;
                    A.prog_value = v;
                    preview();
                    return 1;
                }
        }
        int i = placed_at(x, y);
        if (i >= 0) {
            A.held = &A.keys[placed[i].id];
            A.held_id = i;
            ik_control_press(A.held, 1);
            return 1;
        }
        return 0;
    }
    if (!A.held)
        return 0;
    ik_control_press(A.held, 0);
    int i = placed_at(x, y);
    if (i >= 0 && i == A.held_id && &A.keys[placed[i].id] == A.held)
        act(placed[i].k);
    A.held = 0;
    return 1;
}

int
keypad_wheel(int x, int y, int dir)
{
    if (!A.hist_open || !in_rect(r_hist_panel, x, y))
        return 0;
    int total = nhist_rows * 48 + 60;
    A.hist_scroll += dir * 48;
    if (A.hist_scroll > total - r_hist_panel.h)
        A.hist_scroll = total - r_hist_panel.h;
    if (A.hist_scroll < 0)
        A.hist_scroll = 0;
    return 1;
}

// --- the keyboard ------------------------------------------------------------------------------

static void
flash_key_for(const char *insert, int action)
{
    for (int i = 0; i < nplaced; i++) {
        const struct key *k = placed[i].k;
        if ((insert && k->insert && !strcmp(k->insert, insert)) || (!insert && k->action == action)) {
            flash(&A.keys[placed[i].id]);
            return;
        }
    }
}

int
keypad_key(KeySym ks, const char *text, int n, unsigned state)
{
    if (state & ControlMask)
        return 0;
    if (A.hist_open && ks == XK_Escape) {
        A.hist_open = 0;
        ik_anim_to(&A.hist_slide, 0, IK_DURATION_NORMAL, IK_EASE_EXIT);
        return 1;
    }
    if (ks == XK_Return || ks == XK_KP_Enter || (n == 1 && text[0] == '=')) {
        flash_key_for(0, A_EVAL);
        evaluate();
        return 1;
    }
    if (ks == XK_Escape) {
        flash_key_for(0, A_CLEAR);
        clear_all();
        return 1;
    }
    if (ks == XK_BackSpace && A.fresh) {
        flash_key_for(0, A_BACK);
        clear_all();
        return 1;
    }
    if (ks == XK_BackSpace || ks == XK_Delete || ks == XK_Left || ks == XK_Right ||
        ks == XK_Home || ks == XK_End || ks == XK_KP_Delete) {
        if (A.fresh) {
            // Editing what was calculated: it comes back to be changed.
            field_set(&A.expr, A.shown_expr);
            A.fresh = 0;
            A.shown_expr[0] = 0;
        }
        if (ks == XK_BackSpace)
            flash_key_for(0, A_BACK);
        field_key(&A.expr, ks, text, n, state);
        preview();
        return 1;
    }
    if (n <= 0 || (unsigned char)text[0] < 0x20)
        return 0;
    char t[16];
    snprintf(t, sizeof t, "%.*s", n, text);
    // The keyboard's letters for the hexadecimal digits are the keys' capitals.
    if (prog_mode() && n == 1 && t[0] >= 'a' && t[0] <= 'f' && A.prog.base == 16) {
        // ...unless they begin a word: "and", "ans"
        int c0 = A.expr.caret ? A.expr.buf[A.expr.caret - 1] : ' ';
        if (!isalpha(c0) || (c0 >= 'A' && c0 <= 'F'))
            t[0] = (char)toupper((unsigned char)t[0]);
    }
    flash_key_for(t, 0);
    type(t);
    return 1;
}

void
keypad_paste(const char *text)
{
    type(text);
}

void
keypad_copy(int expression)
{
    if (expression) {
        app_copy(A.fresh ? A.shown_expr : A.expr.buf);
        return;
    }
    if (prog_mode() && (A.fresh || A.prog_valid) && !A.result_error) {
        char t[96];
        format_prog(A.prog_value, A.prog.base, 0, 1, t, sizeof t);
        app_copy(t);
        return;
    }
    if (A.result[0] && !A.result_error)
        app_copy(A.result);
    else
        app_copy(A.expr.buf);
}
