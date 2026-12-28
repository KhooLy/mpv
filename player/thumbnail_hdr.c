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

#include <libplacebo/colorspace.h>
#include <libplacebo/tone_mapping.h>

#include "common/common.h"
#include "mpv_talloc.h"
#include "video/fmt-conversion.h"
#include "video/mp_image.h"
#include "video/sws_utils.h"
#include "thumbnail.h"

#define PQ_SIZE 4096
#define TONE_SIZE 256

static const pl_matrix3x3 lms_to_bt2020 = {{
    { 3.06441879, -2.16597676,  0.10155818},
    {-0.65612108,  1.78554118, -0.12943749},
    { 0.01736321, -0.04725154,  1.03004253},
}};

struct hdr_map {
    float pq[PQ_SIZE];
    float tone[TONE_SIZE];
    float in_min, in_max, peak;
    bool hlg;
    const struct pl_dovi_metadata *dovi;
    pl_transform3x3 decode;
    pl_matrix3x3 lms;
    pl_matrix3x3 gamut;
};

bool thumb_hdr_prepare(struct mp_image *img)
{
    if (img->params.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION && !img->params.repr.dovi)
        mp_image_params_restore_dovi_mapping(&img->params);
    return pl_color_transfer_is_hdr(img->params.color.transfer);
}

static float reshape(const struct pl_dovi_metadata *dovi, int n, const float sig[3])
{
    const struct pl_reshape_data *c = &dovi->comp[n];
    if (c->num_pivots < 2)
        return sig[n];
    float s = sig[n];
    int i = 0;
    while (i < c->num_pivots - 2 && s >= c->pivots[i + 1])
        i++;
    float out;
    if (c->method[i] == 0) {
        const float *k = c->poly_coeffs[i];
        out = k[0] + s * (k[1] + s * k[2]);
    } else {
        float term[7] = {
            sig[0], sig[1], sig[2],
            sig[0] * sig[1], sig[0] * sig[2], sig[1] * sig[2],
            sig[0] * sig[1] * sig[2],
        };
        float power[7] = {1, 1, 1, 1, 1, 1, 1};
        out = c->mmr_constant[i];
        for (int order = 0; order < c->mmr_order[i]; order++) {
            for (int k = 0; k < 7; k++) {
                power[k] *= term[k];
                out += c->mmr_coeffs[i][order][k] * power[k];
            }
        }
    }
    return MPCLAMP(out, c->pivots[0], c->pivots[c->num_pivots - 1]);
}

static void hdr_init(struct hdr_map *m, const struct mp_image_params *p)
{
    struct pl_color_space csp = p->color;
    pl_color_space_infer(&csp);
    pl_color_space_nominal_luma_ex(pl_nominal_luma_params(
        .color    = &csp,
        .metadata = PL_HDR_METADATA_HDR10,
        .scaling  = PL_HDR_PQ,
        .out_min  = &m->in_min,
        .out_max  = &m->in_max,
    ));
    m->peak = pl_hdr_rescale(PL_HDR_PQ, PL_HDR_NORM, m->in_max);
    m->hlg = csp.transfer == PL_COLOR_TRC_HLG;

    for (int i = 0; i < PQ_SIZE; i++)
        m->pq[i] = pl_hdr_rescale(PL_HDR_PQ, PL_HDR_NORM, i / (float)(PQ_SIZE - 1));

    struct pl_color_repr repr = p->repr;
    repr.bits = (struct pl_bit_encoding){.sample_depth = 16, .color_depth = 16};
    m->dovi = repr.sys == PL_COLOR_SYSTEM_DOLBYVISION ? repr.dovi : NULL;
    m->decode = pl_color_repr_decode(&repr, NULL);
    if (m->dovi) {
        m->lms = lms_to_bt2020;
        pl_matrix3x3_mul(&m->lms, &m->dovi->linear);
    }
    m->gamut = pl_get_color_mapping_matrix(pl_raw_primaries_get(csp.primaries),
                                           pl_raw_primaries_get(PL_COLOR_PRIM_BT_709),
                                           PL_INTENT_RELATIVE_COLORIMETRIC);
}

static float luma(const float c[3])
{
    return 0.2627f * c[0] + 0.6780f * c[1] + 0.0593f * c[2];
}

static void tone_init(struct hdr_map *m, float (*px)[3], int count)
{
    int seen[TONE_SIZE] = {0};
    for (int i = 0; i < count; i++) {
        float pq = pl_hdr_rescale(PL_HDR_NORM, PL_HDR_PQ, MPMAX(luma(px[i]), 0));
        seen[(int)(MPCLAMP(pq, 0, 1) * (TONE_SIZE - 1))]++;
    }
    int top = TONE_SIZE - 1;
    for (int above = 0; top > 0; top--) {
        above += seen[top];
        if (above > count / 1000)
            break;
    }
    float white = pl_hdr_rescale(PL_HDR_NORM, PL_HDR_PQ, 1);
    m->in_max = MPMAX(MPMIN(m->in_max, (top + 1) / (float)(TONE_SIZE - 1)), white);
    pl_tone_map_generate(m->tone, &(struct pl_tone_map_params) {
        .function = &pl_tone_map_bt2390,
        .constants = {PL_TONE_MAP_CONSTANTS},
        .input_scaling = PL_HDR_PQ,
        .output_scaling = PL_HDR_NORM,
        .lut_size = TONE_SIZE,
        .input_min = m->in_min,
        .input_max = m->in_max,
        .output_min = 1 / PL_COLOR_SDR_CONTRAST,
        .output_max = 1,
    });
}

static float hlg_scene(float x)
{
    return x <= 0.5f ? x * x / 3 : (expf((x - 0.55991073f) / 0.17883277f) + 0.28466892f) / 12;
}

static void linearize(const struct hdr_map *m, float c[3])
{
    if (!m->hlg) {
        for (int n = 0; n < 3; n++)
            c[n] = m->pq[(int)lrintf(MPCLAMP(c[n], 0, 1) * (PQ_SIZE - 1))];
        return;
    }
    for (int n = 0; n < 3; n++)
        c[n] = hlg_scene(MPCLAMP(c[n], 0, 1));
    float gamma = 1.2f + 0.42f * log10f(m->peak * PL_COLOR_SDR_WHITE / 1000);
    float gain = m->peak * powf(MPMAX(luma(c), 1e-6f), gamma - 1);
    for (int n = 0; n < 3; n++)
        c[n] *= gain;
}

static void tone_map(const struct hdr_map *m, float c[3])
{
    float y = MPMAX(luma(c), 1e-6f);
    float at = (pl_hdr_rescale(PL_HDR_NORM, PL_HDR_PQ, y) - m->in_min) /
               (m->in_max - m->in_min) * (TONE_SIZE - 1);
    at = MPCLAMP(at, 0, TONE_SIZE - 1);
    int i = MPMIN((int)at, TONE_SIZE - 2);
    float mapped = m->tone[i] + (m->tone[i + 1] - m->tone[i]) * (at - i);
    for (int n = 0; n < 3; n++)
        c[n] *= mapped / y;
    pl_matrix3x3_apply(&m->gamut, c);
    for (int n = 0; n < 3; n++) {
        float over = c[n] > 1 ? (1 - mapped) / (c[n] - mapped)
                   : c[n] < 0 ? mapped / (mapped - c[n]) : 1;
        for (int k = 0; over < 1 && k < 3; k++)
            c[k] = mapped + (c[k] - mapped) * MPMAX(over, 0);
    }
}

struct mp_image *thumb_hdr_to_sdr(struct mp_sws_context *sws, struct mp_image *src,
                                  int w, int h)
{
    struct mp_image *yuv = mp_image_alloc(pixfmt2imgfmt(AV_PIX_FMT_YUV444P16), w, h);
    struct mp_image *rgb = mp_image_alloc(IMGFMT_BGR0, w, h);
    struct hdr_map *m = talloc_zero(NULL, struct hdr_map);
    float (*px)[3] = talloc_size(m, sizeof(float[3]) * w * h);
    bool ok = false;
    if (!yuv || !rgb)
        goto done;
    yuv->params.repr = src->params.repr;
    yuv->params.color = src->params.color;
    if (mp_sws_scale(sws, yuv, src) < 0)
        goto done;
    hdr_init(m, &src->params);
    for (int y = 0; y < h; y++) {
        const uint16_t *in[3];
        for (int n = 0; n < 3; n++)
            in[n] = (const uint16_t *)(yuv->planes[n] + y * yuv->stride[n]);
        for (int x = 0; x < w; x++) {
            float *c = px[y * w + x];
            for (int n = 0; n < 3; n++)
                c[n] = in[n][x] / 65535.0f;
            if (m->dovi) {
                float sig[3] = {c[0], c[1], c[2]};
                for (int n = 0; n < 3; n++)
                    c[n] = reshape(m->dovi, n, sig);
            }
            pl_transform3x3_apply(&m->decode, c);
            linearize(m, c);
            if (m->dovi)
                pl_matrix3x3_apply(&m->lms, c);
        }
    }
    tone_init(m, px, w * h);
    for (int y = 0; y < h; y++) {
        uint8_t *out = rgb->planes[0] + y * rgb->stride[0];
        for (int x = 0; x < w; x++) {
            float *c = px[y * w + x];
            tone_map(m, c);
            for (int n = 0; n < 3; n++)
                out[x * 4 + 2 - n] = lrintf(powf(MPCLAMP(c[n], 0, 1), 1 / 2.2f) * 255);
            out[x * 4 + 3] = 255;
        }
    }
    ok = true;
done:
    talloc_free(m);
    talloc_free(yuv);
    if (!ok)
        TA_FREEP(&rgb);
    return rgb;
}
