/* SPDX-License-Identifier: Apache-2.0
 * Standard IMA-ADPCM (DVI) 4-bit mono decoder matching tools/apkg_to_kiiko.py.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int32_t pred;
    int8_t index;
} anki_adpcm_state_t;

static const int8_t k_anki_ima_index_table[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
};

static const uint16_t k_anki_ima_step_table[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,
    19,    21,    23,    25,    28,    31,    34,    37,    41,    45,
    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
    130,   143,   157,   173,   190,   209,   230,   253,   279,   307,
    337,   371,   408,   449,   494,   544,   598,   658,   724,   796,
    876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,
    5894,  6484,  7132,  7845,  8630,  9493,  10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
};

/// Initialize ADPCM state from the 4-byte stream header (pred_lo, pred_hi, index, 0).
static inline bool anki_adpcm_init(anki_adpcm_state_t *st, const uint8_t *hdr4) {
    if (!st || !hdr4) return false;
    int16_t pred = (int16_t)((uint16_t)hdr4[0] | ((uint16_t)hdr4[1] << 8));
    uint8_t idx = hdr4[2];
    if (idx > 88) idx = 88;
    st->pred = pred;
    st->index = (int8_t)idx;
    return true;
}

static inline int16_t anki_adpcm_step(anki_adpcm_state_t *st, uint8_t nibble) {
    int step = (int)k_anki_ima_step_table[(uint8_t)st->index];
    int diff = step >> 3;
    if (nibble & 1) diff += step >> 2;
    if (nibble & 2) diff += step >> 1;
    if (nibble & 4) diff += step;
    int32_t pred = st->pred + ((nibble & 8) ? -diff : diff);
    if (pred > 32767) pred = 32767;
    else if (pred < -32768) pred = -32768;
    st->pred = pred;
    int idx = (int)st->index + (int)k_anki_ima_index_table[nibble & 0x0F];
    if (idx < 0) idx = 0;
    else if (idx > 88) idx = 88;
    st->index = (int8_t)idx;
    return (int16_t)pred;
}

/// Decode `nbytes` packed ADPCM bytes into `2 * nbytes` PCM16 samples (low nibble first).
static inline size_t anki_adpcm_decode_chunk(anki_adpcm_state_t *st, const uint8_t *in,
                                             size_t nbytes, int16_t *out) {
    if (!st || !in || !out) return 0;
    size_t written = 0;
    for (size_t i = 0; i < nbytes; ++i) {
        uint8_t b = in[i];
        out[written++] = anki_adpcm_step(st, (uint8_t)(b & 0x0F));
        out[written++] = anki_adpcm_step(st, (uint8_t)((b >> 4) & 0x0F));
    }
    return written;
}

#ifdef __cplusplus
}
#endif
