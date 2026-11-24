// SPDX-License-Identifier: GPL-2.0-or-later
//
// Calculator's mathematics, with no window in it: what the application asks
// and what the tests (Tests/test_engine.c, `make calc-check`) check.
//
// Two engines, because they answer different questions:
//
//   - calc_*: real and complex numbers in double precision, for Standard,
//     Scientific, Graphing and the unit converter's input. An expression is
//     compiled once into a small stack program and run as often as wanted --
//     a graph runs it for every column of pixels with a different x.
//
//   - prog_*: Programmer. Exact integers of 8, 16, 32 or 64 bits, signed or
//     not, with C's operators. Never a floating-point number anywhere.
//
// Both report what went wrong as a code (enum calc_error), where in the text
// it went wrong, and a sentence for a person (calc_message).
#ifndef CALC_ENGINE_H
#define CALC_ENGINE_H

#include <complex.h>
#include <stddef.h>
#include <stdint.h>

enum calc_error {
    CALC_OK,
    CALC_EMPTY,             // nothing to calculate
    CALC_SYNTAX,            // a token where it cannot be
    CALC_UNBALANCED,        // ( without ), or ) without (
    CALC_UNKNOWN,           // a name that is no function or constant
    CALC_ARITY,             // a function given the wrong number of arguments
    CALC_DIV_ZERO,          // x / 0, x mod 0, for x not 0
    CALC_ZERO_BY_ZERO,      // 0 / 0 exactly
    CALC_DOMAIN,            // outside where the function is defined
    CALC_NEEDS_COMPLEX,     // defined, but only as a complex number
    CALC_OVERFLOW,          // too large to represent
    CALC_BAD_DIGIT,         // programmer: a digit the base does not have
    CALC_TOO_WIDE,          // programmer: a literal wider than the word
    CALC_SHIFT,             // programmer: a shift by more than the word
    CALC_TOO_COMPLEX,       // nested or long beyond the engine's limits
};

typedef double complex calc_num;

struct calc_status {
    enum calc_error error;
    int pos;                // byte offset in the text where it was found, or -1
    char detail[64];        // a name or a function, for the message
};

// A sentence for a person: "Division by zero", "ln is undefined at 0", ...
// For CALC_ZERO_BY_ZERO it is the one the calculator is known for.
const char *calc_message(const struct calc_status *st, char *buf, size_t cap);

// --- real and complex -------------------------------------------------------

enum { CALC_MAXCODE = 256, CALC_MAXSTACK = 64 };

struct calc_op {
    unsigned char kind, argc;
    short fn;               // which function, for kind CALL
    int pos;                // where in the text, for runtime errors
    calc_num value;         // for kind PUSH
};

struct calc_program {
    struct calc_op code[CALC_MAXCODE];
    int n;
    int uses_x;             // mentions x: a function to graph
};

struct calc_env {
    int degrees;            // angles in degrees (else radians)
    int complex_ok;         // complex results allowed (else they are errors)
    calc_num ans;           // what "ans" is: the last result
    double x;               // what "x" is, for graphing
};

// Text to a program. 0 and st->error CALC_OK on success. `allow_x` lets the
// name x through (graphing); elsewhere x is unknown, so that "2x" in Standard
// is an error rather than a surprise.
int calc_compile(const char *text, int allow_x, struct calc_program *prog, struct calc_status *st);
// A program to a number.
int calc_run(const struct calc_program *prog, const struct calc_env *env, calc_num *out,
             struct calc_status *st);
// Both at once.
int calc_eval(const char *text, const struct calc_env *env, calc_num *out, struct calc_status *st);

// A number as the calculator shows it: up to `digits` significant digits
// (15 is what a double holds), trailing zeros dropped, scientific notation
// outside 1e-6 .. 1e15, a complex number as "3 + 4i". What it writes can be
// pasted back in and reads as the same number.
void calc_format(calc_num v, int digits, char *out, size_t cap);
void calc_format_real(double v, int digits, char *out, size_t cap);

// --- programmer ---------------------------------------------------------------

struct prog_env {
    int bits;               // 8, 16, 32, 64
    int is_signed;          // two's complement
    int base;               // 2, 8, 10, 16: how bare digits are read
    uint64_t ans;
};

struct prog_result {
    uint64_t value;         // the bits, masked to the word
    int wrapped;            // some step overflowed and was wrapped to the word
};

int prog_eval(const char *text, const struct prog_env *env, struct prog_result *out,
              struct calc_status *st);
// The word's bits as a number of the given base; decimal honours is_signed.
// Other bases are the bits as they are, as C's printf("%x") has them.
void prog_format(uint64_t value, const struct prog_env *env, int base, int group,
                 char *out, size_t cap);
// The bits masked to the word, and read signed when the word is.
uint64_t prog_mask(uint64_t v, int bits);
int64_t prog_signed(uint64_t v, int bits);

#endif
