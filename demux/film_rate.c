/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <math.h>
#include <stdbool.h>
#include <stdlib.h>

#include "common/common.h"
#include "demux/film_rate.h"

// Matroska usually rounds a time to whole ms.
#define ROUNDING 0.001
// So many pictures in a row at an even distance decide against the file.
#define MIN_STEPS 12

// Of two that fit, the earlier one is far more common.
static const double rates[] = {
    24000 / 1001.0, 24, 25, 30000 / 1001.0, 30, 60000 / 1001.0, 60, 50,
    48000 / 1001.0, 48, 120000 / 1001.0, 120, 100, 15000 / 1001.0, 15, 12000 / 1001.0, 12,
};

static int compare(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

// A length in whole ms (42 ms: 23.81 a second) stands for a usual rate next to it.
static double unrounded(double told)
{
    if (!(told > 0) || !isfinite(told))
        return told;
    double ms = 1000 / told;
    if (fabs(ms - round(ms)) > 0.002)
        return told;
    for (int n = 0; n < MP_ARRAY_SIZE(rates); n++) {
        if (fabs(rates[n] - told) < 1e-3)
            return told;
    }
    for (int n = 0; n < MP_ARRAY_SIZE(rates); n++) {
        if (fabs(1000 / rates[n] - ms) < 1)
            return rates[n];
    }
    return told;
}

double mp_film_rate(double *times, int num, double told, bool *measured)
{
    *measured = false;
    if (num > MIN_STEPS) {
        qsort(times, num, sizeof(times[0]), compare);

        // The longest stretch with even steps. The last pictures come out of order, so
        // some between them can be missing.
        int from = 0, steps = 0;
        for (int start = 0; start + 1 < num;) {
            double low = times[start + 1] - times[start], high = low;
            int end = start + 1;
            while (end + 1 < num) {
                double step = times[end + 1] - times[end];
                if (MPMAX(high, step) - MPMIN(low, step) > 2.1 * ROUNDING)
                    break;
                low = MPMIN(low, step);
                high = MPMAX(high, step);
                end++;
            }
            if (low > 2.1 * ROUNDING && end - start > steps) {
                from = start;
                steps = end - start;
            }
            start = end;
        }

        if (steps >= MIN_STEPS) {
            double length = (times[from + steps] - times[from]) / steps;
            double error = 1.05 * ROUNDING / steps;
            *measured = true;
            if (told > 0 && fabs(1 / told - length) <= error)
                return told;
            for (int n = 0; n < MP_ARRAY_SIZE(rates); n++) {
                if (fabs(1 / rates[n] - length) <= error)
                    return rates[n];
            }
            return 1 / length;
        }
    }
    return unrounded(told);
}
