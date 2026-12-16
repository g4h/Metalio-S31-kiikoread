/* SPDX-License-Identifier: Apache-2.0
 * Offline Anki flashcard study page (.kanki decks with embedded 16 kHz IMA-ADPCM audio).
 */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

#include "anki_srs.h"
#include "app.h"
#include "app_content_open.h"
#include "app_registry.h"
#include "display.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "read_pico_sd.h"
#include "ui_gesture.h"
#include "ui_kit.h"
#include "ui_menu.h"
#include "ui_nav.h"

#if KIIKO_BOARD_METALIO47
#include "metalio_audio_s31.h"
#include "metalio_hw.h"
#endif

#define ANKI_DECK_MAX 24
#define ANKI_PATH_MAX 288
#define ANKI_AUDIO_BUF_MAX (256 * 1024)
#define ANKI_DIRTY_QUEUE_MAX 32
#define ANKI_UNDO_MAX 16
#define ANKI_LAST_DECK_FILE_A "/sdcard/anki/.last_deck"
#define ANKI_LAST_DECK_FILE_B "/sdcard/.anki_last"

typedef enum {
    ANKI_VIEW_DECKS = 0,
    ANKI_VIEW_STUDY = 1,
    ANKI_VIEW_SETTINGS = 2,
    ANKI_VIEW_STATS = 3,
} anki_view_t;

typedef struct {
    char name[64];
    char path[ANKI_PATH_MAX];
    uint32_t card_count;
    uint32_t learned_count;
    uint32_t due_count;
} anki_deck_item_t;

typedef struct {
    uint32_t card_idx;
    anki_card_state_t prev_state;
    uint32_t prev_today_new;
    uint32_t prev_today_rev;
    uint32_t prev_session_total;
    uint32_t prev_session_pass;
} anki_undo_entry_t;

static anki_deck_item_t *s_decks;
static int s_deck_count;
static int s_deck_page;
static int s_last_deck_idx = -1;
static char s_last_deck_path[ANKI_PATH_MAX];
static char s_message[96];
static char s_requested_path[ANKI_PATH_MAX];

static anki_view_t s_view = ANKI_VIEW_DECKS;
static bool s_deck_open;
static char s_active_path[ANKI_PATH_MAX];
static char s_progress_path[ANKI_PATH_MAX + 8];
static char s_config_path[ANKI_PATH_MAX + 8];
static anki_deck_t s_deck;
static anki_deck_config_t s_cfg;
static anki_card_state_t *s_states;
static uint8_t *s_audio_buf;
static uint32_t s_cur_audio_idx = UINT32_MAX;
static uint32_t s_cur_audio_len;
static bool s_pending_autoplay;
static anki_card_content_t s_card;
static uint32_t s_cur_idx = UINT32_MAX;
static uint32_t s_today_day;
static uint32_t s_today_new;
static uint32_t s_today_rev;
static uint32_t s_session_total;
static uint32_t s_session_pass;
static uint32_t s_next_rand_seed = 1;
static bool s_revealed;
static int s_answer_page;
static int s_answer_pages = 1;
static uint32_t s_extra_new_today;
static uint32_t s_extra_rev_today;
static bool s_card_read_error;

static uint32_t s_prefetch_idx = UINT32_MAX;
static anki_card_content_t s_prefetch_card;
static uint8_t *s_prefetch_audio_buf;
static uint32_t s_prefetch_audio_len;
static bool s_prefetch_audio_ready;
static bool s_prefetch_tried;

static uint32_t s_dirty_queue[ANKI_DIRTY_QUEUE_MAX];
static uint8_t s_dirty_head;
static uint8_t s_dirty_tail;
static uint8_t s_dirty_count;
static bool s_dirty_overflow;

static anki_undo_entry_t s_undo_stack[ANKI_UNDO_MAX];
static uint8_t s_undo_head;
static uint8_t s_undo_count;

static uint32_t current_day(void) {
    time_t now = time(NULL);
    if (now < 1700000000) return 0;
    return (uint32_t)((now + 8 * 3600) / 86400);
}

static anki_deck_config_t effective_cfg(void) {
    anki_deck_config_t eff = s_cfg;
    if (eff.daily_new_limit < 9999U) {
        uint32_t lim = eff.daily_new_limit + s_extra_new_today;
        eff.daily_new_limit = lim > 9999U ? 9999U : lim;
    }
    if (eff.daily_rev_limit < 9999U) {
        uint32_t lim = eff.daily_rev_limit + s_extra_rev_today;
        eff.daily_rev_limit = lim > 9999U ? 9999U : lim;
    }
    return eff;
}

static uint32_t count_remaining_new(void) {
    if (!s_states) return 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < s_deck.hdr.card_count; ++i) {
        if (s_states[i].state == ANKI_NEW) n++;
    }
    return n;
}

static EpdRect done_action_btn_rect(void) {
    return (EpdRect){104, 676, 476, 84};
}

static uint32_t current_sec(void) {
    time_t now = time(NULL);
    if (now >= 1700000000) return (uint32_t)now;
    return 1000000000U + (uint32_t)(esp_timer_get_time() / 1000000LL);
}

static bool alloc_deck_list(void) {
    if (!s_decks) {
        s_decks = heap_caps_calloc(ANKI_DECK_MAX, sizeof(anki_deck_item_t),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    return s_decks != NULL;
}

static void make_sidecar_path(const char *deck_path, const char *ext, char *out, size_t cap) {
    snprintf(out, cap, "%s%s", deck_path, ext);
}

static void invalidate_prefetch(void) {
    s_prefetch_idx = UINT32_MAX;
    s_prefetch_audio_len = 0;
    s_prefetch_audio_ready = false;
    s_prefetch_tried = false;
}

static void reset_dirty_queue(void) {
    s_dirty_head = 0;
    s_dirty_tail = 0;
    s_dirty_count = 0;
    s_dirty_overflow = false;
}

static void clear_undo(void) {
    s_undo_head = 0;
    s_undo_count = 0;
}

static void push_undo(const anki_undo_entry_t *entry) {
    uint8_t slot = (uint8_t)((s_undo_head + s_undo_count) % ANKI_UNDO_MAX);
    if (s_undo_count == ANKI_UNDO_MAX) {
        s_undo_stack[s_undo_head] = *entry;
        s_undo_head = (uint8_t)((s_undo_head + 1) % ANKI_UNDO_MAX);
    } else {
        s_undo_stack[slot] = *entry;
        s_undo_count++;
    }
}

static bool pop_undo(anki_undo_entry_t *out) {
    if (s_undo_count == 0) return false;
    uint8_t top = (uint8_t)((s_undo_head + s_undo_count - 1) % ANKI_UNDO_MAX);
    *out = s_undo_stack[top];
    s_undo_count--;
    return true;
}

static void enqueue_dirty(uint32_t card_idx) {
    if (s_dirty_overflow || card_idx == UINT32_MAX) return;
    for (uint8_t i = 0; i < s_dirty_count; ++i) {
        uint8_t slot = (uint8_t)((s_dirty_head + i) % ANKI_DIRTY_QUEUE_MAX);
        if (s_dirty_queue[slot] == card_idx) return;
    }
    if (s_dirty_count >= ANKI_DIRTY_QUEUE_MAX) {
        s_dirty_overflow = true;
        return;
    }
    s_dirty_queue[s_dirty_tail] = card_idx;
    s_dirty_tail = (uint8_t)((s_dirty_tail + 1) % ANKI_DIRTY_QUEUE_MAX);
    s_dirty_count++;
}

static void deck_suspend_fp(void) {
    if (s_deck.fp) {
        fclose(s_deck.fp);
        s_deck.fp = NULL;
    }
}

static bool deck_reopen_fp(void) {
    deck_suspend_fp();
    if (!s_deck_open || !s_active_path[0]) return false;
    s_deck.fp = fopen(s_active_path, "rb");
    return s_deck.fp != NULL;
}

static bool deck_read_card_safe(uint32_t index, anki_card_content_t *out) {
    if (!s_deck.fp && !deck_reopen_fp()) return false;
    if (anki_deck_read_card(&s_deck, index, out)) return true;
    if (!deck_reopen_fp()) return false;
    return anki_deck_read_card(&s_deck, index, out);
}

static bool deck_read_audio_safe(uint32_t audio_off, uint32_t audio_len,
                                 uint8_t *buf, size_t cap) {
    if (!s_deck.fp && !deck_reopen_fp()) return false;
    if (anki_deck_read_audio(&s_deck, audio_off, audio_len, buf, cap)) return true;
    if (!deck_reopen_fp()) return false;
    return anki_deck_read_audio(&s_deck, audio_off, audio_len, buf, cap);
}

static void flush_progress(void) {
    if (!s_deck_open || !s_states || !s_progress_path[0]) return;
    if (s_dirty_count == 0 && !s_dirty_overflow) return;
    if (s_dirty_overflow || s_dirty_count > 8) {
        if (anki_progress_save(s_progress_path, s_states, s_deck.hdr.card_count,
                               s_today_day, s_today_new, s_today_rev)) {
            reset_dirty_queue();
        }
        return;
    }
    while (s_dirty_count > 0) {
        uint32_t idx = s_dirty_queue[s_dirty_head];
        if (!anki_progress_update_one(s_progress_path, idx, s_states, s_deck.hdr.card_count,
                                      s_today_day, s_today_new, s_today_rev)) {
            break;
        }
        s_dirty_head = (uint8_t)((s_dirty_head + 1) % ANKI_DIRTY_QUEUE_MAX);
        s_dirty_count--;
    }
}

static void save_last_deck_path(const char *path) {
    if (!path || !path[0]) return;
    snprintf(s_last_deck_path, sizeof(s_last_deck_path), "%s", path);
    FILE *fp = fopen(ANKI_LAST_DECK_FILE_A, "wb");
    if (!fp) fp = fopen(ANKI_LAST_DECK_FILE_B, "wb");
    if (fp) {
        fwrite(path, 1, strlen(path), fp);
        fclose(fp);
    }
}

static void load_last_deck_path(void) {
    s_last_deck_path[0] = 0;
    FILE *fp = fopen(ANKI_LAST_DECK_FILE_A, "rb");
    if (!fp) fp = fopen(ANKI_LAST_DECK_FILE_B, "rb");
    if (!fp) return;
    size_t n = fread(s_last_deck_path, 1, sizeof(s_last_deck_path) - 1, fp);
    fclose(fp);
    s_last_deck_path[n] = 0;
    while (n > 0 && (s_last_deck_path[n - 1] == '\n' || s_last_deck_path[n - 1] == '\r')) {
        s_last_deck_path[--n] = 0;
    }
}

static void close_study(void) {
#if KIIKO_BOARD_METALIO47
    metalio_audio_release();
#endif
    flush_progress();
    reset_dirty_queue();
    clear_undo();
    anki_deck_close(&s_deck);
    heap_caps_free(s_states);
    s_states = NULL;
    heap_caps_free(s_audio_buf);
    s_audio_buf = NULL;
    heap_caps_free(s_prefetch_audio_buf);
    s_prefetch_audio_buf = NULL;
    s_cur_audio_idx = UINT32_MAX;
    s_cur_audio_len = 0;
    s_pending_autoplay = false;
    invalidate_prefetch();
    s_deck_open = false;
    s_view = ANKI_VIEW_DECKS;
    s_revealed = false;
    s_answer_page = 0;
    s_answer_pages = 1;
    s_extra_new_today = 0;
    s_extra_rev_today = 0;
    s_card_read_error = false;
    s_cur_idx = UINT32_MAX;
    memset(&s_card, 0, sizeof(s_card));
}

static void play_current_audio(void) {
#if KIIKO_BOARD_METALIO47
    if (!s_deck_open || s_cur_idx == UINT32_MAX || s_card.audio_len == 0 ||
        s_cfg.muted || metalio_audio_get_volume() <= 0) {
        return;
    }
    if (s_card.audio_len > ANKI_AUDIO_BUF_MAX) return;
    if (s_cur_audio_idx == s_cur_idx && s_cur_audio_len == s_card.audio_len && s_audio_buf) {
        (void)metalio_audio_play_adpcm(s_audio_buf, s_card.audio_len);
        return;
    }
    if (!s_audio_buf) {
        s_audio_buf = heap_caps_malloc(ANKI_AUDIO_BUF_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_audio_buf) return;
    }
    if (deck_read_audio_safe(s_card.audio_off, s_card.audio_len,
                             s_audio_buf, ANKI_AUDIO_BUF_MAX)) {
        s_cur_audio_idx = s_cur_idx;
        s_cur_audio_len = s_card.audio_len;
        (void)metalio_audio_play_adpcm(s_audio_buf, s_card.audio_len);
    }
#endif
}

static uint32_t advance_seed(uint32_t s) {
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s ? s : 1U;
}

static void load_next_card(bool auto_play) {
    s_revealed = false;
    s_answer_page = 0;
    s_answer_pages = 1;
    s_cur_audio_idx = UINT32_MAX;
    s_cur_audio_len = 0;
    s_card_read_error = false;
    s_pending_autoplay = auto_play;
    uint32_t day_now = current_day();
    if (day_now != 0 && s_today_day != 0 && day_now != s_today_day) {
        s_today_new = 0;
        s_today_rev = 0;
        s_extra_new_today = 0;
        s_extra_rev_today = 0;
    }
    s_today_day = day_now;
    anki_deck_config_t eff = effective_cfg();
    s_cur_idx = anki_srs_pick_next_timed(s_states, s_deck.hdr.card_count, s_today_day,
                                         current_sec(), s_today_new, s_today_rev,
                                         &eff, s_cur_idx, s_next_rand_seed);
    s_next_rand_seed = advance_seed(s_next_rand_seed);
    if (s_cur_idx == UINT32_MAX) {
        invalidate_prefetch();
        s_pending_autoplay = false;
        memset(&s_card, 0, sizeof(s_card));
        flush_progress();
        return;
    }
    if (s_prefetch_idx == s_cur_idx) {
        s_card = s_prefetch_card;
        if (s_prefetch_audio_ready && s_prefetch_audio_buf && s_prefetch_audio_len == s_card.audio_len) {
            uint8_t *tmp = s_audio_buf;
            s_audio_buf = s_prefetch_audio_buf;
            s_prefetch_audio_buf = tmp;
            s_cur_audio_idx = s_cur_idx;
            s_cur_audio_len = s_card.audio_len;
        }
        invalidate_prefetch();
        return;
    }
    invalidate_prefetch();
    if (!deck_read_card_safe(s_cur_idx, &s_card)) {
        s_cur_idx = UINT32_MAX;
        s_card_read_error = true;
        s_pending_autoplay = false;
        snprintf(s_message, sizeof(s_message), "读取词卡失败");
        return;
    }
}

static bool has_kanki_ext(const char *name) {
    if (!name || !name[0] || name[0] == '.') return false;
    const char *ext = strrchr(name, '.');
    return ext && strcasecmp(ext, ".kanki") == 0;
}

static void scan_dir(const char *root, uint32_t today) {
    if (!alloc_deck_list()) return;
    DIR *dir = opendir(root);
    if (!dir) return;
    struct dirent *entry;
    while (s_deck_count < ANKI_DECK_MAX && (entry = readdir(dir))) {
        if (!has_kanki_ext(entry->d_name)) continue;
        anki_deck_item_t *item = &s_decks[s_deck_count];
        if (snprintf(item->path, sizeof(item->path), "%s/%s", root, entry->d_name) >= (int)sizeof(item->path)) {
            continue;
        }
        bool dup = false;
        for (int i = 0; i < s_deck_count; ++i) {
            if (strcasecmp(s_decks[i].path, item->path) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        anki_deck_t tmp;
        if (!anki_deck_open(&tmp, item->path)) continue;
        item->card_count = tmp.hdr.card_count;
        const char *src_name = tmp.hdr.deck_name[0] ? tmp.hdr.deck_name : entry->d_name;
        snprintf(item->name, sizeof(item->name), "%.*s", (int)(sizeof(item->name) - 1), src_name);
        anki_deck_close(&tmp);

        char prog_path[ANKI_PATH_MAX + 8];
        make_sidecar_path(item->path, ".kprog", prog_path, sizeof(prog_path));
        item->learned_count = 0;
        item->due_count = item->card_count;
        (void)anki_progress_peek_learned(prog_path, item->card_count,
                                         &item->learned_count, &item->due_count, today);
        s_deck_count++;
    }
    closedir(dir);
}

static int deck_rows_per_page(void) {
    return (s_last_deck_idx >= 0) ? 6 : 7;
}

static void scan_decks(void) {
    s_deck_count = 0;
    s_last_deck_idx = -1;
    s_message[0] = 0;
    read_pico_sd_info_t sd = {0};
    read_pico_sd_get_info(&sd);
    if (!sd.mounted) {
        snprintf(s_message, sizeof(s_message), "请先插入存有 .kanki 词库的 TF 卡");
        return;
    }
    load_last_deck_path();
    uint32_t today = current_day();
    scan_dir("/sdcard/anki", today);
    scan_dir("/sdcard/Anki", today);
    scan_dir("/sdcard", today);
    for (int i = 0; i < s_deck_count; ++i) {
        if (s_last_deck_path[0] && strcasecmp(s_decks[i].path, s_last_deck_path) == 0) {
            s_last_deck_idx = i;
            break;
        }
    }
    if (s_deck_count == 0) {
        snprintf(s_message, sizeof(s_message), "未找到 .kanki 词库，请放到 TF 卡 /anki 目录");
    }
    int rpp = deck_rows_per_page();
    if (s_deck_page * rpp >= s_deck_count) s_deck_page = 0;
}

static bool open_deck(const char *path) {
    close_study();
    if (!anki_deck_open(&s_deck, path)) {
        snprintf(s_message, sizeof(s_message), "无法打开词库文件");
        return false;
    }
    size_t state_bytes = (size_t)s_deck.hdr.card_count * sizeof(anki_card_state_t);
    s_states = heap_caps_malloc(state_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_states) {
        anki_deck_close(&s_deck);
        snprintf(s_message, sizeof(s_message), "PSRAM 内存不足");
        return false;
    }
    snprintf(s_active_path, sizeof(s_active_path), "%s", path);
    make_sidecar_path(path, ".kprog", s_progress_path, sizeof(s_progress_path));
    make_sidecar_path(path, ".kcfg", s_config_path, sizeof(s_config_path));
    (void)anki_config_load(s_config_path, &s_cfg);

    s_today_day = current_day();
    (void)anki_progress_load(s_progress_path, s_states, s_deck.hdr.card_count,
                             s_today_day, &s_today_new, &s_today_rev);
    s_session_total = 0;
    s_session_pass = 0;
    s_extra_new_today = 0;
    s_extra_rev_today = 0;
    s_card_read_error = false;
    s_next_rand_seed = (uint32_t)(time(NULL) ^ s_today_rev ^ s_deck.hdr.card_count ^ 0x9E3779B9U);
    if (s_next_rand_seed == 0) s_next_rand_seed = 1;
    reset_dirty_queue();
    clear_undo();
    s_deck_open = true;
    s_view = ANKI_VIEW_STUDY;
    s_message[0] = 0;
    save_last_deck_path(path);
    load_next_card(s_cfg.auto_play != 0 && s_cfg.muted == 0);
    return true;
}

bool app_anki_request_open(const char *path) {
    if (!path || !path[0] || strlen(path) >= sizeof(s_requested_path)) return false;
    snprintf(s_requested_path, sizeof(s_requested_path), "%s", path);
    return true;
}

static int utf8_char_bytes(const char *s) {
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) return 2;
    if ((c & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) return 3;
    if ((c & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) return 4;
    return 1;
}

static void layout_wrapped_section(uint8_t *fb, int x, int max_w, int y_start, int max_y,
                                   int px, int line_h, const char *text, const char *end,
                                   int *y_io, int *page_io, bool *has_content_io,
                                   int target_page) {
    if (!text || !text[0] || (end && text >= end)) return;
    const char *p = text;
    char line[256];
    while (*p && (!end || p < end)) {
        if (*p == '\n') {
            p++;
            if (*has_content_io) *y_io += line_h / 2;
            continue;
        }
        size_t len = 0;
        size_t last_space = 0;
        const char *q = p;
        while (*q && (!end || q < end) && *q != '\n') {
            int cb = utf8_char_bytes(q);
            if (end && q + cb > end) cb = (int)(end - q);
            if (len + (size_t)cb >= sizeof(line)) break;
            memcpy(line + len, q, (size_t)cb);
            line[len + (size_t)cb] = 0;
            if (ui_text_fixed_width_px(px, line) > max_w) {
                if (len == 0) {
                    len += (size_t)cb;
                    q += cb;
                }
                break;
            }
            if (cb == 1 && q[0] == ' ') last_space = len;
            len += (size_t)cb;
            q += cb;
        }
        if (*q && (!end || q < end) && *q != '\n' && last_space > 0) {
            len = last_space;
            q = p + last_space + 1;
        }
        line[len] = 0;
        if (*y_io + px > max_y && *has_content_io) {
            (*page_io)++;
            *y_io = y_start;
            *has_content_io = false;
        }
        if (fb && *page_io == target_page && *y_io + px <= max_y) {
            ui_text_fixed(fb, x, *y_io, px, line, EPD_DRAW_ALIGN_LEFT, false);
        }
        *y_io += line_h;
        *has_content_io = true;
        p = q;
        while ((!end || p < end) && *p == ' ') p++;
        if ((!end || p < end) && *p == '\n') p++;
    }
}

static void render_answer_body(uint8_t *fb, int y_start, int max_y,
                               int target_page, int *total_pages_out) {
    int y = y_start;
    int page = 0;
    bool has_content = false;
    if (s_card.meaning[0]) {
        const char *ext = strstr(s_card.meaning, "\n\n");
        if (ext && ext > s_card.meaning) {
            layout_wrapped_section(fb, 40, 604, y_start, max_y, 52, 66,
                                   s_card.meaning, ext, &y, &page, &has_content, target_page);
            ext += 2;
            while (*ext == '\n') ext++;
            if (*ext) {
                if (has_content) y += 12;
                layout_wrapped_section(fb, 40, 604, y_start, max_y, 42, 54,
                                       ext, NULL, &y, &page, &has_content, target_page);
            }
        } else {
            layout_wrapped_section(fb, 40, 604, y_start, max_y, 52, 66,
                                   s_card.meaning, NULL, &y, &page, &has_content, target_page);
        }
    }
    if (s_card.example[0]) {
        if (has_content) {
            if (y + 24 + 42 > max_y) {
                page++;
                y = y_start;
                has_content = false;
            } else {
                y += 12;
                if (fb && page == target_page) {
                    ui_hairline(fb, y, 40, 604, UI_GRAY_LIGHT);
                }
                y += 12;
            }
        }
        layout_wrapped_section(fb, 40, 604, y_start, max_y, 42, 54,
                               s_card.example, NULL, &y, &page, &has_content, target_page);
    }
    if (total_pages_out) *total_pages_out = page + 1;
}

#define ANKI_BACK_ICON_PX 72

static EpdRect back_btn_rect(void) { return (EpdRect){22, 68, 92, 80}; }

static void render_back_btn(uint8_t *fb) {
    /* Render native 72px circle-chevron-left in the top-left header for a larger visual & hit target. */
    ui_draw_icon(fb, 68, 107, ANKI_BACK_ICON_PX, UI_ICON_ANIMATE_CIRCLE_CHEVRON_LEFT, 0x30);
}
static EpdRect refresh_btn_rect(void) { return (EpdRect){532, 75, 116, 64}; }
static EpdRect resume_btn_rect(void) { return (EpdRect){36, 214, 612, 78}; }
static EpdRect audio_btn_rect(void) { return (EpdRect){504, 75, 144, 64}; }
static EpdRect toolbar_btn_rect(int col) { return (EpdRect){36 + col * 156, 152, 144, 52}; }
static EpdRect show_answer_btn_rect(void) { return (EpdRect){24, 780, 636, 396}; }
static EpdRect setting_row_rect(int row) { return (EpdRect){36, 204 + row * 80, 612, 72}; }
static EpdRect sub_back_bar_rect(void) { return (EpdRect){36, 1104, 612, 84}; }

static EpdRect deck_item_rect(int row) {
    int y0 = (s_last_deck_idx >= 0) ? 310 : 216;
    return (EpdRect){36, y0 + row * 124, 612, 108};
}

static EpdRect rate_btn_rect(int rating) {
    if (s_cfg.rate_layout == ANKI_RATE_LAYOUT_2X2) {
        /* Match AnkiDroid 2x2: Hard top-left, Easy top-right, Again bottom-left, Good bottom-right */
        int grid_col = (rating == ANKI_RATE_EASY || rating == ANKI_RATE_GOOD) ? 1 : 0;
        int grid_row = (rating == ANKI_RATE_AGAIN || rating == ANKI_RATE_GOOD) ? 1 : 0;
        return (EpdRect){18 + grid_col * 330, UI_LOCK_HEIGHT - 260 + grid_row * 130, 318, 122};
    }
    return (EpdRect){18 + rating * 165, UI_LOCK_HEIGHT - 230, 153, 214};
}

static void format_interval_hint(anki_rating_t r, char *out, size_t cap) {
    if (!s_deck_open || s_cur_idx == UINT32_MAX || !s_states) {
        out[0] = 0;
        return;
    }
    anki_card_state_t sim = s_states[s_cur_idx];
    uint32_t delay_min = anki_srs_rate_timed(&sim, r, s_today_day, current_sec(), &s_cfg);
    if (delay_min > 0) {
        snprintf(out, cap, "%lu分", (unsigned long)delay_min);
    } else if (sim.state == ANKI_LEARNING || sim.interval_days == 0) {
        snprintf(out, cap, "<10分");
    } else if (sim.interval_days < 30) {
        snprintf(out, cap, "%u天", (unsigned)sim.interval_days);
    } else if (sim.interval_days < 365) {
        snprintf(out, cap, "%u月", (unsigned)((sim.interval_days + 15) / 30));
    } else {
        snprintf(out, cap, "%u年", (unsigned)((sim.interval_days + 182) / 365));
    }
}

static void format_limit_label(uint32_t limit, char *out, size_t cap) {
    if (limit >= 9999) snprintf(out, cap, "不限");
    else snprintf(out, cap, "%lu 词", (unsigned long)limit);
}

static void anki_draw_card(uint8_t *fb, EpdRect r, int radius, uint8_t edge) {
    ui_fill_round_rect(fb, r, radius, UI_GRAY_WHITE);
    ui_draw_round_rect(fb, r, radius, edge);
    ui_draw_round_rect(fb, ui_inset_rect(r, 1), radius > 1 ? radius - 1 : 0, edge);
}

static void render_deck_list(uint8_t *fb) {
    ui_clear_page(fb);
    ui_nav_status(fb);
    render_back_btn(fb);
    ui_text_vc(fb, 342, 107, 34, "背单词", EPD_DRAW_ALIGN_CENTER, false);

    EpdRect rb = refresh_btn_rect();
    anki_draw_card(fb, rb, 28, UI_GRAY_BLACK);
    ui_text_vc(fb, rb.x + rb.width / 2, rb.y + rb.height / 2, 22, "刷新", EPD_DRAW_ALIGN_CENTER, false);

    char sub[64];
    snprintf(sub, sizeof(sub), "%d 个词库 · 点击切换学习", s_deck_count);
    ui_text(fb, 36, 165, 21, sub, EPD_DRAW_ALIGN_LEFT, false);
    ui_hairline(fb, 202, 36, 612, UI_GRAY_LIGHT);

    if (s_last_deck_idx >= 0) {
        EpdRect res = resume_btn_rect();
        ui_fill_round_rect(fb, res, 22, UI_GRAY_BLACK);
        char resume_lbl[96];
        snprintf(resume_lbl, sizeof(resume_lbl), "继续学习：%.*s", 40, s_decks[s_last_deck_idx].name);
        ui_text_vc(fb, 58, res.y + res.height / 2, 25, resume_lbl, EPD_DRAW_ALIGN_LEFT, true);
        ui_text_vc(fb, 623, res.y + res.height / 2, 26, "›", EPD_DRAW_ALIGN_RIGHT, true);
    }

    int rpp = deck_rows_per_page();
    for (int row = 0; row < rpp; ++row) {
        int idx = s_deck_page * rpp + row;
        if (idx >= s_deck_count) break;
        EpdRect box = deck_item_rect(row);
        anki_draw_card(fb, box, 20, UI_GRAY_BLACK);
        char label[96];
        snprintf(label, sizeof(label), "%.*s", 44, s_decks[idx].name);
        ui_text_vc(fb, 58, box.y + 33, 26, label, EPD_DRAW_ALIGN_LEFT, false);
        if (idx == s_last_deck_idx) {
            EpdRect tag = {524, box.y + 18, 66, 30};
            ui_fill_round_rect(fb, tag, 15, UI_GRAY_BLACK);
            ui_text_vc(fb, tag.x + tag.width / 2, tag.y + tag.height / 2, 18, "上次", EPD_DRAW_ALIGN_CENTER, true);
        }
        ui_text_vc(fb, 623, box.y + 33, 26, "›", EPD_DRAW_ALIGN_RIGHT, false);

        char meta[96];
        snprintf(meta, sizeof(meta), "共 %lu 词 · 已学 %lu · 待复 %lu",
                 (unsigned long)s_decks[idx].card_count,
                 (unsigned long)s_decks[idx].learned_count,
                 (unsigned long)s_decks[idx].due_count);
        ui_text_vc(fb, 58, box.y + 68, 20, meta, EPD_DRAW_ALIGN_LEFT, false);

        EpdRect bar = {58, box.y + 92, 560, 6};
        ui_fill_round_rect(fb, bar, 3, 0xd8);
        if (s_decks[idx].card_count > 0 && s_decks[idx].learned_count > 0) {
            EpdRect fill = bar;
            uint32_t pct = (s_decks[idx].learned_count * 100u) / s_decks[idx].card_count;
            if (pct > 100u) pct = 100u;
            fill.width = (int)(bar.width * pct / 100u);
            if (fill.width < 6) fill.width = 6;
            ui_fill_round_rect(fb, fill, 3, UI_GRAY_BLACK);
        }
    }

    if (s_message[0]) {
        ui_text_vc(fb, 342, 560, 26, s_message, EPD_DRAW_ALIGN_CENTER, false);
    }

    int pages = (s_deck_count + rpp - 1) / rpp;
    if (pages > 1) {
        char pstr[24];
        snprintf(pstr, sizeof(pstr), "%d / %d", s_deck_page + 1, pages);
        ui_pager_draw(fb, pstr, s_deck_page, pages, false, UI_PAGER_NONE);
    }
    ui_draw_menu_handle(fb, false);
}

static int fit_word_px(const char *word, int max_px, int min_px, int max_w) {
    if (!word || !word[0]) return max_px;
    int px = max_px;
    while (px > min_px && ui_text_fixed_width_px(px, word) > max_w) {
        px -= 4;
    }
    return px < min_px ? min_px : px;
}

static void render_study(uint8_t *fb) {
    ui_clear_page(fb);
    ui_nav_status(fb);
    render_back_btn(fb);

    anki_counts_t cnt;
    anki_deck_config_t eff = effective_cfg();
    anki_srs_counts_ex(s_states, s_deck.hdr.card_count, s_today_day,
                       s_today_new, s_today_rev, &eff, &cnt);

    char hdr_title[64];
    snprintf(hdr_title, sizeof(hdr_title), "%.*s", 31, s_deck.hdr.deck_name);
    ui_text_vc(fb, 300, 96, 26, hdr_title, EPD_DRAW_ALIGN_CENTER, false);

    char stats[64];
    snprintf(stats, sizeof(stats), "新 %lu · 学 %lu · 复 %lu",
             (unsigned long)cnt.new_left,
             (unsigned long)cnt.learning_left,
             (unsigned long)cnt.review_left);
    ui_text(fb, 300, 124, 19, stats, EPD_DRAW_ALIGN_CENTER, false);

    if (s_cur_idx != UINT32_MAX && s_card.audio_len > 0) {
        EpdRect ab = audio_btn_rect();
        anki_draw_card(fb, ab, 30, UI_GRAY_BLACK);
        char audio_lbl[24];
#if KIIKO_BOARD_METALIO47
        if (s_cfg.muted) snprintf(audio_lbl, sizeof(audio_lbl), "已静音");
        else snprintf(audio_lbl, sizeof(audio_lbl), "声音 %d%%", metalio_audio_get_volume());
#else
        snprintf(audio_lbl, sizeof(audio_lbl), s_cfg.muted ? "已静音" : "声音");
#endif
        ui_text_vc(fb, ab.x + ab.width / 2, ab.y + ab.height / 2, 22,
                   audio_lbl, EPD_DRAW_ALIGN_CENTER, false);
    }

    char undo_lbl[20];
    if (s_undo_count > 0) snprintf(undo_lbl, sizeof(undo_lbl), "撤销(%u)", (unsigned)s_undo_count);
    else snprintf(undo_lbl, sizeof(undo_lbl), "无撤销");
    const char *tb_labels[4] = {undo_lbl, "统计", "设置", "换库"};
    for (int col = 0; col < 4; ++col) {
        EpdRect tb = toolbar_btn_rect(col);
        anki_draw_card(fb, tb, 18, (col == 0 && s_undo_count == 0) ? UI_GRAY_LIGHT : 0x20);
        ui_text_vc(fb, tb.x + tb.width / 2, tb.y + tb.height / 2, 22,
                   tb_labels[col], EPD_DRAW_ALIGN_CENTER, false);
    }
    ui_hairline(fb, 216, 36, 612, UI_GRAY_LIGHT);

    if (s_cur_idx == UINT32_MAX) {
        if (s_card_read_error) {
            ui_text_vc(fb, 342, 500, 36, "读取词卡失败", EPD_DRAW_ALIGN_CENTER, false);
            ui_text_vc(fb, 342, 560, 24, "请检查 TF 卡连接后重试", EPD_DRAW_ALIGN_CENTER, false);
            EpdRect retry_btn = done_action_btn_rect();
            ui_fill_round_rect(fb, retry_btn, 18, UI_GRAY_BLACK);
            ui_text_vc(fb, retry_btn.x + retry_btn.width / 2, retry_btn.y + retry_btn.height / 2,
                       30, "重试读取", EPD_DRAW_ALIGN_CENTER, true);
        } else {
            ui_text_vc(fb, 342, 480, 36, "今日复习已完成", EPD_DRAW_ALIGN_CENTER, false);
            char done_sub[64];
            snprintf(done_sub, sizeof(done_sub), "今日已复习 %lu 张卡片（新学 %lu）",
                     (unsigned long)s_today_rev, (unsigned long)s_today_new);
            ui_text_vc(fb, 342, 540, 24, done_sub, EPD_DRAW_ALIGN_CENTER, false);
            uint32_t rem_new = count_remaining_new();
            if (rem_new > 0) {
                char rem_line[80];
                if (eff.daily_new_limit >= 9999U) {
                    snprintf(rem_line, sizeof(rem_line), "词库还有 %lu 个未学新词",
                             (unsigned long)rem_new);
                } else {
                    snprintf(rem_line, sizeof(rem_line), "词库还有 %lu 个未学新词（今日上限 %lu）",
                             (unsigned long)rem_new, (unsigned long)eff.daily_new_limit);
                }
                ui_text_vc(fb, 342, 600, 22, rem_line, EPD_DRAW_ALIGN_CENTER, false);
                EpdRect extra_btn = done_action_btn_rect();
                ui_fill_round_rect(fb, extra_btn, 18, UI_GRAY_BLACK);
                ui_text_vc(fb, extra_btn.x + extra_btn.width / 2,
                           extra_btn.y + extra_btn.height / 2,
                           30, "继续加学 20 词", EPD_DRAW_ALIGN_CENTER, true);
            }
        }
        ui_draw_button(fb, ui_bar_rect(0, 1), "返回词库列表", false);
        return;
    }

    if (!s_revealed) {
        EpdRect word_card = {24, 232, 636, 524};
        anki_draw_card(fb, word_card, 24, UI_GRAY_BLACK);
        int word_px = fit_word_px(s_card.word, 104, 52, 596);
        ui_text_fixed_vc(fb, 342, 430, word_px, s_card.word, EPD_DRAW_ALIGN_CENTER, false);
        if (s_card.phonetic[0]) {
            ui_text_fixed_vc(fb, 342, 550, 38, s_card.phonetic, EPD_DRAW_ALIGN_CENTER, false);
        }
        EpdRect hint_pill = {162, 682, 360, 44};
        ui_fill_round_rect(fb, hint_pill, 22, 0xe8);
        ui_text_vc(fb, 342, 704, 22, "轻触方框外播放单词发音", EPD_DRAW_ALIGN_CENTER, false);

        EpdRect btn = show_answer_btn_rect();
        anki_draw_card(fb, btn, 24, 0x30);
        EpdRect cta = {162, 932, 360, 88};
        ui_fill_round_rect(fb, cta, 44, UI_GRAY_BLACK);
        ui_text_vc(fb, cta.x + cta.width / 2, cta.y + cta.height / 2, 40,
                   "显示答案", EPD_DRAW_ALIGN_CENTER, true);
        return;
    }

    const bool grid2x2 = (s_cfg.rate_layout == ANKI_RATE_LAYOUT_2X2);
    const int card_bottom = grid2x2 ? (UI_LOCK_HEIGHT - 274) : (UI_LOCK_HEIGHT - 252);
    EpdRect body_card = {20, 224, 644, card_bottom - 224};
    anki_draw_card(fb, body_card, 22, 0x40);

    ui_text_fixed(fb, 40, 240, 56, s_card.word, EPD_DRAW_ALIGN_LEFT, false);
    int y = 306;
    if (s_card.phonetic[0]) {
        ui_text_fixed(fb, 40, y, 34, s_card.phonetic, EPD_DRAW_ALIGN_LEFT, false);
        y = 352;
    }
    ui_hairline(fb, y, 40, 604, 0xc0);
    y += 14;

    const int max_y = card_bottom - 40;
    render_answer_body(NULL, y, max_y, 0, &s_answer_pages);
    if (s_answer_pages < 1) s_answer_pages = 1;
    if (s_answer_page >= s_answer_pages) s_answer_page = s_answer_pages - 1;
    if (s_answer_page < 0) s_answer_page = 0;
    render_answer_body(fb, y, max_y, s_answer_page, &s_answer_pages);
    if (s_answer_pages > 1) {
        char pg[64];
        snprintf(pg, sizeof(pg), "第 %d/%d 页 · 翻页键/滑屏",
                 s_answer_page + 1, s_answer_pages);
        ui_text(fb, 640, card_bottom - 34, 22, pg, EPD_DRAW_ALIGN_RIGHT, false);
    }

    static const char *const k_labels[4] = {"重来", "困难", "良好", "简单"};
    for (int i = 0; i < 4; ++i) {
        EpdRect c = rate_btn_rect(i);
        char iv[16];
        format_interval_hint((anki_rating_t)i, iv, sizeof(iv));
        if (grid2x2) {
            anki_draw_card(fb, c, 20, UI_GRAY_BLACK);
            ui_text_vc(fb, c.x + c.width / 2, c.y + 38, 26, iv,
                       EPD_DRAW_ALIGN_CENTER, false);
            ui_text_vc(fb, c.x + c.width / 2, c.y + 84, 38, k_labels[i],
                       EPD_DRAW_ALIGN_CENTER, false);
        } else {
            ui_text_vc(fb, c.x + c.width / 2, UI_LOCK_HEIGHT - 208, 28, iv,
                       EPD_DRAW_ALIGN_CENTER, false);
            EpdRect btn = {c.x, UI_LOCK_HEIGHT - 178, c.width, 156};
            anki_draw_card(fb, btn, 20, UI_GRAY_BLACK);
            ui_text_vc(fb, btn.x + btn.width / 2, btn.y + btn.height / 2, 40,
                       k_labels[i], EPD_DRAW_ALIGN_CENTER, false);
        }
    }
}

static void render_settings(uint8_t *fb) {
    ui_clear_page(fb);
    ui_nav_status(fb);
    render_back_btn(fb);
    ui_text_vc(fb, 342, 98, 32, "牌组参数设置", EPD_DRAW_ALIGN_CENTER, false);
    char sub[64];
    snprintf(sub, sizeof(sub), "%.*s", 31, s_deck.hdr.deck_name);
    ui_text_vc(fb, 342, 134, 21, sub, EPD_DRAW_ALIGN_CENTER, false);
    ui_hairline(fb, 168, 36, 612, UI_GRAY_LIGHT);
    ui_text(fb, 36, 186, 21, "点击条目即可切换，修改后立即保存", EPD_DRAW_ALIGN_LEFT, false);

    static const char *const k_learn_labels[4] = {
        "2分 / 15分",
        "2分 / 8分 / 20分",
        "5分 / 30分",
        "立即复习",
    };
    const char *learn_val = k_learn_labels[s_cfg.learn_preset <= ANKI_LEARN_INSTANT ? s_cfg.learn_preset : 0];
    char new_val[24], rev_val[24], ret_val[24];
    format_limit_label(s_cfg.daily_new_limit, new_val, sizeof(new_val));
    format_limit_label(s_cfg.daily_rev_limit, rev_val, sizeof(rev_val));
    if (s_cfg.scheduler == ANKI_SCHED_FSRS) {
        snprintf(ret_val, sizeof(ret_val), "%u%%", (unsigned)s_cfg.desired_retention);
    } else {
        snprintf(ret_val, sizeof(ret_val), "仅 FSRS");
    }
    const char *names[11] = {
        "每日新词上限",
        "每日复习上限",
        "切词自动朗读",
        "新词出现顺序",
        "学习调度顺序",
        "学习步骤",
        "记忆算法",
        "目标留存率",
        "朗读静音",
        "底部电容键",
        "评分按钮外观",
    };
    const char *vals[11] = {
        new_val,
        rev_val,
        s_cfg.auto_play ? "开启" : "关闭",
        (s_cfg.new_order == ANKI_ORDER_RAND) ? "随机" : "顺序",
        s_cfg.review_first ? "复习优先" : "新词优先",
        learn_val,
        (s_cfg.scheduler == ANKI_SCHED_FSRS) ? "FSRS-4.5" : "SM-2",
        ret_val,
        s_cfg.muted ? "开启" : "关闭",
        (s_cfg.cap_key_mode == ANKI_CAP_KEYS_RATE) ? "答题(重/良/简)" : "返回/翻页",
        (s_cfg.rate_layout == ANKI_RATE_LAYOUT_2X2) ? "2×2 宫格" : "1×4 横排",
    };
    for (int row = 0; row < 11; ++row) {
        EpdRect box = setting_row_rect(row);
        ui_draw_control_frame(fb, box, 14, UI_GRAY_BLACK);
        ui_text_vc(fb, 60, box.y + box.height / 2, 24, names[row], EPD_DRAW_ALIGN_LEFT, false);
        ui_text_vc(fb, 622, box.y + box.height / 2, 24, vals[row], EPD_DRAW_ALIGN_RIGHT, false);
    }

    EpdRect back_bar = sub_back_bar_rect();
    ui_draw_control_frame(fb, back_bar, 14, UI_GRAY_BLACK);
    ui_text_vc(fb, back_bar.x + back_bar.width / 2, back_bar.y + back_bar.height / 2, 28,
               "返回学习", EPD_DRAW_ALIGN_CENTER, false);
}

static unsigned pct_of(uint32_t part, uint32_t total) {
    if (total == 0) return 0;
    return (unsigned)((part * 100ULL + total / 2) / total);
}

static void render_stats(uint8_t *fb) {
    ui_clear_page(fb);
    ui_nav_status(fb);
    render_back_btn(fb);
    ui_text_vc(fb, 342, 98, 32, "学习统计", EPD_DRAW_ALIGN_CENTER, false);
    char sub[64];
    snprintf(sub, sizeof(sub), "%.*s", 31, s_deck.hdr.deck_name);
    ui_text_vc(fb, 342, 134, 21, sub, EPD_DRAW_ALIGN_CENTER, false);
    ui_hairline(fb, 168, 36, 612, UI_GRAY_LIGHT);

    anki_stats_t st;
    anki_srs_stats(s_states, s_deck.hdr.card_count, s_today_day, &st);

    /* Card 1: Today's activity */
    EpdRect c1 = {36, 192, 612, 176};
    ui_draw_control_frame(fb, c1, 14, UI_GRAY_BLACK);
    ui_text(fb, 60, 212, 26, "今日学习", EPD_DRAW_ALIGN_LEFT, false);

    char new_lim[16], rev_lim[16], line1[64], line2[64], line3[64];
    if (s_cfg.daily_new_limit >= 9999) snprintf(new_lim, sizeof(new_lim), "不限");
    else snprintf(new_lim, sizeof(new_lim), "%lu", (unsigned long)s_cfg.daily_new_limit);
    if (s_cfg.daily_rev_limit >= 9999) snprintf(rev_lim, sizeof(rev_lim), "不限");
    else snprintf(rev_lim, sizeof(rev_lim), "%lu", (unsigned long)s_cfg.daily_rev_limit);

    snprintf(line1, sizeof(line1), "新学：%lu / %s", (unsigned long)s_today_new, new_lim);
    snprintf(line2, sizeof(line2), "复习：%lu / %s", (unsigned long)s_today_rev, rev_lim);
    ui_text(fb, 60, 260, 24, line1, EPD_DRAW_ALIGN_LEFT, false);
    ui_text(fb, 356, 260, 24, line2, EPD_DRAW_ALIGN_LEFT, false);

    snprintf(line1, sizeof(line1), "本次答题：%lu 次", (unsigned long)s_session_total);
    if (s_session_total > 0) {
        snprintf(line3, sizeof(line3), "本次通过率：%u%%", pct_of(s_session_pass, s_session_total));
    } else {
        snprintf(line3, sizeof(line3), "本次通过率：--");
    }
    ui_text(fb, 60, 308, 24, line1, EPD_DRAW_ALIGN_LEFT, false);
    ui_text(fb, 356, 308, 24, line3, EPD_DRAW_ALIGN_LEFT, false);

    /* Card 2: Mastery distribution */
    EpdRect c2 = {36, 392, 612, 344};
    ui_draw_control_frame(fb, c2, 14, UI_GRAY_BLACK);
    uint32_t learned = st.total_cards - st.new_cards;
    snprintf(line1, sizeof(line1), "掌握进度（已学 %lu / %lu，%u%%）",
             (unsigned long)learned, (unsigned long)st.total_cards,
             pct_of(learned, st.total_cards));
    ui_text(fb, 60, 412, 24, line1, EPD_DRAW_ALIGN_LEFT, false);

    EpdRect pbar = {60, 456, 564, 24};
    ui_draw_control_frame(fb, pbar, 6, UI_GRAY_BLACK);
    if (st.total_cards > 0 && learned > 0) {
        int fill_w = (int)((uint64_t)(pbar.width - 4) * learned / st.total_cards);
        if (fill_w < 4) fill_w = 4;
        epd_fill_rect((EpdRect){pbar.x + 2, pbar.y + 2, fill_w, pbar.height - 4}, UI_GRAY_BLACK, fb);
    }

    const char *m_labels[4] = {
        "已掌握 (间隔≥21天)",
        "巩固中 (间隔<21天)",
        "学习中",
        "未学习",
    };
    const uint32_t m_vals[4] = {
        st.mature_cards,
        st.young_cards,
        st.learning_cards,
        st.new_cards,
    };
    for (int i = 0; i < 4; ++i) {
        int ry = 508 + i * 52;
        ui_text(fb, 60, ry, 24, m_labels[i], EPD_DRAW_ALIGN_LEFT, false);
        snprintf(line2, sizeof(line2), "%lu 张 (%u%%)",
                 (unsigned long)m_vals[i], pct_of(m_vals[i], st.total_cards));
        ui_text(fb, 622, ry, 24, line2, EPD_DRAW_ALIGN_RIGHT, false);
    }

    /* Card 3: Forecast & ease */
    EpdRect c3 = {36, 760, 612, 284};
    ui_draw_control_frame(fb, c3, 14, UI_GRAY_BLACK);
    ui_text(fb, 60, 780, 26, "复习预测与难度", EPD_DRAW_ALIGN_LEFT, false);

    const char *f_labels[4] = {
        "今日待复习",
        "明日到期",
        "未来 7 天到期",
        "平均熟练度 / 累计遗忘",
    };
    char f_vals[4][48];
    snprintf(f_vals[0], sizeof(f_vals[0]), "%lu 张", (unsigned long)st.due_today);
    snprintf(f_vals[1], sizeof(f_vals[1]), "%lu 张", (unsigned long)st.due_tomorrow);
    snprintf(f_vals[2], sizeof(f_vals[2]), "%lu 张", (unsigned long)st.due_7days);
    snprintf(f_vals[3], sizeof(f_vals[3]), "%lu%% / %lu 次",
             (unsigned long)st.avg_ease_x100, (unsigned long)st.total_lapses);
    for (int i = 0; i < 4; ++i) {
        int ry = 832 + i * 50;
        ui_text(fb, 60, ry, 24, f_labels[i], EPD_DRAW_ALIGN_LEFT, false);
        ui_text(fb, 622, ry, 24, f_vals[i], EPD_DRAW_ALIGN_RIGHT, false);
    }

    EpdRect back_bar = sub_back_bar_rect();
    ui_draw_control_frame(fb, back_bar, 14, UI_GRAY_BLACK);
    ui_text_vc(fb, back_bar.x + back_bar.width / 2, back_bar.y + back_bar.height / 2, 28,
               "返回学习", EPD_DRAW_ALIGN_CENTER, false);
}

static void render(app_ctx_t *ctx, uint8_t *fb) {
    (void)ctx;
    if (!s_deck_open || s_view == ANKI_VIEW_DECKS) {
        render_deck_list(fb);
    } else if (s_view == ANKI_VIEW_SETTINGS) {
        render_settings(fb);
    } else if (s_view == ANKI_VIEW_STATS) {
        render_stats(fb);
    } else {
        render_study(fb);
    }
#if KIIKO_BOARD_METALIO47
    display_monochrome_frame(fb);
#endif
}

static app_redraw_t rate_current(anki_rating_t rating) {
    if (!s_deck_open || s_cur_idx == UINT32_MAX) return APP_REDRAW_NONE;
    uint32_t rated_idx = s_cur_idx;
    anki_undo_entry_t u = {
        .card_idx = rated_idx,
        .prev_state = s_states[rated_idx],
        .prev_today_new = s_today_new,
        .prev_today_rev = s_today_rev,
        .prev_session_total = s_session_total,
        .prev_session_pass = s_session_pass,
    };
    push_undo(&u);

    if (s_states[rated_idx].state == ANKI_NEW) s_today_new++;
    s_today_rev++;
    s_session_total++;
    if (rating != ANKI_RATE_AGAIN) s_session_pass++;

    (void)anki_srs_rate_timed(&s_states[rated_idx], rating, s_today_day, current_sec(), &s_cfg);
    enqueue_dirty(rated_idx);
    load_next_card(s_cfg.auto_play != 0 && s_cfg.muted == 0);
    return APP_REDRAW_PAGE;
}

static app_redraw_t undo_last_rating(void) {
    if (!s_deck_open || !s_states) return APP_REDRAW_NONE;
    anki_undo_entry_t u;
    if (!pop_undo(&u)) return APP_REDRAW_NONE;
    if (u.card_idx >= s_deck.hdr.card_count) return APP_REDRAW_NONE;

    s_states[u.card_idx] = u.prev_state;
    s_today_new = u.prev_today_new;
    s_today_rev = u.prev_today_rev;
    s_session_total = u.prev_session_total;
    s_session_pass = u.prev_session_pass;
    enqueue_dirty(u.card_idx);

    invalidate_prefetch();
    s_cur_audio_idx = UINT32_MAX;
    s_cur_audio_len = 0;
    s_pending_autoplay = false;
    s_cur_idx = u.card_idx;
    if (!deck_read_card_safe(s_cur_idx, &s_card)) {
        s_cur_idx = UINT32_MAX;
        s_card_read_error = true;
        s_revealed = false;
        snprintf(s_message, sizeof(s_message), "读取词卡失败");
        return APP_REDRAW_PAGE;
    }
    s_card_read_error = false;
    s_revealed = true;
    s_answer_page = 0;
    s_answer_pages = 1;
    return APP_REDRAW_PAGE;
}

static void cycle_setting_row(int row) {
    static const uint32_t k_new_limits[] = {10, 20, 30, 50, 100, 9999};
    static const uint32_t k_rev_limits[] = {50, 100, 200, 500, 9999};
    if (row == 0) {
        size_t n = sizeof(k_new_limits) / sizeof(k_new_limits[0]);
        size_t next = 0;
        for (size_t i = 0; i < n; ++i) {
            if (s_cfg.daily_new_limit == k_new_limits[i]) {
                next = (i + 1) % n;
                break;
            }
        }
        s_cfg.daily_new_limit = k_new_limits[next];
    } else if (row == 1) {
        size_t n = sizeof(k_rev_limits) / sizeof(k_rev_limits[0]);
        size_t next = 0;
        for (size_t i = 0; i < n; ++i) {
            if (s_cfg.daily_rev_limit == k_rev_limits[i]) {
                next = (i + 1) % n;
                break;
            }
        }
        s_cfg.daily_rev_limit = k_rev_limits[next];
    } else if (row == 2) {
        s_cfg.auto_play = s_cfg.auto_play ? 0 : 1;
    } else if (row == 3) {
        s_cfg.new_order = (s_cfg.new_order == ANKI_ORDER_RAND) ? ANKI_ORDER_SEQ : ANKI_ORDER_RAND;
    } else if (row == 4) {
        s_cfg.review_first = s_cfg.review_first ? 0 : 1;
    } else if (row == 5) {
        s_cfg.learn_preset = (uint8_t)((s_cfg.learn_preset + 1) % 4);
    } else if (row == 6) {
        s_cfg.scheduler = (s_cfg.scheduler == ANKI_SCHED_FSRS) ? ANKI_SCHED_SM2 : ANKI_SCHED_FSRS;
    } else if (row == 7) {
        if (s_cfg.desired_retention == 85) s_cfg.desired_retention = 90;
        else if (s_cfg.desired_retention == 90) s_cfg.desired_retention = 95;
        else s_cfg.desired_retention = 85;
    } else if (row == 8) {
        s_cfg.muted = s_cfg.muted ? 0 : 1;
#if KIIKO_BOARD_METALIO47
        if (s_cfg.muted) metalio_audio_release();
#endif
    } else if (row == 9) {
        s_cfg.cap_key_mode = (s_cfg.cap_key_mode == ANKI_CAP_KEYS_RATE)
            ? ANKI_CAP_KEYS_NAV : ANKI_CAP_KEYS_RATE;
    } else if (row == 10) {
        s_cfg.rate_layout = (s_cfg.rate_layout == ANKI_RATE_LAYOUT_2X2)
            ? ANKI_RATE_LAYOUT_1X4 : ANKI_RATE_LAYOUT_2X2;
    } else {
        return;
    }
    (void)anki_config_save(s_config_path, &s_cfg);
    invalidate_prefetch();
}

static uint32_t predict_next_card_idx(void) {
    if (!s_deck_open || !s_states || s_cur_idx == UINT32_MAX || s_cur_idx >= s_deck.hdr.card_count) {
        return UINT32_MAX;
    }
    uint32_t now_s = current_sec();
    anki_card_state_t saved = s_states[s_cur_idx];
    (void)anki_srs_rate_timed(&s_states[s_cur_idx], ANKI_RATE_GOOD, s_today_day, now_s, &s_cfg);
    uint32_t sim_new = s_today_new + (saved.state == ANKI_NEW ? 1U : 0U);
    uint32_t sim_rev = s_today_rev + 1U;
    anki_deck_config_t eff = effective_cfg();
    uint32_t cand = anki_srs_pick_next_timed(s_states, s_deck.hdr.card_count, s_today_day,
                                             now_s, sim_new, sim_rev, &eff,
                                             s_cur_idx, s_next_rand_seed);
    s_states[s_cur_idx] = saved;
    return (cand == s_cur_idx) ? UINT32_MAX : cand;
}

static app_redraw_t on_tick(app_ctx_t *ctx) {
    (void)ctx;
    if (!s_deck_open || !s_states) return APP_REDRAW_NONE;

    if (s_view == ANKI_VIEW_STUDY && s_pending_autoplay) {
        s_pending_autoplay = false;
        play_current_audio();
        return APP_REDRAW_NONE;
    }

    if (s_dirty_overflow) {
        flush_progress();
        return APP_REDRAW_NONE;
    }
    if (s_dirty_count > 0) {
        uint32_t idx = s_dirty_queue[s_dirty_head];
        if (anki_progress_update_one(s_progress_path, idx, s_states, s_deck.hdr.card_count,
                                     s_today_day, s_today_new, s_today_rev)) {
            s_dirty_head = (uint8_t)((s_dirty_head + 1) % ANKI_DIRTY_QUEUE_MAX);
            s_dirty_count--;
        }
        return APP_REDRAW_NONE;
    }

    if (s_view == ANKI_VIEW_STUDY && !s_prefetch_tried && s_cur_idx != UINT32_MAX) {
        s_prefetch_tried = true;
        uint32_t cand = predict_next_card_idx();
        if (cand != UINT32_MAX && cand != s_prefetch_idx) {
            if (deck_read_card_safe(cand, &s_prefetch_card)) {
                s_prefetch_idx = cand;
                s_prefetch_audio_ready = false;
                s_prefetch_audio_len = 0;
#if KIIKO_BOARD_METALIO47
                if (s_prefetch_card.audio_len > 0 && s_prefetch_card.audio_len <= ANKI_AUDIO_BUF_MAX) {
                    if (!s_prefetch_audio_buf) {
                        s_prefetch_audio_buf = heap_caps_malloc(ANKI_AUDIO_BUF_MAX,
                                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                    }
                    if (s_prefetch_audio_buf &&
                        deck_read_audio_safe(s_prefetch_card.audio_off,
                                             s_prefetch_card.audio_len,
                                             s_prefetch_audio_buf, ANKI_AUDIO_BUF_MAX)) {
                        s_prefetch_audio_len = s_prefetch_card.audio_len;
                        s_prefetch_audio_ready = true;
                    }
                }
#endif
            }
        }
    }
    return APP_REDRAW_NONE;
}

static void on_enter(app_ctx_t *ctx) {
    (void)ctx;
    s_message[0] = 0;
    if (s_requested_path[0]) {
        char path[ANKI_PATH_MAX];
        snprintf(path, sizeof(path), "%s", s_requested_path);
        s_requested_path[0] = 0;
        if (open_deck(path)) return;
    }
    scan_decks();
}

static void anki_on_exit(app_ctx_t *ctx) {
    (void)ctx;
    close_study();
}

static void on_media_lost(app_ctx_t *ctx) {
    (void)ctx;
    close_study();
    scan_decks();
}

static void on_media_ready(app_ctx_t *ctx) {
    (void)ctx;
    if (!s_deck_open) scan_decks();
    else if (!s_deck.fp) (void)deck_reopen_fp();
}

static void on_before_lock(app_ctx_t *ctx) {
    (void)ctx;
#if KIIKO_BOARD_METALIO47
    metalio_audio_release();
#endif
    flush_progress();
    deck_suspend_fp();
}

static app_redraw_t return_to_study_from_subview(void) {
    s_view = ANKI_VIEW_STUDY;
    if (s_cur_idx == UINT32_MAX) {
        load_next_card(false);
    }
    return APP_REDRAW_PAGE;
}

/**
 * Cycle Metalio speaker volume in 25% increments (unmuting if needed) without playing audio.
 */
static app_redraw_t tap_audio_button(void) {
#if KIIKO_BOARD_METALIO47
    int next = 25;
    if (s_cfg.muted) {
        s_cfg.muted = 0;
        (void)anki_config_save(s_config_path, &s_cfg);
    } else {
        int vol = metalio_audio_get_volume();
        next = ((vol / 25) + 1) * 25;
        if (next > 100) next = 0;
    }
    metalio_audio_set_volume(next);
    if (next == 0) metalio_audio_stop();
    return APP_REDRAW_PAGE;
#else
    play_current_audio();
    return APP_REDRAW_NONE;
#endif
}

static app_redraw_t on_gesture(app_ctx_t *ctx, const ui_gesture_event_t *ev) {
    if (ev->type != UI_GESTURE_TAP &&
        ev->type != UI_GESTURE_SWIPE_L && ev->type != UI_GESTURE_SWIPE_R) {
        return APP_REDRAW_NONE;
    }

    if (!s_deck_open || s_view == ANKI_VIEW_DECKS) {
        int rpp = deck_rows_per_page();
        int pages = (s_deck_count + rpp - 1) / rpp;
        if (ev->type == UI_GESTURE_SWIPE_L || ev->type == UI_GESTURE_SWIPE_R) {
            int next = s_deck_page + (ev->type == UI_GESTURE_SWIPE_L ? 1 : -1);
            if (next >= 0 && next < pages) {
                s_deck_page = next;
                return APP_REDRAW_PAGE;
            }
            return APP_REDRAW_NONE;
        }
        if (ui_rect_hit(back_btn_rect(), ev->x0, ev->y0)) {
            ctx->request_return = true;
            return APP_REDRAW_NONE;
        }
        if (ui_rect_hit(refresh_btn_rect(), ev->x0, ev->y0)) {
            scan_decks();
            return APP_REDRAW_PAGE;
        }
        if (s_last_deck_idx >= 0 && ui_rect_hit(resume_btn_rect(), ev->x0, ev->y0)) {
            (void)open_deck(s_decks[s_last_deck_idx].path);
            return APP_REDRAW_PAGE;
        }
        int pager = pages > 1 ? ui_pager_hit(ev->x0, ev->y0) : UI_PAGER_NONE;
        if (pager != UI_PAGER_NONE) {
            int next = ui_pager_target(pager, s_deck_page, pages);
            if (next != s_deck_page) {
                s_deck_page = next;
                return APP_REDRAW_PAGE;
            }
            return APP_REDRAW_NONE;
        }
        for (int row = 0; row < rpp; ++row) {
            int idx = s_deck_page * rpp + row;
            if (idx >= s_deck_count) break;
            if (ui_rect_hit(deck_item_rect(row), ev->x0, ev->y0)) {
                (void)open_deck(s_decks[idx].path);
                return APP_REDRAW_PAGE;
            }
        }
        return APP_REDRAW_NONE;
    }

    if (s_view == ANKI_VIEW_SETTINGS) {
        if (ev->type == UI_GESTURE_SWIPE_R) return return_to_study_from_subview();
        if (ev->type != UI_GESTURE_TAP) return APP_REDRAW_NONE;
        if (ui_rect_hit(back_btn_rect(), ev->x0, ev->y0) ||
            ui_rect_hit(sub_back_bar_rect(), ev->x0, ev->y0)) {
            return return_to_study_from_subview();
        }
        for (int row = 0; row < 11; ++row) {
            if (ui_rect_hit(setting_row_rect(row), ev->x0, ev->y0)) {
                cycle_setting_row(row);
                return APP_REDRAW_PAGE;
            }
        }
        return APP_REDRAW_NONE;
    }

    if (s_view == ANKI_VIEW_STATS) {
        if (ev->type == UI_GESTURE_SWIPE_R) return return_to_study_from_subview();
        if (ev->type != UI_GESTURE_TAP) return APP_REDRAW_NONE;
        if (ui_rect_hit(back_btn_rect(), ev->x0, ev->y0) ||
            ui_rect_hit(sub_back_bar_rect(), ev->x0, ev->y0)) {
            return return_to_study_from_subview();
        }
        return APP_REDRAW_NONE;
    }

    if (ev->type == UI_GESTURE_SWIPE_L || ev->type == UI_GESTURE_SWIPE_R) {
        if (s_cur_idx != UINT32_MAX && s_revealed && s_answer_pages > 1) {
            if (ev->type == UI_GESTURE_SWIPE_L && s_answer_page + 1 < s_answer_pages) {
                s_answer_page++;
                return APP_REDRAW_PAGE;
            }
            if (ev->type == UI_GESTURE_SWIPE_R && s_answer_page > 0) {
                s_answer_page--;
                return APP_REDRAW_PAGE;
            }
        }
        return APP_REDRAW_NONE;
    }

    if (ev->type != UI_GESTURE_TAP) return APP_REDRAW_NONE;

    if (ui_rect_hit(back_btn_rect(), ev->x0, ev->y0)) {
        close_study();
        scan_decks();
        return APP_REDRAW_PAGE;
    }
    if (ui_rect_hit(toolbar_btn_rect(0), ev->x0, ev->y0)) {
        return undo_last_rating();
    }
    if (ui_rect_hit(toolbar_btn_rect(1), ev->x0, ev->y0)) {
        s_view = ANKI_VIEW_STATS;
        return APP_REDRAW_PAGE;
    }
    if (ui_rect_hit(toolbar_btn_rect(2), ev->x0, ev->y0)) {
        s_view = ANKI_VIEW_SETTINGS;
        return APP_REDRAW_PAGE;
    }
    if (ui_rect_hit(toolbar_btn_rect(3), ev->x0, ev->y0)) {
        close_study();
        scan_decks();
        return APP_REDRAW_PAGE;
    }

    if (s_cur_idx == UINT32_MAX) {
        if (ui_rect_hit(done_action_btn_rect(), ev->x0, ev->y0)) {
            if (s_card_read_error) {
                load_next_card(s_cfg.auto_play != 0 && s_cfg.muted == 0);
                return APP_REDRAW_PAGE;
            }
            if (count_remaining_new() > 0) {
                s_extra_new_today += 20U;
                s_extra_rev_today += 50U;
                invalidate_prefetch();
                load_next_card(s_cfg.auto_play != 0 && s_cfg.muted == 0);
                return APP_REDRAW_PAGE;
            }
        }
        if (ui_rect_hit(ui_bar_rect(0, 1), ev->x0, ev->y0)) {
            close_study();
            scan_decks();
            return APP_REDRAW_PAGE;
        }
        return APP_REDRAW_NONE;
    }
    if (s_card.audio_len > 0 && ui_rect_hit(audio_btn_rect(), ev->x0, ev->y0)) {
        return tap_audio_button();
    }
    if (!s_revealed) {
        if (ui_rect_hit(show_answer_btn_rect(), ev->x0, ev->y0)) {
            s_revealed = true;
            s_answer_page = 0;
            s_answer_pages = 1;
            return APP_REDRAW_PAGE;
        }
        if (ev->y0 >= 216) {
            play_current_audio();
        }
        return APP_REDRAW_NONE;
    }
    for (int i = 0; i < 4; ++i) {
        if (ui_rect_hit(rate_btn_rect(i), ev->x0, ev->y0)) {
            return rate_current((anki_rating_t)i);
        }
    }
    if (s_answer_pages > 1 && ev->y0 >= 216 && ev->y0 < UI_LOCK_HEIGHT - 236) {
        if (ev->x0 >= UI_LOCK_WIDTH / 2) {
            if (s_answer_page + 1 < s_answer_pages) {
                s_answer_page++;
                return APP_REDRAW_PAGE;
            }
        } else {
            if (s_answer_page > 0) {
                s_answer_page--;
                return APP_REDRAW_PAGE;
            }
        }
    }
    return APP_REDRAW_NONE;
}

static app_redraw_t on_key(app_ctx_t *ctx, int key) {
    if (s_deck_open && s_view == ANKI_VIEW_STUDY &&
        s_cur_idx != UINT32_MAX && s_cfg.cap_key_mode == ANKI_CAP_KEYS_RATE) {
        if (!s_revealed) {
            if (key == UI_KEY_1 || key == UI_KEY_2 || key == UI_KEY_3) {
                s_revealed = true;
                s_answer_page = 0;
                s_answer_pages = 1;
                return APP_REDRAW_PAGE;
            }
            return APP_REDRAW_NONE;
        }
        if (key == UI_KEY_2) return rate_current(ANKI_RATE_AGAIN);
        if (key == UI_KEY_1) return rate_current(ANKI_RATE_GOOD);
        if (key == UI_KEY_3) return rate_current(ANKI_RATE_EASY);
        return APP_REDRAW_NONE;
    }

    /* Default navigation mode (left UI_KEY_2 saves and returns directly to Home). */
    if (key == UI_KEY_2) {
        close_study();
        ctx->request_app = app_home_page();
        return APP_REDRAW_NONE;
    }

    if (!s_deck_open || s_view == ANKI_VIEW_DECKS) {
        int rpp = deck_rows_per_page();
        int pages = (s_deck_count + rpp - 1) / rpp;
        if (key == UI_KEY_1 && s_deck_page > 0) {
            s_deck_page--;
            return APP_REDRAW_PAGE;
        }
        if (key == UI_KEY_3 && s_deck_page + 1 < pages) {
            s_deck_page++;
            return APP_REDRAW_PAGE;
        }
        return APP_REDRAW_NONE;
    }

    if (s_view == ANKI_VIEW_SETTINGS || s_view == ANKI_VIEW_STATS) {
        if (key == UI_KEY_1) return return_to_study_from_subview();
        return APP_REDRAW_NONE;
    }

    if (s_cur_idx == UINT32_MAX) {
        return APP_REDRAW_NONE;
    }
    if (!s_revealed) {
        if (key == UI_KEY_3) {
            s_revealed = true;
            s_answer_page = 0;
            s_answer_pages = 1;
            return APP_REDRAW_PAGE;
        }
        return APP_REDRAW_NONE;
    }
    if (s_answer_pages > 1) {
        if (key == UI_KEY_1 && s_answer_page > 0) {
            s_answer_page--;
            return APP_REDRAW_PAGE;
        }
        if (key == UI_KEY_3 && s_answer_page + 1 < s_answer_pages) {
            s_answer_page++;
            return APP_REDRAW_PAGE;
        }
    }
    return APP_REDRAW_NONE;
}

#if KIIKO_BOARD_METALIO47
bool app_anki_volume_key(app_ctx_t *ctx, int direction, app_redraw_t *redraw) {
    (void)ctx;
    if (!s_deck_open || s_view == ANKI_VIEW_DECKS) {
        int rpp = deck_rows_per_page();
        int pages = (s_deck_count + rpp - 1) / rpp;
        if (pages > 1) {
            int next = s_deck_page + (direction > 0 ? 1 : -1);
            if (next >= 0 && next < pages) {
                s_deck_page = next;
                if (redraw) *redraw = APP_REDRAW_PAGE;
            } else if (redraw) {
                *redraw = APP_REDRAW_NONE;
            }
            return true;
        }
    }
    if (s_deck_open && s_view == ANKI_VIEW_STUDY &&
        s_cur_idx != UINT32_MAX && s_revealed && s_answer_pages > 1) {
        int next = s_answer_page + (direction > 0 ? 1 : -1);
        if (next >= 0 && next < s_answer_pages) {
            s_answer_page = next;
            if (redraw) *redraw = APP_REDRAW_PAGE;
        } else if (redraw) {
            *redraw = APP_REDRAW_NONE;
        }
        return true;
    }
    int vol = metalio_audio_get_volume();
    vol += (direction < 0) ? 10 : -10;
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    metalio_audio_set_volume(vol);
    if (redraw) {
        *redraw = (s_deck_open && s_view == ANKI_VIEW_STUDY &&
                   s_cur_idx != UINT32_MAX && s_card.audio_len > 0)
            ? APP_REDRAW_PAGE
            : APP_REDRAW_NONE;
    }
    return true;
}
#endif

static bool menu_handle_enabled(app_ctx_t *ctx) {
    (void)ctx;
    return !s_deck_open || s_view == ANKI_VIEW_DECKS;
}

const app_desc_t app_anki = {
    .title = "背单词",
    .detail = "Anki 词库与语音记忆",
    .enter_full = true,
    .binary_ui = true,
    .owns_keys = true,
    .menu_handle_enabled = menu_handle_enabled,
    .on_enter = on_enter,
    .on_exit = anki_on_exit,
    .on_media_lost = on_media_lost,
    .on_media_ready = on_media_ready,
    .on_before_lock = on_before_lock,
    .render = render,
    .on_gesture = on_gesture,
    .on_key = on_key,
    .on_tick = on_tick,
};
