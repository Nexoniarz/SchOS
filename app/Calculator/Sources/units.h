// SPDX-License-Identifier: GPL-2.0-or-later
//
// The unit converter's tables: each unit as a linear map onto its category's
// base unit, base = (value + offset) * factor. Only temperature has an offset.
#ifndef CALC_UNITS_H
#define CALC_UNITS_H

#include "engine.h"

struct unit {
    const char *name, *symbol;
    double factor, offset;
};

struct unit_category {
    const char *name;
    const struct unit *units;
    int n;
    int from, to;               // the pair shown first
};

extern const struct unit_category unit_categories[];
extern const int unit_ncategories;

// v in units[from] as units[to]. 0, or -1 and st (a temperature below
// absolute zero, a result too large).
int unit_convert(const struct unit_category *c, int from, int to, double v, double *out,
                 struct calc_status *st);

#endif
