#!/usr/bin/env python3
"""Host regression tests for main/anki/anki_srs.c and main/anki/anki_adpcm.h."""
from pathlib import Path
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

UNIT_C = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "anki_srs.h"
#include "anki_adpcm.h"

int main(void) {
    /* 1. IMA-ADPCM decode check */
    uint8_t adpcm[6] = {0x00, 0x04, 0x00, 0x00, 0x07, 0x80}; /* pred=1024, idx=0 */
    anki_adpcm_state_t ast;
    assert(anki_adpcm_init(&ast, adpcm));
    assert(ast.pred == 1024 && ast.index == 0);
    int16_t pcm[4] = {0};
    assert(anki_adpcm_decode_chunk(&ast, adpcm + 4, 2, pcm) == 4);
    assert(pcm[0] > 1024);

    /* 2. SM-2 scheduling checks */
    anki_card_state_t st[3];
    anki_srs_init_states(st, 3);
    assert(st[0].state == ANKI_NEW && st[0].ease_x100 == 250);

    anki_counts_t cnt;
    anki_srs_counts(st, 3, 20000, 0, 20, &cnt);
    assert(cnt.new_left == 3 && cnt.learning_left == 0 && cnt.review_left == 0);
    assert(anki_srs_pick_next(st, 3, 20000, 0, 20, UINT32_MAX) == 0);

    anki_srs_rate(&st[0], ANKI_RATE_GOOD, 20000);
    assert(st[0].state == ANKI_REVIEW && st[0].interval_days == 1 && st[0].due_day == 20001);

    anki_srs_rate(&st[1], ANKI_RATE_AGAIN, 20000);
    assert(st[1].state == ANKI_LEARNING && st[1].due_day == 20000);
    assert(anki_srs_pick_next(st, 3, 20000, 1, 20, 0) == 1);

    anki_srs_rate(&st[1], ANKI_RATE_EASY, 20000);
    assert(st[1].state == ANKI_REVIEW && st[1].interval_days == 4 && st[1].due_day == 20004);

    /* Next day review */
    assert(anki_srs_pick_next(st, 3, 20001, 20, 20, UINT32_MAX) == 0);
    anki_srs_rate(&st[0], ANKI_RATE_GOOD, 20001);
    assert(st[0].interval_days == 6 && st[0].due_day == 20007);

    /* 3. .kanki deck read + .kprog roundtrip */
    FILE *df = fopen("test.kanki", "wb");
    assert(df);
    kanki_header_t hdr = {0};
    memcpy(hdr.magic, KANKI_MAGIC, 8);
    hdr.version = 1;
    hdr.card_count = 1;
    hdr.index_offset = sizeof(kanki_header_t);
    hdr.text_offset = sizeof(kanki_header_t) + sizeof(kanki_entry_t);
    const char *w = "apple", *ph = "[aepl]", *m = "n.苹果", *ex = "An apple.";
    uint32_t tlen = (uint32_t)(strlen(w) + strlen(ph) + strlen(m) + strlen(ex));
    hdr.audio_offset = hdr.text_offset + tlen;
    hdr.flags = 1;
    strcpy(hdr.deck_name, "TestDeck");
    kanki_entry_t ent = {
        .text_off = 0,
        .word_len = (uint16_t)strlen(w),
        .phonetic_len = (uint16_t)strlen(ph),
        .meaning_len = (uint16_t)strlen(m),
        .example_len = (uint16_t)strlen(ex),
        .audio_off = 0,
        .audio_len = sizeof(adpcm),
        .note_id = 42,
    };
    fwrite(&hdr, sizeof(hdr), 1, df);
    fwrite(&ent, sizeof(ent), 1, df);
    fwrite(w, 1, strlen(w), df);
    fwrite(ph, 1, strlen(ph), df);
    fwrite(m, 1, strlen(m), df);
    fwrite(ex, 1, strlen(ex), df);
    fwrite(adpcm, 1, sizeof(adpcm), df);
    fclose(df);

    anki_deck_t deck;
    assert(anki_deck_open(&deck, "test.kanki"));
    assert(deck.hdr.card_count == 1 && strcmp(deck.hdr.deck_name, "TestDeck") == 0);
    anki_card_content_t card;
    assert(anki_deck_read_card(&deck, 0, &card));
    assert(strcmp(card.word, w) == 0 && strcmp(card.meaning, m) == 0 && card.audio_len == sizeof(adpcm));
    uint8_t abuf[16];
    assert(anki_deck_read_audio(&deck, card.audio_off, card.audio_len, abuf, sizeof(abuf)));
    assert(memcmp(abuf, adpcm, sizeof(adpcm)) == 0);
    anki_deck_close(&deck);

    uint32_t tnew = 0, trev = 0;
    assert(anki_progress_save("test.kprog", st, 3, 20001, 5, 12));
    anki_card_state_t loaded[3];
    assert(anki_progress_load("test.kprog", loaded, 3, 20001, &tnew, &trev));
    assert(tnew == 5 && trev == 12 && memcmp(loaded, st, sizeof(st)) == 0);
    assert(anki_progress_load("test.kprog", loaded, 3, 20002, &tnew, &trev));
    assert(tnew == 0 && trev == 0);

    /* 4. Incremental .kprog update check */
    assert(anki_progress_update_one("inc.kprog", 1, st, 3, 20001, 2, 4));
    assert(anki_progress_load("inc.kprog", loaded, 3, 20001, &tnew, &trev));
    assert(tnew == 2 && trev == 4 && memcmp(loaded, st, sizeof(st)) == 0);

    anki_card_state_t orig0 = st[0];
    anki_card_state_t orig2 = st[2];
    anki_srs_rate(&st[1], ANKI_RATE_GOOD, 20001);
    assert(anki_progress_update_one("inc.kprog", 1, st, 3, 20001, 2, 5));
    assert(anki_progress_load("inc.kprog", loaded, 3, 20001, &tnew, &trev));
    assert(tnew == 2 && trev == 5);
    assert(memcmp(&loaded[0], &orig0, sizeof(orig0)) == 0);
    assert(memcmp(&loaded[1], &st[1], sizeof(st[1])) == 0);
    assert(memcmp(&loaded[2], &orig2, sizeof(orig2)) == 0);

    /* 5. Deck config roundtrip + extended picker + stats + peek */
    anki_deck_config_t cfg;
    anki_config_default(&cfg);
    assert(cfg.daily_new_limit == 20 && cfg.daily_rev_limit == 200 && cfg.auto_play == 1);
    cfg.daily_new_limit = 50;
    cfg.daily_rev_limit = 100;
    cfg.auto_play = 0;
    cfg.new_order = ANKI_ORDER_RAND;
    cfg.review_first = 0;
    assert(anki_config_save("test.kcfg", &cfg));
    anki_deck_config_t cfg_loaded;
    assert(anki_config_load("test.kcfg", &cfg_loaded));
    assert(cfg_loaded.daily_new_limit == 50 && cfg_loaded.daily_rev_limit == 100 &&
           cfg_loaded.auto_play == 0 && cfg_loaded.new_order == ANKI_ORDER_RAND &&
           cfg_loaded.review_first == 0);

    anki_card_state_t st2[4];
    anki_srs_init_states(st2, 4);
    anki_srs_rate(&st2[0], ANKI_RATE_GOOD, 20000); /* review due 20001, iv=1 (young) */
    anki_srs_rate(&st2[1], ANKI_RATE_EASY, 20000); /* review due 20004, iv=4 (young) */
    st2[1].interval_days = 25; /* pretend mature */
    anki_srs_rate(&st2[2], ANKI_RATE_AGAIN, 20000); /* learning */
    /* st2[3] remains ANKI_NEW */

    /* Learning card st2[2] takes precedence over review and new */
    assert(anki_srs_pick_next_ex(st2, 4, 20001, 0, 0, &cfg_loaded, 0, 1) == 2);

    anki_card_state_t st3[4];
    memcpy(st3, st2, sizeof(st2));
    anki_srs_rate(&st3[2], ANKI_RATE_EASY, 20000); /* graduate st3[2] to due 20004 */
    /* review_first=0 should pick new card (idx 3) over due review (idx 0) */
    assert(anki_srs_pick_next_ex(st3, 4, 20001, 0, 0, &cfg_loaded, 2, 1) == 3);
    /* If today_new reaches limit, review card idx 0 is picked (respecting daily_rev_limit) */
    assert(anki_srs_pick_next_ex(st3, 4, 20001, 50, 0, &cfg_loaded, 2, 1) == 0);
    /* If today_rev also reaches daily_rev_limit, nothing left */
    assert(anki_srs_pick_next_ex(st3, 4, 20001, 50, 100, &cfg_loaded, 2, 1) == UINT32_MAX);

    /* Random new order picks starting near seed */
    anki_card_state_t st_new[4];
    anki_srs_init_states(st_new, 4);
    assert(anki_srs_pick_next_ex(st_new, 4, 20001, 0, 0, &cfg_loaded, UINT32_MAX, 2) == 2);

    anki_stats_t stats;
    anki_srs_stats(st2, 4, 20001, &stats);
    assert(stats.total_cards == 4 && stats.new_cards == 1 && stats.learning_cards == 1 &&
           stats.young_cards == 1 && stats.mature_cards == 1 && stats.due_today == 2 &&
           stats.due_tomorrow == 0 && stats.due_7days == 1 && stats.total_lapses == 0);

    assert(anki_progress_save("peek.kprog", st2, 4, 20001, 1, 3));
    uint32_t learned = 0, due = 0;
    assert(anki_progress_peek_learned("peek.kprog", 4, &learned, &due, 20001));
    assert(learned == 3 && due == 2);

    /* 6. Timed minute-level learning steps + Learn Ahead (SM-2) */
    anki_deck_config_t tcfg;
    anki_config_default(&tcfg); /* ANKI_LEARN_2_15: {2m, 15m} */
    tcfg.scheduler = ANKI_SCHED_SM2;
    anki_card_state_t tst[3];
    anki_srs_init_states(tst, 3);
    uint32_t now_s = 1750000000U;

    anki_card_state_t sim = tst[0];
    assert(anki_srs_rate_timed(&sim, ANKI_RATE_AGAIN, 20001, now_s, &tcfg) == 2);
    assert(sim.state == ANKI_LEARNING && sim.interval_days == 0 && sim.due_day == now_s + 120U);

    sim = tst[0];
    assert(anki_srs_rate_timed(&sim, ANKI_RATE_HARD, 20001, now_s, &tcfg) == 9);
    assert(sim.state == ANKI_LEARNING && sim.due_day == now_s + 540U);

    assert(anki_srs_rate_timed(&tst[0], ANKI_RATE_GOOD, 20001, now_s, &tcfg) == 15);
    assert(tst[0].state == ANKI_LEARNING && tst[0].interval_days == 1 && tst[0].due_day == now_s + 900U);

    /* Cooldown skips tst[0] and picks tst[1] (new) */
    assert(anki_srs_pick_next_timed(tst, 3, 20001, now_s + 60U, 1, 1, &tcfg, 0, 1) == 1);

    /* After 15m expires, tst[0] is due and picked first */
    assert(anki_srs_pick_next_timed(tst, 3, 20001, now_s + 900U, 1, 1, &tcfg, 1, 1) == 0);
    /* Second Good graduates tst[0] to ANKI_REVIEW (1 day) */
    assert(anki_srs_rate_timed(&tst[0], ANKI_RATE_GOOD, 20001, now_s + 900U, &tcfg) == 0);
    assert(tst[0].state == ANKI_REVIEW && tst[0].interval_days == 1 && tst[0].due_day == 20002);

    /* Put tst[1] and tst[2] in cooling-down learning with today_new saturated -> Learn Ahead picks earliest */
    assert(anki_srs_rate_timed(&tst[1], ANKI_RATE_GOOD, 20001, now_s, &tcfg) == 15); /* due now_s+900 */
    assert(anki_srs_rate_timed(&tst[2], ANKI_RATE_AGAIN, 20001, now_s, &tcfg) == 2); /* due now_s+120 */
    assert(anki_srs_pick_next_timed(tst, 3, 20001, now_s + 10U, tcfg.daily_new_limit, 0, &tcfg, 0, 1) == 2);

    /* Verify ANKI_LEARN_2_8_20 and ANKI_LEARN_5_30 presets */
    tcfg.learn_preset = ANKI_LEARN_2_8_20;
    anki_srs_init_states(&sim, 1);
    assert(anki_srs_rate_timed(&sim, ANKI_RATE_AGAIN, 20001, now_s, &tcfg) == 2);
    assert(anki_srs_rate_timed(&sim, ANKI_RATE_GOOD, 20001, now_s, &tcfg) == 8);
    assert(anki_srs_rate_timed(&sim, ANKI_RATE_GOOD, 20001, now_s, &tcfg) == 20);
    assert(anki_srs_rate_timed(&sim, ANKI_RATE_GOOD, 20001, now_s, &tcfg) == 0);
    assert(sim.state == ANKI_REVIEW && sim.interval_days == 1);

    tcfg.learn_preset = ANKI_LEARN_5_30;
    anki_srs_init_states(&sim, 1);
    assert(anki_srs_rate_timed(&sim, ANKI_RATE_AGAIN, 20001, now_s, &tcfg) == 5);
    assert(anki_srs_rate_timed(&sim, ANKI_RATE_HARD, 20001, now_s, &tcfg) == 18);
    assert(anki_srs_rate_timed(&sim, ANKI_RATE_GOOD, 20001, now_s, &tcfg) == 30);
    assert(sim.state == ANKI_LEARNING && sim.due_day == now_s + 1800U);
    assert(anki_srs_pick_next_timed(&sim, 1, 20001, now_s, tcfg.daily_new_limit, 0, &tcfg, UINT32_MAX, 1) == 0);
    assert(anki_srs_rate_timed(&sim, ANKI_RATE_GOOD, 20001, now_s, &tcfg) == 0);
    assert(sim.state == ANKI_REVIEW && sim.interval_days == 1);
    tcfg.learn_preset = ANKI_LEARN_2_15;

    /* 7. FSRS-4.5 scheduler + config persistence + legacy .kcfg compat */
    anki_deck_config_t fcfg;
    anki_config_default(&fcfg);
    assert(fcfg.scheduler == ANKI_SCHED_FSRS && fcfg.desired_retention == 90 &&
           fcfg.muted == 0 && fcfg.cap_key_mode == ANKI_CAP_KEYS_NAV &&
           fcfg.rate_layout == ANKI_RATE_LAYOUT_1X4);
    fcfg.desired_retention = 85;
    fcfg.muted = 1;
    fcfg.cap_key_mode = ANKI_CAP_KEYS_RATE;
    fcfg.rate_layout = ANKI_RATE_LAYOUT_2X2;
    assert(anki_config_save("fsrs.kcfg", &fcfg));
    anki_deck_config_t fcfg_loaded;
    assert(anki_config_load("fsrs.kcfg", &fcfg_loaded));
    assert(fcfg_loaded.scheduler == ANKI_SCHED_FSRS && fcfg_loaded.desired_retention == 85 &&
           fcfg_loaded.muted == 1 && fcfg_loaded.cap_key_mode == ANKI_CAP_KEYS_RATE &&
           fcfg_loaded.rate_layout == ANKI_RATE_LAYOUT_2X2);

    /* Legacy 20-byte .kcfg (8-byte magic + 12-byte body) loads cleanly with FSRS defaults */
    FILE *lfp = fopen("legacy.kcfg", "wb");
    assert(lfp);
    char lmagic[8] = {0};
    memcpy(lmagic, KCFG_MAGIC, 7);
    fwrite(lmagic, 1, 8, lfp);
    fwrite(&tcfg, 1, 12, lfp);
    fclose(lfp);
    assert(anki_config_load("legacy.kcfg", &fcfg_loaded));
    assert(fcfg_loaded.scheduler == ANKI_SCHED_FSRS && fcfg_loaded.desired_retention == 90);

    anki_config_default(&fcfg);
    anki_card_state_t fcards[3];
    anki_srs_init_states(fcards, 3);

    /* Learning step 0 -> Good -> 15m, then Good graduates via FSRS (~4d at 90%) */
    assert(anki_srs_rate_timed(&fcards[0], ANKI_RATE_GOOD, 20000, now_s, &fcfg) == 15);
    assert(fcards[0].state == ANKI_LEARNING);
    assert(anki_srs_rate_timed(&fcards[0], ANKI_RATE_GOOD, 20000, now_s + 900U, &fcfg) == 0);
    assert(fcards[0].state == ANKI_REVIEW && (fcards[0].ease_x100 & 0x8000U) != 0);
    uint16_t iv_grad = fcards[0].interval_days;
    assert(iv_grad >= 3 && iv_grad <= 6);

    /* Immediate Easy from new card -> FSRS (~14d at 90%) */
    assert(anki_srs_rate_timed(&fcards[1], ANKI_RATE_EASY, 20000, now_s, &fcfg) == 0);
    assert(fcards[1].state == ANKI_REVIEW && fcards[1].interval_days >= 10);

    /* Subsequent GOOD review grows interval; overdue review rewards larger interval */
    anki_card_state_t on_time = fcards[0];
    anki_card_state_t overdue = fcards[0];
    assert(anki_srs_rate_timed(&on_time, ANKI_RATE_GOOD, on_time.due_day, now_s, &fcfg) == 0);
    assert(on_time.interval_days > iv_grad);
    assert(anki_srs_rate_timed(&overdue, ANKI_RATE_GOOD, overdue.due_day + 10U, now_s, &fcfg) == 0);
    assert(overdue.interval_days > on_time.interval_days);

    /* Higher desired retention (95%) gives shorter interval than 85% */
    anki_card_state_t r95 = fcards[0], r85 = fcards[0];
    anki_deck_config_t c95 = fcfg, c85 = fcfg;
    c95.desired_retention = 95;
    c85.desired_retention = 85;
    assert(anki_srs_rate_timed(&r95, ANKI_RATE_GOOD, r95.due_day, now_s, &c95) == 0);
    assert(anki_srs_rate_timed(&r85, ANKI_RATE_GOOD, r85.due_day, now_s, &c85) == 0);
    assert(r95.interval_days < r85.interval_days);

    /* Stats and SM-2 conversion never leak 0x8000 flag */
    anki_stats_t fstats;
    anki_srs_stats(&on_time, 1, on_time.due_day, &fstats);
    assert(fstats.avg_ease_x100 >= 130 && fstats.avg_ease_x100 <= 400);
    anki_srs_rate(&on_time, ANKI_RATE_GOOD, on_time.due_day);
    assert((on_time.ease_x100 & 0x8000U) == 0 && on_time.ease_x100 >= 130 && on_time.ease_x100 <= 400);

    /* 8. Long meaning (>512B, up to 4096B) and example (>512B, up to 1024B) roundtrip */
    char long_m[2601], long_e[801];
    memset(long_m, 'M', 2600); long_m[2600] = 0;
    memset(long_e, 'E', 800); long_e[800] = 0;
    FILE *lf = fopen("long.kanki", "wb");
    assert(lf);
    kanki_header_t lhdr = {0};
    memcpy(lhdr.magic, KANKI_MAGIC, 7);
    lhdr.version = 1;
    lhdr.card_count = 1;
    lhdr.index_offset = sizeof(kanki_header_t);
    lhdr.text_offset = sizeof(kanki_header_t) + sizeof(kanki_entry_t);
    lhdr.audio_offset = lhdr.text_offset + (uint32_t)(strlen(w) + strlen(ph) + 2600 + 800);
    snprintf(lhdr.deck_name, sizeof(lhdr.deck_name), "LongDeck");
    kanki_entry_t lent = {
        .text_off = 0,
        .word_len = (uint16_t)strlen(w),
        .phonetic_len = (uint16_t)strlen(ph),
        .meaning_len = 2600,
        .example_len = 800,
        .audio_off = 0,
        .audio_len = 0,
        .note_id = 99,
    };
    fwrite(&lhdr, sizeof(lhdr), 1, lf);
    fwrite(&lent, sizeof(lent), 1, lf);
    fwrite(w, 1, strlen(w), lf);
    fwrite(ph, 1, strlen(ph), lf);
    fwrite(long_m, 1, 2600, lf);
    fwrite(long_e, 1, 800, lf);
    fclose(lf);
    anki_deck_t ldeck;
    assert(anki_deck_open(&ldeck, "long.kanki"));
    anki_card_content_t lcard;
    assert(anki_deck_read_card(&ldeck, 0, &lcard));
    assert(strlen(lcard.meaning) == 2600 && strlen(lcard.example) == 800);
    assert(strcmp(lcard.meaning, long_m) == 0 && strcmp(lcard.example, long_e) == 0);
    anki_deck_close(&ldeck);

    puts("PASS: anki_srs + anki_adpcm host tests");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as d:
    p = Path(d)
    (p / "test.c").write_text(UNIT_C, encoding="utf-8")
    exe = p / "test.exe"
    subprocess.run([
        "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
        f"-I{ROOT / 'main' / 'anki'}",
        str(p / "test.c"),
        str(ROOT / "main" / "anki" / "anki_srs.c"),
        "-lm",
        "-o", str(exe),
    ], check=True)
    subprocess.run([str(exe)], cwd=p, check=True)
