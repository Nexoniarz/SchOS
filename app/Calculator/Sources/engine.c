// SPDX-License-Identifier: GPL-2.0-or-later
//
// Calculator's mathematics: see engine.h. Nothing here knows about windows.
#include "engine.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PI 3.14159265358979323846

// --- messages ------------------------------------------------------------------------

static int
fail(struct calc_status *st, enum calc_error e, int pos, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

#include <stdarg.h>

static int
fail(struct calc_status *st, enum calc_error e, int pos, const char *fmt, ...)
{
    st->error = e;
    st->pos = pos;
    st->detail[0] = 0;
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(st->detail, sizeof st->detail, fmt, ap);
        va_end(ap);
    }
    return -1;
}

const char *
calc_message(const struct calc_status *st, char *buf, size_t cap)
{
    const char *d = st->detail;
    switch (st->error) {
    case CALC_OK:            snprintf(buf, cap, "%s", ""); break;
    case CALC_EMPTY:         snprintf(buf, cap, "Nothing to calculate"); break;
    case CALC_SYNTAX:
        if (*d)
            snprintf(buf, cap, "%s", d);
        else
            snprintf(buf, cap, "The expression is incomplete");
        break;
    case CALC_UNBALANCED:    snprintf(buf, cap, "%s", *d ? d : "Parentheses do not match"); break;
    case CALC_UNKNOWN:       snprintf(buf, cap, "Unknown name '%s'", d); break;
    case CALC_ARITY:         snprintf(buf, cap, "%s", d); break;
    case CALC_DIV_ZERO:      snprintf(buf, cap, "%s", *d ? d : "Cannot divide by zero"); break;
    // 0 / 0 has no value at all -- not infinity, not anything -- and the
    // calculator says so in its own words. Every other division by zero gets
    // the plain message above, and both stop the calculation the same way.
    case CALC_ZERO_BY_ZERO:  snprintf(buf, cap, "You goofball, you can't do that!"); break;
    case CALC_DOMAIN:        snprintf(buf, cap, "%s", *d ? d : "Outside the function's domain"); break;
    case CALC_NEEDS_COMPLEX:
        snprintf(buf, cap, "%s is not a real number. Turn on complex numbers", *d ? d : "The result");
        break;
    case CALC_OVERFLOW:      snprintf(buf, cap, "%s", *d ? d : "The result is too large"); break;
    case CALC_BAD_DIGIT:     snprintf(buf, cap, "%s", d); break;
    case CALC_TOO_WIDE:      snprintf(buf, cap, "%s", d); break;
    case CALC_SHIFT:         snprintf(buf, cap, "%s", d); break;
    case CALC_TOO_COMPLEX:   snprintf(buf, cap, "The expression is too long or too deeply nested"); break;
    }
    return buf;
}

// --- formatting ----------------------------------------------------------------------

void
calc_format_real(double v, int digits, char *out, size_t cap)
{
    if (digits < 1 || digits > 17)
        digits = 15;
    if (v == 0 || !isfinite(v)) {
        snprintf(out, cap, "%s", v == 0 ? "0" : isnan(v) ? "NaN" : v > 0 ? "inf" : "-inf");
        return;
    }
    char tmp[64];
    snprintf(tmp, sizeof tmp, "%.*g", digits, v);
    // "1.5e+20" reads as "1.5e20", "1e-05" as "1e-5": the same number, as a
    // person writes it, and the engine reads it back.
    char *e = strchr(tmp, 'e');
    if (e) {
        char mant[40], *m = mant;
        snprintf(mant, sizeof mant, "%.*s", (int)(e - tmp), tmp);
        int ex = atoi(e + 1);
        snprintf(out, cap, "%se%d", m, ex);
    } else {
        snprintf(out, cap, "%s", tmp);
    }
    if (!strcmp(out, "-0"))
        snprintf(out, cap, "0");
}

void
calc_format(calc_num v, int digits, char *out, size_t cap)
{
    double re = creal(v), im = cimag(v);
    char a[48], b[48];
    if (im == 0) {
        calc_format_real(re, digits, out, cap);
        return;
    }
    calc_format_real(fabs(im), digits, b, sizeof b);
    const char *ib = strcmp(b, "1") ? b : "";
    if (re == 0) {
        snprintf(out, cap, "%s%si", im < 0 ? "-" : "", ib);
        return;
    }
    calc_format_real(re, digits, a, sizeof a);
    snprintf(out, cap, "%s %c %si", a, im < 0 ? '-' : '+', ib);
}

// --- the real and complex engine -------------------------------------------------------

enum {
    OP_PUSH, OP_X, OP_ANS, OP_NEG, OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD, OP_POW,
    OP_FACT, OP_PCT, OP_PCTADD, OP_PCTSUB, OP_DEG, OP_CALL,
};

enum {
    F_SIN, F_COS, F_TAN, F_ASIN, F_ACOS, F_ATAN, F_ATAN2, F_SINH, F_COSH, F_TANH,
    F_ASINH, F_ACOSH, F_ATANH, F_LN, F_LOG, F_LOG2, F_EXP, F_SQRT, F_CBRT, F_ROOT,
    F_ABS, F_FLOOR, F_CEIL, F_ROUND, F_SIGN, F_GAMMA, F_FACT, F_NCR, F_NPR, F_MOD,
    F_MIN, F_MAX, F_RE, F_IM, F_ARG, F_CONJ,
};

static const struct fn {
    const char *name;
    short id;
    unsigned char min, max;
} fns[] = {
    { "sin", F_SIN, 1, 1 },     { "cos", F_COS, 1, 1 },     { "tan", F_TAN, 1, 1 },
    { "asin", F_ASIN, 1, 1 },   { "acos", F_ACOS, 1, 1 },   { "atan", F_ATAN, 1, 1 },
    { "arcsin", F_ASIN, 1, 1 }, { "arccos", F_ACOS, 1, 1 }, { "arctan", F_ATAN, 1, 1 },
    { "atan2", F_ATAN2, 2, 2 },
    { "sinh", F_SINH, 1, 1 },   { "cosh", F_COSH, 1, 1 },   { "tanh", F_TANH, 1, 1 },
    { "asinh", F_ASINH, 1, 1 }, { "acosh", F_ACOSH, 1, 1 }, { "atanh", F_ATANH, 1, 1 },
    { "ln", F_LN, 1, 1 },       { "log", F_LOG, 1, 2 },     { "log10", F_LOG, 1, 1 },
    { "lg", F_LOG, 1, 1 },      { "log2", F_LOG2, 1, 1 },   { "exp", F_EXP, 1, 1 },
    { "sqrt", F_SQRT, 1, 1 },   { "cbrt", F_CBRT, 1, 1 },   { "root", F_ROOT, 2, 2 },
    { "abs", F_ABS, 1, 1 },     { "floor", F_FLOOR, 1, 1 }, { "ceil", F_CEIL, 1, 1 },
    { "round", F_ROUND, 1, 1 }, { "sign", F_SIGN, 1, 1 },   { "gamma", F_GAMMA, 1, 1 },
    { "fact", F_FACT, 1, 1 },   { "ncr", F_NCR, 2, 2 },     { "npr", F_NPR, 2, 2 },
    { "nCr", F_NCR, 2, 2 },     { "nPr", F_NPR, 2, 2 },     { "mod", F_MOD, 2, 2 },
    { "min", F_MIN, 2, 2 },     { "max", F_MAX, 2, 2 },     { "re", F_RE, 1, 1 },
    { "im", F_IM, 1, 1 },       { "arg", F_ARG, 1, 1 },     { "conj", F_CONJ, 1, 1 },
};

static const char *
fn_name(int id)
{
    for (unsigned i = 0; i < sizeof fns / sizeof fns[0]; i++)
        if (fns[i].id == id)
            return fns[i].name;
    return "?";
}

enum tok {
    T_END, T_NUM, T_NAME, T_PLUS, T_MINUS, T_MUL, T_DIV, T_POW, T_FACT, T_PCT,
    T_LP, T_RP, T_COMMA, T_SQRT, T_SQ, T_CUBE, T_DEG, T_MOD, T_BAD,
};

struct lex {
    const char *s;
    int p;                  // where the next token starts
    enum tok t;
    int tpos, tlen;
    double num;
    char name[32];
};

// The UTF-8 a keyboard, a paste or the keypad may bring: × ÷ − · π √ ² ³ °.
static int
utf8_is(const char *s, const char *seq)
{
    return !strncmp(s, seq, strlen(seq));
}

static void
next(struct lex *L)
{
    const char *s = L->s;
    while (s[L->p] == ' ' || s[L->p] == '\t' || s[L->p] == '\n' || s[L->p] == '\r')
        L->p++;
    L->tpos = L->p;
    const char *c = s + L->p;
    int len = 1;
    if (!*c) {
        L->t = T_END;
        len = 0;
    } else if (isdigit((unsigned char)*c) || (*c == '.' && isdigit((unsigned char)c[1]))) {
        const char *e = c;
        while (isdigit((unsigned char)*e))
            e++;
        if (*e == '.') {
            e++;
            while (isdigit((unsigned char)*e))
                e++;
        }
        // An exponent only when digits follow: "2e3" is 2000, "2e" is 2 times e.
        if ((*e == 'e' || *e == 'E') &&
            (isdigit((unsigned char)e[1]) ||
             ((e[1] == '+' || e[1] == '-') && isdigit((unsigned char)e[2])))) {
            e += 2;
            while (isdigit((unsigned char)*e))
                e++;
        }
        char buf[64];
        snprintf(buf, sizeof buf, "%.*s", (int)(e - c), c);
        L->num = strtod(buf, 0);
        L->t = T_NUM;
        len = (int)(e - c);
    } else if (isalpha((unsigned char)*c) || *c == '_') {
        const char *e = c;
        while (isalnum((unsigned char)*e) || *e == '_')
            e++;
        len = (int)(e - c);
        snprintf(L->name, sizeof L->name, "%.*s", len, c);
        L->t = strcmp(L->name, "mod") ? T_NAME : T_MOD;
    } else if (utf8_is(c, "\xcf\x80")) {            // π
        snprintf(L->name, sizeof L->name, "pi");
        L->t = T_NAME;
        len = 2;
    } else if (utf8_is(c, "\xc3\x97") || utf8_is(c, "\xc2\xb7")) {   // × ·
        L->t = T_MUL;
        len = 2;
    } else if (utf8_is(c, "\xc3\xb7")) {            // ÷
        L->t = T_DIV;
        len = 2;
    } else if (utf8_is(c, "\xe2\x88\x92")) {        // −
        L->t = T_MINUS;
        len = 3;
    } else if (utf8_is(c, "\xe2\x88\x9a")) {        // √
        L->t = T_SQRT;
        len = 3;
    } else if (utf8_is(c, "\xc2\xb2")) {            // ²
        L->t = T_SQ;
        len = 2;
    } else if (utf8_is(c, "\xc2\xb3")) {            // ³
        L->t = T_CUBE;
        len = 2;
    } else if (utf8_is(c, "\xc2\xb0")) {            // °
        L->t = T_DEG;
        len = 2;
    } else {
        switch (*c) {
        case '+': L->t = T_PLUS; break;
        case '-': L->t = T_MINUS; break;
        case '*':
            if (c[1] == '*') {
                L->t = T_POW;
                len = 2;
            } else
                L->t = T_MUL;
            break;
        case '/': L->t = T_DIV; break;
        case '^': L->t = T_POW; break;
        case '!': L->t = T_FACT; break;
        case '%': L->t = T_PCT; break;
        case '(': L->t = T_LP; break;
        case ')': L->t = T_RP; break;
        case ',': L->t = T_COMMA; break;
        default:
            L->t = T_BAD;
            // a whole UTF-8 character, for the message
            if ((unsigned char)*c >= 0xC0)
                while ((c[len] & 0xC0) == 0x80)
                    len++;
            break;
        }
    }
    L->tlen = len;
    L->p += len;
}

struct parser {
    struct lex L;
    struct calc_program *prog;
    struct calc_status *st;
    int allow_x, depth, stack;
};

static int
emit(struct parser *P, int kind, int argc, int fn, int pos, calc_num v)
{
    struct calc_program *g = P->prog;
    if (g->n >= CALC_MAXCODE)
        return fail(P->st, CALC_TOO_COMPLEX, pos, 0);
    g->code[g->n++] = (struct calc_op){ .kind = (unsigned char)kind, .argc = (unsigned char)argc,
                                         .fn = (short)fn, .pos = pos, .value = v };
    // What the program will have on its stack here, so that running it can
    // never go past CALC_MAXSTACK.
    switch (kind) {
    case OP_PUSH: case OP_X: case OP_ANS: P->stack++; break;
    case OP_NEG: case OP_FACT: case OP_PCT: case OP_DEG: break;
    case OP_CALL: P->stack -= argc - 1; break;
    default: P->stack--; break;
    }
    if (P->stack > CALC_MAXSTACK)
        return fail(P->st, CALC_TOO_COMPLEX, pos, 0);
    return 0;
}

static void
tok_text(const struct lex *L, char *out, size_t cap)
{
    if (L->t == T_END)
        snprintf(out, cap, "end");
    else
        snprintf(out, cap, "%.*s", L->tlen > 20 ? 20 : L->tlen, L->s + L->tpos);
}

static int
unexpected(struct parser *P)
{
    char t[32];
    if (P->L.t == T_END)
        return fail(P->st, CALC_SYNTAX, P->L.tpos, "The expression ends too soon");
    if (P->L.t == T_RP)
        return fail(P->st, CALC_UNBALANCED, P->L.tpos, "There is a ')' without a '('");
    tok_text(&P->L, t, sizeof t);
    if (P->L.t == T_BAD)
        return fail(P->st, CALC_SYNTAX, P->L.tpos, "'%s' is not something the calculator knows", t);
    return fail(P->st, CALC_SYNTAX, P->L.tpos, "'%s' cannot be here", t);
}

static int starts_operand(enum tok t) { return t == T_NUM || t == T_NAME || t == T_LP || t == T_SQRT; }

static int parse_expr(struct parser *P);
static int parse_unary(struct parser *P, int *pct);

static const struct fn *
find_fn(const char *name)
{
    for (unsigned i = 0; i < sizeof fns / sizeof fns[0]; i++)
        if (!strcmp(fns[i].name, name))
            return &fns[i];
    return 0;
}

static int
parse_call(struct parser *P, const struct fn *f, int pos)
{
    int argc = 0;
    if (P->L.t == T_LP) {
        next(&P->L);
        if (P->L.t == T_RP) {
            next(&P->L);
        } else {
            for (;;) {
                if (parse_expr(P))
                    return -1;
                argc++;
                if (P->L.t == T_COMMA) {
                    next(&P->L);
                    continue;
                }
                if (P->L.t == T_RP) {
                    next(&P->L);
                    break;
                }
                if (P->L.t == T_END)            // closed by the end, as typed so far
                    break;
                return unexpected(P);
            }
        }
    } else if (starts_operand(P->L.t) || P->L.t == T_MINUS) {
        // "sin 30", "ln 2": a function of what follows, as written by hand.
        int pct;
        if (parse_unary(P, &pct))
            return -1;
        argc = 1;
    } else {
        return fail(P->st, CALC_SYNTAX, pos, "%s needs an argument, as in %s(x)", f->name, f->name);
    }
    if (argc < f->min || argc > f->max) {
        if (f->min == f->max)
            return fail(P->st, CALC_ARITY, pos, "%s takes %d argument%s", f->name, f->min,
                        f->min == 1 ? "" : "s");
        return fail(P->st, CALC_ARITY, pos, "%s takes %d or %d arguments", f->name, f->min, f->max);
    }
    return emit(P, OP_CALL, argc, f->id, pos, 0);
}

static int
parse_primary(struct parser *P)
{
    if (++P->depth > 48)
        return fail(P->st, CALC_TOO_COMPLEX, P->L.tpos, 0);
    int pos = P->L.tpos, r = 0;
    switch (P->L.t) {
    case T_NUM: {
        double v = P->L.num;
        if (isinf(v)) {
            r = fail(P->st, CALC_OVERFLOW, pos, "The number is too large");
            break;
        }
        next(&P->L);
        r = emit(P, OP_PUSH, 0, 0, pos, v);
        break;
    }
    case T_LP:
        next(&P->L);
        if (P->L.t == T_RP) {
            r = fail(P->st, CALC_SYNTAX, P->L.tpos, "There is nothing between the parentheses");
            break;
        }
        if ((r = parse_expr(P)))
            break;
        if (P->L.t == T_RP)
            next(&P->L);
        else if (P->L.t != T_END)       // an open parenthesis at the end closes itself
            r = unexpected(P);
        break;
    case T_SQRT: {
        next(&P->L);
        int pct;
        if (!(r = parse_unary(P, &pct)))
            r = emit(P, OP_CALL, 1, F_SQRT, pos, 0);
        break;
    }
    case T_NAME: {
        char name[32];
        snprintf(name, sizeof name, "%s", P->L.name);
        next(&P->L);
        const struct fn *f = find_fn(name);
        if (f) {
            r = parse_call(P, f, pos);
        } else if (!strcmp(name, "pi")) {
            r = emit(P, OP_PUSH, 0, 0, pos, PI);
        } else if (!strcmp(name, "tau")) {
            r = emit(P, OP_PUSH, 0, 0, pos, 2 * PI);
        } else if (!strcmp(name, "e")) {
            r = emit(P, OP_PUSH, 0, 0, pos, 2.71828182845904523536);
        } else if (!strcmp(name, "phi")) {
            r = emit(P, OP_PUSH, 0, 0, pos, 1.61803398874989484820);
        } else if (!strcmp(name, "i")) {
            r = emit(P, OP_PUSH, 0, 0, pos, I);
        } else if (!strcmp(name, "ans") || !strcmp(name, "Ans")) {
            r = emit(P, OP_ANS, 0, 0, pos, 0);
        } else if (P->allow_x && !strcmp(name, "x")) {
            r = emit(P, OP_X, 0, 0, pos, 0);
            P->prog->uses_x = 1;
        } else {
            r = fail(P->st, CALC_UNKNOWN, pos, "%s", name);
        }
        break;
    }
    default:
        r = unexpected(P);
        break;
    }
    P->depth--;
    return r;
}

static int
parse_postfix(struct parser *P, int *pct)
{
    if (parse_primary(P))
        return -1;
    *pct = 0;
    for (;;) {
        int pos = P->L.tpos;
        switch (P->L.t) {
        case T_FACT: next(&P->L); if (emit(P, OP_FACT, 0, 0, pos, 0)) return -1; *pct = 0; break;
        case T_PCT:  next(&P->L); if (emit(P, OP_PCT, 0, 0, pos, 0)) return -1; *pct = 1; break;
        case T_DEG:  next(&P->L); if (emit(P, OP_DEG, 0, 0, pos, 0)) return -1; *pct = 0; break;
        case T_SQ:
        case T_CUBE:
            next(&P->L);
            if (emit(P, OP_PUSH, 0, 0, pos, P->L.s[pos + 1] == '\xb2' ? 2 : 3) ||
                emit(P, OP_POW, 0, 0, pos, 0))
                return -1;
            *pct = 0;
            break;
        default:
            return 0;
        }
    }
}

// Exponents bind tighter than a sign and to the right: -2^2 is -4, 2^3^2 is 512.
static int
parse_power(struct parser *P, int *pct)
{
    if (parse_postfix(P, pct))
        return -1;
    if (P->L.t == T_POW) {
        int pos = P->L.tpos, dummy;
        next(&P->L);
        if (parse_unary(P, &dummy) || emit(P, OP_POW, 0, 0, pos, 0))
            return -1;
        *pct = 0;
    }
    return 0;
}

static int
parse_unary(struct parser *P, int *pct)
{
    if (++P->depth > 48)
        return fail(P->st, CALC_TOO_COMPLEX, P->L.tpos, 0);
    int r;
    if (P->L.t == T_MINUS) {
        int pos = P->L.tpos;
        next(&P->L);
        r = parse_unary(P, pct) || emit(P, OP_NEG, 0, 0, pos, 0) ? -1 : 0;
    } else if (P->L.t == T_PLUS) {
        next(&P->L);
        r = parse_unary(P, pct);
    } else {
        r = parse_power(P, pct);
    }
    P->depth--;
    return r;
}

// Multiplication, division and mod, and multiplication by juxtaposition --
// 2pi, 3(4+1), (1+i)(1-i), 2x -- all at the same level, left to right, so
// 1/2pi is (1/2)pi, as written. *pct says the term is only "n%".
static int
parse_term(struct parser *P, int *pct)
{
    if (parse_unary(P, pct))
        return -1;
    int alone = 1;
    for (;;) {
        int pos = P->L.tpos, kind, dummy;
        if (P->L.t == T_MUL || P->L.t == T_DIV || P->L.t == T_MOD) {
            kind = P->L.t == T_MUL ? OP_MUL : P->L.t == T_DIV ? OP_DIV : OP_MOD;
            next(&P->L);
        } else if (starts_operand(P->L.t) && P->L.t != T_NUM) {
            kind = OP_MUL;
        } else {
            break;
        }
        if (parse_unary(P, &dummy) || emit(P, kind, 0, 0, pos, 0))
            return -1;
        alone = 0;
    }
    if (!alone)
        *pct = 0;
    return 0;
}

// "a + b%" is a plus b percent of a, as on every calculator: 50 + 10% is 55.
// Elsewhere n% is n/100: 200 * 10% is 20.
static int
parse_expr(struct parser *P)
{
    int pct;
    if (parse_term(P, &pct))
        return -1;
    while (P->L.t == T_PLUS || P->L.t == T_MINUS) {
        int pos = P->L.tpos, plus = P->L.t == T_PLUS;
        next(&P->L);
        if (parse_term(P, &pct))
            return -1;
        int kind = pct ? (plus ? OP_PCTADD : OP_PCTSUB) : (plus ? OP_ADD : OP_SUB);
        if (emit(P, kind, 0, 0, pos, 0))
            return -1;
    }
    return 0;
}

int
calc_compile(const char *text, int allow_x, struct calc_program *prog, struct calc_status *st)
{
    memset(prog, 0, sizeof *prog);
    st->error = CALC_OK;
    st->pos = -1;
    st->detail[0] = 0;
    struct parser P = { .L = { .s = text ? text : "" }, .prog = prog, .st = st, .allow_x = allow_x };
    next(&P.L);
    if (P.L.t == T_END)
        return fail(st, CALC_EMPTY, 0, 0);
    if (parse_expr(&P))
        return -1;
    if (P.L.t != T_END)
        return unexpected(&P);
    return 0;
}

// --- running --------------------------------------------------------------------------

struct run {
    const struct calc_env *env;
    struct calc_status *st;
    int pos;
};

static int is_real(calc_num z) { return cimag(z) == 0; }

// Complex multiplication and division written out. The C operators call
// compiler-rt's __muldc3 and __divdc3, which SchOS's applications do not
// link; and written out, a real operand stays exactly real.
static calc_num
cmul(calc_num a, calc_num b)
{
    double ar = creal(a), ai = cimag(a), br = creal(b), bi = cimag(b);
    if (ai == 0 && bi == 0)
        return ar * br;
    return CMPLX(ar * br - ai * bi, ar * bi + ai * br);
}

// Smith's algorithm: no overflow in the intermediate products.
static calc_num
cdiv(calc_num a, calc_num b)
{
    double ar = creal(a), ai = cimag(a), br = creal(b), bi = cimag(b);
    if (bi == 0)
        return CMPLX(ar / br, ai / br);
    if (fabs(br) >= fabs(bi)) {
        double r = bi / br, d = br + bi * r;
        return CMPLX((ar + ai * r) / d, (ai - ar * r) / d);
    }
    double r = br / bi, d = br * r + bi;
    return CMPLX((ar * r + ai) / d, (ai * r - ar) / d);
}
static int is_int(double x) { return isfinite(x) && x == floor(x); }

static calc_num to_rad(const struct run *R, calc_num z) { return R->env->degrees ? z * (PI / 180) : z; }
static calc_num from_rad(const struct run *R, calc_num z) { return R->env->degrees ? z * (180 / PI) : z; }

// Complex where the real answer does not exist, if the person allows it.
static int
complex_or(struct run *R, calc_num z, calc_num *out, const char *what)
{
    if (!R->env->complex_ok)
        return fail(R->st, CALC_NEEDS_COMPLEX, R->pos, "%s", what);
    *out = z;
    return 0;
}

// The angle as a whole number of quarter turns, when it is one: sin, cos and
// tan are then exact -- sin(180°) is 0, not 1.2e-16, and tan(90°) is an error,
// not 1.6e16. In radians it recognises the multiples of pi/2 a person types.
static int
quarter_turns(const struct run *R, double x, long long *k)
{
    double q = R->env->degrees ? x / 90.0 : x / (PI / 2);
    double r = nearbyint(q);
    if (fabs(q) > 1e15)
        return 0;
    if (R->env->degrees ? q != r : fabs(q - r) > 1e-12 * fmax(1, fabs(q)))
        return 0;
    *k = (((long long)r % 4) + 4) % 4;
    return 1;
}

static int
trig(struct run *R, int fn, calc_num a, calc_num *out)
{
    if (!is_real(a)) {
        calc_num z = to_rad(R, a);
        *out = fn == F_SIN ? csin(z) : fn == F_COS ? ccos(z) : ctan(z);
        return 0;
    }
    double x = creal(a);
    long long k;
    if (quarter_turns(R, x, &k)) {
        static const double s[4] = { 0, 1, 0, -1 }, c[4] = { 1, 0, -1, 0 };
        if (fn == F_SIN) *out = s[k];
        else if (fn == F_COS) *out = c[k];
        else if (k & 1) {
            char v[48];
            calc_format_real(x, 12, v, sizeof v);
            return fail(R->st, CALC_DOMAIN, R->pos, R->env->degrees ? "tan is undefined at %s\xc2\xb0"
                                                                     : "tan is undefined at %s (pi/2 and its odd multiples)", v);
        } else *out = 0;
        return 0;
    }
    if (R->env->degrees)
        x = fmod(x, 360.0);
    double r = creal(to_rad(R, x));
    *out = fn == F_SIN ? sin(r) : fn == F_COS ? cos(r) : tan(r);
    return 0;
}

static int
factorial(struct run *R, calc_num a, calc_num *out)
{
    if (!is_real(a))
        return fail(R->st, CALC_DOMAIN, R->pos, "Factorial needs a real number");
    double x = creal(a);
    if (is_int(x)) {
        if (x < 0)
            return fail(R->st, CALC_DOMAIN, R->pos, "Factorial is undefined for negative integers");
        if (x > 170)
            return fail(R->st, CALC_OVERFLOW, R->pos, "%.0f! is too large", x);
        double r = 1;
        for (int i = 2; i <= (int)x; i++)
            r *= i;
        *out = r;
        return 0;
    }
    double r = tgamma(x + 1);           // the factorial of a fraction is gamma's
    if (isinf(r))
        return fail(R->st, CALC_OVERFLOW, R->pos, "The factorial is too large");
    *out = r;
    return 0;
}

// a^b, exact where it can be: integer powers of complex numbers by
// multiplication ((1+i)^2 is 2i, not 1.2e-16 + 2i), real roots of negative
// numbers only when complex numbers are on.
static int
power(struct run *R, calc_num a, calc_num b, calc_num *out)
{
    if (a == 0) {
        if (b == 0) {
            *out = 1;                   // 0^0 = 1, the convention of every library
            return 0;
        }
        if (is_real(b) && creal(b) > 0) {
            *out = 0;
            return 0;
        }
        if (is_real(b))
            return fail(R->st, CALC_DIV_ZERO, R->pos, "Zero to a negative power divides by zero");
        return fail(R->st, CALC_DOMAIN, R->pos, "Zero to a complex power is undefined");
    }
    if (is_real(a) && is_real(b)) {
        double x = creal(a), y = creal(b);
        if (x < 0 && !is_int(y))
            return complex_or(R, cpow(a, b), out, "A negative number to a fractional power");
        double r = pow(x, y);
        if (isinf(r))
            return fail(R->st, CALC_OVERFLOW, R->pos, "The power is too large");
        *out = r;
        return 0;
    }
    if (is_real(b) && is_int(creal(b)) && fabs(creal(b)) <= 1024) {
        long n = (long)fabs(creal(b));
        calc_num r = 1, base = a;
        while (n) {
            if (n & 1)
                r = cmul(r, base);
            base = cmul(base, base);
            n >>= 1;
        }
        *out = creal(b) < 0 ? cdiv(1, r) : r;
        return 0;
    }
    *out = cpow(a, b);
    return 0;
}

static int
divide(struct run *R, calc_num a, calc_num b, calc_num *out)
{
    if (b == 0) {
        if (a == 0)
            return fail(R->st, CALC_ZERO_BY_ZERO, R->pos, 0);
        return fail(R->st, CALC_DIV_ZERO, R->pos, 0);
    }
    *out = cdiv(a, b);
    return 0;
}

// Floored, as in mathematics: -7 mod 3 is 2, and the result has the divisor's sign.
static int
modulo(struct run *R, calc_num a, calc_num b, calc_num *out)
{
    if (!is_real(a) || !is_real(b))
        return fail(R->st, CALC_DOMAIN, R->pos, "mod needs real numbers");
    double x = creal(a), y = creal(b);
    if (y == 0)
        return fail(R->st, CALC_DIV_ZERO, R->pos, "The remainder of a division by zero is undefined");
    double r = fmod(x, y);
    if (r != 0 && ((r < 0) != (y < 0)))
        r += y;
    *out = r;
    return 0;
}

static int
need_real(struct run *R, calc_num a, int fn)
{
    if (!is_real(a))
        return fail(R->st, CALC_DOMAIN, R->pos, "%s needs a real number", fn_name(fn));
    return 0;
}

static int
logarithm(struct run *R, calc_num a, double (*real)(double), calc_num div, const char *name, calc_num *out)
{
    if (a == 0)
        return fail(R->st, CALC_DOMAIN, R->pos, "%s is undefined at 0", name);
    if (is_real(a) && creal(a) > 0) {
        *out = real(creal(a));
        return 0;
    }
    char what[48];
    snprintf(what, sizeof what, "The %s of a negative number", name);
    return complex_or(R, cdiv(clog(a), div), out, what);
}

static int
call(struct run *R, int fn, calc_num *v, int argc, calc_num *out)
{
    calc_num a = v[0], b = argc > 1 ? v[1] : 0;
    double x = creal(a);
    switch (fn) {
    case F_SIN: case F_COS: case F_TAN:
        return trig(R, fn, a, out);
    case F_ASIN: case F_ACOS:
        if (is_real(a) && fabs(x) <= 1) {
            *out = from_rad(R, fn == F_ASIN ? asin(x) : acos(x));
            // asin(1) in degrees is 90, not 90.00000000000001
            if (R->env->degrees)
                *out = nearbyint(creal(*out) * 1e9) / 1e9 == nearbyint(creal(*out))
                    ? nearbyint(creal(*out)) : *out;
            return 0;
        }
        return complex_or(R, from_rad(R, fn == F_ASIN ? casin(a) : cacos(a)), out,
                          fn == F_ASIN ? "asin of a number outside -1..1" : "acos of a number outside -1..1");
    case F_ATAN:
        *out = is_real(a) ? from_rad(R, atan(x)) : from_rad(R, catan(a));
        if (is_real(a) && R->env->degrees && fabs(creal(*out) - nearbyint(creal(*out))) < 1e-9)
            *out = nearbyint(creal(*out));
        return 0;
    case F_ATAN2:
        if (!is_real(a) || !is_real(b))
            return fail(R->st, CALC_DOMAIN, R->pos, "atan2 needs real numbers");
        if (x == 0 && creal(b) == 0)
            return fail(R->st, CALC_DOMAIN, R->pos, "atan2(0, 0) is undefined");
        *out = from_rad(R, atan2(x, creal(b)));
        return 0;
    case F_SINH: *out = is_real(a) ? sinh(x) : csinh(a); return 0;
    case F_COSH: *out = is_real(a) ? cosh(x) : ccosh(a); return 0;
    case F_TANH: *out = is_real(a) ? tanh(x) : ctanh(a); return 0;
    case F_ASINH: *out = is_real(a) ? asinh(x) : casinh(a); return 0;
    case F_ACOSH:
        if (is_real(a) && x >= 1) {
            *out = acosh(x);
            return 0;
        }
        return complex_or(R, cacosh(a), out, "acosh of a number below 1");
    case F_ATANH:
        if (is_real(a) && fabs(x) == 1)
            return fail(R->st, CALC_DOMAIN, R->pos, "atanh is undefined at %s", x > 0 ? "1" : "-1");
        if (is_real(a) && fabs(x) < 1) {
            *out = atanh(x);
            return 0;
        }
        return complex_or(R, catanh(a), out, "atanh of a number outside -1..1");
    case F_LN:
        return logarithm(R, a, log, 1, "ln", out);
    case F_LOG2:
        return logarithm(R, a, log2, log(2), "log2", out);
    case F_LOG:
        if (argc == 1 || b == 10)
            return logarithm(R, a, log10, log(10), "log", out);
        if (b == 2)
            return logarithm(R, a, log2, log(2), "log", out);
        if (b == 1 || b == 0 || (is_real(b) && creal(b) < 0 && !R->env->complex_ok))
            return fail(R->st, CALC_DOMAIN, R->pos, "A logarithm's base must be positive and not 1");
        {
            calc_num la, lb;
            if (logarithm(R, a, log, 1, "log", &la))
                return -1;
            lb = is_real(b) && creal(b) > 0 ? log(creal(b)) : clog(b);
            *out = cdiv(la, lb);
            // log(8, 2)-like answers come out exact rather than 2.9999999999999996
            if (is_real(*out) && fabs(creal(*out) - nearbyint(creal(*out))) < 1e-12 &&
                is_real(a) && is_real(b) && pow(creal(b), nearbyint(creal(*out))) == x)
                *out = nearbyint(creal(*out));
        }
        return 0;
    case F_EXP:
        *out = is_real(a) ? exp(x) : cexp(a);
        return 0;
    case F_SQRT:
        if (is_real(a) && x >= 0) {
            *out = sqrt(x);
            return 0;
        }
        if (is_real(a))
            return complex_or(R, I * sqrt(-x), out, "The square root of a negative number");
        *out = csqrt(a);
        return 0;
    case F_CBRT:
        *out = is_real(a) ? cbrt(x) : cpow(a, 1.0 / 3);
        return 0;
    case F_ROOT: {
        if (!is_real(b) || !is_int(creal(b)))
            return power(R, a, cdiv(1, b), out);
        double n = creal(b);
        if (n == 0)
            return fail(R->st, CALC_DOMAIN, R->pos, "The 0th root is undefined");
        if (is_real(a)) {
            if (x < 0 && fmod(n, 2) == 0)
                return complex_or(R, cpow(a, 1 / n), out, "An even root of a negative number");
            double r = x < 0 ? -pow(-x, 1 / n) : n == 2 ? sqrt(x) : n == 3 ? cbrt(x) : pow(x, 1 / n);
            double rr = nearbyint(r);
            if (pow(rr, n) == x)
                r = rr;
            *out = r;
            return 0;
        }
        *out = cpow(a, 1 / n);
        return 0;
    }
    case F_ABS:
        *out = is_real(a) ? fabs(x) : cabs(a);
        return 0;
    case F_FLOOR: if (need_real(R, a, fn)) return -1; *out = floor(x); return 0;
    case F_CEIL:  if (need_real(R, a, fn)) return -1; *out = ceil(x); return 0;
    case F_ROUND: if (need_real(R, a, fn)) return -1; *out = round(x); return 0;
    case F_SIGN:
        if (is_real(a))
            *out = x > 0 ? 1 : x < 0 ? -1 : 0;
        else
            *out = a / cabs(a);
        return 0;
    case F_GAMMA:
        if (need_real(R, a, fn))
            return -1;
        if (is_int(x) && x <= 0)
            return fail(R->st, CALC_DOMAIN, R->pos, "gamma is undefined at 0 and the negative integers");
        *out = tgamma(x);
        return 0;
    case F_FACT:
        return factorial(R, a, out);
    case F_NCR:
    case F_NPR: {
        double n = x, k = creal(b);
        if (!is_real(a) || !is_real(b) || !is_int(n) || !is_int(k) || n < 0 || k < 0)
            return fail(R->st, CALC_DOMAIN, R->pos, "%s needs whole numbers that are not negative", fn_name(fn));
        if (k > n) {
            *out = 0;
            return 0;
        }
        double r = 1;
        if (fn == F_NCR) {
            if (k > n - k)
                k = n - k;
            for (double i = 1; i <= k; i++)
                r = r * (n - k + i) / i;
            r = nearbyint(r);
        } else {
            for (double i = 0; i < k; i++)
                r *= n - i;
        }
        *out = r;
        return 0;
    }
    case F_MOD:
        return modulo(R, a, b, out);
    case F_MIN: case F_MAX:
        if (!is_real(a) || !is_real(b))
            return fail(R->st, CALC_DOMAIN, R->pos, "%s needs real numbers", fn_name(fn));
        *out = (fn == F_MIN) == (x < creal(b)) ? x : creal(b);
        return 0;
    case F_RE: *out = creal(a); return 0;
    case F_IM: *out = cimag(a); return 0;
    case F_ARG:
        if (a == 0)
            return fail(R->st, CALC_DOMAIN, R->pos, "The argument of 0 is undefined");
        *out = from_rad(R, carg(a));
        return 0;
    case F_CONJ: *out = conj(a); return 0;
    }
    return fail(R->st, CALC_SYNTAX, R->pos, 0);
}

int
calc_run(const struct calc_program *prog, const struct calc_env *env, calc_num *out, struct calc_status *st)
{
    calc_num stack[CALC_MAXSTACK + 1];
    int sp = 0;
    st->error = CALC_OK;
    st->pos = -1;
    st->detail[0] = 0;
    struct run R = { env, st, 0 };
    if (!prog->n)
        return fail(st, CALC_EMPTY, 0, 0);
    for (int i = 0; i < prog->n; i++) {
        const struct calc_op *op = &prog->code[i];
        R.pos = op->pos;
        calc_num r = 0, a = 0, b = 0;
        int binary = op->kind >= OP_ADD && op->kind <= OP_POW;
        if (op->kind == OP_PCTADD || op->kind == OP_PCTSUB)
            binary = 1;
        if (binary) {
            b = stack[--sp];
            a = stack[--sp];
        }
        switch (op->kind) {
        case OP_PUSH: r = op->value; break;
        case OP_X: r = env->x; break;
        case OP_ANS: r = env->ans; break;
        case OP_NEG: r = -stack[--sp]; break;
        case OP_ADD: r = a + b; break;
        case OP_SUB: r = a - b; break;
        case OP_MUL: r = cmul(a, b); break;
        case OP_DIV: if (divide(&R, a, b, &r)) return -1; break;
        case OP_MOD: if (modulo(&R, a, b, &r)) return -1; break;
        case OP_POW: if (power(&R, a, b, &r)) return -1; break;
        case OP_PCT: r = stack[--sp] / 100; break;
        case OP_PCTADD: r = a + cmul(a, b); break;
        case OP_PCTSUB: r = a - cmul(a, b); break;
        case OP_DEG: r = env->degrees ? stack[--sp] : stack[--sp] * (PI / 180); break;
        case OP_FACT: if (factorial(&R, stack[--sp], &r)) return -1; break;
        case OP_CALL:
            sp -= op->argc;
            if (call(&R, op->fn, &stack[sp], op->argc, &r))
                return -1;
            break;
        }
        if (!isfinite(creal(r)) || !isfinite(cimag(r))) {
            if (isnan(creal(r)) || isnan(cimag(r)))
                return fail(st, CALC_DOMAIN, op->pos, "The result is undefined");
            return fail(st, CALC_OVERFLOW, op->pos, "The result is too large");
        }
        if (!env->complex_ok && cimag(r) != 0)
            return fail(st, CALC_NEEDS_COMPLEX, op->pos, 0);
        // No negative zeros: -1 is -1 + 0i, not -1 - 0i, which would put
        // ln(-1) on the far side of its branch cut, at -pi i.
        stack[sp++] = CMPLX(creal(r) + 0.0, cimag(r) + 0.0);
    }
    calc_num v = stack[0];
    // A part a quadrillion times smaller than the other is rounding left over
    // from the arithmetic: e^(i pi) is -1, not -1 + 1.2e-16i.
    double re = creal(v), im = cimag(v);
    if (im != 0 && fabs(im) < 1e-14 * fabs(re)) im = 0;
    if (re != 0 && fabs(re) < 1e-14 * fabs(im)) re = 0;
    *out = CMPLX(re + 0.0, im + 0.0);
    return 0;
}

int
calc_eval(const char *text, const struct calc_env *env, calc_num *out, struct calc_status *st)
{
    static struct calc_program prog;   // 6 KB: not on a small stack
    if (calc_compile(text, 0, &prog, st))
        return -1;
    return calc_run(&prog, env, out, st);
}

// --- programmer -------------------------------------------------------------------------

typedef __int128 i128;
typedef unsigned __int128 u128;

uint64_t
prog_mask(uint64_t v, int bits)
{
    return bits >= 64 ? v : v & ((1ULL << bits) - 1);
}

int64_t
prog_signed(uint64_t v, int bits)
{
    v = prog_mask(v, bits);
    if (bits < 64 && (v >> (bits - 1)) & 1)
        v |= ~0ULL << bits;
    return (int64_t)v;
}

enum ptok {
    P_END, P_NUM, P_ANS, P_PLUS, P_MINUS, P_MUL, P_DIV, P_MOD, P_AND, P_OR, P_XOR, P_NOT,
    P_SHL, P_SHR, P_ROL, P_ROR, P_POW, P_LP, P_RP, P_BAD,
};

struct pp {
    const char *s;
    int p;
    const struct prog_env *env;
    struct calc_status *st;
    int wrapped, depth;
    enum ptok t;
    int tpos, tlen;
    u128 mag;               // a literal's value, before it meets the word
    int lit_base;
};

static const char *
base_name(int base)
{
    return base == 2 ? "binary" : base == 8 ? "octal" : base == 16 ? "hexadecimal" : "decimal";
}

static int
digit_of(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'z') return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
    return 99;
}

// s[0..n) as digits of base, '_' allowed between them. 1 if it is one.
static int
all_digits(const char *s, int n, int base)
{
    int any = 0;
    for (int i = 0; i < n; i++) {
        if (s[i] == '_')
            continue;
        if (digit_of(s[i]) >= base)
            return 0;
        any = 1;
    }
    return any;
}

static int
read_digits(struct pp *P, const char *s, int n, int base, int pos)
{
    u128 v = 0, limit = (u128)1 << 65;
    for (int i = 0; i < n; i++) {
        if (s[i] == '_')
            continue;
        v = v * base + digit_of(s[i]);
        if (v > limit)
            v = limit;              // wider than anything: reported as too wide
    }
    P->mag = v;
    P->lit_base = base;
    (void)pos;
    return 0;
}

static int
pnext(struct pp *P)
{
    const char *s = P->s;
    while (s[P->p] == ' ' || s[P->p] == '\t' || s[P->p] == '\n' || s[P->p] == '\r')
        P->p++;
    P->tpos = P->p;
    const char *c = s + P->p;
    int len = 1;
    if (!*c) {
        P->t = P_END;
        len = 0;
    } else if (isalnum((unsigned char)*c) || *c == '_') {
        const char *e = c;
        while (isalnum((unsigned char)*e) || *e == '_')
            e++;
        len = (int)(e - c);
        int base = 0, skip = 0;
        // 0x, 0b, 0o, 0d say the base whatever the keypad's is -- when what
        // follows is digits of it: "0b12" in hexadecimal is 0xB12.
        if (len > 2 && c[0] == '0') {
            int pb = (c[1] | 0x20) == 'x' ? 16 : (c[1] | 0x20) == 'b' ? 2 :
                     (c[1] | 0x20) == 'o' ? 8 : (c[1] | 0x20) == 'd' ? 10 : 0;
            if (pb && all_digits(c + 2, len - 2, pb)) {
                base = pb;
                skip = 2;
            }
        }
        if (!base && all_digits(c, len, P->env->base))
            base = P->env->base;
        if (base) {
            read_digits(P, c + skip, len - skip, base, P->tpos);
            P->t = P_NUM;
        } else {
            char w[16];
            snprintf(w, sizeof w, "%.*s", len < 15 ? len : 15, c);
            for (char *q = w; *q; q++)
                *q = (char)tolower((unsigned char)*q);
            static const struct { const char *w; enum ptok t; } words[] = {
                { "and", P_AND }, { "or", P_OR }, { "xor", P_XOR }, { "not", P_NOT },
                { "mod", P_MOD }, { "shl", P_SHL }, { "shr", P_SHR }, { "rol", P_ROL },
                { "ror", P_ROR }, { "ans", P_ANS },
            };
            P->t = P_BAD;
            for (unsigned i = 0; i < sizeof words / sizeof words[0]; i++)
                if (len < 15 && !strcmp(w, words[i].w))
                    P->t = words[i].t;
            if (P->t == P_BAD) {
                // The first character the base does not have, by name.
                if (isdigit((unsigned char)*c) || (P->env->base == 16 && digit_of(*c) < 16)) {
                    int bad = 0;
                    while (bad < len && (c[bad] == '_' || digit_of(c[bad]) < P->env->base))
                        bad++;
                    return fail(P->st, CALC_BAD_DIGIT, P->tpos + bad, "'%c' is not a %s digit",
                                c[bad], base_name(P->env->base));
                }
                return fail(P->st, CALC_UNKNOWN, P->tpos, "%.*s", len < 30 ? len : 30, c);
            }
        }
    } else {
        switch (*c) {
        case '+': P->t = P_PLUS; break;
        case '-': P->t = P_MINUS; break;
        case '*':
            if (c[1] == '*') { P->t = P_POW; len = 2; } else P->t = P_MUL;
            break;
        case '/': P->t = P_DIV; break;
        case '%': P->t = P_MOD; break;
        case '&': P->t = P_AND; if (c[1] == '&') len = 2; break;
        case '|': P->t = P_OR; if (c[1] == '|') len = 2; break;
        case '^': P->t = P_XOR; break;
        case '~': P->t = P_NOT; break;
        case '!': P->t = P_NOT; break;
        case '(': P->t = P_LP; break;
        case ')': P->t = P_RP; break;
        case '<':
            if (c[1] == '<') { P->t = P_SHL; len = 2; } else P->t = P_BAD;
            break;
        case '>':
            if (c[1] == '>') { P->t = P_SHR; len = 2; } else P->t = P_BAD;
            break;
        default:
            if (utf8_is(c, "\xc3\x97")) { P->t = P_MUL; len = 2; }
            else if (utf8_is(c, "\xc3\xb7")) { P->t = P_DIV; len = 2; }
            else if (utf8_is(c, "\xe2\x88\x92")) { P->t = P_MINUS; len = 3; }
            else P->t = P_BAD;
            break;
        }
        if (P->t == P_BAD) {
            int n = 1;
            if ((unsigned char)*c >= 0xC0)
                while ((c[n] & 0xC0) == 0x80)
                    n++;
            return fail(P->st, CALC_SYNTAX, P->tpos, "'%.*s' is not something the calculator knows", n, c);
        }
    }
    P->tlen = len;
    P->p += len;
    return 0;
}

static i128 pmin(const struct pp *P) { return P->env->is_signed ? -((i128)1 << (P->env->bits - 1)) : 0; }
static i128 pmax(const struct pp *P)
{
    return P->env->is_signed ? ((i128)1 << (P->env->bits - 1)) - 1 : ((i128)1 << P->env->bits) - 1;
}
static i128 pval(const struct pp *P, uint64_t v)
{
    return P->env->is_signed ? (i128)prog_signed(v, P->env->bits) : (i128)prog_mask(v, P->env->bits);
}

// A true result put into the word: wrapped, two's complement, if it does not fit.
static uint64_t
fit(struct pp *P, i128 r)
{
    if (r < pmin(P) || r > pmax(P))
        P->wrapped = 1;
    return prog_mask((uint64_t)r, P->env->bits);
}

static int pexpr(struct pp *P, uint64_t *v);
static int punary(struct pp *P, uint64_t *v);

static int
punexpected(struct pp *P)
{
    if (P->t == P_END)
        return fail(P->st, CALC_SYNTAX, P->tpos, "The expression ends too soon");
    if (P->t == P_RP)
        return fail(P->st, CALC_UNBALANCED, P->tpos, "There is a ')' without a '('");
    return fail(P->st, CALC_SYNTAX, P->tpos, "'%.*s' cannot be here", P->tlen > 20 ? 20 : P->tlen, P->s + P->tpos);
}

// A literal, as a value of the word. `negated`: written after a minus, so
// -128 is a signed byte, though 128 is not.
static int
literal(struct pp *P, int negated, uint64_t *v)
{
    u128 m = P->mag;
    int bits = P->env->bits;
    u128 all = bits >= 64 ? ~(u128)0 >> 64 : ((u128)1 << bits) - 1;
    char what[32];
    snprintf(what, sizeof what, "%.*s", P->tlen > 24 ? 24 : P->tlen, P->s + P->tpos);
    const char *kind = P->env->is_signed ? "signed" : "unsigned";
    if (P->lit_base == 10 && P->env->is_signed) {
        u128 lim = ((u128)1 << (bits - 1)) - (negated ? 0 : 1);
        if (m > lim)
            return fail(P->st, CALC_TOO_WIDE, P->tpos, "%s%s does not fit in a %s %d-bit word",
                        negated ? "-" : "", what, kind, bits);
    } else if (m > all) {
        return fail(P->st, CALC_TOO_WIDE, P->tpos, "%s does not fit in %d bits", what, bits);
    }
    if (negated) {
        // Signed: exact, the limit was checked. Unsigned: -n wraps, and says so.
        if (!P->env->is_signed && m)
            P->wrapped = 1;
        if (P->lit_base != 10 && P->env->is_signed && (i128)m > -pmin(P))
            P->wrapped = 1;
        *v = prog_mask((uint64_t)(0 - (uint64_t)m), bits);
    } else {
        *v = prog_mask((uint64_t)m, bits);
    }
    return 0;
}

static int
pprimary(struct pp *P, uint64_t *v)
{
    if (++P->depth > 64)
        return fail(P->st, CALC_TOO_COMPLEX, P->tpos, 0);
    int r = 0;
    if (P->t == P_NUM) {
        r = literal(P, 0, v) || pnext(P) ? -1 : 0;
    } else if (P->t == P_ANS) {
        *v = prog_mask(P->env->ans, P->env->bits);
        r = pnext(P);
    } else if (P->t == P_LP) {
        if (pnext(P))
            r = -1;
        else if (P->t == P_RP)
            r = fail(P->st, CALC_SYNTAX, P->tpos, "There is nothing between the parentheses");
        else if (!(r = pexpr(P, v))) {
            if (P->t == P_RP)
                r = pnext(P);
            else if (P->t != P_END)
                r = punexpected(P);
        }
    } else {
        r = punexpected(P);
    }
    P->depth--;
    return r;
}

// a ** b, exact: the true magnitude is followed until it leaves 64 bits,
// the bits themselves by multiplication modulo 2^64.
static int
ppower(struct pp *P, uint64_t *v)
{
    if (pprimary(P, v))
        return -1;
    if (P->t != P_POW)
        return 0;
    int pos = P->tpos;
    uint64_t e;
    if (pnext(P) || punary(P, &e))
        return -1;
    i128 base = pval(P, *v), ex = pval(P, e);
    if (ex < 0)
        return fail(P->st, CALC_DOMAIN, pos, "A negative exponent has no whole-number result");
    u128 mag = 1, b = base < 0 ? (u128)(-base) : (u128)base, cap = (u128)1 << 66;
    for (i128 k = 0; k < ex && mag <= cap && b > 1; k++)
        mag *= b;
    if (b == 0)
        mag = ex == 0;
    uint64_t r = 1, sq = (uint64_t)base;
    for (u128 n = (u128)ex; n; n >>= 1) {
        if (n & 1)
            r *= sq;
        sq *= sq;
    }
    int negative = base < 0 && (ex & 1);
    if (mag > cap || (negative ? -(i128)mag < pmin(P) : (i128)mag > pmax(P)))
        P->wrapped = 1;
    *v = prog_mask(r, P->env->bits);
    return 0;
}

static int
punary(struct pp *P, uint64_t *v)
{
    if (++P->depth > 64)
        return fail(P->st, CALC_TOO_COMPLEX, P->tpos, 0);
    int r;
    enum ptok t = P->t;
    if (t == P_MINUS || t == P_PLUS || t == P_NOT) {
        if (pnext(P)) {
            r = -1;
        } else if (t == P_MINUS && P->t == P_NUM) {
            // -128: a negative literal, unless an exponent takes the number first.
            struct pp save = *P;
            if (pnext(P))
                r = -1;
            else if (P->t == P_POW) {
                *P = save;
                r = punary(P, v);
                if (!r)
                    *v = fit(P, -pval(P, *v));
            } else {
                struct pp after = *P;
                *P = save;
                r = literal(P, 1, v);
                if (!r) {
                    int w = P->wrapped;
                    *P = after;
                    P->wrapped |= w;
                }
            }
        } else if (!(r = punary(P, v))) {
            if (t == P_MINUS)
                *v = fit(P, -pval(P, *v));
            else if (t == P_NOT)
                *v = prog_mask(~*v, P->env->bits);
        }
    } else {
        r = ppower(P, v);
    }
    P->depth--;
    return r;
}

static int
pbinary(struct pp *P, enum ptok op, int pos, uint64_t a, uint64_t b, uint64_t *out)
{
    int bits = P->env->bits;
    i128 x = pval(P, a), y = pval(P, b);
    switch (op) {
    case P_PLUS: *out = fit(P, x + y); return 0;
    case P_MINUS: *out = fit(P, x - y); return 0;
    case P_MUL:
        if (!P->env->is_signed && bits == 64) {
            u128 p = (u128)a * b;
            if (p >> 64)
                P->wrapped = 1;
            *out = (uint64_t)p;
        } else {
            *out = fit(P, x * y);
        }
        return 0;
    case P_DIV:
    case P_MOD:
        if (y == 0) {
            if (op == P_DIV && x == 0)
                return fail(P->st, CALC_ZERO_BY_ZERO, pos, 0);
            return fail(P->st, CALC_DIV_ZERO, pos, op == P_DIV ? 0
                        : "The remainder of a division by zero is undefined");
        }
        // C's: the quotient truncated toward zero, the remainder with the
        // dividend's sign -- what the kernel's own arithmetic does. In 64-bit
        // arithmetic (128-bit division is compiler-rt's), with the one case
        // that does not fit, MIN / -1, worked out by negation.
        if (P->env->is_signed) {
            int64_t sx = (int64_t)x, sy = (int64_t)y;
            if (sy == -1)
                *out = fit(P, op == P_DIV ? -x : 0);
            else
                *out = fit(P, op == P_DIV ? sx / sy : sx % sy);
        } else {
            uint64_t ux = (uint64_t)x, uy = (uint64_t)y;
            *out = fit(P, op == P_DIV ? (i128)(ux / uy) : (i128)(ux % uy));
        }
        return 0;
    case P_AND: *out = a & b; return 0;
    case P_OR:  *out = a | b; return 0;
    case P_XOR: *out = a ^ b; return 0;
    case P_SHL: case P_SHR: case P_ROL: case P_ROR: {
        if (y < 0)
            return fail(P->st, CALC_SHIFT, pos, "A shift by a negative amount is undefined");
        if ((op == P_SHL || op == P_SHR) && y >= bits)
            return fail(P->st, CALC_SHIFT, pos, "A shift by %lld is not less than the %d-bit word",
                        (long long)(y > 999999 ? 999999 : y), bits);
        int n = (int)((uint64_t)y % (uint64_t)bits);   // y is 0..2^64: no 128-bit remainder
        uint64_t m = prog_mask(a, bits);
        if (op == P_SHL)
            *out = prog_mask(m << n, bits);
        else if (op == P_SHR)
            *out = P->env->is_signed ? prog_mask((uint64_t)(prog_signed(m, bits) >> n), bits) : m >> n;
        else if (n == 0)
            *out = m;
        else if (op == P_ROL)
            *out = prog_mask((m << n) | (m >> (bits - n)), bits);
        else
            *out = prog_mask((m >> n) | (m << (bits - n)), bits);
        return 0;
    }
    default:
        return punexpected(P);
    }
}

// C's precedence, lowest first: | ^ & (<< >> rol ror) (+ -) (* / %), then
// the unary operators and **.
static const enum ptok levels[5][4] = {
    { P_OR }, { P_XOR }, { P_AND }, { P_SHL, P_SHR, P_ROL, P_ROR }, { P_PLUS, P_MINUS },
};

static int
in_level(int level, enum ptok t)
{
    if (level == 5)
        return t == P_MUL || t == P_DIV || t == P_MOD;
    for (int i = 0; i < 4; i++)
        if (levels[level][i] == t && t != P_END)
            return 1;
    return 0;
}

static int
plevel(struct pp *P, int level, uint64_t *v)
{
    if (level > 5)
        return punary(P, v);
    if (plevel(P, level + 1, v))
        return -1;
    while (in_level(level, P->t)) {
        enum ptok op = P->t;
        int pos = P->tpos;
        uint64_t b;
        if (pnext(P) || plevel(P, level + 1, &b) || pbinary(P, op, pos, *v, b, v))
            return -1;
    }
    return 0;
}

static int
pexpr(struct pp *P, uint64_t *v)
{
    return plevel(P, 0, v);
}

int
prog_eval(const char *text, const struct prog_env *env, struct prog_result *out, struct calc_status *st)
{
    st->error = CALC_OK;
    st->pos = -1;
    st->detail[0] = 0;
    struct pp P = { .s = text ? text : "", .env = env, .st = st };
    if (pnext(&P))
        return -1;
    if (P.t == P_END)
        return fail(st, CALC_EMPTY, 0, 0);
    uint64_t v;
    if (pexpr(&P, &v))
        return -1;
    if (P.t != P_END)
        return punexpected(&P);
    out->value = prog_mask(v, env->bits);
    out->wrapped = P.wrapped;
    return 0;
}

void
prog_format(uint64_t value, const struct prog_env *env, int base, int group, char *out, size_t cap)
{
    int bits = env->bits;
    value = prog_mask(value, bits);
    if (base == 10) {
        char tmp[32];
        if (env->is_signed)
            snprintf(tmp, sizeof tmp, "%lld", (long long)prog_signed(value, bits));
        else
            snprintf(tmp, sizeof tmp, "%llu", (unsigned long long)value);
        if (!group) {
            snprintf(out, cap, "%s", tmp);
            return;
        }
        // 1,234,567
        char g[48];
        int n = 0, neg = tmp[0] == '-', len = (int)strlen(tmp) - neg;
        if (neg)
            g[n++] = '-';
        for (int i = 0; i < len; i++) {
            if (i && (len - i) % 3 == 0)
                g[n++] = ',';
            g[n++] = tmp[neg + i];
        }
        g[n] = 0;
        snprintf(out, cap, "%s", g);
        return;
    }
    int per = base == 16 ? 4 : base == 8 ? 3 : 1;
    int width = (bits + per - 1) / per;     // every digit of the word, when grouped
    char d[80];
    int n = 0;
    do {
        d[n++] = "0123456789ABCDEF"[value % (uint64_t)base];
        value /= (uint64_t)base;
    } while (value && n < 70);
    if (group)
        while (n < width)
            d[n++] = '0';
    int gsize = base == 8 ? 3 : 4;
    size_t o = 0;
    for (int i = n - 1; i >= 0 && o + 2 < cap; i--) {
        out[o++] = d[i];
        if (group && i && i % gsize == 0)
            out[o++] = ' ';
    }
    out[o] = 0;
}
