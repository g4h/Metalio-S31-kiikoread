/* SPDX-License-Identifier: Apache-2.0
 * Pure C .kanki deck reader, SM-2 scheduler, and .kprog persistence.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KANKI_MAGIC "KANKI01"
#define KPRG_MAGIC "KPRG01"
#define KCFG_MAGIC "KCFG01"
#define KANKI_WORD_MAX 128
#define KANKI_PHONETIC_MAX 160
#define KANKI_MEANING_MAX 4096
#define KANKI_EXAMPLE_MAX 1024

typedef enum {
    ANKI_NEW = 0,
    ANKI_LEARNING = 1,
    ANKI_REVIEW = 2,
} anki_card_phase_t;

typedef enum {
    ANKI_RATE_AGAIN = 0,
    ANKI_RATE_HARD = 1,
    ANKI_RATE_GOOD = 2,
    ANKI_RATE_EASY = 3,
} anki_rating_t;

typedef struct {
    char magic[8];
    uint32_t version;
    uint32_t card_count;
    uint32_t index_offset;
    uint32_t text_offset;
    uint32_t audio_offset;
    uint32_t flags;
    char deck_name[32];
} kanki_header_t;

typedef struct {
    uint32_t text_off;
    uint16_t word_len;
    uint16_t phonetic_len;
    uint16_t meaning_len;
    uint16_t example_len;
    uint32_t audio_off;
    uint32_t audio_len;
    uint32_t note_id;
} kanki_entry_t;

typedef struct {
    uint32_t due_day;
    uint16_t interval_days;
    uint16_t ease_x100;
    uint16_t reps;
    uint8_t state;
    uint8_t lapses;
} anki_card_state_t;

typedef struct {
    char magic[8];
    uint32_t card_count;
    uint32_t last_day;
    uint32_t today_new;
    uint32_t today_rev;
} anki_progress_header_t;

typedef struct {
    char word[KANKI_WORD_MAX + 1];
    char phonetic[KANKI_PHONETIC_MAX + 1];
    char meaning[KANKI_MEANING_MAX + 1];
    char example[KANKI_EXAMPLE_MAX + 1];
    uint32_t audio_off;
    uint32_t audio_len;
    uint32_t note_id;
} anki_card_content_t;

typedef struct {
    FILE *fp;
    kanki_header_t hdr;
} anki_deck_t;

typedef struct {
    uint32_t new_left;
    uint32_t learning_left;
    uint32_t review_left;
} anki_counts_t;

typedef enum {
    ANKI_ORDER_SEQ = 0,
    ANKI_ORDER_RAND = 1,
} anki_new_order_t;

typedef enum {
    ANKI_LEARN_2_15 = 0,     /* 2m, 15m (default) */
    ANKI_LEARN_2_8_20 = 1,   /* 2m, 8m, 20m */
    ANKI_LEARN_5_30 = 2,     /* 5m, 30m */
    ANKI_LEARN_INSTANT = 3,  /* immediate graduation on Good */
} anki_learn_preset_t;

typedef enum {
    ANKI_SCHED_SM2 = 0,
    ANKI_SCHED_FSRS = 1,
} anki_scheduler_t;

typedef enum {
    ANKI_CAP_KEYS_NAV = 0,   /* default: left=Home, mid/right=Prev/Next page */
    ANKI_CAP_KEYS_RATE = 1,  /* study: any key=Show Answer; revealed: left=Again, mid=Good, right=Easy */
} anki_cap_key_mode_t;

typedef enum {
    ANKI_RATE_LAYOUT_1X4 = 0,  /* default: 1x4 horizontal cards */
    ANKI_RATE_LAYOUT_2X2 = 1,  /* AnkiDroid 2x2 grid: Hard/Easy top, Again/Good bottom */
} anki_rate_layout_t;

/* When FSRS is active and (ease_x100 & 0x8000) is set, bits 0..10 store FSRS D * 100 (100..1000). */
typedef struct {
    uint32_t daily_new_limit;
    uint32_t daily_rev_limit;
    uint8_t auto_play;
    uint8_t new_order;
    uint8_t review_first;
    uint8_t learn_preset;
    uint8_t scheduler;          /* anki_scheduler_t */
    uint8_t desired_retention;  /* 85, 90, or 95 (percent) */
    uint8_t muted;              /* 0 = sound on, 1 = muted */
    uint8_t cap_key_mode;       /* anki_cap_key_mode_t */
    uint8_t rate_layout;        /* anki_rate_layout_t */
} anki_deck_config_t;

typedef struct {
    uint32_t total_cards;
    uint32_t new_cards;
    uint32_t learning_cards;
    uint32_t young_cards;
    uint32_t mature_cards;
    uint32_t due_today;
    uint32_t due_tomorrow;
    uint32_t due_7days;
    uint32_t total_lapses;
    uint32_t avg_ease_x100;
} anki_stats_t;

bool anki_deck_open(anki_deck_t *deck, const char *path);
void anki_deck_close(anki_deck_t *deck);
bool anki_deck_read_entry(anki_deck_t *deck, uint32_t index, kanki_entry_t *out);
bool anki_deck_read_card(anki_deck_t *deck, uint32_t index, anki_card_content_t *out);
bool anki_deck_read_audio(anki_deck_t *deck, uint32_t audio_off, uint32_t audio_len,
                          uint8_t *buf, size_t cap);

void anki_config_default(anki_deck_config_t *cfg);
bool anki_config_load(const char *path, anki_deck_config_t *cfg);
bool anki_config_save(const char *path, const anki_deck_config_t *cfg);

void anki_srs_init_states(anki_card_state_t *states, uint32_t count);
void anki_srs_rate(anki_card_state_t *st, anki_rating_t rating, uint32_t today_day);
uint32_t anki_srs_rate_timed(anki_card_state_t *st, anki_rating_t rating,
                             uint32_t today_day, uint32_t now_sec,
                             const anki_deck_config_t *cfg);
uint32_t anki_srs_pick_next(const anki_card_state_t *states, uint32_t count,
                            uint32_t today_day, uint32_t today_new,
                            uint32_t daily_new_limit, uint32_t last_idx);
uint32_t anki_srs_pick_next_ex(const anki_card_state_t *states, uint32_t count,
                               uint32_t today_day, uint32_t today_new, uint32_t today_rev,
                               const anki_deck_config_t *cfg, uint32_t last_idx,
                               uint32_t rand_seed);
uint32_t anki_srs_pick_next_timed(const anki_card_state_t *states, uint32_t count,
                                  uint32_t today_day, uint32_t now_sec,
                                  uint32_t today_new, uint32_t today_rev,
                                  const anki_deck_config_t *cfg, uint32_t last_idx,
                                  uint32_t rand_seed);
void anki_srs_counts(const anki_card_state_t *states, uint32_t count,
                     uint32_t today_day, uint32_t today_new,
                     uint32_t daily_new_limit, anki_counts_t *out);
void anki_srs_counts_ex(const anki_card_state_t *states, uint32_t count,
                        uint32_t today_day, uint32_t today_new, uint32_t today_rev,
                        const anki_deck_config_t *cfg, anki_counts_t *out);
void anki_srs_stats(const anki_card_state_t *states, uint32_t count,
                    uint32_t today_day, anki_stats_t *out);

bool anki_progress_load(const char *path, anki_card_state_t *states, uint32_t count,
                        uint32_t today_day, uint32_t *today_new, uint32_t *today_rev);
bool anki_progress_save(const char *path, const anki_card_state_t *states, uint32_t count,
                        uint32_t today_day, uint32_t today_new, uint32_t today_rev);
bool anki_progress_update_one(const char *path, uint32_t card_idx,
                              const anki_card_state_t *states, uint32_t count,
                              uint32_t today_day, uint32_t today_new, uint32_t today_rev);
bool anki_progress_peek_learned(const char *path, uint32_t count,
                                uint32_t *learned_out, uint32_t *due_out,
                                uint32_t today_day);

#ifdef __cplusplus
}
#endif
