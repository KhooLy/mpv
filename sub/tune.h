#pragma once

#include <stdbool.h>

struct mp_subtitle_opts;

struct sub_tune {
    bool on;
    float scale[3], offset, saturation, power;
};

struct sub_tune sub_tune_get(const struct mp_subtitle_opts *opts);
void sub_tune_apply(const struct sub_tune *t, int rgb[3]);
