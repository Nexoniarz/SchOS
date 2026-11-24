// SPDX-License-Identifier: GPL-2.0-or-later
//
// Calculator's engine, checked on the build machine: `make calc-check`.
// Precedence, the edge cases of each function, programmer arithmetic in
// every word size, number bases, units, and what each error says.
#include "engine.h"
#include "units.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures, checks;

static struct calc_env env = { .degrees = 0, .complex_ok = 0 };

#define FAIL(...) do { failures++; fprintf(stderr, "%s:%d: ", __FILE__, __LINE__); \
                       fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)

static void
num_at(int line, const char *expr, double re, double im)
{
    checks++;
    calc_num v;
    struct calc_status st;
    char msg[128];
    if (calc_eval(expr, &env, &v, &st)) {
        failures++;
        fprintf(stderr, "line %d: %s: error %d (%s), wanted %.17g%+.17gi\n", line, expr, st.error,
                calc_message(&st, msg, sizeof msg), re, im);
        return;
    }
    double tol = 1e-12 * fmax(1, fmax(fabs(re), fabs(im)));
    if (fabs(creal(v) - re) > tol || fabs(cimag(v) - im) > tol) {
        failures++;
        fprintf(stderr, "line %d: %s = %.17g%+.17gi, wanted %.17g%+.17gi\n", line, expr,
                creal(v), cimag(v), re, im);
    }
}
#define NUM(e, v) num_at(__LINE__, e, v, 0)
#define CNUM(e, re, im) num_at(__LINE__, e, re, im)

static void
shows_at(int line, const char *expr, const char *want)
{
    checks++;
    calc_num v;
    struct calc_status st;
    char got[96], msg[128];
    if (calc_eval(expr, &env, &v, &st)) {
        failures++;
        fprintf(stderr, "line %d: %s: error (%s), wanted %s\n", line, expr, calc_message(&st, msg, sizeof msg), want);
        return;
    }
    calc_format(v, 15, got, sizeof got);
    if (strcmp(got, want)) {
        failures++;
        fprintf(stderr, "line %d: %s shows '%s', wanted '%s'\n", line, expr, got, want);
    }
}
#define SHOWS(e, s) shows_at(__LINE__, e, s)

static void
err_at(int line, const char *expr, enum calc_error want, const char *text)
{
    checks++;
    calc_num v;
    struct calc_status st;
    char msg[160];
    if (!calc_eval(expr, &env, &v, &st)) {
        failures++;
        fprintf(stderr, "line %d: %s = %.17g, wanted error %d\n", line, expr, creal(v), want);
        return;
    }
    calc_message(&st, msg, sizeof msg);
    if (st.error != want) {
        failures++;
        fprintf(stderr, "line %d: %s: error %d (%s), wanted %d\n", line, expr, st.error, msg, want);
    } else if (text && !strstr(msg, text)) {
        failures++;
        fprintf(stderr, "line %d: %s says '%s', wanted it to say '%s'\n", line, expr, msg, text);
    }
}
#define ERR(e, code) err_at(__LINE__, e, code, 0)
#define ERRS(e, code, text) err_at(__LINE__, e, code, text)

static struct prog_env pe = { .bits = 64, .is_signed = 1, .base = 10 };

static void
prog_at(int line, const char *expr, uint64_t want, int wrapped)
{
    checks++;
    struct prog_result r;
    struct calc_status st;
    char msg[128];
    if (prog_eval(expr, &pe, &r, &st)) {
        failures++;
        fprintf(stderr, "line %d: [%d-bit %s base %d] %s: error (%s)\n", line, pe.bits,
                pe.is_signed ? "signed" : "unsigned", pe.base, expr, calc_message(&st, msg, sizeof msg));
        return;
    }
    if (r.value != want || r.wrapped != wrapped) {
        failures++;
        fprintf(stderr, "line %d: [%d-bit %s base %d] %s = 0x%llx%s, wanted 0x%llx%s\n", line, pe.bits,
                pe.is_signed ? "signed" : "unsigned", pe.base, expr, (unsigned long long)r.value,
                r.wrapped ? " (wrapped)" : "", (unsigned long long)want, wrapped ? " (wrapped)" : "");
    }
}
#define PROG(e, v) prog_at(__LINE__, e, v, 0)
#define PROGW(e, v) prog_at(__LINE__, e, v, 1)

static void
prog_err_at(int line, const char *expr, enum calc_error want, const char *text)
{
    checks++;
    struct prog_result r;
    struct calc_status st;
    char msg[128];
    if (!prog_eval(expr, &pe, &r, &st)) {
        failures++;
        fprintf(stderr, "line %d: %s = 0x%llx, wanted error %d\n", line, expr, (unsigned long long)r.value, want);
        return;
    }
    calc_message(&st, msg, sizeof msg);
    if (st.error != want || (text && !strstr(msg, text))) {
        failures++;
        fprintf(stderr, "line %d: %s: error %d (%s), wanted %d%s%s\n", line, expr, st.error, msg, want,
                text ? " saying " : "", text ? text : "");
    }
}
#define PERR(e, code) prog_err_at(__LINE__, e, code, 0)
#define PERRS(e, code, t) prog_err_at(__LINE__, e, code, t)

static void
pfmt_at(int line, uint64_t v, int base, int group, const char *want)
{
    checks++;
    char got[128];
    prog_format(v, &pe, base, group, got, sizeof got);
    if (strcmp(got, want)) {
        failures++;
        fprintf(stderr, "line %d: format 0x%llx base %d = '%s', wanted '%s'\n", line,
                (unsigned long long)v, base, got, want);
    }
}
#define PFMT(v, b, g, s) pfmt_at(__LINE__, v, b, g, s)

static void
unit_at(int line, const char *cat, const char *from, const char *to, double v, double want)
{
    checks++;
    const struct unit_category *c = 0;
    for (int i = 0; i < unit_ncategories; i++)
        if (!strcmp(unit_categories[i].name, cat))
            c = &unit_categories[i];
    int a = -1, b = -1;
    for (int i = 0; c && i < c->n; i++) {
        if (!strcmp(c->units[i].symbol, from)) a = i;
        if (!strcmp(c->units[i].symbol, to)) b = i;
    }
    if (a < 0 || b < 0) {
        failures++;
        fprintf(stderr, "line %d: no unit %s or %s in %s\n", line, from, to, cat);
        return;
    }
    double r;
    struct calc_status st;
    if (unit_convert(c, a, b, v, &r, &st) || fabs(r - want) > 1e-9 * fmax(1, fabs(want))) {
        failures++;
        fprintf(stderr, "line %d: %g %s = %.15g %s, wanted %.15g\n", line, v, from, r, to, want);
    }
}
#define UNIT(c, f, t, v, w) unit_at(__LINE__, c, f, t, v, w)

int
main(void)
{
    // --- precedence and associativity
    NUM("2+3*4", 14);
    NUM("(2+3)*4", 20);
    NUM("10-4-3", 3);
    NUM("100/10/5", 2);
    NUM("2^3^2", 512);
    NUM("-2^2", -4);
    NUM("(-2)^2", 4);
    NUM("2^-1", 0.5);
    NUM("2*-3", -6);
    NUM("--3", 3);
    NUM("-3!", -6);
    NUM("3!^2", 36);
    NUM("2pi", 2 * M_PI);
    NUM("2(3+4)", 14);
    NUM("(1+2)(3+4)", 21);
    NUM("1/2pi", M_PI / 2);
    NUM("6/2(1+2)", 9);
    NUM("7 mod 3", 1);
    NUM("-7 mod 3", 2);
    NUM("7 mod -3", -2);
    NUM("2+3*4^2/8-1", 7);
    NUM("((((1))))", 1);
    NUM("(2+3", 5);                     // closed by the end of the line
    NUM("sqrt(16", 4);
    NUM("1e3", 1000);
    NUM("1.5E-3", 0.0015);
    NUM("2e", 2 * M_E);
    NUM(".5", 0.5);
    NUM("3 \xc3\x97 4 \xc3\xb7 2 \xe2\x88\x92 1", 5);   // × ÷ −
    NUM("\xe2\x88\x9a" "9", 3);                          // √9
    NUM("3\xc2\xb2", 9);                                 // 3²
    NUM("2\xc2\xb3", 8);                                 // 2³
    NUM("2**10", 1024);

    // --- percent
    NUM("50+10%", 55);
    NUM("50-10%", 45);
    NUM("200*10%", 20);
    NUM("10%", 0.1);
    NUM("50+10%*2", 50.2);              // a percent multiplied is a number

    // --- formatting: what a person sees, and can paste back
    SHOWS("0.1+0.2", "0.3");
    SHOWS("1/3", "0.333333333333333");
    SHOWS("2^70", "1.18059162071741e21");
    SHOWS("1/2^20", "9.5367431640625e-7");
    SHOWS("-0", "0");
    SHOWS("10^15", "1e15");
    SHOWS("123456789012", "123456789012");
    SHOWS("170!", "7.25741561530799e306");

    // --- functions, radians
    NUM("sin(pi)", 0);
    NUM("cos(pi)", -1);
    NUM("sin(pi/2)", 1);
    NUM("tan(pi/4)", 1);
    NUM("tan(pi)", 0);
    NUM("sin(1)", sin(1));
    NUM("atan(1)", M_PI / 4);
    NUM("asin(1)", M_PI / 2);
    NUM("sin 0.5", sin(0.5));
    NUM("ln(e)", 1);
    NUM("ln e^2", 2);                    // ln(e^2): the function takes the power
    NUM("log(1000)", 3);
    NUM("log(8, 2)", 3);
    NUM("log(81, 3)", 4);
    NUM("log2(1024)", 10);
    NUM("exp(0)", 1);
    NUM("sqrt(2)^2", 2);
    NUM("cbrt(-27)", -3);
    NUM("root(625, 4)", 5);
    NUM("root(-32, 5)", -2);
    NUM("abs(-3.5)", 3.5);
    NUM("floor(-2.5)", -3);
    NUM("ceil(2.1)", 3);
    NUM("round(2.5)", 3);
    NUM("sign(-4)", -1);
    NUM("0!", 1);
    NUM("5!", 120);
    NUM("0.5!", sqrt(M_PI) / 2);
    NUM("gamma(5)", 24);
    NUM("ncr(5, 2)", 10);
    NUM("ncr(52, 5)", 2598960);
    NUM("npr(5, 2)", 20);
    NUM("ncr(3, 5)", 0);
    NUM("min(3, -1)", -1);
    NUM("max(3, -1)", 3);
    NUM("atan2(1, 1)", M_PI / 4);
    NUM("sinh(0)", 0);
    NUM("acosh(1)", 0);
    NUM("0^0", 1);
    NUM("tau/2", M_PI);
    NUM("phi^2-phi", 1);

    // --- degrees
    env.degrees = 1;
    NUM("sin(30)", 0.5);
    NUM("sin(180)", 0);
    NUM("cos(90)", 0);
    NUM("cos(360)", 1);
    NUM("sin(-90)", -1);
    NUM("sin(720030)", 0.5);            // reduced exactly before the radians
    NUM("tan(45)", 1);
    NUM("tan(180)", 0);
    NUM("asin(1)", 90);
    NUM("acos(0.5)", 60);
    NUM("atan(1)", 45);
    SHOWS("asin(0.5)", "30");
    ERRS("tan(90)", CALC_DOMAIN, "tan is undefined at 90");
    ERR("tan(-270)", CALC_DOMAIN);
    env.degrees = 0;
    NUM("sin(90\xc2\xb0)", 1);           // 90° in radian mode
    NUM("180\xc2\xb0", M_PI);

    // --- complex numbers
    ERR("sqrt(-1)", CALC_NEEDS_COMPLEX);
    ERR("ln(-1)", CALC_NEEDS_COMPLEX);
    ERR("asin(2)", CALC_NEEDS_COMPLEX);
    ERR("(-8)^(1/3)", CALC_NEEDS_COMPLEX);
    ERR("i", CALC_NEEDS_COMPLEX);
    NUM("(-8)^3", -512);                 // an integer power of a negative number is real
    env.complex_ok = 1;
    CNUM("sqrt(-4)", 0, 2);
    CNUM("i^2", -1, 0);
    CNUM("(1+i)^2", 0, 2);
    CNUM("(1+i)(1-i)", 2, 0);
    CNUM("(3+4i)/(1-2i)", -1, 2);
    CNUM("e^(i pi)", -1, 0);
    CNUM("ln(-1)", 0, M_PI);
    NUM("abs(3+4i)", 5);
    NUM("re(3+4i)", 3);
    NUM("im(3+4i)", 4);
    NUM("arg(i)", M_PI / 2);
    CNUM("conj(3+4i)", 3, -4);
    CNUM("2i", 0, 2);
    SHOWS("3+4i", "3 + 4i");
    SHOWS("3-4i", "3 - 4i");
    SHOWS("-i", "-i");
    SHOWS("1+i", "1 + i");
    SHOWS("sqrt(-1)", "i");
    ERR("floor(i)", CALC_DOMAIN);
    ERR("(1+i)!", CALC_DOMAIN);
    env.complex_ok = 0;

    // --- ans
    env.ans = 42;
    NUM("ans/2", 21);
    NUM("2ans", 84);

    // --- errors, and what they say
    ERRS("0/0", CALC_ZERO_BY_ZERO, "You goofball, you can't do that!");
    ERRS("(1-1)/(2-2)", CALC_ZERO_BY_ZERO, "goofball");
    ERRS("1/0", CALC_DIV_ZERO, "Cannot divide by zero");
    ERRS("-5/0", CALC_DIV_ZERO, "Cannot divide by zero");
    ERRS("0/0.0", CALC_ZERO_BY_ZERO, "goofball");
    ERR("5 mod 0", CALC_DIV_ZERO);
    ERR("0 mod 0", CALC_DIV_ZERO);       // a remainder, not 0/0: the plain message
    ERR("0^-1", CALC_DIV_ZERO);
    ERRS("ln(0)", CALC_DOMAIN, "ln is undefined at 0");
    ERR("log(0)", CALC_DOMAIN);
    ERR("log(5, 1)", CALC_DOMAIN);
    ERRS("(-1)!", CALC_DOMAIN, "negative integers");
    ERR("gamma(0)", CALC_DOMAIN);
    ERR("atanh(1)", CALC_DOMAIN);
    ERR("atan2(0, 0)", CALC_DOMAIN);
    ERR("ncr(2.5, 1)", CALC_DOMAIN);
    ERR("root(4, 0)", CALC_DOMAIN);
    ERRS("171!", CALC_OVERFLOW, "too large");
    ERR("10^400", CALC_OVERFLOW);
    ERR("exp(1000)", CALC_OVERFLOW);
    ERR("1e999", CALC_OVERFLOW);
    ERR("", CALC_EMPTY);
    ERR("   ", CALC_EMPTY);
    ERRS("2+", CALC_SYNTAX, "ends too soon");
    ERRS("2)", CALC_UNBALANCED, "')'");
    ERR("2*/3", CALC_SYNTAX);
    ERR("2 3", CALC_SYNTAX);
    ERRS("()", CALC_SYNTAX, "nothing between");
    ERRS("foo(2)", CALC_UNKNOWN, "'foo'");
    ERRS("x+1", CALC_UNKNOWN, "'x'");    // x is only for graphs
    ERRS("sin(1, 2)", CALC_ARITY, "sin takes 1 argument");
    ERRS("log(1, 2, 3)", CALC_ARITY, "1 or 2");
    ERRS("sqrt", CALC_SYNTAX, "sqrt(x)");
    ERRS("2 $ 3", CALC_SYNTAX, "'$'");
    {
        char deep[400] = "";
        for (int i = 0; i < 120; i++) strcat(deep, "(");
        strcat(deep, "1");
        ERR(deep, CALC_TOO_COMPLEX);
    }
    {
        // the position of an error points at the culprit
        calc_num v;
        struct calc_status st;
        checks++;
        if (!calc_eval("1 + 2 / (3 - 3)", &env, &v, &st) || st.pos != 6)
            FAIL("division by zero reported at %d, wanted 6", st.pos);
    }

    // --- a program run many times, as a graph does
    {
        static struct calc_program g;
        struct calc_status st;
        checks++;
        if (calc_compile("x^2 - 2x + 1", 1, &g, &st) || !g.uses_x)
            FAIL("x^2 - 2x + 1 does not compile as a function of x");
        struct calc_env e = env;
        for (int k = -5; k <= 5; k++) {
            calc_num v;
            e.x = k;
            checks++;
            if (calc_run(&g, &e, &v, &st) || creal(v) != (k - 1) * (k - 1))
                FAIL("f(%d) wrong", k);
        }
        e.x = 0;
        checks++;
        if (calc_compile("1/x", 1, &g, &st) || !calc_run(&g, &e, &(calc_num){ 0 }, &st) ||
            st.error != CALC_DIV_ZERO)
            FAIL("1/x at 0 is not a division by zero");
    }

    // --- programmer: 64-bit signed decimal
    PROG("2+3*4", 14);
    PROG("(2+3)*4", 20);
    PROG("7/2", 3);
    PROG("-7/2", (uint64_t)-3);          // truncated toward zero, as in C
    PROG("-7%3", (uint64_t)-1);
    PROG("1<<4|1", 17);                  // + binds tighter than <<, << tighter than |
    PROG("1+1<<2", 8);
    PROG("6&3^1", (6 & 3) ^ 1);
    PROG("6|3&1", 6 | (3 & 1));
    PROG("~0", (uint64_t)-1);
    PROG("not 0", (uint64_t)-1);
    PROG("12 and 10", 8);
    PROG("12 or 3", 15);
    PROG("12 xor 10", 6);
    PROG("2**10", 1024);
    PROG("-2**2", (uint64_t)-4);
    PROG("0x10 + 0b11 + 0o17 + 0d9", 16 + 3 + 15 + 9);
    PROG("1_000_000", 1000000);
    PROG("-9223372036854775808", 0x8000000000000000ULL);
    PROG("9223372036854775807", 0x7FFFFFFFFFFFFFFFULL);
    PROGW("9223372036854775807+1", 0x8000000000000000ULL);
    PROGW("-9223372036854775807-2", 0x7FFFFFFFFFFFFFFFULL);
    PROGW("(-9223372036854775807-1)/-1", 0x8000000000000000ULL);
    PROGW("3037000500*3037000500", (uint64_t)3037000500ULL * 3037000500ULL);
    PROG("-16>>2", (uint64_t)-4);        // signed: arithmetic shift
    PROG("ans+1", 1);
    PERR("9223372036854775808", CALC_TOO_WIDE);
    PERRS("0/0", CALC_ZERO_BY_ZERO, "goofball");
    PERRS("5/0", CALC_DIV_ZERO, "Cannot divide by zero");
    PERR("5%0", CALC_DIV_ZERO);
    PERRS("1<<64", CALC_SHIFT, "64-bit");
    PERR("1<<-1", CALC_SHIFT);
    PERR("2**-1", CALC_DOMAIN);
    PERRS("12a", CALC_BAD_DIGIT, "'a' is not a decimal digit");
    PERR("3+", CALC_SYNTAX);
    PROG("(3", 3);                       // closed by the end of the line
    PERR("3)", CALC_UNBALANCED);
    PERRS("1.5", CALC_SYNTAX, "'.'");
    PERRS("foo", CALC_UNKNOWN, "foo");

    // --- unsigned, and smaller words
    pe.is_signed = 0;
    PROG("18446744073709551615", ~0ULL);
    PROGW("18446744073709551615+1", 0);
    PROGW("0-1", ~0ULL);
    PROGW("-1", ~0ULL);
    PROGW("-16>>2", 0x3FFFFFFFFFFFFFFCULL);  // unsigned: -16 wraps, then a logical shift
    PROGW("0xFFFFFFFFFFFFFFFF*2", 0xFFFFFFFFFFFFFFFEULL);
    PROG("0xFFFFFFFF*0xFFFFFFFF", 0xFFFFFFFE00000001ULL);
    pe.bits = 8;
    PROG("255", 255);
    PERRS("256", CALC_TOO_WIDE, "8 bits");
    PROGW("255+1", 0);
    PROGW("200*2", 144);
    PROG("1 rol 1", 2);
    PROG("0x81 rol 1", 0x03);
    PROG("0x81 ror 1", 0xC0);
    PROG("0x81 rol 9", 0x03);            // rotations go round
    PROG("~0", 0xFF);
    PROG("0xF0 >> 4", 0x0F);
    PERRS("1 << 8", CALC_SHIFT, "8-bit");
    pe.is_signed = 1;
    PROG("-128", 0x80);
    PROG("127", 0x7F);
    PERRS("128", CALC_TOO_WIDE, "signed 8-bit");
    PERR("-129", CALC_TOO_WIDE);
    PROG("0xFF", 0xFF);                  // a bit pattern: -1
    PROGW("127+1", 0x80);
    PROGW("-128-1", 0x7F);
    PROGW("-(-128)", 0x80);
    PROG("-128/2", 0xC0);
    PROG("0x80 >> 7", 0xFF);             // arithmetic: the sign bit spreads
    PROGW("16**2", 0);
    PROG("(-2)**7", 0x80);
    PROGW("2**7", 0x80);
    pe.bits = 16;
    PROG("-1", 0xFFFF);
    PROGW("32767+1", 0x8000);
    pe.bits = 32;
    PROG("0x7FFFFFFF", 0x7FFFFFFF);
    PROGW("0x7FFFFFFF+1", 0x80000000);
    PROG("-2147483648", 0x80000000);

    // --- bases
    pe.bits = 32;
    pe.is_signed = 0;
    pe.base = 16;
    PROG("FF", 255);
    PROG("ff + 1", 256);
    PROG("dead and beef", 0xDEAD & 0xBEEF);
    PROG("0b101", 5);
    PROG("0b12", 0xB12);                 // not binary digits: hexadecimal
    PROG("0d10", 10);
    PERRS("FG", CALC_BAD_DIGIT, "'G' is not a hexadecimal digit");
    pe.base = 2;
    PROG("1010", 10);
    PROG("1010 << 1", 20);               // the shift count is binary too: 1
    PERRS("102", CALC_BAD_DIGIT, "'2' is not a binary digit");
    PROG("0xFF", 255);
    pe.base = 8;
    PROG("17", 15);
    PERRS("19", CALC_BAD_DIGIT, "'9' is not a octal digit");
    pe.base = 10;

    // --- formatting words
    pe.bits = 8;
    pe.is_signed = 1;
    PFMT(0xFF, 10, 0, "-1");
    PFMT(0xFF, 16, 0, "FF");
    PFMT(0x05, 2, 0, "101");
    PFMT(0x05, 2, 1, "0000 0101");
    PFMT(0x80, 8, 0, "200");
    pe.is_signed = 0;
    PFMT(0xFF, 10, 0, "255");
    pe.bits = 32;
    PFMT(0xDEADBEEF, 16, 1, "DEAD BEEF");
    PFMT(1234567, 10, 1, "1,234,567");
    pe.is_signed = 1;
    PFMT(0xFFFFFFFF, 10, 1, "-1");
    PFMT(0xFFFF8000, 10, 1, "-32,768");
    pe.bits = 64;
    PFMT(0, 16, 0, "0");
    PFMT(~0ULL, 16, 0, "FFFFFFFFFFFFFFFF");

    // --- units
    UNIT("Length", "km", "m", 1, 1000);
    UNIT("Length", "mi", "km", 1, 1.609344);
    UNIT("Length", "in", "cm", 1, 2.54);
    UNIT("Length", "ft", "in", 1, 12);
    UNIT("Mass", "lb", "kg", 1, 0.45359237);
    UNIT("Mass", "kg", "g", 2.5, 2500);
    UNIT("Temperature", "\xc2\xb0" "C", "\xc2\xb0" "F", 100, 212);
    UNIT("Temperature", "\xc2\xb0" "F", "\xc2\xb0" "C", -40, -40);
    UNIT("Temperature", "\xc2\xb0" "C", "K", 0, 273.15);
    UNIT("Temperature", "K", "\xc2\xb0R", 100, 180);
    UNIT("Time", "h", "s", 1, 3600);
    UNIT("Time", "d", "min", 1, 1440);
    UNIT("Speed", "km/h", "m/s", 36, 10);
    UNIT("Speed", "kn", "km/h", 1, 1.852);
    UNIT("Pressure", "atm", "Pa", 1, 101325);
    UNIT("Pressure", "bar", "psi", 1, 14.503773773);
    UNIT("Energy", "kWh", "J", 1, 3.6e6);
    UNIT("Energy", "kcal", "kJ", 1, 4.184);
    UNIT("Angle", "turn", "\xc2\xb0", 1, 360);
    UNIT("Angle", "rad", "\xc2\xb0", M_PI, 180);
    UNIT("Angle", "\xc2\xb0", "'", 1, 60);
    UNIT("Digital storage", "B", "bit", 1, 8);
    UNIT("Digital storage", "KiB", "B", 1, 1024);
    UNIT("Digital storage", "GB", "MB", 1, 1000);
    UNIT("Digital storage", "GiB", "MiB", 1, 1024);
    UNIT("Digital storage", "TB", "TiB", 1, 1e12 / 1099511627776.0);
    UNIT("Digital storage", "MiB", "MB", 1, 1.048576);
    {
        checks++;
        double r;
        struct calc_status st;
        const struct unit_category *t = &unit_categories[2];
        if (!unit_convert(t, 0, 2, -300, &r, &st) || st.error != CALC_DOMAIN)
            FAIL("-300 \xc2\xb0" "C is not reported as below absolute zero");
    }

    printf("calc-check: %d of %d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
