/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 *
 * 锁屏进睡、浅睡等待按键或拿起、软睡/关机拉掉 EN。
 *
 * Enter lock and sleep, light-sleep wait for key or pickup, and drop EN
 * for soft sleep / power-off.
 * 用户修订：票根从任意页面进入均用系统字体；浅睡唤醒恢复此前阅读字体，深睡由启动检查点恢复。
 * User revision: tickets use the system face from every page; light wake restores the previous reader face, while deep wake uses the startup checkpoint.
 * 用户修订：单击锁屏提示复用Pico布局；双击/PIN和S31外设休眠顺序保持。
 * User revision: use Pico's single-click hint layout, retaining double-click/PIN and S31 peripheral sleep sequencing.
 */

#include "sleep.h"
#include "ui_avatar.h"
#include "book_cover_jobs.h"
#include "metalio_hw.h"
#include "metalio_sleep.h"
#include "ble_page_turner.h"
#include "driver/usb_serial_jtag.h"
#include "ttf_font.h"
#include "output_lcd/lcd_driver.h"
#include "boot_state.h"
#include "lock_pin.h"
#include "lock_screen.h"
#include "read_pico_sd.h"
#include "usb_storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

#include "app.h"
#include "app_font_context.h"
#include "book_cover.h"
#include "book_source.h"
#include "book_lock_collage.h"
#include "book_lock_bookmark.h"
#include "book_ticket.h"
#include "display.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_app_desc.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pmu_selftest.h"
#include "read_pico_board.h"
#include "read_pico_pmu.h"
#include "read_pico_transfer.h"
#include "sc7a20h_lab.h"
#include "settings.h"
#include "ui_kit.h"
#include "ui_image_dither.h"
#include "ui_wallpaper.h"
#include "ui_lock_feedback.h"
#include "e0470_epaper_waveform.h"
#include "ota_online.h"

static const char* TAG = "read_pico";
// 只消费新动作；单击选项不把持续按住的锁屏长按当作下一次解锁。
// Consume new actions only: a held lock-initiating press cannot unlock again.
static bool lock_take_key_wakeup(void) {
    return app_settings_wake_presses() == 1 ? read_pico_pmu_take_key_wakeup_single() :
        read_pico_pmu_take_key_wakeup();
}
static bool s_lock_io_pending;
static bool s_lock_io_no_media;
static int64_t s_lock_io_retry_us;
static unsigned s_lock_io_failures;
static bool s_lock_io_failed;
// 恢复失败不能无限挡住主循环的卡恢复；真正的重挂由消费者释放后执行。
// Bounded reopen failures yield to loop-owned card recovery after consumers close.
static esp_err_t lock_media_result(esp_err_t err) {
    if (err == ESP_OK) { s_lock_io_failures = 0; s_lock_io_failed = false; }
    else if (err != ESP_ERR_NOT_FINISHED && ++s_lock_io_failures >= 3) s_lock_io_failed = true;
    return err;
}
// TF异步挂载完成才恢复书籍/字体；失败保持原路径和挂起句柄，允许后续重试。
// Reopen book/font IO only after asynchronous TF mount; retain paths and suspended handles on failure.
static esp_err_t lock_resume_media_io(uint32_t wait_ms) {
    if (!s_lock_io_pending) return ESP_OK;
    if (usb_storage_active()) return ESP_ERR_INVALID_STATE;
    if (s_lock_io_failed) return ESP_FAIL;
    // 无卡且无待重开的句柄时可以完成恢复；不为内建字体强制挂卡。
    // With no card or suspended handles, complete recovery without mounting for the built-in face.
    if (s_lock_io_no_media) {
        s_lock_io_no_media=false;
        if (!ttf_font_io_pending() && !book_io_pending()) {
            s_lock_io_pending=false; return lock_media_result(ESP_OK);
        }
    }
    read_pico_sd_info_t info = {0};
    esp_err_t err = read_pico_sd_get_info(&info);
    if (err != ESP_ERR_NOT_FINISHED && !info.mounted) err = read_pico_sd_remount();
    int64_t deadline = esp_timer_get_time() + (int64_t)wait_ms * 1000;
    while (err == ESP_OK || err == ESP_ERR_NOT_FINISHED) {
        err = read_pico_sd_get_info(&info);
        if (err != ESP_ERR_NOT_FINISHED) break;
        if (esp_timer_get_time() >= deadline) break;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (err != ESP_OK || !info.mounted)
        return lock_media_result(err == ESP_OK ? ESP_ERR_INVALID_STATE : err);
    esp_err_t font = ttf_font_resume_io(), book = book_resume_io();
    if (font == ESP_OK && book == ESP_OK) s_lock_io_pending = false;
    return lock_media_result(font != ESP_OK ? font : book);
}
static void lock_resume_io_service(void) {
    metalio_sleep_report_reset();
    if (s_lock_io_pending && esp_timer_get_time() >= s_lock_io_retry_us) {
        s_lock_io_retry_us = esp_timer_get_time() + INT64_C(1000000);
        (void)lock_resume_media_io(0);
    }
}
bool app_sleep_media_ready(void) {
    // 解锁后仍继续恢复；不能把有意卸载当拔卡，也不能销毁尚待恢复的字体槽。
    // Continue after unlock; intentional unmount is not card removal and pending font slots must survive.
    lock_resume_io_service();
    return !s_lock_io_pending;
}
bool app_sleep_media_failed(void) { return s_lock_io_pending && s_lock_io_failed; }
bool app_sleep_media_pending(void) { return s_lock_io_pending; }
void app_sleep_discard_media_io(void) {
    s_lock_io_pending = false;
    s_lock_io_no_media = false;
    s_lock_io_retry_us = 0;
    s_lock_io_failures = 0;
    s_lock_io_failed = false;
}
static bool s_lock_feedback_started;
static bool s_lock_deep_ready;
static bool s_lock_frame_cached;
static cst836u_handle_t s_lock_sleep_touch;
static bool s_boot_from_deep, s_boot_power_wake, s_boot_power_on;
void app_lock_capture_boot_wakeup(void) {
    esp_reset_reason_t reason = esp_reset_reason();
    s_boot_power_on = (reason == ESP_RST_POWERON || reason == ESP_RST_EXT);
    s_boot_from_deep = (reason == ESP_RST_DEEPSLEEP);
    s_boot_power_wake = s_boot_from_deep && esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT1 &&
        (esp_sleep_get_ext1_wakeup_status() & (UINT64_C(1) << READ_PICO_IOE_INT_GPIO)) != 0;
}
bool app_lock_boot_power_wake(void) { return s_boot_power_wake; }
static esp_err_t lock_light_sleep_once(sc7a20h_handle_t acc, cst836u_handle_t touch, bool *key_wake, int64_t wake_by, bool off_at_deadline);
void app_lock_set_resume_ready(bool ready) { s_lock_deep_ready = ready; }



extern const uint8_t lock_4bpp_bin_start[] asm("_binary_lock_4bpp_bin_start");

// 中文：保留S31灭灯/按键边界，反馈期间的新按键留给锁屏唤醒。
// English: Keep S31 lamp/key boundaries; preserve new presses during feedback for waking.
void app_lock_feedback(EpdiyHighlevelState *hl) {
    s_lock_feedback_started = false;
    if (!hl || app_settings_lock_style() != 2 || pico_online_busy()) return;
    read_pico_transfer_status_t transfer = {0};
    read_pico_transfer_get_status(&transfer);
    if (transfer.state == READ_PICO_TRANSFER_UPLOADING) return;
    uint8_t *fb = epd_hl_get_framebuffer(hl);
    if (!fb || epd_rotated_display_width() < 97 || epd_rotated_display_height() < 97) return;
    metalio_frontlight(0, 50);
    read_pico_pmu_drain_events();
    s_lock_feedback_started = true;
    display_main_transition_cancel();
    epd_hl_set_all_white(hl);
    if (update_display_full(hl) != EPD_DRAW_SUCCESS) return;
    EpdRect area = ui_lock_feedback_draw(fb);
    (void)update_display_area_diff_with(hl, &E0470_FOLLOW_WAVEFORM, MODE_DU, area);
    epd_poweroff();
}

static bool draw_wallpaper(uint8_t *framebuffer) {
    return app_settings_lock_style() == 1 &&
        ui_wallpaper_prepare_lock(framebuffer, app_settings_wallpaper_path());
}

void app_lock_wait_key_idle(int timeout_ms) {
    int64_t start = esp_timer_get_time() / 1000;
    int64_t released_from = -1;
    while (esp_timer_get_time() / 1000 - start < timeout_ms) {
        read_pico_pmu_drain_events();
        read_pico_clear_ioe_int();
        bool held = true;
        if (read_pico_pmu_poll() == ESP_OK) {
            held = (read_pico_pmu_get()->key_state & 0x01) != 0;
        }
        // GPIO2还承载触摸/传感器中断，不能用它判断电源键是否松开。
        // GPIO2 also carries touch/sensor IRQs; use the debounced TCA power-key state.
        if (!held) {
            if (released_from < 0) released_from = esp_timer_get_time() / 1000;
            if (esp_timer_get_time() / 1000 - released_from >= 30) return;
        } else {
            released_from = -1;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

app_wake_source_t app_last_wake_source(void) {
    return (app_wake_source_t)app_settings_last_wake();
}

// 单击等待650ms再局部提示，三秒后还原原图；不唤灯、不把触摸当作解锁。
// Wait650ms for a double click, show locally for3s, then restore art without waking the lamp or granting touch unlock.
static EpdiyHighlevelState *s_lock_hint_hl;
static EpdiyHighlevelState *s_boot_lock_hl;
static bool s_boot_lock_active, s_boot_lock_known, s_boot_lock_draw;

static EpdRect lock_clamp_rect(int x, int y, int w, int h, int max_w, int max_h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > max_w) w = max_w - x;
    if (y + h > max_h) h = max_h - y;
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    return (EpdRect){x, y, w, h};
}

static EpdiyHighlevelState *s_lock_clock_hl;
static int64_t s_lock_clock_minute = -1;
static int64_t s_lock_clock_day = -1;
static int s_lock_clock_bat = -2;
static int64_t s_lock_clock_entered_us;
static char s_lock_clock_digits[4] = {'-', '-', '-', '-'};

static bool lock_clock_local_tm(struct tm *out, int64_t *minute_out, int64_t *day_out) {
    time_t now = time(NULL);
    if (now < 1700000000) return false;
    time_t local = now + 8 * 3600;
    if (out) gmtime_r(&local, out);
    if (minute_out) *minute_out = (int64_t)local / 60;
    if (day_out) *day_out = (int64_t)local / 86400;
    return true;
}

static bool lock_clock_active(void) {
    return app_settings_lock_style() == 4 && s_lock_clock_hl != NULL && time(NULL) >= 1700000000;
}

// 夜间（00:00-07:00）或锁屏满 30 分钟后降为每 5 分钟刷新一次（对齐到 :00/:05/:10...）。
static int lock_clock_interval_minutes(const struct tm *tm_now) {
    if (tm_now && tm_now->tm_hour < 7) return 5;
    if (s_lock_clock_entered_us > 0 &&
        esp_timer_get_time() - s_lock_clock_entered_us >= INT64_C(30) * 60 * 1000000) return 5;
    return 1;
}

static bool lock_clock_refresh_due(int64_t min_now, const struct tm *tm_now) {
    if (min_now == s_lock_clock_minute) return false;
    int interval = lock_clock_interval_minutes(tm_now);
    if (interval <= 1) return true;
    return (min_now % interval == 0) || s_lock_clock_minute < 0 ||
           (min_now - s_lock_clock_minute >= interval);
}

static int lock_land_w(void) { return epd_rotated_display_height(); }
static int lock_land_h(void) { return epd_rotated_display_width(); }

static EpdRect lock_land_rect(int lx, int ly, int lw, int lh) {
    int pw = epd_rotated_display_width(), ph = epd_rotated_display_height();
    return lock_clamp_rect(pw - (ly + lh), lx, lh, lw, pw, ph);
}

static void lock_land_fill_rect(uint8_t *fb, int lx, int ly, int lw, int lh, uint8_t gray) {
    EpdRect r = lock_land_rect(lx, ly, lw, lh);
    if (r.width > 0 && r.height > 0) ui_fill_rect_fast(r, gray, fb);
}

static void lock_land_fill_round_rect(uint8_t *fb, int lx, int ly, int lw, int lh, int radius, uint8_t gray) {
    EpdRect r = lock_land_rect(lx, ly, lw, lh);
    if (r.width > 0 && r.height > 0) ui_fill_round_rect(fb, r, radius, gray);
}

static void draw_clock_digit(uint8_t *fb, int x, int y, int w, int h, int t, int ch) {
    static const uint8_t k_seg[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};
    uint8_t mask = (ch >= '0' && ch <= '9') ? k_seg[ch - '0'] : (ch == '-' ? 0x40 : 0);
    int half = h / 2;
    int r = t / 2;
    int hlen = w - t;
    int vtop = half - t / 2;
    int vbot = h - half - t / 2;
    if (mask & 0x01) lock_land_fill_round_rect(fb, x + r, y, hlen, t, r, UI_GRAY_BLACK);
    if (mask & 0x02) lock_land_fill_round_rect(fb, x + w - t, y + r, t, vtop, r, UI_GRAY_BLACK);
    if (mask & 0x04) lock_land_fill_round_rect(fb, x + w - t, y + half, t, vbot, r, UI_GRAY_BLACK);
    if (mask & 0x08) lock_land_fill_round_rect(fb, x + r, y + h - t, hlen, t, r, UI_GRAY_BLACK);
    if (mask & 0x10) lock_land_fill_round_rect(fb, x, y + half, t, vbot, r, UI_GRAY_BLACK);
    if (mask & 0x20) lock_land_fill_round_rect(fb, x, y + r, t, vtop, r, UI_GRAY_BLACK);
    if (mask & 0x40) lock_land_fill_round_rect(fb, x + r, y + half - t / 2, hlen, t, r, UI_GRAY_BLACK);
}

static const uint8_t *clock_mini_glyph(char ch) {
    static const uint8_t k_space[5] = {0x00,0x00,0x00,0x00,0x00};
    static const uint8_t k_dash[5]  = {0x08,0x08,0x08,0x08,0x08};
    static const uint8_t k_pct[5]   = {0x23,0x13,0x08,0x64,0x62};
    static const uint8_t k_digits[10][5] = {
        {0x3E,0x51,0x49,0x45,0x3E}, {0x00,0x42,0x7F,0x40,0x00},
        {0x42,0x61,0x51,0x49,0x46}, {0x21,0x41,0x45,0x4B,0x31},
        {0x18,0x14,0x12,0x7F,0x10}, {0x27,0x45,0x45,0x45,0x39},
        {0x3C,0x4A,0x49,0x49,0x30}, {0x01,0x71,0x09,0x05,0x03},
        {0x36,0x49,0x49,0x49,0x36}, {0x06,0x49,0x49,0x29,0x1E},
    };
    static const struct { char c; uint8_t g[5]; } k_alpha[] = {
        {'E', {0x7F,0x49,0x49,0x49,0x41}}, {'I', {0x00,0x41,0x7F,0x41,0x00}},
        {'M', {0x7F,0x02,0x0C,0x02,0x7F}}, {'N', {0x7F,0x04,0x08,0x10,0x7F}},
        {'O', {0x3E,0x41,0x41,0x41,0x3E}}, {'S', {0x46,0x49,0x49,0x49,0x31}},
        {'T', {0x01,0x01,0x7F,0x01,0x01}},
    };
    if (ch >= '0' && ch <= '9') return k_digits[ch - '0'];
    if (ch == '-') return k_dash;
    if (ch == '%') return k_pct;
    for (unsigned i = 0; i < sizeof(k_alpha) / sizeof(k_alpha[0]); ++i) {
        if (k_alpha[i].c == ch) return k_alpha[i].g;
    }
    return k_space;
}

static void draw_clock_mini_text(uint8_t *fb, int x, int y, int scale, const char *text, uint8_t gray) {
    int len = (int)strlen(text);
    int adv = 6 * scale;
    for (int i = 0; i < len; ++i) {
        const uint8_t *g = clock_mini_glyph(text[i]);
        for (int col = 0; col < 5; ++col) {
            uint8_t bits = g[col];
            for (int row = 0; row < 7; ++row) {
                if (bits & (1u << row)) {
                    lock_land_fill_rect(fb, x + col * scale, y + row * scale, scale, scale, gray);
                }
            }
        }
        x += adv;
    }
}

static void draw_clock_hanzi(uint8_t *fb, int lx, int ly, int scale, int idx, uint8_t gray) {
    // 16x16 bitmap glyphs (zero-SD, light-sleep safe):
    // 0:星 1:期 2:日 3:一 4:二 5:三 6:四 7:五 8:六 9:阅 10:读 11:时 12:分
    static const uint16_t k_clock_hanzi[13][16] = {
        {0x1FF8,0x1008,0x1FF8,0x1008,0x1FF8,0x0000,0x1100,0x1100,0x3FF8,0x4100,0x0100,0x1FF0,0x0100,0x0100,0x7FFC,0x0000},
        {0x2200,0x223E,0x7FA2,0x2222,0x3E22,0x223E,0x3E22,0x2222,0x3E3E,0x2222,0x2222,0x7FA2,0x2222,0x4122,0x814E,0x0000},
        {0x0000,0x1FF8,0x1008,0x1008,0x1008,0x1008,0x1008,0x1FF8,0x1008,0x1008,0x1008,0x1008,0x1008,0x1FF8,0x1008,0x0000},
        {0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x7FFE,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000},
        {0x0000,0x0000,0x0000,0x0000,0x1FF8,0x0000,0x0000,0x0000,0x0000,0x0000,0x0000,0x7FFE,0x0000,0x0000,0x0000,0x0000},
        {0x0000,0x0000,0x0000,0x3FFC,0x0000,0x0000,0x0000,0x1FF8,0x0000,0x0000,0x0000,0x0000,0x7FFE,0x0000,0x0000,0x0000},
        {0x0000,0x0000,0x7FFE,0x4422,0x4422,0x4422,0x4422,0x4822,0x483A,0x5002,0x6002,0x4002,0x7FFE,0x4002,0x0000,0x0000},
        {0x0000,0x3FFC,0x0100,0x0100,0x0200,0x0200,0x1FF0,0x0210,0x0410,0x0410,0x0410,0x0810,0x0810,0x7FFE,0x0000,0x0000},
        {0x0000,0x0100,0x0080,0x0000,0x7FFE,0x0000,0x0000,0x0810,0x0808,0x1008,0x1004,0x2004,0x4002,0x4002,0x0000,0x0000},
        {0x1000,0x09FC,0x4002,0x4422,0x4242,0x4FF2,0x4812,0x4FF2,0x4242,0x4242,0x4442,0x484A,0x503A,0x4006,0x4002,0x0000},
        {0x2020,0x1020,0x03FE,0x0020,0x73FC,0x1002,0x1090,0x1048,0x13FE,0x1020,0x1440,0x1850,0x1088,0x0104,0x0202,0x0000},
        {0x0010,0x0010,0x7C10,0x4410,0x45FE,0x4410,0x4410,0x7C10,0x4490,0x4450,0x4410,0x4410,0x7C10,0x4450,0x0020,0x0000},
        {0x0000,0x0820,0x0810,0x1010,0x2008,0x4004,0x8002,0x1FF0,0x0210,0x0210,0x0410,0x0810,0x1010,0x2050,0x0020,0x0000},
    };
    if (idx < 0 || idx >= 13) return;
    for (int row = 0; row < 16; ++row) {
        uint16_t bits = k_clock_hanzi[idx][row];
        for (int col = 0; col < 16; ++col) {
            if (bits & (0x8000u >> col)) {
                lock_land_fill_rect(fb, lx + col * scale, ly + row * scale, scale, scale, gray);
            }
        }
    }
}

static void lock_clock_metrics(int *w_out, int *h_out, int *dw, int *dh, int *t, int *gap, int *cw, int *x0, int *y0) {
    int lw = lock_land_w(), lh = lock_land_h();
    int d_w = (lw >= 1000) ? 216 : 132;
    int d_h = (lw >= 1000) ? 340 : 216;
    int d_t = (lw >= 1000) ? 34 : 22;
    int d_g = (lw >= 1000) ? 32 : 20;
    int d_c = (lw >= 1000) ? 64 : 40;
    int total_w = 4 * d_w + 4 * d_g + d_c;
    if (w_out) *w_out = lw;
    if (h_out) *h_out = lh;
    if (dw) *dw = d_w;
    if (dh) *dh = d_h;
    if (t) *t = d_t;
    if (gap) *gap = d_g;
    if (cw) *cw = d_c;
    if (x0) *x0 = (lw - total_w) / 2;
    if (y0) *y0 = (lw >= 1000) ? 136 : (lh / 2 - d_h / 2 - 36);
}

static int lock_clock_digit_origin_x(int idx, int dw, int gap, int cw, int x0) {
    switch (idx) {
        case 0: return x0;
        case 1: return x0 + dw + gap;
        case 2: return x0 + 2 * (dw + gap) + cw + gap;
        default: return x0 + 3 * (dw + gap) + cw + gap;
    }
}

static EpdRect lock_clock_digit_rect(int idx) {
    int lw, lh, dw, dh, t, gap, cw, x0, y0;
    lock_clock_metrics(&lw, &lh, &dw, &dh, &t, &gap, &cw, &x0, &y0);
    int lx = lock_clock_digit_origin_x(idx, dw, gap, cw, x0);
    return lock_land_rect(lx - 8, y0 - 8, dw + 16, dh + 16);
}

static EpdRect lock_clock_time_rect(void) {
    int lw, lh, dw, dh, t, gap, cw, x0, y0;
    lock_clock_metrics(&lw, &lh, &dw, &dh, &t, &gap, &cw, &x0, &y0);
    int total_w = 4 * dw + 4 * gap + cw;
    return lock_land_rect(x0 - 16, y0 - 16, total_w + 32, dh + 32);
}

static EpdRect lock_clock_date_rect(void) {
    int lw, lh, dw, dh, t, gap, cw, x0, y0;
    lock_clock_metrics(&lw, &lh, &dw, &dh, &t, &gap, &cw, &x0, &y0);
    return lock_land_rect((lw - 540) / 2, y0 + dh + 44, 540, 56);
}

static EpdRect lock_clock_bat_rect(void) {
    int lw = lock_land_w();
    return lock_land_rect(lw - 210, 20, 194, 42);
}

static void draw_lock_clock_time(uint8_t *fb, bool valid, int hour, int min) {
    int lw, lh, dw, dh, t, gap, cw, x0, y0;
    lock_clock_metrics(&lw, &lh, &dw, &dh, &t, &gap, &cw, &x0, &y0);
    ui_fill_rect_fast(lock_clock_time_rect(), UI_GRAY_WHITE, fb);
    char d[4] = {'-', '-', '-', '-'};
    if (valid) {
        d[0] = (char)('0' + (hour / 10) % 10);
        d[1] = (char)('0' + (hour % 10));
        d[2] = (char)('0' + (min / 10) % 10);
        d[3] = (char)('0' + (min % 10));
    }
    int x = x0;
    draw_clock_digit(fb, x, y0, dw, dh, t, d[0]); x += dw + gap;
    draw_clock_digit(fb, x, y0, dw, dh, t, d[1]); x += dw + gap;
    int dot_r = t / 2;
    int dot_x = x + (cw - t) / 2;
    lock_land_fill_round_rect(fb, dot_x, y0 + dh / 3 - dot_r, t, t, dot_r, UI_GRAY_BLACK);
    lock_land_fill_round_rect(fb, dot_x, y0 + (dh * 2) / 3 - dot_r, t, t, dot_r, UI_GRAY_BLACK);
    x += cw + gap;
    draw_clock_digit(fb, x, y0, dw, dh, t, d[2]); x += dw + gap;
    draw_clock_digit(fb, x, y0, dw, dh, t, d[3]);
}

static void draw_lock_clock_date(uint8_t *fb, bool valid, const struct tm *tm_now) {
    static const uint8_t k_wday_idx[7] = {2, 3, 4, 5, 6, 7, 8};
    int lw, lh, dw, dh, t, gap, cw, x0, y0;
    lock_clock_metrics(&lw, &lh, &dw, &dh, &t, &gap, &cw, &x0, &y0);
    ui_fill_rect_fast(lock_clock_date_rect(), UI_GRAY_WHITE, fb);
    int ly = y0 + dh + 54;
    if (valid && tm_now) {
        char date_str[40];
        snprintf(date_str, sizeof(date_str), "%04d-%02d-%02d",
                 tm_now->tm_year + 1900, tm_now->tm_mon + 1, tm_now->tm_mday);
        int date_w = 10 * (6 * 5) - 5; // 295px
        int wday_w = 2 * 36 + 32;      // 104px (3 chars @ 32px, pitch 36px)
        int total_w = date_w + 36 + wday_w;
        int sx = (lw - total_w) / 2;
        draw_clock_mini_text(fb, sx, ly, 5, date_str, 0x30);
        int wx = sx + date_w + 36;
        int wd = (tm_now->tm_wday >= 0 && tm_now->tm_wday < 7) ? tm_now->tm_wday : 0;
        draw_clock_hanzi(fb, wx, ly + 2, 2, 0, 0x30);
        draw_clock_hanzi(fb, wx + 36, ly + 2, 2, 1, 0x30);
        draw_clock_hanzi(fb, wx + 72, ly + 2, 2, k_wday_idx[wd], 0x30);
    } else {
        const char *msg = "TIME NOT SET";
        int msg_w = (int)strlen(msg) * (6 * 4) - 4;
        draw_clock_mini_text(fb, (lw - msg_w) / 2, ly + 4, 4, msg, 0x30);
    }
}

static void draw_lock_clock_battery(uint8_t *fb, int pct) {
    int lw = lock_land_w();
    ui_fill_rect_fast(lock_clock_bat_rect(), UI_GRAY_WHITE, fb);
    int bx = lw - 196, by = 29, bw = 44, bh = 22;
    lock_land_fill_rect(fb, bx, by, bw, 3, UI_GRAY_BLACK);
    lock_land_fill_rect(fb, bx, by + bh - 3, bw, 3, UI_GRAY_BLACK);
    lock_land_fill_rect(fb, bx, by, 3, bh, UI_GRAY_BLACK);
    lock_land_fill_rect(fb, bx + bw - 3, by, 3, bh, UI_GRAY_BLACK);
    lock_land_fill_rect(fb, bx + bw, by + 6, 4, 10, UI_GRAY_BLACK);
    if (pct >= 0) {
        int clamped = pct > 100 ? 100 : pct;
        int inner_w = ((bw - 10) * clamped + 50) / 100;
        if (inner_w > 0) lock_land_fill_rect(fb, bx + 5, by + 5, inner_w, bh - 10, UI_GRAY_BLACK);
    }
    char text[12];
    if (pct >= 0) snprintf(text, sizeof(text), "%d%%", pct > 100 ? 100 : pct);
    else snprintf(text, sizeof(text), "--%%");
    draw_clock_mini_text(fb, lw - 140, 30, 3, text, UI_GRAY_BLACK);
}

static void draw_lock_clock_reading_total(uint8_t *fb, uint64_t total_sec) {
    draw_clock_hanzi(fb, 28, 24, 2, 9, 0x30);
    draw_clock_hanzi(fb, 64, 24, 2, 10, 0x30);
    uint64_t total_min = total_sec / 60;
    uint64_t hours = total_min / 60;
    uint64_t mins = total_min % 60;
    int x = 108;
    if (hours > 0) {
        char hbuf[24];
        snprintf(hbuf, sizeof(hbuf), "%llu", (unsigned long long)hours);
        draw_clock_mini_text(fb, x, 30, 3, hbuf, 0x30);
        x += (int)strlen(hbuf) * 18 + 2;
        draw_clock_hanzi(fb, x, 24, 2, 11, 0x30);
        x += 36;
    }
    char mbuf[24];
    snprintf(mbuf, sizeof(mbuf), "%llu", (unsigned long long)mins);
    draw_clock_mini_text(fb, x, 30, 3, mbuf, 0x30);
    x += (int)strlen(mbuf) * 18 + 2;
    draw_clock_hanzi(fb, x, 24, 2, 12, 0x30);
}

static bool draw_lock_clock_full(uint8_t *fb) {
    int lw, lh, dw, dh, t, gap, cw, x0, y0;
    lock_clock_metrics(&lw, &lh, &dw, &dh, &t, &gap, &cw, &x0, &y0);
    ui_fill_rect_fast((EpdRect){0, 0, epd_rotated_display_width(), epd_rotated_display_height()}, UI_GRAY_WHITE, fb);
    int line_w = (lw >= 840) ? 760 : (lw - 80);
    lock_land_fill_rect(fb, (lw - line_w) / 2, y0 - 38, line_w, 2, 0xB0);
    lock_land_fill_rect(fb, (lw - line_w) / 2, y0 + dh + 114, line_w, 2, 0xB0);
    struct tm tm_now = {0};
    int64_t min_val = -1, day_val = -1;
    bool valid = lock_clock_local_tm(&tm_now, &min_val, &day_val);
    if (read_pico_pmu_ready()) (void)read_pico_pmu_poll();
    int bat = pmu_battery_percent(read_pico_pmu_get());
    draw_lock_clock_time(fb, valid, tm_now.tm_hour, tm_now.tm_min);
    draw_lock_clock_date(fb, valid, &tm_now);
    draw_lock_clock_battery(fb, bat);
    draw_lock_clock_reading_total(fb, book_ticket_total_seconds());
    s_lock_clock_minute = valid ? min_val : -1;
    s_lock_clock_day = valid ? day_val : -1;
    s_lock_clock_bat = bat;
    if (valid) {
        s_lock_clock_digits[0] = (char)('0' + (tm_now.tm_hour / 10) % 10);
        s_lock_clock_digits[1] = (char)('0' + (tm_now.tm_hour % 10));
        s_lock_clock_digits[2] = (char)('0' + (tm_now.tm_min / 10) % 10);
        s_lock_clock_digits[3] = (char)('0' + (tm_now.tm_min % 10));
    } else {
        memset(s_lock_clock_digits, '-', sizeof(s_lock_clock_digits));
    }
    s_lock_clock_entered_us = esp_timer_get_time();
    return true;
}

static bool lock_clock_present_delta(EpdiyHighlevelState *hl) {
    if (!hl || app_settings_lock_style() != 4) return false;
    struct tm tm_now = {0};
    int64_t min_val = -1, day_val = -1;
    if (!lock_clock_local_tm(&tm_now, &min_val, &day_val) || min_val == s_lock_clock_minute) return false;
    epd_poweron();
    if (!read_pico_rails_on()) {
        ESP_LOGW(TAG, "lock clock delta skipped: EPD rails not ready");
        return false;
    }
    uint8_t *fb = epd_hl_get_framebuffer(hl);
    if (!fb) return false;
    char next_d[4] = {
        (char)('0' + (tm_now.tm_hour / 10) % 10),
        (char)('0' + (tm_now.tm_hour % 10)),
        (char)('0' + (tm_now.tm_min / 10) % 10),
        (char)('0' + (tm_now.tm_min % 10)),
    };
    bool day_changed = day_val != s_lock_clock_day;
    bool settle = (tm_now.tm_min % 30 == 0) || day_changed;
    bool digits_valid = (s_lock_clock_digits[0] >= '0' && s_lock_clock_digits[0] <= '9');
    EpdRect dirty = {0};
    bool has_dirty = false;
    if (settle || !digits_valid) {
        draw_lock_clock_time(fb, true, tm_now.tm_hour, tm_now.tm_min);
        dirty = lock_clock_time_rect();
        has_dirty = true;
    } else {
        int lw, lh, dw, dh, t, gap, cw, x0, y0;
        lock_clock_metrics(&lw, &lh, &dw, &dh, &t, &gap, &cw, &x0, &y0);
        for (int i = 0; i < 4; ++i) {
            if (next_d[i] != s_lock_clock_digits[i]) {
                EpdRect dr = lock_clock_digit_rect(i);
                ui_fill_rect_fast(dr, UI_GRAY_WHITE, fb);
                draw_clock_digit(fb, lock_clock_digit_origin_x(i, dw, gap, cw, x0), y0, dw, dh, t, next_d[i]);
                dirty = has_dirty ? ui_rect_union(dirty, dr) : dr;
                has_dirty = true;
            }
        }
    }
    if (day_changed) {
        draw_lock_clock_date(fb, true, &tm_now);
        EpdRect dr = lock_clock_date_rect();
        dirty = has_dirty ? ui_rect_union(dirty, dr) : dr;
        has_dirty = true;
    }
    const pmu_snapshot_t *pmu = read_pico_pmu_get();
    int bat = pmu_battery_percent(pmu);
    if (bat != s_lock_clock_bat) {
        ESP_LOGI(TAG, "lock clock bat=%d (prev=%d) mv=%u soc_pm=%u valid=%u",
                 bat, s_lock_clock_bat, pmu ? (unsigned)pmu->battery_mv : 0u,
                 pmu ? (unsigned)pmu->soc_permille : 0u,
                 (pmu && (pmu->flags & PMU_STATUS_BATTERY_VALID)) ? 1u : 0u);
        draw_lock_clock_battery(fb, bat);
        EpdRect br = lock_clock_bat_rect();
        dirty = has_dirty ? ui_rect_union(dirty, br) : br;
        has_dirty = true;
    }
    if (!has_dirty) {
        s_lock_clock_minute = min_val;
        s_lock_clock_day = day_val;
        s_lock_clock_bat = bat;
        return true;
    }
    enum EpdDrawError err = settle
        ? update_display_area_full_with(hl, &E0470_WAVEFORM, MODE_GL16, dirty)
        : update_display_area_diff_with(hl, &E0470_FOLLOW_WAVEFORM, MODE_DU, dirty);
    guard_draw_result(hl, err);
    if (err == EPD_DRAW_SUCCESS) {
        memcpy(s_lock_clock_digits, next_d, sizeof(s_lock_clock_digits));
        s_lock_clock_minute = min_val;
        s_lock_clock_day = day_val;
        s_lock_clock_bat = bat;
        return true;
    }
    return false;
}

static enum EpdDrawError lock_present_art(EpdiyHighlevelState *hl,uint8_t style) {
    if (style == 1) {
        // 壁纸直接从真实旧帧走一轮完整GC48，避免先白屏再输出；不继承文件/设置页的黑白策略。
        // Present wallpaper from the real prior frame in one native GC48 pass, bypassing inherited system BW policy.
        const bool binary = display_system_binary_set(false);
        enum EpdDrawError result = update_display_full(hl);
        display_system_binary_set(binary);
        return result;
    }
    // PNG已合成在目标帧中；只清除物理旧态再输出，透明区的底页和不透明主体都保留。
    // The PNG is already composed into the target; clear only the prior optical state, retaining both the backdrop and opaque artwork.
    return style==3 ? update_display_image_gray(hl) : update_display_full(hl);
}

// 未恢复像素前不做差分提示；缺卡/坏透明底图仍保留物理锁图，不假设白底。
// Never hint against unknown pixels; absent media or a damaged transparent backdrop keeps physical art rather than assuming white.
static void lock_resume_service(void) {
    EpdiyHighlevelState *hl=s_boot_lock_hl;
    if(!hl)return;
    read_pico_sd_info_t info={0};
    if(read_pico_sd_get_info(&info)==ESP_ERR_NOT_FINISHED)return;
    if(!info.mounted){s_boot_lock_hl=NULL;return;}
    uint8_t *fb=epd_hl_get_framebuffer(hl);
    uint8_t style=app_settings_lock_style();
    bool restored=(style==4)?false:lock_screen_restore(fb);
    if(!restored && !s_boot_lock_draw)return;
    s_boot_lock_hl=NULL;
    if(!restored) {
        if(style==3)return;
        epd_hl_set_all_white(hl);
        app_lock_font_t saved;app_font_begin_lock(&saved);
        bool drawn=style==0?book_ticket_draw(fb,false):style==2?book_lock_collage_prepare(fb):style==4?draw_lock_clock_full(fb):draw_wallpaper(fb);
        app_font_end_lock(&saved);
        if(!drawn)return;
    }
    if(restored && pico_boot_resume_frame_cached())
        memcpy(hl->back_fb,fb,(size_t)epd_width()*epd_height()/2);
    else {
        enum EpdDrawError result=lock_present_art(hl,app_settings_lock_style());
        guard_draw_result(hl,result);epd_poweroff();
        if(result!=EPD_DRAW_SUCCESS)return;
        if(app_settings_lock_style()==2)book_lock_collage_cache_commit(fb);
        if(app_settings_lock_style()==1)ui_wallpaper_cache_commit(fb);
        if(lock_screen_save(fb))(void)pico_boot_mark_frame_cached();
    }
    s_boot_lock_known=true;s_lock_hint_hl=hl;
}

bool app_lock_resume_frame(EpdiyHighlevelState *hl) {
    s_boot_lock_hl=hl;s_boot_lock_active=hl!=NULL;
    s_boot_lock_known=s_boot_lock_draw=false;s_lock_hint_hl=NULL;
    lock_resume_service();return s_boot_lock_known;
}

static struct {
    uint8_t *pixels;
    EpdRect area;
    uint32_t serial;
    int64_t pending_at, until;
} s_lock_hint;

static uint8_t lock_hint_pixel(uint8_t *fb,int x,int y) {
    int px=x,py=y;
    switch(epd_get_rotation()) {
        case EPD_ROT_PORTRAIT:px=epd_width()-y-1;py=x;break;
        case EPD_ROT_INVERTED_LANDSCAPE:px=epd_width()-x-1;py=epd_height()-y-1;break;
        case EPD_ROT_INVERTED_PORTRAIT:px=y;py=epd_height()-x-1;break;
        default:break;
    }
    return epd_get_pixel(px,py,epd_width(),epd_height(),fb);
}

static void lock_hint_present(void) {
    epd_poweron();
    enum EpdDrawError result=update_display_area_diff_with(s_lock_hint_hl,&E0470_WAVEFORM,MODE_GL16,s_lock_hint.area);
    guard_draw_result(s_lock_hint_hl,result);
    epd_poweroff();
}

static void lock_hint_finish(bool restore) {
    if(s_lock_hint.pixels) {
        uint8_t *fb=epd_hl_get_framebuffer(s_lock_hint_hl);
        EpdRect r=s_lock_hint.area;
        for(int y=0;y<r.height;++y)for(int x=0;x<r.width;++x) {
            size_t i=(size_t)y*r.width+x;
            uint8_t v=(s_lock_hint.pixels[i/2]>>((i&1)*4))&15;
            epd_draw_pixel(r.x+x,r.y+y,(uint8_t)(v*17),fb);
        }
        if(restore)lock_hint_present();
        heap_caps_free(s_lock_hint.pixels);s_lock_hint.pixels=NULL;
    }
    s_lock_hint.pending_at=s_lock_hint.until=0;
}

static void lock_hint_service(void) {
    if(!s_lock_hint_hl || app_settings_wake_presses() != 2)return;
    int64_t now=esp_timer_get_time()/1000;
    uint32_t serial=read_pico_pmu_lock_key_serial();
    if(serial!=s_lock_hint.serial) {
        s_lock_hint.serial=serial;s_lock_hint.pending_at=now+650;
    }
    if(s_lock_hint.pending_at && now>=s_lock_hint.pending_at) {
        s_lock_hint.pending_at=0;s_lock_hint.until=now+3000;
        if(!s_lock_hint.pixels) {
            uint8_t *fb=epd_hl_get_framebuffer(s_lock_hint_hl);
            const int w=epd_rotated_display_width(),h=epd_rotated_display_height();
            s_lock_hint.area=(EpdRect){(w-448)/2,h-196,448,72};
            if(fb && w>=448 && h>=268)
                s_lock_hint.pixels=heap_caps_calloc(1,448u*72u/2u,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
            if(s_lock_hint.pixels) {
                EpdRect r=s_lock_hint.area;
                for(int y=0;y<r.height;++y)for(int x=0;x<r.width;++x) {
                    size_t i=(size_t)y*r.width+x;
                    s_lock_hint.pixels[i/2]|=(lock_hint_pixel(fb,r.x+x,r.y+y)>>4)<<((i&1)*4);
                }
                ui_fill_round_rect(fb,r,28,UI_GRAY_WHITE);
                ui_draw_round_rect(fb,r,28,UI_GRAY_BLACK);
                ui_text_fixed_vc(fb,w/2,r.y+r.height/2,28,"双击电源键解锁",EPD_DRAW_ALIGN_CENTER,false);
                lock_hint_present();
            }
        }
    }
    if(s_lock_hint.until && now>=s_lock_hint.until)lock_hint_finish(true);
}

static int64_t s_lock_clock_retry_us;
static void lock_clock_service(void) {
    if (s_lock_hint.pending_at || s_lock_hint.until || !lock_clock_active()) return;
    int64_t now = esp_timer_get_time();
    if (s_lock_clock_retry_us && now < s_lock_clock_retry_us) return;
    struct tm tm_now = {0};
    int64_t min_val = -1;
    if (!lock_clock_local_tm(&tm_now, &min_val, NULL) || !lock_clock_refresh_due(min_val, &tm_now)) {
        s_lock_clock_retry_us = 0;
        return;
    }
    if (read_pico_pmu_ready()) (void)read_pico_pmu_poll();
    epd_poweron();
    bool ok = lock_clock_present_delta(s_lock_clock_hl);
    epd_poweroff();
    s_lock_clock_retry_us = ok ? 0 : esp_timer_get_time() + INT64_C(2000000);
}

static void lock_hint_begin(EpdiyHighlevelState *hl) {
    s_lock_hint_hl=s_boot_lock_active&&!s_boot_lock_known?NULL:hl;
    s_lock_hint.serial=read_pico_pmu_lock_key_serial();
}
static void lock_hint_end(void) {
    lock_hint_finish(false);
    s_lock_hint_hl=NULL;
}

// 锁屏先浅睡，十分钟后同步外挂RTC并硬关机；USB/输入和交接失败保持锁定。
// Light-sleep locks, then sync the external RTC and power off after ten minutes; failed handoffs retain the gate.
app_wake_source_t app_light_sleep_wait_timed(sc7a20h_handle_t acc,uint32_t timeout_ms) {
    if (!(book_cover_jobs_quiesce(2000) && ui_avatar_quiesce(2000))) return APP_WAKE_TIMEOUT;
    const int64_t start=esp_timer_get_time();
    if (s_lock_clock_entered_us == 0) s_lock_clock_entered_us = start;
    read_pico_pmu_stats_set_active(false);
    const int64_t deadline=timeout_ms?start+(int64_t)timeout_ms*1000:0;
    bool pickup=acc && app_settings_pickup_wake();
    sc7a20h_sample_t last={0}; bool last_valid=false;
    int64_t motion_at=start;
    if(pickup) sc7a20h_power_up(acc);
    else if(acc) (void)sc7a20h_shared_irq_idle(acc);
    metalio_frontlight(0,50);
    app_wake_source_t wake=APP_WAKE_NONE;
    bool usb_was_blocked=metalio_usb_blocks_sleep();
    const uint8_t smode = app_settings_shutdown_mode();
    const int64_t off_delay = smode == APP_SHUTDOWN_IMMEDIATE ? 1
        : smode == APP_SHUTDOWN_LIGHT_10M ? APP_LOCK_OFF_AFTER_US
        : smode == APP_SHUTDOWN_LIGHT_30M ? APP_LOCK_OFF_AFTER_US * 3
        : 0;
    int64_t off_at = (s_lock_sleep_touch && !timeout_ms && off_delay > 0) ? start + off_delay : 0;
    int64_t off_retry_at=off_at;
    bool frame_marked=false,frame_mark_attempted=false;
    unsigned light_failures=0;
    int64_t light_retry_at=0;
    ESP_LOGI(TAG,"S31 lock wait: off_delay_ms=%lld usb=%u pickup=%u checkpoint=%u",
        (long long)(off_delay/1000),(unsigned)usb_was_blocked,(unsigned)pickup,(unsigned)s_lock_deep_ready);
    for(;;) {
        if(lock_take_key_wakeup()) { wake=APP_WAKE_KEY; break; }
        bool usb=metalio_usb_blocks_sleep();
        if (usb && !usb_was_blocked) metalio_usb_serial_reconnect();
        // 充电暂缓关机；拔线后重新计满十分钟，不能执行充电期间已过期的截止时间。
        // Charging defers shutdown; unplugging starts a fresh ten-minute interval.
        if (usb && off_at) off_retry_at=off_at=esp_timer_get_time()+off_delay;
        if (!usb && usb_was_blocked && off_at)
            off_retry_at=off_at=esp_timer_get_time()+off_delay;
        usb_was_blocked=usb;
        lock_resume_io_service();
        lock_resume_service();
        lock_hint_service();
        lock_clock_service();
        if (!s_lock_hint.pending_at && !s_lock_hint.until && s_lock_sleep_touch && !pickup && !usb) {
            if(off_at && esp_timer_get_time()>=off_retry_at && s_lock_deep_ready) {
                if(s_lock_frame_cached && !lock_pin_enabled() && !frame_marked && !frame_mark_attempted) {
                    frame_mark_attempted=true;
                    frame_marked=pico_boot_mark_frame_cached()==ESP_OK;
                }
                esp_err_t err=app_enter_host_sleep(APP_SLEEP_OFF);
                (void)lock_resume_media_io(0);
                // 关机未完成仍保持锁定；30秒后重试，不因卡未挂载永远禁用关机。
                // A failed power-off stays locked and retries after30s, without requiring a mounted card.
                off_retry_at=esp_timer_get_time()+INT64_C(30000000);
                ESP_LOGW(TAG,"S31 lock power-off deferred: %s; retry_ms=30000",esp_err_to_name(err));
            }
            if((!s_lock_io_pending || s_lock_io_failed) && esp_timer_get_time()>=light_retry_at) {
                bool key=false;
                int64_t wake_by=deadline;
                if(off_at && s_lock_deep_ready && (!wake_by || off_retry_at<wake_by)) wake_by=off_retry_at;
                bool off_deadline=off_at && s_lock_deep_ready && wake_by==off_retry_at;
                if(off_deadline && s_lock_frame_cached && !lock_pin_enabled() && !frame_marked && !frame_mark_attempted) {
                    frame_mark_attempted=true;
                    frame_marked=pico_boot_mark_frame_cached()==ESP_OK;
                }
                esp_err_t err=lock_light_sleep_once(acc,s_lock_sleep_touch,&key,wake_by,off_deadline);
                if(key) { wake=APP_WAKE_KEY; break; }
                if(off_deadline && err==ESP_ERR_TIMEOUT && esp_timer_get_time()>=off_retry_at)
                    off_retry_at=esp_timer_get_time()+INT64_C(30000000);
                // 为按键去抖/双击和提示保留窗口；一次中断或I/O失败不能整晚禁止浅睡。
                // Leave time for debounce/double-click/hints; one IRQ or IO failure must not disable sleep all night.
                static const unsigned retry_ms[]={1000,3000,10000,30000};
                unsigned delay=1000;
                if(err==ESP_OK) light_failures=0;
                else {
                    unsigned step=light_failures<4?light_failures++:3;
                    delay=retry_ms[step];
                    ESP_LOGW(TAG,"S31 light deferred: %s; retry_ms=%u",esp_err_to_name(err),delay);
                }
                light_retry_at=esp_timer_get_time()+(int64_t)delay*1000;
            }
        }
        int64_t now_us=esp_timer_get_time();
        if(pickup && now_us>=motion_at) {
            motion_at=now_us+250000;
            sc7a20h_sample_t now;
            // 仅比较新的完整样本，降低采样频率；短按由原厂TCA后台任务去抖。
            // Compare fresh complete samples at 4Hz; vendor TCA background sampling debounces short keys.
            if(sc7a20h_read(acc,&now)==ESP_OK && (now.status&0x08)) {
                if(last_valid && (abs(now.x_mg-last.x_mg)+abs(now.y_mg-last.y_mg)+abs(now.z_mg-last.z_mg)>550)) { wake=APP_WAKE_PICKUP; break; }
                last=now;last_valid=true;
            }
        }
        if(deadline && esp_timer_get_time()>=deadline && !usb) { wake=APP_WAKE_TIMEOUT; break; }
        read_pico_clear_ioe_int();
        // 不重复操作低功耗/唤醒寄存器；每轮阻塞以保证按键、空闲任务和看门狗得到调度。
        // Avoid repeated sleep/wake register transitions; block each loop for key/idle/watchdog scheduling.
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    lock_hint_finish(wake!=APP_WAKE_KEY);
    if(pickup) (void)sc7a20h_shared_irq_idle(acc);
    if (wake != APP_WAKE_TIMEOUT) {
        metalio_frontlight_restore();
        read_pico_pmu_stats_set_active(true);
    }
    app_settings_set_last_wake((uint8_t)(wake==APP_WAKE_TIMEOUT?APP_WAKE_NONE:wake));
    ESP_LOGI(TAG,"S31 retained lock exit cause=%u elapsed_ms=%lld irq=%d",(unsigned)wake,
        (long long)((esp_timer_get_time()-start)/1000),read_pico_ioe_int_level());
    return wake;
}

app_wake_source_t app_light_sleep_wait(sc7a20h_handle_t acc) {
    return app_light_sleep_wait_timed(acc, 0);
}

static void lock_restore_key_wake(void) {
    (void)esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    esp_err_t err=metalio_restore_key_io();
    read_pico_pmu_keys_resume();
    if(err!=ESP_OK) ESP_LOGE(TAG,"S31 sleep input restore: %s",esp_err_to_name(err));
}

static bool lock_prepare_key_wake(bool *key_seen) {
    if (key_seen) *key_seen = false;
    if(read_pico_pmu_keys_pause()!=ESP_OK) return false;
    esp_err_t err=metalio_prepare_key_wake();
    bool idle=false;
    // 对齐原厂 WaitIntLineHigh 的有界等待；确认电源键和共享低有效线已释放。
    // Follow the vendor bounded WaitIntLineHigh check; confirm key and shared active-low IRQ release.
    for(unsigned tries=0;err==ESP_OK && tries<30;tries++) {
        uint16_t inputs;
        err=metalio_io_read(&inputs);
        if(err==ESP_OK && !(inputs&(1u<<15))) {
            if (key_seen) *key_seen = true;
            break;
        }
        if(err==ESP_OK && (inputs&(1u<<15)) && read_pico_ioe_int_level()!=0) { idle=true; break; }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if(idle) {
        err=esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
        if(err==ESP_OK) err=esp_sleep_enable_ext1_wakeup_io(1ULL<<READ_PICO_IOE_INT_GPIO,ESP_EXT1_WAKEUP_ANY_LOW);
    }
    if(err==ESP_OK && idle) return true;
    ESP_LOGW(TAG,"S31 deep sleep deferred: shared IRQ=%d result=%s",read_pico_ioe_int_level(),esp_err_to_name(err));
    lock_restore_key_wake();
    return false;
}

// 中文：按官方 power_hw 的顺序执行；保留PSRAM/排版/字体缓存，定时唤醒不解锁或点灯。
// English: Follow vendor power_hw ordering; timer wakes retain RAM/layout/font caches and never unlock/light.
// 维护切片不跨越十分钟交接点；定时到达只恢复外设，不作为解锁动作。
// Maintenance slices cannot overrun the ten-minute handoff; a deadline restores peripherals, never unlocks.
static uint64_t lock_light_sleep_slice_us(int64_t wake_by) {
    int64_t max_slice = INT64_C(60000000);
    if(lock_clock_active()) {
        struct tm tm_now = {0};
        int interval = lock_clock_local_tm(&tm_now, NULL, NULL) ? lock_clock_interval_minutes(&tm_now) : 1;
        int64_t period_s = (int64_t)interval * 60;
        int64_t secs_left = period_s - (((int64_t)time(NULL) + 8 * 3600) % period_s);
        if(secs_left <= 0 || secs_left > period_s) secs_left = period_s;
        max_slice = secs_left * INT64_C(1000000) + INT64_C(150000);
    }
    int64_t remaining = wake_by ? wake_by - esp_timer_get_time() : max_slice;
    if(remaining < 1) return 1;
    int64_t slice = remaining < max_slice ? remaining : max_slice;
    return slice < 1 ? 1 : (uint64_t)slice;
}
// TF/字体已同步关闭且电源轨仍停放时直接断电，不先恢复LCD/TF/前光。
// With media already closed/synced and rails parked, power off without reviving LCD/SD/light.
static esp_err_t lock_power_off_parked(void) {
    esp_err_t rtc=app_sync_time_to_pmu();
    if(rtc!=ESP_OK && rtc!=ESP_ERR_INVALID_STATE) {
        vTaskDelay(pdMS_TO_TICKS(20));rtc=app_sync_time_to_pmu();
    }
    if(rtc!=ESP_OK) ESP_LOGW(TAG,"S31 parked off RTC: %s; keep existing time",esp_err_to_name(rtc));
    if(metalio_usb_blocks_sleep() || metalio_confirm_power_key())return ESP_ERR_INVALID_STATE;
    read_pico_pmu_stats_flush();
    metalio_frontlight(0,50);
    metalio_poweroff();
    vTaskDelay(pdMS_TO_TICKS(1000));
    return ESP_ERR_TIMEOUT; // 实际断电不返回。/ An actual power cut never returns.
}
static bool lock_confirm_ext1_power_wake(void) {
    uint16_t inputs = 0xffff;
    if (metalio_io_read(&inputs) != ESP_OK) return false;
    if (!(inputs & (1u << 15))) return true;
    // 快按已在唤醒前松手时，读 IO 输入若同时清除了 TCA9555 锁存的 INT，即确认为真实电源键短按。
    return read_pico_ioe_int_level() != 0;
}
static bool lock_check_shared_irq_wake(bool *key_irq, bool *power_confirmed) {
    if (read_pico_ioe_int_level() != 0) return false;
    if (metalio_confirm_power_key()) {
        *power_confirmed = true;
        *key_irq = true;
    }
    return true;
}
static esp_err_t lock_light_sleep_once(sc7a20h_handle_t acc,cst836u_handle_t touch,bool *key_wake,int64_t wake_by,bool off_at_deadline) {
    *key_wake=false;
    if (!touch || metalio_usb_blocks_sleep() || usb_storage_active() || pico_online_busy())
        return ESP_ERR_INVALID_STATE;
    read_pico_sd_info_t info={0};
    // 挂载/写卡事务仍需等待；无卡或已挂载失败不等于有活动I/O。
    // Defer active mount/write transactions; absent or failed media is not active IO.
    esp_err_t media_state=read_pico_sd_get_info(&info);
    if(media_state==ESP_ERR_NOT_FINISHED || (media_state!=ESP_OK && info.mounted)) return media_state;
    bool touch_asleep=false,sd_closed=false,lcd_stopped=false,keys_ready=false,rails_cut=false,pins_prepared=false;
    uint16_t saved_rails=0;
    bool key_irq=false,power_confirmed=false;
    s_lock_io_no_media=!info.mounted && !s_lock_io_pending;
    s_lock_io_pending=true;
    esp_err_t err=book_suspend_io();
    if(err==ESP_OK) err=ttf_font_suspend_io();
    if(err==ESP_OK) {
        err=cst836u_set_mode(touch,CST836U_MODE_DEEPSLEEP);
        touch_asleep=err==ESP_OK;
    }
    if(err==ESP_OK) { err=read_pico_sd_sync(); sd_closed=err==ESP_OK; }
    if(err==ESP_OK) {
        metalio_haptic_stop();
        metalio_frontlight(0,50);
        epd_poweroff();
        vTaskDelay(pdMS_TO_TICKS(120));
        epd_lcd_deinit(); lcd_stopped=true;
        pins_prepared=true;
        err=metalio_prepare_light_sleep_pins();
        if(err==ESP_OK && acc) err=sc7a20h_shared_irq_idle(acc);
    }
    // SD/屏总线准备期间仍由正常按键任务采样，不吞掉这段时间的新短按。
    // Keep clicks sampled during SD/panel preparation instead of masking them away.
    if(err==ESP_OK && lock_take_key_wakeup()) {
        *key_wake=true; err=ESP_ERR_INVALID_STATE;
    }
    if(err==ESP_OK) {
        bool prepare_key_seen = false;
        keys_ready = lock_prepare_key_wake(&prepare_key_seen);
        if(!keys_ready) {
            if (prepare_key_seen) {
                if (app_settings_wake_presses() == 1) {
                    *key_wake = true;
                } else {
                    read_pico_pmu_latch_power_wakeup();
                    if (lock_take_key_wakeup()) *key_wake = true;
                }
            }
            err=ESP_ERR_INVALID_STATE;
        }
    }
    if(err==ESP_OK) err=esp_sleep_enable_timer_wakeup(lock_light_sleep_slice_us(wake_by));
    if(err==ESP_OK && metalio_usb_blocks_sleep()) err=ESP_ERR_INVALID_STATE;
    if(err==ESP_OK) {
        rails_cut=true; err=metalio_sleep_cut_rails(&saved_rails);
    }
    if(err==ESP_OK) {
        err=metalio_hold_for_light_sleep();
    }
    if(err==ESP_OK) {
        ESP_LOGI(TAG,"S31 light sleep: slice<=60s; handles paused, RAM/font/index retained");
        unsigned maintenance=0;
        for(;;) {
            if(wake_by && esp_timer_get_time()>=wake_by) break;
            err=metalio_light_sleep_start();
            if(err!=ESP_OK) break;
            uint32_t causes=esp_sleep_get_wakeup_causes();
            key_irq=(causes & (1u<<ESP_SLEEP_WAKEUP_EXT1))!=0;
            // 恢复方向和慢挂卡之前验证P17；定时/USB/共享线毛刺不能补造解锁事件。
            // Verify P17 before direction/media restoration; timers, USB and shared-line glitches cannot synthesize unlocks.
            if(key_irq)power_confirmed=lock_confirm_ext1_power_wake();
            if(key_irq || !(causes & (1u<<ESP_SLEEP_WAKEUP_TIMER)) ||
                (wake_by && esp_timer_get_time()>=wake_by)) break;
            // 定时切片仅检查USB和共享唤醒线；保持TF/字体/LCD和电源轨关闭。
            // Timer slices check USB and the shared wake line with media/LCD/rails still suspended.
            ++maintenance;
            if(metalio_usb_blocks_sleep() || lock_check_shared_irq_wake(&key_irq, &power_confirmed)) break;
            vTaskDelay(pdMS_TO_TICKS(30));
            if(lock_check_shared_irq_wake(&key_irq, &power_confirmed)) break;
            if(lock_clock_active()&&(!wake_by||esp_timer_get_time()<wake_by)) {
                struct tm tm_now = {0};
                int64_t min_now = -1;
                if(lock_clock_local_tm(&tm_now,&min_now,NULL)&&lock_clock_refresh_due(min_now,&tm_now)) {
                    metalio_release_light_sleep_pins();
                    bool rails_ok = (metalio_sleep_restore_rails(saved_rails) == ESP_OK);
                    if (rails_ok && metalio_restore_key_io() == ESP_OK) {
                        vTaskDelay(pdMS_TO_TICKS(80));
                        metalio_frontlight(0, 50);
                        if (read_pico_pmu_ready()) (void)read_pico_pmu_poll();
                        read_pico_epd_restore_lcd();
                        epd_poweron();
                        (void)lock_clock_present_delta(s_lock_clock_hl);
                        epd_poweroff();
                        vTaskDelay(pdMS_TO_TICKS(120));
                        epd_lcd_deinit();
                        if (touch) (void)cst836u_set_mode(touch, CST836U_MODE_DEEPSLEEP);
                        if (acc) (void)sc7a20h_shared_irq_idle(acc);
                    }
                    metalio_prepare_light_sleep_pins();
                    esp_err_t kw_err = metalio_prepare_key_wake();
                    bool irq_idle = false;
                    for (unsigned tries = 0; kw_err == ESP_OK && tries < 30; ++tries) {
                        uint16_t inputs = 0xffff;
                        kw_err = metalio_io_read(&inputs);
                        if (kw_err == ESP_OK && !(inputs & (1u << 15))) {
                            key_irq = true;
                            power_confirmed = true;
                            break;
                        }
                        if (kw_err == ESP_OK && (inputs & (1u << 15)) && read_pico_ioe_int_level() != 0) {
                            irq_idle = true;
                            break;
                        }
                        vTaskDelay(pdMS_TO_TICKS(20));
                    }
                    uint16_t ignored_rails = 0;
                    (void)metalio_sleep_cut_rails(&ignored_rails);
                    (void)metalio_hold_for_light_sleep();
                    bool irq_stuck = false;
                    if (!key_irq && kw_err == ESP_OK && irq_idle && read_pico_ioe_int_level() == 0) {
                        if (lock_confirm_ext1_power_wake()) {
                            key_irq = true;
                            power_confirmed = true;
                        } else {
                            irq_stuck = (read_pico_ioe_int_level() == 0);
                        }
                    }
                    if (key_irq || kw_err != ESP_OK || !irq_idle || irq_stuck || metalio_usb_blocks_sleep()) {
                        if (!key_irq) {
                            ESP_LOGW(TAG, "S31 clock re-sleep exit kw=%s irq_idle=%u irq_stuck=%u",
                                     esp_err_to_name(kw_err), (unsigned)irq_idle, (unsigned)irq_stuck);
                        }
                        break;
                    }
                }
            }
            err=esp_sleep_enable_timer_wakeup(lock_light_sleep_slice_us(wake_by));
            if(err!=ESP_OK) break;
        }
        ESP_LOGI(TAG,"S31 light wake: maintenance=%u ext1=%u power_confirmed=%u result=%s",
            maintenance,(unsigned)key_irq,(unsigned)power_confirmed,esp_err_to_name(err));
    }
    if(err==ESP_OK && off_at_deadline && wake_by && esp_timer_get_time()>=wake_by &&
       sd_closed && rails_cut && pins_prepared && keys_ready && !key_irq && !metalio_usb_blocks_sleep()) {
        power_confirmed=metalio_confirm_power_key();
        if(power_confirmed)key_irq=true;
        else {
            err=lock_power_off_parked();
            // 断电未完成才恢复外设，仍保持锁屏；交接期间的新按键继续保留。
            // Only a failed cut restores peripherals, retaining the lock and new physical input.
            power_confirmed=metalio_confirm_power_key();
            if(power_confirmed)key_irq=true;
        }
    }
    if(pins_prepared) metalio_release_light_sleep_pins();
    (void)esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    if(rails_cut) {
        esp_err_t restore=metalio_sleep_restore_rails(saved_rails);
        if(err==ESP_OK) err=restore;
        metalio_frontlight(0,50);
    }
    if(keys_ready) {
        lock_restore_key_wake();
        // 只补记已确认且在恢复期间松开的真实按键；共享IRQ本身不提供解锁授权。
        // Retain only a confirmed press released during restoration; a shared IRQ alone cannot authorize unlock.
        if(power_confirmed) read_pico_pmu_latch_power_wakeup();
    }
    const int64_t restore_at=esp_timer_get_time();
    if(sd_closed) (void)read_pico_sd_remount();
    if(lcd_stopped) read_pico_epd_restore_lcd();
    if(touch_asleep) {
        esp_err_t restore=cst836u_wake(touch);
        if(err==ESP_OK) err=restore;
    }
    metalio_haptic_resume();
    // 恢复输入先于TF；正常卡短暂等待，慢卡由已有主循环重试，不阻塞解锁十五秒。
    // Restore input before TF; briefly allow normal media, then let the main loop retry slow media.
    esp_err_t restored_io=lock_resume_media_io(500);
    if(restored_io!=ESP_OK)
        ESP_LOGW(TAG,"S31 wake media pending: %s",esp_err_to_name(restored_io));
    ESP_LOGI(TAG,"S31 wake peripherals_ms=%lld media=%s",
        (long long)((esp_timer_get_time()-restore_at)/1000),esp_err_to_name(restored_io));
    // 单击模式下已确认的 EXT1 电源键唤醒直接解锁；双击模式仍须收齐两次短按。
    if(key_irq){
        if(power_confirmed && app_settings_wake_presses()==1) {
            read_pico_pmu_drain_events();
            *key_wake=true;
        } else if(lock_take_key_wakeup()) {
            *key_wake=true;
        } else if(err==ESP_OK) {
            err=ESP_ERR_INVALID_STATE;
        }
    }
    // 恢复失败仍保持锁屏；仅真正的电源键可交给PIN/解锁逻辑。
    // Restore failure retains the lock; only a real power wake reaches PIN/unlock handling.
    ESP_LOGI(TAG,"S31 light restore: result=%s power_wake=%u",esp_err_to_name(err),*key_wake);
    return err;
}

// 关机只关闭文件，不切换/重载字体；硬件交接失败时仍恢复同一字体与锁屏。
// Power-off closes handles without selecting/loading fonts; a failed handoff restores the same face and lock.
static esp_err_t lock_power_off(void) {
    esp_err_t rtc=app_sync_time_to_pmu();
    if(rtc!=ESP_OK && rtc!=ESP_ERR_INVALID_STATE) {
        vTaskDelay(pdMS_TO_TICKS(20));
        rtc=app_sync_time_to_pmu();
    }
    if(rtc!=ESP_OK) ESP_LOGW(TAG,"S31 power-off RTC sync: %s; retain existing RTC time",esp_err_to_name(rtc));
    read_pico_sd_info_t info={0};
    (void)read_pico_sd_get_info(&info);
    if(!s_lock_io_pending)s_lock_io_no_media=!info.mounted;
    s_lock_io_pending=true;
    esp_err_t err=book_suspend_io();
    if(err==ESP_OK)err=ttf_font_suspend_io();
    bool sd_closed=false;
    if(err==ESP_OK) { err=read_pico_sd_sync();sd_closed=err==ESP_OK; }
    bool keys_paused=false;
    if(err==ESP_OK) {
        err=read_pico_pmu_keys_pause();
        keys_paused=err==ESP_OK;
    }
    if(err==ESP_OK) {
        read_pico_pmu_stats_flush();
        metalio_haptic_stop();
        metalio_frontlight(0,50);epd_poweroff();
        metalio_poweroff();
        vTaskDelay(pdMS_TO_TICKS(1000));
        err=ESP_ERR_TIMEOUT;
    }
    if(keys_paused)read_pico_pmu_keys_resume();
    if(sd_closed)(void)read_pico_sd_remount();
    (void)lock_resume_media_io(500);
    metalio_haptic_resume();
    return err;
}

esp_err_t app_enter_host_sleep(app_sleep_mode_t mode) {
    if (!(book_cover_jobs_quiesce(2000) && ui_avatar_quiesce(2000))) return ESP_ERR_NOT_FINISHED;
    if (mode != APP_SLEEP_OFF && mode != APP_SLEEP_DEEP) return ESP_ERR_INVALID_ARG;
    if (mode == APP_SLEEP_DEEP && metalio_usb_blocks_sleep()) return ESP_ERR_INVALID_STATE;
    if (pico_online_busy() || !read_pico_transfer_pause_for_sleep()) return ESP_ERR_NOT_FINISHED;
    // 锁屏调用方已经持有无线暂停；失败时不能擅自恢复其会话。
    // An active lock owns the radio pause; failed deep admission must not release that ownership.
    bool restore_radios=s_lock_sleep_touch==NULL;
    esp_err_t err = ble_pt_suspend_for_sleep();
    if (err != ESP_OK) { if(restore_radios) read_pico_transfer_resume_after_sleep(); return err; }
    if(mode==APP_SLEEP_OFF) {
        err=lock_power_off();
        if(restore_radios) { ble_pt_resume_after_sleep(); read_pico_transfer_resume_after_sleep(); }
        return err;
    }
    if (mode == APP_SLEEP_DEEP && !lock_prepare_key_wake(NULL)) {
        if(restore_radios) { ble_pt_resume_after_sleep(); read_pico_transfer_resume_after_sleep(); }
        return ESP_ERR_INVALID_STATE;
    }
    (void)app_sync_time_to_pmu();
    app_lock_font_t saved_font = {0};
    app_font_begin_lock(&saved_font);
    (void)ttf_font_open_builtin();
    if(mode==APP_SLEEP_DEEP) {
        s_lock_io_pending=true;
        err=ttf_font_suspend_io();
    }
    if(err==ESP_OK) err = read_pico_sd_sync();
    if (err != ESP_OK) {
        if (mode == APP_SLEEP_DEEP) {
            lock_restore_key_wake();
            (void)lock_resume_media_io(15000);
        }
        app_font_end_lock(&saved_font);
        if(restore_radios) { ble_pt_resume_after_sleep(); read_pico_transfer_resume_after_sleep(); }
        return err;
    }
    metalio_frontlight(0, 50); epd_poweroff();
    if (mode == APP_SLEEP_DEEP) {
        // 复用已验证的原厂浅睡断轨/总线准备，避免仅停CPU而外设仍带电。
        // Reuse validated vendor light-sleep rails/bus preparation so peripherals are parked as well as the CPU.
        bool pins_prepared=false,rails_cut=false,touch_asleep=false;
        uint16_t saved_rails=0;
        if(s_lock_sleep_touch) {
            err=cst836u_set_mode(s_lock_sleep_touch,CST836U_MODE_DEEPSLEEP);
            touch_asleep=err==ESP_OK;
        }
        epd_lcd_deinit();
        if(err==ESP_OK) { pins_prepared=true;err=metalio_prepare_light_sleep_pins(); }
        if(err==ESP_OK && (metalio_usb_blocks_sleep() || read_pico_ioe_int_level()==0)) err=ESP_ERR_INVALID_STATE;
        if(err==ESP_OK) { rails_cut=true;err=metalio_sleep_cut_rails(&saved_rails); }
        if(err==ESP_OK) {
            read_pico_pmu_stats_flush();
            metalio_hold_for_deep_sleep();
            esp_deep_sleep_start();
        }
        if(pins_prepared) metalio_release_light_sleep_pins();
        if(rails_cut) (void)metalio_sleep_restore_rails(saved_rails);
        metalio_frontlight(0,50);
        lock_restore_key_wake();
        (void)read_pico_sd_remount();
        (void)lock_resume_media_io(15000);
        read_pico_epd_restore_lcd();
        if(touch_asleep) (void)cst836u_wake(s_lock_sleep_touch);
        app_font_end_lock(&saved_font);
        metalio_haptic_resume();
        if(restore_radios) { ble_pt_resume_after_sleep(); read_pico_transfer_resume_after_sleep(); }
        return err;
    }
    return ESP_ERR_INVALID_STATE;
}

esp_err_t app_sync_time_to_pmu(void) {
    time_t now = time(NULL);
    if (now < 946684800 || now > 4102444799U) {
        ESP_LOGW(TAG, "skip PMU time sync: system clock invalid");
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t seconds = (uint32_t)now;
    uint8_t payload[4] = {
        (uint8_t)(seconds & 0xff),
        (uint8_t)((seconds >> 8) & 0xff),
        (uint8_t)((seconds >> 16) & 0xff),
        (uint8_t)((seconds >> 24) & 0xff),
    };
    esp_err_t err = read_pico_pmu_cmd(PMU_CMD_TIME_SYNC, payload, sizeof(payload));
    ESP_LOGI(TAG, "PMU time sync before power action: %s", esp_err_to_name(err));
    return err;
}

void app_restart_host(void) {
    (void)app_sync_time_to_pmu();
    read_pico_pmu_stats_flush();
    ttf_font_open_builtin(); (void)read_pico_sd_sync();
    metalio_haptic_stop(); metalio_frontlight(0,50); epd_poweroff(); esp_restart();
}

static bool s_download_active;
static void download_trace(const char *stage,bool first) {
    char state[256];metalio_usb_describe(state,sizeof(state));
    ESP_LOGI(TAG,"USB download %s: %s",stage,state);
    // 只记录本次准备过程，覆盖旧记录，不在滑动/常规轮询中写卡。
    // Keep one bounded preparation trace; no writes during normal polling or dragging.
    (void)mkdir("/sdcard/.metalio_s31",0777);
    FILE *log=fopen("/sdcard/.metalio_s31/usb-download.log",first?"w":"a");
    if (log) {
        fprintf(log,"%s %s %s\n",esp_app_get_description()->version,stage,state);
        (void)fclose(log);
    }
}
bool app_download_active(void) { return s_download_active; }
void app_cancel_download(void) {
    if (!s_download_active) return;
    metalio_download_cancel();
    s_download_active=false;
    ble_pt_resume_after_sleep();
    read_pico_transfer_resume_after_sleep();
}
esp_err_t app_enter_download(void) {
    if (usb_storage_active()) return ESP_ERR_INVALID_STATE;
    if (s_download_active) {
        download_trace("before_recover",true);
        esp_err_t retry=metalio_request_download();
        download_trace(retry==ESP_OK?"waiting_host":"recovery_failed",false);
        if (retry!=ESP_OK) app_cancel_download();
        return retry;
    }
    if (!(book_cover_jobs_quiesce(2000) && ui_avatar_quiesce(2000))) return ESP_ERR_NOT_FINISHED;
    if (!read_pico_transfer_pause_for_sleep()) return ESP_ERR_NOT_FINISHED;
    esp_err_t err=ble_pt_suspend_for_sleep();
    if (err!=ESP_OK) { read_pico_transfer_resume_after_sleep(); return err; }
    download_trace("before_prepare",true);
    err=metalio_download_prepare();
    if (err!=ESP_OK) {
        ble_pt_resume_after_sleep(); read_pico_transfer_resume_after_sleep(); return err;
    }
    (void)app_sync_time_to_pmu();
    // 保持TF/字体/LCD和调度器，由电脑使用官方USJ控制线进入ROM；等待时仍可返回退出。
    // Retain TF/fonts/LCD and scheduling; the host enters ROM via official USJ control lines. Cancel stays usable.
    err=metalio_request_download();
    if (err!=ESP_OK) {
        download_trace("recovery_failed",false);
        metalio_download_cancel();
        ble_pt_resume_after_sleep(); read_pico_transfer_resume_after_sleep();
        return err;
    }
    s_download_active=true;
    download_trace("waiting_host",false);
    return ESP_OK;
}

static void lock_wait_for_unlock(sc7a20h_handle_t acc) {
    (void)acc;
    for(;;) {
        app_wake_source_t wake=app_light_sleep_wait_timed(NULL,APP_LOCK_IDLE_TIMEOUT_MS);
        if(wake==APP_WAKE_KEY || wake==APP_WAKE_PICKUP) return;
        // 超时不能触发重启或解锁；稳定性版继续保留当前锁屏内存。
        // A timeout cannot reboot or unlock; retain the current lock context in this stability build.
    }
}

bool lock_pin_grace_active(void) {
    if(!lock_pin_enabled() || !lock_pin_available() || !app_settings_pin_grace_minutes())return false;
    const time_t now=time(NULL);
    const uint32_t locked_at=app_settings_pin_locked_at();
    if(now<1704067200 || now>4102444799LL || locked_at<1704067200 || (uint64_t)now<locked_at)return false;
    return (uint64_t)now-locked_at<(uint64_t)app_settings_pin_grace_minutes()*60u;
}

void enter_lock_and_sleep(
    EpdiyHighlevelState* hl, int64_t* ignore_until_ms, sc7a20h_handle_t acc, cst836u_handle_t touch,
    bool reader_background
) {
    const int64_t lock_at = esp_timer_get_time();
    // 先灭灯并消费本次锁屏动作；后续生成/推屏期间的新短按必须保留给唤醒。
    // Turn the lamp off and consume the initiating action before composition; retain later wake presses.
    metalio_frontlight(0, 50);
    if (!s_lock_feedback_started) read_pico_pmu_drain_events();
    s_lock_feedback_started = false;
    // Refuse to interrupt an active upload. The caller repaints its page when
    // this function returns, and the user can lock again after the transfer.
    bool radio_paused = read_pico_transfer_pause_for_sleep();
    const int64_t transfer_at = esp_timer_get_time();
    if (!radio_paused) {
        metalio_frontlight_restore();
        pico_boot_clear_resume();
        ESP_LOGW(TAG, "lock postponed while transfer is busy");
        return;
    }
    if (ble_pt_suspend_for_sleep()!=ESP_OK) {
        read_pico_transfer_resume_after_sleep();
        metalio_frontlight_restore();
        pico_boot_clear_resume();
        ESP_LOGW(TAG,"S31 lock postponed: BLE shutdown failed"); return;
    }
    const int64_t radio_at = esp_timer_get_time();
    uint8_t* framebuffer = epd_hl_get_framebuffer(hl);
    // 仅清目标内存，旧页面在拼贴准备期间仍留在屏幕；不提前清白物理面板。
    // Clear only target memory; retain the old physical page until the complete collage is ready.
    epd_poweroff();
    uint8_t lock_style = app_settings_lock_style();
    // 壁纸先在内存准备完整画面，再从真实back一次全像素GC48；不提前推白，也不伪造白底历史。
    // 票根/拼贴保留既有擦白；透明PNG仍先从最后成功帧合成，再由图片出口清理物理旧态。
    // Prepare wallpaper in memory and present once with full-pixel GC48 from actual back history.
    // Retain ticket/collage whitening and transparent-PNG composition/optical cleanup.
    if (lock_style == 0 || lock_style == 2) guard_draw_result(hl, update_display_white(hl));
    s_lock_frame_cached=false;
    // 透明书封以最后成功推屏的真实参考作为底图，不取未显示的目标。
    // Overlay the last successfully presented reference, never an uncommitted target.
    if(lock_style==3)memcpy(framebuffer,hl->back_fb,(size_t)epd_width()*epd_height()/2);
    else epd_hl_set_all_white(hl);
    bool ticket = lock_style == 0;
    bool system_lock = ticket || lock_style == 2 || lock_pin_enabled();
    app_lock_font_t lock_font = {0};
    if (system_lock) app_font_begin_lock(&lock_font);
    // 阅读票根独占锁屏画布：始终先画最近书籍封面，再叠票根；自定义壁纸只属于壁纸模式。
    // Ticket mode owns the lock canvas: book cover first, ticket on top. Custom wallpaper is wallpaper-only.
    bool lock_drawn = ticket
        ? book_ticket_draw(framebuffer, reader_background)
        : lock_style == 2 ? book_lock_collage_prepare(framebuffer) :
          lock_style == 3 ? book_lock_bookmark_draw(framebuffer,app_settings_bookmark_path()) :
          lock_style == 4 ? draw_lock_clock_full(framebuffer) : draw_wallpaper(framebuffer);
    if (!lock_drawn) {
        ui_lock_fallback_draw(framebuffer);
    }
    const int64_t draw_at = esp_timer_get_time();
    enum EpdDrawError result = lock_present_art(hl,lock_style);
    if (result != EPD_DRAW_SUCCESS) {
        guard_draw_result(hl, result);
        result = lock_present_art(hl,lock_style);
    }
    const int64_t presented_at = esp_timer_get_time();
    ESP_LOGI(TAG, "S31 lock style=%u GC48 result=%d transfer_ms=%lld ble_ms=%lld prepare_ms=%lld push_ms=%lld visible_ms=%lld", lock_style,
        (int)result, (long long)((transfer_at - lock_at) / 1000),
        (long long)((radio_at - transfer_at) / 1000), (long long)((draw_at - radio_at) / 1000),
        (long long)((presented_at - draw_at) / 1000), (long long)((presented_at - lock_at) / 1000));
    if (result != EPD_DRAW_SUCCESS && !lock_pin_enabled()) {
        // 推屏失败不宣布锁屏完成；恢复本页与灯光，允许再次尝试。
        // A failed presentation does not enter sleep; restore the page and lamp for another attempt.
        epd_poweroff();
        if (system_lock) app_font_end_lock(&lock_font);
        read_pico_transfer_resume_after_sleep();
        ble_pt_resume_after_sleep();
        metalio_frontlight_restore();
        pico_boot_clear_resume();
        return;
    }
    // 中文：只缓存成功显示的完整锁屏，必须在密码层覆盖前提交。
    // English: Commit only successfully presented lock art, before the PIN overlay.
    if (lock_drawn && result == EPD_DRAW_SUCCESS) {
        if (lock_style == 2) book_lock_collage_cache_commit(framebuffer);
        if (lock_style == 1) ui_wallpaper_cache_commit(framebuffer);
        s_lock_frame_cached=lock_screen_save(framebuffer);
    }
    // 密码启用时即使显示失败也保持验证边界，绝不回到未验证页面。
    // A display failure must never return an unauthenticated page when the PIN is enabled.
    // 锁屏按所选策略定时或直接硬件关机；始终保留锁图、密码和阅读检查点。
    // Apply the selected timed/immediate hardware-off policy, retaining artwork, PIN and reader checkpoints.
    ESP_LOGI(TAG, "lock LIGHT");
    epd_poweroff();
    s_lock_sleep_touch=touch;
    s_lock_clock_hl=hl;
    lock_hint_begin(hl);
    if(lock_pin_enabled()) {
        time_t now=time(NULL);
        app_settings_record_pin_lock(now>=1704067200 && now<=4102444799LL?(uint32_t)now:0);
        lock_screen_authenticate(hl,touch,acc,false);
    }
    else lock_wait_for_unlock(acc);
    lock_hint_end();
    s_lock_clock_hl=NULL;
    memset(s_lock_clock_digits, '-', sizeof(s_lock_clock_digits));
    s_lock_clock_entered_us=0;
    s_lock_clock_retry_us=0;
    s_lock_sleep_touch=NULL;
    s_lock_deep_ready=false;s_lock_frame_cached=false;
    pico_boot_clear_resume();
    (void)lock_resume_media_io(0);
    if (system_lock) app_font_end_lock(&lock_font);
    read_pico_transfer_resume_after_sleep();
    ble_pt_resume_after_sleep();

    // 仅清目标画布，保留面板和真实参考帧；当前页接着单次重绘，无额外白屏。
    // Clear only the target canvas, retaining panel/reference history for the next page presentation.
    read_pico_pmu_drain_events();
    epd_hl_set_all_white(hl);
    read_pico_pmu_drain_events();
    if (ignore_until_ms) {
        *ignore_until_ms = esp_timer_get_time() / 1000 + APP_LOCK_IGNORE_BOOT_MS;
    }
    ESP_LOGI(TAG, "unlocked");
}

void app_lock_boot_gate(EpdiyHighlevelState *hl, cst836u_handle_t touch, sc7a20h_handle_t acc) {
    s_lock_sleep_touch=touch;
    s_lock_clock_hl=hl;
    lock_hint_begin(hl);
    s_boot_lock_draw=true;
    lock_resume_service();
    if (!lock_pin_enabled()) {
        if(pico_boot_has_resume() || pico_boot_lock_pending()) {
            pico_boot_ready();pico_boot_hold_resume();
            // 硬件上电且（采样到电源键按下 或 无密码+单击解锁模式）就直接恢复，不再走短按门禁；
            // 其他复位（软件复位、未确认的深睡唤醒）、双击模式及密码验证不受影响。
            // A hardware power-on with a confirmed power-key press, or in single-press/no-PIN mode
            // (so a quick power-on tap released before HW init doesn't require a second press),
            // restores directly; other resets, double-click mode, and PIN verification keep the gate.
            const bool direct_poweron = (s_boot_power_on &&
                (metalio_boot_power_key() || app_settings_wake_presses() == 1)) ||
                (s_boot_power_wake && app_settings_wake_presses() == 1);
            ESP_LOGI(TAG, "boot gate power_on=%u deep_wake=%u boot_key=%u presses=%u direct=%u",
                     (unsigned)s_boot_power_on, (unsigned)s_boot_power_wake,
                     (unsigned)metalio_boot_power_key(), (unsigned)app_settings_wake_presses(),
                     (unsigned)direct_poweron);
            if (!direct_poweron) {
                // 深睡的已确认单击沿用本次唤醒，不要求用户再按一次。/ Consume the confirmed single deep-wake key without requiring another press.
                if(s_boot_power_wake && metalio_boot_power_key() && app_settings_wake_presses()==1)
                    read_pico_pmu_latch_power_wakeup();
                lock_wait_for_unlock(NULL);
            }
        }
        lock_hint_end();
        s_lock_clock_hl=NULL;
        memset(s_lock_clock_digits, '-', sizeof(s_lock_clock_digits));
        s_lock_clock_entered_us=0;
        s_lock_clock_retry_us=0;
        s_lock_sleep_touch=NULL;
        (void)lock_resume_media_io(0);
        (void)app_lock_resume_frame(NULL);
        // 异常启动不自动续读，但真实解锁后可以消费已保留的锁定标记。
        // Abnormal startup cannot resume books, but verified unlock can consume the retained lock marker.
        if(pico_boot_lock_pending() && !pico_boot_has_resume())pico_boot_clear_resume();
        return;
    }
    // 卡挂载有界等待仅为了字体/锁屏图；没有卡仍必须验证。
    // Bound mount waiting for the face/art only; absent media still requires authentication.
    read_pico_sd_info_t info;
    for (unsigned i = 0; i < 150 && read_pico_sd_get_info(&info) == ESP_ERR_NOT_FINISHED; ++i)
        vTaskDelay(pdMS_TO_TICKS(20));
    app_lock_font_t saved; app_font_begin_lock(&saved);
    uint8_t *fb = epd_hl_get_framebuffer(hl);
    if (!lock_screen_restore(fb)) {
        if(app_settings_lock_style()==3)memset(fb,255,(size_t)epd_width()*epd_height()/2);
        bool drawn = app_settings_lock_style() == 0 ? book_ticket_draw(fb, false) :
            app_settings_lock_style() == 2 ? book_lock_collage_prepare(fb) :
            app_settings_lock_style() == 3 ? book_lock_bookmark_draw(fb,app_settings_bookmark_path()) :
            app_settings_lock_style() == 4 ? draw_lock_clock_full(fb) : draw_wallpaper(fb);
        if (!drawn) ui_lock_fallback_draw(fb);
        enum EpdDrawError result=lock_present_art(hl,app_settings_lock_style());
        guard_draw_result(hl,result);epd_poweroff();
        if(drawn && result==EPD_DRAW_SUCCESS)(void)lock_screen_save(fb);
    }
    lock_screen_authenticate(hl, touch, acc, true);
    lock_hint_end();
    s_lock_clock_hl=NULL;
    memset(s_lock_clock_digits, '-', sizeof(s_lock_clock_digits));
    s_lock_clock_entered_us=0;
    s_lock_clock_retry_us=0;
    s_lock_sleep_touch=NULL;
    (void)lock_resume_media_io(0);
    (void)app_lock_resume_frame(NULL);
    app_font_end_lock(&saved);
    if(pico_boot_lock_pending() && !pico_boot_has_resume())pico_boot_clear_resume();
}
