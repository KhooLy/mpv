/*
 * Copyright (C) 2006 Evgeniy Stepanov <eugeni.stepanov@gmail.com>
 *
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

#include "common/common.h"
#include "options/options.h"
#include "tune.h"

struct sub_tune sub_tune_get(const struct mp_subtitle_opts *opts)
{
    float contrast = 1 + opts->sub_contrast / 100;
    float tint = fabsf(opts->sub_temperature) / 100;
    float dim = contrast * (1 - 0.5f * tint);
    bool warm = opts->sub_temperature > 0;
    return (struct sub_tune) {
        .on = opts->sub_brightness || opts->sub_contrast || opts->sub_gamma ||
              opts->sub_saturation || opts->sub_temperature,
        .scale = {warm ? contrast : dim, contrast * (1 - 0.15f * tint), warm ? dim : contrast},
        .offset = opts->sub_brightness / 100,
        .saturation = 1 + opts->sub_saturation / 100,
        .power = powf(8, -opts->sub_gamma / 100),
    };
}

void sub_tune_apply(const struct sub_tune *t, int rgb[3])
{
    float luma = 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
    for (int i = 0; i < 3; i++) {
        float v = (luma + (rgb[i] - luma) * t->saturation) / 255;
        v = MPCLAMP(v * t->scale[i] + t->offset, 0, 1);
        rgb[i] = lrintf(powf(v, t->power) * 255);
    }
}
