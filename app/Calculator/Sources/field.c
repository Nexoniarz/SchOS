// SPDX-License-Identifier: GPL-2.0-or-later
//
// A line of text being typed in: the expression, a function to graph, a value
// to convert. Byte offsets, moved a whole UTF-8 character at a time.
#include "app.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void
pretty(const char *s, int n, char *out, size_t cap)
{
    size_t o = 0;
    for (int i = 0; i < n && s[i] && o + 4 < cap; i++) {
        if (s[i] == '*' && s[i + 1] != '*' && (i == 0 || s[i - 1] != '*')) {
            memcpy(out + o, "\xc3\x97", 2);         // ×
            o += 2;
        } else if (s[i] == '/') {
            memcpy(out + o, "\xc3\xb7", 2);         // ÷
            o += 2;
        } else {
            out[o++] = s[i];
        }
    }
    out[o] = 0;
}

static int
shown_w(const struct field *f, const ik_font *font, int n)
{
    char tmp[FIELD_MAX * 2];
    if (f->pretty)
        pretty(f->buf, n, tmp, sizeof tmp);
    else
        snprintf(tmp, sizeof tmp, "%.*s", n, f->buf);
    return ik_text_w(font, tmp);
}

void
field_set(struct field *f, const char *s)
{
    snprintf(f->buf, sizeof f->buf, "%s", s ? s : "");
    f->len = (int)strlen(f->buf);
    f->caret = f->len;
}

void
field_clear(struct field *f)
{
    field_set(f, "");
    f->scroll = 0;
}

void
field_insert(struct field *f, const char *s)
{
    // Only printable text: a paste's line breaks become spaces, the rest goes.
    char clean[FIELD_MAX];
    size_t n = 0;
    for (const char *p = s; *p && n + 1 < sizeof clean; p++) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '\n' || ch == '\r' || ch == '\t')
            ch = ' ';
        if (ch < 0x20 || ch == 0x7F)
            continue;
        clean[n++] = (char)ch;
    }
    clean[n] = 0;
    if (f->len + (int)n >= FIELD_MAX)
        n = (size_t)(FIELD_MAX - 1 - f->len);
    if (!n)
        return;
    memmove(f->buf + f->caret + n, f->buf + f->caret, (size_t)(f->len - f->caret + 1));
    memcpy(f->buf + f->caret, clean, n);
    f->len += (int)n;
    f->caret += (int)n;
}

static int
prev_char(const struct field *f, int i)
{
    if (i <= 0)
        return 0;
    i--;
    while (i > 0 && (f->buf[i] & 0xC0) == 0x80)
        i--;
    return i;
}

static int
next_char(const struct field *f, int i)
{
    if (i >= f->len)
        return f->len;
    i++;
    while (i < f->len && (f->buf[i] & 0xC0) == 0x80)
        i++;
    return i;
}

static int
word_left(const struct field *f, int i)
{
    while (i > 0 && f->buf[i - 1] == ' ')
        i--;
    int alnum = i > 0 && (isalnum((unsigned char)f->buf[i - 1]) || f->buf[i - 1] == '.');
    while (i > 0 && f->buf[i - 1] != ' ' &&
           (isalnum((unsigned char)f->buf[i - 1]) || f->buf[i - 1] == '.') == alnum)
        i--;
    return i;
}

int
field_key(struct field *f, KeySym ks, const char *text, int n, unsigned state)
{
    int ctrl = state & ControlMask;
    switch (ks) {
    case XK_Left: case XK_KP_Left:
        f->caret = ctrl ? word_left(f, f->caret) : prev_char(f, f->caret);
        return 1;
    case XK_Right: case XK_KP_Right:
        if (ctrl) {
            while (f->caret < f->len && f->buf[f->caret] == ' ')
                f->caret++;
            while (f->caret < f->len && f->buf[f->caret] != ' ')
                f->caret = next_char(f, f->caret);
        } else
            f->caret = next_char(f, f->caret);
        return 1;
    case XK_Home: case XK_KP_Home:
        f->caret = 0;
        return 1;
    case XK_End: case XK_KP_End:
        f->caret = f->len;
        return 1;
    case XK_BackSpace: {
        int from = ctrl ? word_left(f, f->caret) : prev_char(f, f->caret);
        memmove(f->buf + from, f->buf + f->caret, (size_t)(f->len - f->caret + 1));
        f->len -= f->caret - from;
        f->caret = from;
        return 1;
    }
    case XK_Delete: case XK_KP_Delete: {
        int to = next_char(f, f->caret);
        memmove(f->buf + f->caret, f->buf + to, (size_t)(f->len - to + 1));
        f->len -= to - f->caret;
        return 1;
    }
    }
    if (ctrl || n <= 0 || (unsigned char)text[0] < 0x20 || text[0] == 0x7F)
        return 0;
    char t[16];
    snprintf(t, sizeof t, "%.*s", n, text);
    field_insert(f, t);
    return 1;
}

void
field_draw(ik_canvas *c, struct field *f, struct rect r, const ik_font *font, ik_rgb ink,
           int focused, int align_right)
{
    char shown[FIELD_MAX * 2];
    if (f->pretty)
        pretty(f->buf, f->len, shown, sizeof shown);
    else
        snprintf(shown, sizeof shown, "%s", f->buf);
    int tw = ik_text_w(font, shown), cw = shown_w(f, font, f->caret);
    // Scrolled so that the caret is in view, and no further than needed.
    if (tw <= r.w) {
        f->scroll = 0;
    } else {
        if (cw - f->scroll > r.w - 2)
            f->scroll = cw - r.w + 2;
        if (cw - f->scroll < 0)
            f->scroll = cw;
        if (f->scroll > tw - r.w + 2)
            f->scroll = tw - r.w + 2;
        if (f->scroll < 0)
            f->scroll = 0;
    }
    int x = tw <= r.w && align_right ? r.x + r.w - tw : r.x - f->scroll;
    int base = r.y + (r.h + ik_font_ascent(font)) / 2 - 1;
    ik_clip(c, r.x - 1, r.y, r.w + 3, r.h);
    ik_text(c, font, x, base, shown, ink);
    if (focused) {
        int h = ik_font_ascent(font) + 3;
        ik_fill(c, x + cw, base - h + 2, 2, h + 1, IK_ACCENT);
    }
    ik_unclip(c);
}

void
field_click(struct field *f, struct rect r, const ik_font *font, int x, int align_right)
{
    int tw = shown_w(f, font, f->len);
    int x0 = tw <= r.w && align_right ? r.x + r.w - tw : r.x - f->scroll;
    int best = 0, bestd = 1 << 30;
    for (int i = 0; i <= f->len; i = i < f->len ? next_char(f, i) : f->len + 1) {
        int d = abs(x0 + shown_w(f, font, i) - x);
        if (d < bestd) {
            bestd = d;
            best = i;
        }
        if (i == f->len)
            break;
    }
    f->caret = best;
}
