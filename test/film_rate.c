#include <math.h>
#include <stdbool.h>
#include <stdlib.h>

#include "common/common.h"
#include "demux/film_rate.h"
#include "test_utils.h"

#define NTSC(x) ((x) * 1000 / 1001.0)

// Times as a file has them: decode order with B pictures, rounded to 1/unit s.
static int make(double *out, int num, double fps, double unit, double start)
{
    for (int n = 0; n < num; n++) {
        int shown = n ? 1 + (n - 1) / 4 * 4 + (int[]){3, 1, 0, 2}[(n - 1) % 4] : 0;
        double t = start + shown / fps;
        out[n] = unit ? round(t * unit) / unit : t;
    }
    return num;
}

static void check(double real, double told, int num, double unit, double want, bool sure)
{
    static const double starts[] = {0, 0.0417, 620.4533, 5000.0008, 7199.9995};
    for (int n = 0; n < MP_ARRAY_SIZE(starts); n++) {
        double times[600];
        bool measured;
        double got = mp_film_rate(times, make(times, num, real, unit, starts[n]), told, &measured);
        assert_float_equal(got, want, 0.002);
        assert_true(measured == sure);
    }
}

int main(void)
{
    static const double usual[] = {NTSC(24), 24, 25, NTSC(30), 30, 50, NTSC(60), 60};
    for (int r = 0; r < MP_ARRAY_SIZE(usual); r++) {
        double real = usual[r];
        for (int num = 24; num <= 600; num += 72) {
            // What is right stays, in Matroska's ms, in MPEG-TS and exact.
            check(real, real, num, 1000, real, true);
            check(real, real, num, 90000, real, true);
            check(real, real, num, 0, real, true);
        }
        for (int w = 0; w < MP_ARRAY_SIZE(usual); w++) {
            // Another usual rate, however close: 4 s of pictures tell them apart.
            check(real, usual[w], lrint(real * 4), 1000, real, true);
        }
        // Nothing, nonsense, or rounded.
        double none[] = {0, 1000, 90000, 1, 1000 / round(1000 / real)};
        for (int w = 0; w < MP_ARRAY_SIZE(none); w++)
            check(real, none[w], lrint(real * 4), 1000, real, true);
    }

    // The file that was found: 42 ms, really 23.976. Also with few pictures.
    for (int num = 20; num < 200; num += 5)
        check(NTSC(24), 1000 / 42.0, num, 1000, NTSC(24), true);
    // No pictures yet: rounded is known, anything else is believed.
    check(NTSC(24), 1000 / 42.0, 5, 1000, NTSC(24), false);
    check(NTSC(24), 1000 / 33.0, 5, 1000, NTSC(30), false);
    check(NTSC(24), 25, 5, 1000, 25, false);
    check(NTSC(24), 0, 5, 1000, 0, false);

    // Pictures that really come every 42 ms.
    check(1000 / 42.0, 1000 / 42.0, 100, 1000, 1000 / 42.0, true);
    check(1000 / 42.0, NTSC(24), 100, 1000, 1000 / 42.0, true);

    // Uneven (2 and 3 fields in turn, or random): the file is believed.
    double times[200];
    bool measured;
    double t = 0;
    for (int n = 0; n < 200; n++, t += n % 2 ? 0.0333667 : 0.05005)
        times[n] = t;
    assert_float_equal(mp_film_rate(times, 200, NTSC(24), &measured), NTSC(24), 1e-6);
    assert_true(!measured);
    srand(1);
    t = 0;
    for (int n = 0; n < 200; n++, t += 0.02 + rand() % 50 / 1000.0)
        times[n] = t;
    assert_float_equal(mp_film_rate(times, 200, 25, &measured), 25, 1e-6);
    assert_true(!measured);

    // A cut in the times, and the same time twice.
    int num = make(times, 100, NTSC(24), 1000, 10);
    num += make(times + num, 60, NTSC(24), 1000, 100.0137);
    assert_float_equal(mp_film_rate(times, num, 1000 / 42.0, &measured), NTSC(24), 1e-3);
    for (int n = 0; n < 50; n++)
        times[n] = 5;
    assert_float_equal(mp_film_rate(times, 50, 24, &measured), 24, 1e-6);
    assert_true(!measured);
    return 0;
}
