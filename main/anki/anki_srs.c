/* SPDX-License-Identifier: Apache-2.0 */
#include "anki_srs.h"

#include <math.h>
#include <string.h>

#define ANKI_FSRS_FLAG 0x8000U

_Static_assert(sizeof(kanki_header_t) == 64, "kanki_header_t must be 64 bytes");
_Static_assert(sizeof(kanki_entry_t) == 24, "kanki_entry_t must be 24 bytes");
_Static_assert(sizeof(anki_card_state_t) == 12, "anki_card_state_t must be 12 bytes");
_Static_assert(sizeof(anki_progress_header_t) == 24, "anki_progress_header_t must be 24 bytes");

bool anki_deck_open(anki_deck_t *deck, const char *path) {
    if (!deck || !path) return false;
    memset(deck, 0, sizeof(*deck));
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    if (fread(&deck->hdr, sizeof(deck->hdr), 1, fp) != 1 ||
        memcmp(deck->hdr.magic, KANKI_MAGIC, 8) != 0 ||
        deck->hdr.version != 1 || deck->hdr.card_count == 0 ||
        deck->hdr.index_offset < sizeof(kanki_header_t)) {
        fclose(fp);
        memset(deck, 0, sizeof(*deck));
        return false;
    }
    deck->hdr.deck_name[sizeof(deck->hdr.deck_name) - 1] = 0;
    deck->fp = fp;
    return true;
}

void anki_deck_close(anki_deck_t *deck) {
    if (!deck) return;
    if (deck->fp) fclose(deck->fp);
    memset(deck, 0, sizeof(*deck));
}

bool anki_deck_read_entry(anki_deck_t *deck, uint32_t index, kanki_entry_t *out) {
    if (!deck || !deck->fp || !out || index >= deck->hdr.card_count) return false;
    long pos = (long)deck->hdr.index_offset + (long)index * (long)sizeof(kanki_entry_t);
    if (fseek(deck->fp, pos, SEEK_SET) != 0) return false;
    return fread(out, sizeof(*out), 1, deck->fp) == 1;
}

static bool read_field_bytes(FILE *fp, uint16_t raw_len, char *dst, size_t dst_cap) {
    size_t copy_len = raw_len < dst_cap ? raw_len : (dst_cap - 1);
    if (copy_len > 0 && fread(dst, 1, copy_len, fp) != copy_len) return false;
    dst[copy_len] = 0;
    if (raw_len > copy_len && fseek(fp, (long)(raw_len - copy_len), SEEK_CUR) != 0) return false;
    return true;
}

bool anki_deck_read_card(anki_deck_t *deck, uint32_t index, anki_card_content_t *out) {
    if (!deck || !deck->fp || !out) return false;
    memset(out, 0, sizeof(*out));
    kanki_entry_t e;
    if (!anki_deck_read_entry(deck, index, &e)) return false;
    long pos = (long)deck->hdr.text_offset + (long)e.text_off;
    if (fseek(deck->fp, pos, SEEK_SET) != 0) return false;
    if (!read_field_bytes(deck->fp, e.word_len, out->word, sizeof(out->word))) return false;
    if (!read_field_bytes(deck->fp, e.phonetic_len, out->phonetic, sizeof(out->phonetic))) return false;
    if (!read_field_bytes(deck->fp, e.meaning_len, out->meaning, sizeof(out->meaning))) return false;
    if (!read_field_bytes(deck->fp, e.example_len, out->example, sizeof(out->example))) return false;
    out->audio_off = e.audio_off;
    out->audio_len = e.audio_len;
    out->note_id = e.note_id;
    return true;
}

bool anki_deck_read_audio(anki_deck_t *deck, uint32_t audio_off, uint32_t audio_len,
                          uint8_t *buf, size_t cap) {
    if (!deck || !deck->fp || !buf || audio_len == 0 || audio_len > cap) return false;
    long pos = (long)deck->hdr.audio_offset + (long)audio_off;
    if (fseek(deck->fp, pos, SEEK_SET) != 0) return false;
    return fread(buf, 1, audio_len, deck->fp) == audio_len;
}

void anki_srs_init_states(anki_card_state_t *states, uint32_t count) {
    if (!states) return;
    for (uint32_t i = 0; i < count; ++i) {
        states[i] = (anki_card_state_t){
            .due_day = 0,
            .interval_days = 0,
            .ease_x100 = 250,
            .reps = 0,
            .state = ANKI_NEW,
            .lapses = 0,
        };
    }
}

static float fsrs_clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* FSRS-4.5 default pre-trained weights (17 parameters). */
static const float k_fsrs_w[17] = {
    0.4872f, 1.4003f, 3.7145f, 13.8206f,
    5.1618f, 1.2298f, 0.8975f, 0.0310f,
    1.6474f, 0.1367f, 1.0461f, 2.1072f,
    0.0793f, 0.3246f, 1.5870f, 0.2272f,
    2.8755f,
};
static const float k_fsrs_decay = -0.5f;
static const float k_fsrs_factor = 19.0f / 81.0f;

static uint16_t fsrs_encode_d(float d) {
    float c = fsrs_clampf(d, 1.0f, 10.0f);
    uint16_t dx100 = (uint16_t)(c * 100.0f + 0.5f);
    return (uint16_t)(ANKI_FSRS_FLAG | (dx100 & 0x07FFU));
}

static float fsrs_decode_d(uint16_t ease_x100) {
    if (ease_x100 & ANKI_FSRS_FLAG) {
        return fsrs_clampf((float)(ease_x100 & 0x07FFU) / 100.0f, 1.0f, 10.0f);
    }
    uint16_t sm2 = ease_x100 < 130 ? 250 : ease_x100;
    return fsrs_clampf(5.0f + (250.0f - (float)sm2) / 30.0f, 1.0f, 10.0f);
}

static uint16_t fsrs_to_sm2_ease(uint16_t ease_x100) {
    if (!(ease_x100 & ANKI_FSRS_FLAG)) {
        return ease_x100 < 130 ? 250 : ease_x100;
    }
    float d = fsrs_decode_d(ease_x100);
    float sm2 = fsrs_clampf(250.0f - (d - 5.0f) * 30.0f, 130.0f, 400.0f);
    return (uint16_t)(sm2 + 0.5f);
}

static uint32_t fsrs_interval_from_s(float s, uint8_t ret_pct) {
    float req_r = fsrs_clampf((float)ret_pct / 100.0f, 0.70f, 0.99f);
    float scale = (powf(req_r, 1.0f / k_fsrs_decay) - 1.0f) / k_fsrs_factor;
    float iv_f = s * scale;
    if (iv_f < 1.0f) return 1;
    if (iv_f > 36500.0f) return 36500;
    return (uint32_t)(iv_f + 0.5f);
}

static float fsrs_s_from_interval(uint16_t iv, uint8_t ret_pct) {
    float req_r = fsrs_clampf((float)ret_pct / 100.0f, 0.70f, 0.99f);
    float scale = (powf(req_r, 1.0f / k_fsrs_decay) - 1.0f) / k_fsrs_factor;
    if (scale < 0.01f) scale = 1.0f;
    float iv_f = iv > 0 ? (float)iv : 1.0f;
    float s = iv_f / scale;
    return s < 0.1f ? 0.1f : s;
}

void anki_srs_rate(anki_card_state_t *st, anki_rating_t rating, uint32_t today_day) {
    if (!st) return;
    st->ease_x100 = fsrs_to_sm2_ease(st->ease_x100);

    if (rating == ANKI_RATE_AGAIN) {
        if (st->state == ANKI_REVIEW && st->lapses < 255) st->lapses++;
        st->state = ANKI_LEARNING;
        st->reps = 0;
        st->interval_days = 0;
        st->due_day = today_day;
        if (st->ease_x100 > 150) st->ease_x100 -= 20;
        else st->ease_x100 = 130;
        return;
    }

    uint32_t next_iv = 1;
    if (st->state == ANKI_NEW || st->state == ANKI_LEARNING) {
        if (rating == ANKI_RATE_HARD) {
            st->state = ANKI_LEARNING;
            st->interval_days = 0;
            st->due_day = today_day;
            return;
        }
        next_iv = (rating == ANKI_RATE_EASY) ? 4 : 1;
        st->state = ANKI_REVIEW;
        st->reps = 1;
    } else {
        uint32_t cur = st->interval_days > 0 ? st->interval_days : 1;
        if (rating == ANKI_RATE_HARD) {
            next_iv = (cur * 12 + 5) / 10;
            if (next_iv <= cur) next_iv = cur + 1;
            if (st->ease_x100 > 145) st->ease_x100 -= 15;
            else st->ease_x100 = 130;
        } else if (rating == ANKI_RATE_GOOD) {
            if (st->reps == 0) next_iv = 1;
            else if (st->reps == 1) next_iv = 6;
            else next_iv = (cur * st->ease_x100 + 50) / 100;
            if (next_iv <= cur) next_iv = cur + 1;
        } else { /* ANKI_RATE_EASY */
            if (st->reps <= 1) next_iv = 4;
            else next_iv = (cur * st->ease_x100 * 13 + 500) / 1000;
            if (next_iv <= cur + 1) next_iv = cur + 2;
            if (st->ease_x100 <= 385) st->ease_x100 += 15;
        }
        if (st->reps < 65535) st->reps++;
    }

    if (next_iv > 36500) next_iv = 36500;
    st->interval_days = (uint16_t)next_iv;
    st->due_day = today_day + next_iv;
}

uint32_t anki_srs_pick_next(const anki_card_state_t *states, uint32_t count,
                            uint32_t today_day, uint32_t today_new,
                            uint32_t daily_new_limit, uint32_t last_idx) {
    if (!states || count == 0) return UINT32_MAX;

    uint32_t fallback_learning = UINT32_MAX;
    uint32_t start = (last_idx < count) ? ((last_idx + 1) % count) : 0;

    /* 1. Learning cards (prefer one other than last_idx if multiple exist). */
    for (uint32_t off = 0; off < count; ++off) {
        uint32_t idx = (start + off) % count;
        if (states[idx].state == ANKI_LEARNING) {
            if (idx != last_idx) return idx;
            fallback_learning = idx;
        }
    }
    if (fallback_learning != UINT32_MAX) return fallback_learning;

    /* 2. Due review cards. */
    for (uint32_t off = 0; off < count; ++off) {
        uint32_t idx = (start + off) % count;
        if (states[idx].state == ANKI_REVIEW && states[idx].due_day <= today_day) return idx;
    }

    /* 3. New cards within daily budget. */
    if (today_new < daily_new_limit) {
        for (uint32_t i = 0; i < count; ++i) {
            if (states[i].state == ANKI_NEW) return i;
        }
    }
    return UINT32_MAX;
}

void anki_srs_counts(const anki_card_state_t *states, uint32_t count,
                     uint32_t today_day, uint32_t today_new,
                     uint32_t daily_new_limit, anki_counts_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!states) return;
    uint32_t total_new = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (states[i].state == ANKI_LEARNING) out->learning_left++;
        else if (states[i].state == ANKI_REVIEW && states[i].due_day <= today_day) out->review_left++;
        else if (states[i].state == ANKI_NEW) total_new++;
    }
    uint32_t budget = (today_new < daily_new_limit) ? (daily_new_limit - today_new) : 0;
    out->new_left = total_new < budget ? total_new : budget;
}

bool anki_progress_load(const char *path, anki_card_state_t *states, uint32_t count,
                        uint32_t today_day, uint32_t *today_new, uint32_t *today_rev) {
    if (!states) return false;
    anki_srs_init_states(states, count);
    if (today_new) *today_new = 0;
    if (today_rev) *today_rev = 0;
    if (!path || count == 0) return false;
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    anki_progress_header_t hdr;
    if (fread(&hdr, sizeof(hdr), 1, fp) != 1 ||
        memcmp(hdr.magic, KPRG_MAGIC, 7) != 0 ||
        hdr.card_count != count) {
        fclose(fp);
        return false;
    }
    if (fread(states, sizeof(anki_card_state_t), count, fp) != count) {
        fclose(fp);
        anki_srs_init_states(states, count);
        return false;
    }
    fclose(fp);
    if (hdr.last_day == today_day) {
        if (today_new) *today_new = hdr.today_new;
        if (today_rev) *today_rev = hdr.today_rev;
    }
    return true;
}

bool anki_progress_save(const char *path, const anki_card_state_t *states, uint32_t count,
                        uint32_t today_day, uint32_t today_new, uint32_t today_rev) {
    if (!path || !states || count == 0) return false;
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;
    anki_progress_header_t hdr = {0};
    memcpy(hdr.magic, KPRG_MAGIC, 7);
    hdr.card_count = count;
    hdr.last_day = today_day;
    hdr.today_new = today_new;
    hdr.today_rev = today_rev;
    bool ok = fwrite(&hdr, sizeof(hdr), 1, fp) == 1 &&
              fwrite(states, sizeof(anki_card_state_t), count, fp) == count;
    if (fflush(fp) != 0) ok = false;
    fclose(fp);
    return ok;
}

bool anki_progress_update_one(const char *path, uint32_t card_idx,
                              const anki_card_state_t *states, uint32_t count,
                              uint32_t today_day, uint32_t today_new, uint32_t today_rev) {
    if (!path || !states || count == 0 || card_idx >= count) return false;
    FILE *fp = fopen(path, "r+b");
    if (!fp) {
        return anki_progress_save(path, states, count, today_day, today_new, today_rev);
    }
    anki_progress_header_t hdr = {0};
    if (fread(&hdr, sizeof(hdr), 1, fp) != 1 ||
        memcmp(hdr.magic, KPRG_MAGIC, 7) != 0 ||
        hdr.card_count != count) {
        fclose(fp);
        return anki_progress_save(path, states, count, today_day, today_new, today_rev);
    }
    hdr.last_day = today_day;
    hdr.today_new = today_new;
    hdr.today_rev = today_rev;
    long entry_off = (long)(sizeof(anki_progress_header_t) + (size_t)card_idx * sizeof(anki_card_state_t));
    bool ok = fseek(fp, 0, SEEK_SET) == 0 &&
              fwrite(&hdr, sizeof(hdr), 1, fp) == 1 &&
              fseek(fp, entry_off, SEEK_SET) == 0 &&
              fwrite(&states[card_idx], sizeof(anki_card_state_t), 1, fp) == 1;
    if (fflush(fp) != 0) ok = false;
    fclose(fp);
    return ok;
}

typedef struct {
    char magic[8];
    anki_deck_config_t cfg;
} anki_config_file_t;

void anki_config_default(anki_deck_config_t *cfg) {
    if (!cfg) return;
    cfg->daily_new_limit = 20;
    cfg->daily_rev_limit = 200;
    cfg->auto_play = 1;
    cfg->new_order = ANKI_ORDER_SEQ;
    cfg->review_first = 1;
    cfg->learn_preset = ANKI_LEARN_2_15;
    cfg->scheduler = ANKI_SCHED_FSRS;
    cfg->desired_retention = 90;
    cfg->muted = 0;
    cfg->cap_key_mode = ANKI_CAP_KEYS_NAV;
    cfg->rate_layout = ANKI_RATE_LAYOUT_1X4;
}

static void sanitize_config(anki_deck_config_t *cfg) {
    if (cfg->daily_new_limit == 0) cfg->daily_new_limit = 20;
    if (cfg->daily_rev_limit == 0) cfg->daily_rev_limit = 200;
    cfg->auto_play = cfg->auto_play ? 1 : 0;
    cfg->new_order = (cfg->new_order == ANKI_ORDER_RAND) ? ANKI_ORDER_RAND : ANKI_ORDER_SEQ;
    cfg->review_first = cfg->review_first ? 1 : 0;
    if (cfg->learn_preset > ANKI_LEARN_INSTANT) cfg->learn_preset = ANKI_LEARN_2_15;
    if (cfg->scheduler > ANKI_SCHED_FSRS) cfg->scheduler = ANKI_SCHED_FSRS;
    if (cfg->desired_retention != 85 && cfg->desired_retention != 90 && cfg->desired_retention != 95) {
        cfg->desired_retention = 90;
    }
    cfg->muted = cfg->muted ? 1 : 0;
    cfg->cap_key_mode = (cfg->cap_key_mode == ANKI_CAP_KEYS_RATE)
        ? ANKI_CAP_KEYS_RATE : ANKI_CAP_KEYS_NAV;
    cfg->rate_layout = (cfg->rate_layout == ANKI_RATE_LAYOUT_2X2)
        ? ANKI_RATE_LAYOUT_2X2 : ANKI_RATE_LAYOUT_1X4;
}

bool anki_config_load(const char *path, anki_deck_config_t *cfg) {
    if (!cfg) return false;
    anki_config_default(cfg);
    if (!path || !path[0]) return false;
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    char magic[8] = {0};
    if (fread(magic, 1, sizeof(magic), fp) != sizeof(magic) ||
        memcmp(magic, KCFG_MAGIC, 7) != 0) {
        fclose(fp);
        return false;
    }
    anki_deck_config_t loaded;
    anki_config_default(&loaded);
    size_t n = fread(&loaded, 1, sizeof(loaded), fp);
    fclose(fp);
    if (n < 12) return false;
    *cfg = loaded;
    sanitize_config(cfg);
    return true;
}

bool anki_config_save(const char *path, const anki_deck_config_t *cfg) {
    if (!path || !path[0] || !cfg) return false;
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;
    anki_config_file_t file = {0};
    memcpy(file.magic, KCFG_MAGIC, 7);
    file.cfg = *cfg;
    sanitize_config(&file.cfg);
    bool ok = fwrite(&file, sizeof(file), 1, fp) == 1;
    if (fflush(fp) != 0) ok = false;
    fclose(fp);
    return ok;
}

static uint32_t pick_due_review(const anki_card_state_t *states, uint32_t count,
                                uint32_t today_day, uint32_t start) {
    for (uint32_t off = 0; off < count; ++off) {
        uint32_t idx = (start + off) % count;
        if (states[idx].state == ANKI_REVIEW && states[idx].due_day <= today_day) {
            return idx;
        }
    }
    return UINT32_MAX;
}

static uint32_t pick_new_card(const anki_card_state_t *states, uint32_t count,
                              uint8_t new_order, uint32_t rand_seed) {
    uint32_t start = (new_order == ANKI_ORDER_RAND) ? (rand_seed % count) : 0;
    for (uint32_t off = 0; off < count; ++off) {
        uint32_t idx = (start + off) % count;
        if (states[idx].state == ANKI_NEW) return idx;
    }
    return UINT32_MAX;
}

static uint32_t pick_review_or_new(const anki_card_state_t *states, uint32_t count,
                                   uint32_t today_day, uint32_t today_new, uint32_t today_rev,
                                   const anki_deck_config_t *cfg, uint32_t start,
                                   uint32_t rand_seed) {
    if (cfg->review_first) {
        if (today_rev < cfg->daily_rev_limit) {
            uint32_t idx = pick_due_review(states, count, today_day, start);
            if (idx != UINT32_MAX) return idx;
        }
        if (today_new < cfg->daily_new_limit) {
            uint32_t idx = pick_new_card(states, count, cfg->new_order, rand_seed);
            if (idx != UINT32_MAX) return idx;
        }
    } else {
        if (today_new < cfg->daily_new_limit) {
            uint32_t idx = pick_new_card(states, count, cfg->new_order, rand_seed);
            if (idx != UINT32_MAX) return idx;
        }
        if (today_rev < cfg->daily_rev_limit) {
            uint32_t idx = pick_due_review(states, count, today_day, start);
            if (idx != UINT32_MAX) return idx;
        }
    }
    return UINT32_MAX;
}

static size_t get_learn_steps(uint8_t preset, const uint16_t **steps_out) {
    static const uint16_t k_steps_2_15[] = {2, 15};
    static const uint16_t k_steps_2_8_20[] = {2, 8, 20};
    static const uint16_t k_steps_5_30[] = {5, 30};
    switch (preset) {
        case ANKI_LEARN_2_8_20:
            *steps_out = k_steps_2_8_20;
            return sizeof(k_steps_2_8_20) / sizeof(k_steps_2_8_20[0]);
        case ANKI_LEARN_5_30:
            *steps_out = k_steps_5_30;
            return sizeof(k_steps_5_30) / sizeof(k_steps_5_30[0]);
        case ANKI_LEARN_INSTANT:
            *steps_out = NULL;
            return 0;
        case ANKI_LEARN_2_15:
        default:
            *steps_out = k_steps_2_15;
            return sizeof(k_steps_2_15) / sizeof(k_steps_2_15[0]);
    }
}

static float fsrs_next_d_after_rating(float d, int g) {
    float next_d = d - k_fsrs_w[6] * (float)(g - 3);
    return fsrs_clampf(k_fsrs_w[7] * k_fsrs_w[4] + (1.0f - k_fsrs_w[7]) * next_d, 1.0f, 10.0f);
}

static void fsrs_rate_review_or_graduate(anki_card_state_t *st, anki_rating_t rating,
                                         uint32_t today_day, uint8_t ret_pct, bool is_initial) {
    int g = (int)rating + 1;
    if (g < 1) g = 1;
    if (g > 4) g = 4;

    if (is_initial) {
        float s = k_fsrs_w[g - 1];
        float d = (st->ease_x100 & ANKI_FSRS_FLAG)
            ? fsrs_decode_d(st->ease_x100)
            : fsrs_clampf(k_fsrs_w[4] - (float)(g - 3) * k_fsrs_w[5], 1.0f, 10.0f);
        if (st->lapses > 0 && rating != ANKI_RATE_EASY) {
            if (s > 2.0f) s = (rating == ANKI_RATE_GOOD) ? 1.0f : 2.0f;
        }
        uint32_t iv = fsrs_interval_from_s(s, ret_pct);
        st->state = ANKI_REVIEW;
        st->reps = 1;
        st->ease_x100 = fsrs_encode_d(d);
        st->interval_days = (uint16_t)iv;
        st->due_day = today_day + iv;
        return;
    }

    float d = fsrs_decode_d(st->ease_x100);
    float s = fsrs_s_from_interval(st->interval_days > 0 ? st->interval_days : 1, ret_pct);
    uint32_t last_day = (st->due_day >= st->interval_days) ? (st->due_day - st->interval_days) : today_day;
    uint32_t elapsed = (today_day > last_day) ? (today_day - last_day) : 0;
    float r = powf(1.0f + k_fsrs_factor * (float)elapsed / s, k_fsrs_decay);
    float new_d = fsrs_next_d_after_rating(d, g);

    if (rating == ANKI_RATE_AGAIN) {
        float s_f = k_fsrs_w[11] * powf(new_d, -k_fsrs_w[12]) *
                    (powf(s + 1.0f, k_fsrs_w[13]) - 1.0f) * expf(k_fsrs_w[14] * (1.0f - r));
        float new_s = fsrs_clampf(fminf(s_f, s), 0.1f, 36500.0f);
        uint32_t iv = fsrs_interval_from_s(new_s, ret_pct);
        if (st->lapses < 255) st->lapses++;
        st->ease_x100 = fsrs_encode_d(new_d);
        st->interval_days = (uint16_t)iv;
        st->due_day = today_day + iv;
        return;
    }

    float hard_pen = (g == 2) ? k_fsrs_w[15] : 1.0f;
    float easy_bon = (g == 4) ? k_fsrs_w[16] : 1.0f;
    float new_s = s * (1.0f + expf(k_fsrs_w[8]) * (11.0f - new_d) * powf(s, -k_fsrs_w[9]) *
                               (expf(k_fsrs_w[10] * (1.0f - r)) - 1.0f) * hard_pen * easy_bon);
    if (new_s < s) new_s = s;
    uint32_t iv = fsrs_interval_from_s(new_s, ret_pct);
    if ((rating == ANKI_RATE_GOOD || rating == ANKI_RATE_EASY) &&
        elapsed >= st->interval_days && iv <= st->interval_days && st->interval_days < 36500) {
        iv = (uint32_t)st->interval_days + 1U;
    }
    st->ease_x100 = fsrs_encode_d(new_d);
    st->interval_days = (uint16_t)iv;
    st->due_day = today_day + iv;
    if (st->reps < 65535) st->reps++;
}

uint32_t anki_srs_rate_timed(anki_card_state_t *st, anki_rating_t rating,
                             uint32_t today_day, uint32_t now_sec,
                             const anki_deck_config_t *cfg) {
    if (!st) return 0;
    anki_deck_config_t def_cfg;
    if (!cfg) {
        anki_config_default(&def_cfg);
        cfg = &def_cfg;
    }
    const bool use_fsrs = (cfg->scheduler == ANKI_SCHED_FSRS);
    const uint8_t ret_pct = cfg->desired_retention;
    const uint16_t *steps = NULL;
    size_t step_count = get_learn_steps(cfg->learn_preset, &steps);
    if (step_count == 0 || !steps) {
        if (use_fsrs) {
            fsrs_rate_review_or_graduate(st, rating, today_day, ret_pct, st->state != ANKI_REVIEW);
        } else {
            anki_srs_rate(st, rating, today_day);
        }
        return 0;
    }
    if (!use_fsrs) {
        st->ease_x100 = fsrs_to_sm2_ease(st->ease_x100);
    }

    if (rating == ANKI_RATE_AGAIN) {
        if (st->state == ANKI_REVIEW) {
            if (st->lapses < 255) st->lapses++;
            if (use_fsrs) {
                float d = fsrs_decode_d(st->ease_x100);
                st->ease_x100 = fsrs_encode_d(fsrs_next_d_after_rating(d, 1));
            } else {
                st->ease_x100 = (st->ease_x100 > 150) ? (uint16_t)(st->ease_x100 - 20) : 130;
            }
            uint16_t relearn_step = (uint16_t)(step_count - 1);
            uint32_t delay_min = steps[relearn_step];
            st->state = ANKI_LEARNING;
            st->reps = 0;
            st->interval_days = relearn_step;
            st->due_day = now_sec + delay_min * 60U;
            return delay_min;
        }
        if (use_fsrs) {
            if (!(st->ease_x100 & ANKI_FSRS_FLAG)) {
                st->ease_x100 = fsrs_encode_d(k_fsrs_w[4] - (1.0f - 3.0f) * k_fsrs_w[5]);
            }
        } else if (st->state == ANKI_LEARNING) {
            st->ease_x100 = (st->ease_x100 > 150) ? (uint16_t)(st->ease_x100 - 20) : 130;
        }
        uint32_t delay_min = steps[0];
        st->state = ANKI_LEARNING;
        st->reps = 0;
        st->interval_days = 0;
        st->due_day = now_sec + delay_min * 60U;
        return delay_min;
    }

    if (st->state == ANKI_NEW || st->state == ANKI_LEARNING) {
        uint16_t cur_step = (st->state == ANKI_NEW) ? 0 : st->interval_days;
        if (cur_step >= step_count) cur_step = (uint16_t)(step_count - 1);

        if (use_fsrs && st->state == ANKI_NEW && !(st->ease_x100 & ANKI_FSRS_FLAG)) {
            int g = (int)rating + 1;
            st->ease_x100 = fsrs_encode_d(k_fsrs_w[4] - (float)(g - 3) * k_fsrs_w[5]);
        }

        if (rating == ANKI_RATE_HARD) {
            uint32_t delay_min = (cur_step == 0 && step_count >= 2)
                ? (uint32_t)((steps[0] + steps[1] + 1) / 2)
                : (uint32_t)steps[cur_step];
            st->state = ANKI_LEARNING;
            st->interval_days = cur_step;
            st->due_day = now_sec + delay_min * 60U;
            return delay_min;
        }
        if (rating == ANKI_RATE_GOOD) {
            uint16_t next_step = (uint16_t)(cur_step + 1);
            if (next_step < step_count) {
                uint32_t delay_min = steps[next_step];
                st->state = ANKI_LEARNING;
                st->interval_days = next_step;
                st->due_day = now_sec + delay_min * 60U;
                return delay_min;
            }
            if (use_fsrs) {
                fsrs_rate_review_or_graduate(st, rating, today_day, ret_pct, true);
                return 0;
            }
            st->state = ANKI_REVIEW;
            st->reps = 1;
            st->interval_days = 1;
            st->due_day = today_day + 1;
            return 0;
        }
        /* ANKI_RATE_EASY */
        if (use_fsrs) {
            fsrs_rate_review_or_graduate(st, rating, today_day, ret_pct, true);
            return 0;
        }
        st->state = ANKI_REVIEW;
        st->reps = 1;
        st->interval_days = 4;
        st->due_day = today_day + 4;
        return 0;
    }

    if (use_fsrs) {
        fsrs_rate_review_or_graduate(st, rating, today_day, ret_pct, false);
    } else {
        anki_srs_rate(st, rating, today_day);
    }
    return 0;
}

uint32_t anki_srs_pick_next_ex(const anki_card_state_t *states, uint32_t count,
                               uint32_t today_day, uint32_t today_new, uint32_t today_rev,
                               const anki_deck_config_t *cfg, uint32_t last_idx,
                               uint32_t rand_seed) {
    if (!states || count == 0) return UINT32_MAX;
    anki_deck_config_t def_cfg;
    if (!cfg) {
        anki_config_default(&def_cfg);
        cfg = &def_cfg;
    }

    uint32_t fallback_learning = UINT32_MAX;
    uint32_t start = (last_idx < count) ? ((last_idx + 1) % count) : 0;

    /* 1. Learning cards always take precedence. */
    for (uint32_t off = 0; off < count; ++off) {
        uint32_t idx = (start + off) % count;
        if (states[idx].state == ANKI_LEARNING) {
            if (idx != last_idx) return idx;
            fallback_learning = idx;
        }
    }
    if (fallback_learning != UINT32_MAX) return fallback_learning;

    return pick_review_or_new(states, count, today_day, today_new, today_rev, cfg, start, rand_seed);
}

static uint32_t pick_earliest_learning(const anki_card_state_t *states, uint32_t count,
                                       uint32_t max_due_sec, uint32_t last_idx) {
    uint32_t best_idx = UINT32_MAX;
    uint32_t best_due = UINT32_MAX;
    uint32_t start = (last_idx < count) ? ((last_idx + 1) % count) : 0;
    for (uint32_t off = 0; off < count; ++off) {
        uint32_t idx = (start + off) % count;
        if (states[idx].state != ANKI_LEARNING) continue;
        uint32_t due = states[idx].due_day;
        if (due > max_due_sec) continue;
        if (best_idx == UINT32_MAX || due < best_due ||
            (due == best_due && best_idx == last_idx && idx != last_idx)) {
            best_idx = idx;
            best_due = due;
        }
    }
    return best_idx;
}

uint32_t anki_srs_pick_next_timed(const anki_card_state_t *states, uint32_t count,
                                  uint32_t today_day, uint32_t now_sec,
                                  uint32_t today_new, uint32_t today_rev,
                                  const anki_deck_config_t *cfg, uint32_t last_idx,
                                  uint32_t rand_seed) {
    if (!states || count == 0) return UINT32_MAX;
    anki_deck_config_t def_cfg;
    if (!cfg) {
        anki_config_default(&def_cfg);
        cfg = &def_cfg;
    }
    uint32_t start = (last_idx < count) ? ((last_idx + 1) % count) : 0;

    /* 1. Due learning cards (due_day <= now_sec, including legacy day-numbered ones). */
    uint32_t idx = pick_earliest_learning(states, count, now_sec, last_idx);
    if (idx != UINT32_MAX) return idx;

    /* 2 & 3. Due review vs new cards ordered by cfg->review_first. */
    idx = pick_review_or_new(states, count, today_day, today_new, today_rev, cfg, start, rand_seed);
    if (idx != UINT32_MAX) return idx;

    /* 4. Learn Ahead: pull learning cards due within the next 30 minutes (covers 5m/30m steps). */
    return pick_earliest_learning(states, count, now_sec + 1800U, last_idx);
}

void anki_srs_counts_ex(const anki_card_state_t *states, uint32_t count,
                        uint32_t today_day, uint32_t today_new, uint32_t today_rev,
                        const anki_deck_config_t *cfg, anki_counts_t *out) {
    if (!out) return;
    anki_deck_config_t def_cfg;
    if (!cfg) {
        anki_config_default(&def_cfg);
        cfg = &def_cfg;
    }
    anki_srs_counts(states, count, today_day, today_new, cfg->daily_new_limit, out);
    uint32_t rev_budget = (today_rev < cfg->daily_rev_limit) ? (cfg->daily_rev_limit - today_rev) : 0;
    if (out->review_left > rev_budget) out->review_left = rev_budget;
}

void anki_srs_stats(const anki_card_state_t *states, uint32_t count,
                    uint32_t today_day, anki_stats_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->total_cards = count;
    out->avg_ease_x100 = 250;
    if (!states || count == 0) return;

    uint64_t ease_sum = 0;
    uint32_t ease_cnt = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const anki_card_state_t *s = &states[i];
        out->total_lapses += s->lapses;
        if (s->state == ANKI_NEW) {
            out->new_cards++;
            continue;
        }
        ease_sum += fsrs_to_sm2_ease(s->ease_x100);
        ease_cnt++;
        if (s->state == ANKI_LEARNING) {
            out->learning_cards++;
            out->due_today++;
        } else {
            if (s->interval_days >= 21) out->mature_cards++;
            else out->young_cards++;
            if (s->due_day <= today_day) {
                out->due_today++;
            } else {
                if (s->due_day == today_day + 1) out->due_tomorrow++;
                if (s->due_day <= today_day + 7) out->due_7days++;
            }
        }
    }
    if (ease_cnt > 0) {
        out->avg_ease_x100 = (uint32_t)(ease_sum / ease_cnt);
    }
}

bool anki_progress_peek_learned(const char *path, uint32_t count,
                                uint32_t *learned_out, uint32_t *due_out,
                                uint32_t today_day) {
    if (learned_out) *learned_out = 0;
    if (due_out) *due_out = 0;
    if (!path || !path[0] || count == 0) return false;
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    anki_progress_header_t hdr = {0};
    if (fread(&hdr, sizeof(hdr), 1, fp) != 1 ||
        memcmp(hdr.magic, KPRG_MAGIC, 7) != 0 ||
        hdr.card_count != count) {
        fclose(fp);
        return false;
    }
    anki_card_state_t chunk[64];
    uint32_t remaining = count;
    uint32_t learned = 0;
    uint32_t due = 0;
    while (remaining > 0) {
        uint32_t n = remaining > 64 ? 64 : remaining;
        if (fread(chunk, sizeof(anki_card_state_t), n, fp) != n) {
            fclose(fp);
            return false;
        }
        for (uint32_t i = 0; i < n; ++i) {
            if (chunk[i].state != ANKI_NEW) learned++;
            if (chunk[i].state == ANKI_LEARNING ||
                (chunk[i].state == ANKI_REVIEW && chunk[i].due_day <= today_day)) {
                due++;
            }
        }
        remaining -= n;
    }
    fclose(fp);
    if (learned_out) *learned_out = learned;
    if (due_out) *due_out = due;
    return true;
}
