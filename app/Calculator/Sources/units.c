// SPDX-License-Identifier: GPL-2.0-or-later
#include "units.h"

#include <math.h>
#include <stdio.h>

#define PI 3.14159265358979323846
#define N(a) (int)(sizeof a / sizeof a[0])

// Micro is written "u" (ISO 2955's spelling without the Greek letter):
// Instrument Sans has no micro sign.
//
// Base: metre. The inch, foot, yard and mile are exact by definition (1959);
// the light year is the IAU's (Julian year), the astronomical unit exact (2012).
static const struct unit length[] = {
    { "Kilometres", "km", 1e3, 0 },        { "Metres", "m", 1, 0 },
    { "Centimetres", "cm", 1e-2, 0 },      { "Millimetres", "mm", 1e-3, 0 },
    { "Micrometres", "um", 1e-6, 0 }, { "Nanometres", "nm", 1e-9, 0 },
    { "Miles", "mi", 1609.344, 0 },        { "Yards", "yd", 0.9144, 0 },
    { "Feet", "ft", 0.3048, 0 },           { "Inches", "in", 0.0254, 0 },
    { "Nautical miles", "nmi", 1852, 0 },  { "Astronomical units", "au", 149597870700.0, 0 },
    { "Light years", "ly", 9460730472580800.0, 0 }, { "Parsecs", "pc", 3.0856775814913673e16, 0 },
};

// Base: kilogram. The pound is exact (1959).
static const struct unit mass[] = {
    { "Tonnes", "t", 1e3, 0 },             { "Kilograms", "kg", 1, 0 },
    { "Grams", "g", 1e-3, 0 },             { "Milligrams", "mg", 1e-6, 0 },
    { "Micrograms", "ug", 1e-9, 0 }, { "Pounds", "lb", 0.45359237, 0 },
    { "Ounces", "oz", 0.028349523125, 0 }, { "Stones", "st", 6.35029318, 0 },
    { "Short tons (US)", "ton", 907.18474, 0 }, { "Long tons (UK)", "LT", 1016.0469088, 0 },
    { "Carats", "ct", 2e-4, 0 },
};

// Base: kelvin.
static const struct unit temperature[] = {
    { "Celsius", "\xc2\xb0" "C", 1, 273.15 },
    { "Fahrenheit", "\xc2\xb0" "F", 5.0 / 9, 459.67 },
    { "Kelvin", "K", 1, 0 },
    { "Rankine", "\xc2\xb0R", 5.0 / 9, 0 },
};

// Base: second. A month and a year are the Gregorian calendar's averages.
static const struct unit timeu[] = {
    { "Nanoseconds", "ns", 1e-9, 0 },      { "Microseconds", "us", 1e-6, 0 },
    { "Milliseconds", "ms", 1e-3, 0 },     { "Seconds", "s", 1, 0 },
    { "Minutes", "min", 60, 0 },           { "Hours", "h", 3600, 0 },
    { "Days", "d", 86400, 0 },             { "Weeks", "wk", 604800, 0 },
    { "Months (average)", "mo", 2629746, 0 }, { "Years (average)", "yr", 31556952, 0 },
    { "Decades", "dec", 315569520, 0 },    { "Centuries", "c", 3155695200.0, 0 },
};

// Base: metre per second.
static const struct unit speed[] = {
    { "Metres per second", "m/s", 1, 0 },  { "Kilometres per hour", "km/h", 1 / 3.6, 0 },
    { "Miles per hour", "mph", 0.44704, 0 }, { "Knots", "kn", 1852.0 / 3600, 0 },
    { "Feet per second", "ft/s", 0.3048, 0 }, { "Speed of light", "c", 299792458, 0 },
};

// Base: pascal.
static const struct unit pressure[] = {
    { "Pascals", "Pa", 1, 0 },             { "Hectopascals", "hPa", 100, 0 },
    { "Kilopascals", "kPa", 1e3, 0 },      { "Megapascals", "MPa", 1e6, 0 },
    { "Bars", "bar", 1e5, 0 },             { "Millibars", "mbar", 100, 0 },
    { "Atmospheres", "atm", 101325, 0 },   { "Pounds per sq. inch", "psi", 6894.757293168361, 0 },
    { "Torr", "Torr", 101325.0 / 760, 0 }, { "Millimetres of mercury", "mmHg", 133.322387415, 0 },
    { "Inches of mercury", "inHg", 3386.389, 0 },
};

// Base: joule. The calorie is the thermochemical one; the electronvolt exact (2019).
static const struct unit energy[] = {
    { "Joules", "J", 1, 0 },               { "Kilojoules", "kJ", 1e3, 0 },
    { "Megajoules", "MJ", 1e6, 0 },        { "Calories", "cal", 4.184, 0 },
    { "Kilocalories", "kcal", 4184, 0 },   { "Watt-hours", "Wh", 3600, 0 },
    { "Kilowatt-hours", "kWh", 3.6e6, 0 }, { "Electronvolts", "eV", 1.602176634e-19, 0 },
    { "British thermal units", "BTU", 1055.05585262, 0 },
    { "Foot-pounds", "ft\xc2\xb7lbf", 1.3558179483314004, 0 }, { "Ergs", "erg", 1e-7, 0 },
};

// Base: degree, so that degrees, minutes and seconds of arc stay exact.
static const struct unit angle[] = {
    { "Degrees", "\xc2\xb0", 1, 0 },       { "Radians", "rad", 180 / PI, 0 },
    { "Gradians", "grad", 0.9, 0 },        { "Turns", "turn", 360, 0 },
    { "Minutes of arc", "'", 1.0 / 60, 0 }, { "Seconds of arc", "\"", 1.0 / 3600, 0 },
};

// Base: bit. Decimal prefixes are powers of 1000 (SI, what a disk's label
// says); binary ones powers of 1024 (IEC, what the kernel counts).
static const struct unit storage[] = {
    { "Bits", "bit", 1, 0 },               { "Bytes", "B", 8, 0 },
    { "Kilobits", "kbit", 1e3, 0 },        { "Megabits", "Mbit", 1e6, 0 },
    { "Gigabits", "Gbit", 1e9, 0 },        { "Kilobytes", "kB", 8e3, 0 },
    { "Megabytes", "MB", 8e6, 0 },         { "Gigabytes", "GB", 8e9, 0 },
    { "Terabytes", "TB", 8e12, 0 },        { "Petabytes", "PB", 8e15, 0 },
    { "Kibibits", "Kibit", 1024, 0 },      { "Mebibits", "Mibit", 1048576, 0 },
    { "Kibibytes", "KiB", 8.0 * 1024, 0 }, { "Mebibytes", "MiB", 8.0 * 1048576, 0 },
    { "Gibibytes", "GiB", 8.0 * 1073741824, 0 }, { "Tebibytes", "TiB", 8.0 * 1099511627776.0, 0 },
    { "Pebibytes", "PiB", 8.0 * 1125899906842624.0, 0 },
};

const struct unit_category unit_categories[] = {
    { "Length", length, N(length), 1, 8 },
    { "Mass", mass, N(mass), 1, 5 },
    { "Temperature", temperature, N(temperature), 0, 1 },
    { "Time", timeu, N(timeu), 5, 4 },
    { "Speed", speed, N(speed), 1, 2 },
    { "Pressure", pressure, N(pressure), 4, 7 },
    { "Energy", energy, N(energy), 4, 1 },
    { "Angle", angle, N(angle), 0, 1 },
    { "Digital storage", storage, N(storage), 8, 15 },
};
const int unit_ncategories = N(unit_categories);

int
unit_convert(const struct unit_category *c, int from, int to, double v, double *out, struct calc_status *st)
{
    st->error = CALC_OK;
    st->pos = -1;
    st->detail[0] = 0;
    const struct unit *a = &c->units[from], *b = &c->units[to];
    double base = (v + a->offset) * a->factor;
    if (c->units == temperature && base < 0) {
        st->error = CALC_DOMAIN;
        snprintf(st->detail, sizeof st->detail, "That is below absolute zero");
        return -1;
    }
    double r = from == to ? v : base / b->factor - b->offset;
    if (!isfinite(r)) {
        st->error = CALC_OVERFLOW;
        return -1;
    }
    *out = r;
    return 0;
}
