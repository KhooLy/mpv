#pragma once

#include <stdbool.h>
#include <stdint.h>

// Dolby Vision -> HDR10+ for the TV's own decoder (Samsung TVs show HDR10+, not
// Dolby Vision). Each access unit's RPU brightness data (level 1, per scene)
// becomes an HDR10+ SEI (SMPTE ST 2094-40) put in front of the picture, so the
// TV tone-maps scene by scene. The TV's own HDR10+ badge
// shows whether it is used. Annex B HEVC in, Annex B out.
struct mp_log;
struct esplus_hdr10p;

// The film's own brightness limits (Dolby Vision level 6), 0: unknown.
struct esplus_hdr_static {
    double lum_max, lum_min;    // mastering display, nits
    unsigned max_cll, max_fall;
};

struct esplus_hdr10p *esplus_hdr10p_new(struct mp_log *log, int dv_profile);
void esplus_hdr10p_free(struct esplus_hdr10p *h);
// Returns the bytes to send: `in` itself (nothing to add) or a buffer owned by
// `h`, valid until the next call.
const uint8_t *esplus_hdr10p_apply(struct esplus_hdr10p *h, const uint8_t *in,
                                   int len, int *out_len);
// True once, as soon as the limits are known.
bool esplus_hdr10p_static(struct esplus_hdr10p *h, struct esplus_hdr_static *out);
