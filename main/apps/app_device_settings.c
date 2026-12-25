/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：分组设置页；网络短时对时后 PMU 持续走时，开机恢复系统时钟。
 * English: Grouped settings; temporary WiFi sync seeds the PMU, whose RTC restores time at boot.
 * 用户修订：设置列表滑动仅差分刷新内容，滑动过程中不周期插入黑白清屏。
 * User revision: settings lists scroll with content-only differentials and no periodic black/white wipe during swipes.
 * 用户授权新输入法：资料卡和签名共用九宫格/全键盘及离线词语候选，保存仍由设置页负责。
 * Authorized keyboard revision: profile and signature share T9/QWERTY and offline phrases; this page still owns saving.
 * 用户修订：资料卡与签名输入只画变化区域，不因输入次数触发整屏黑白清屏。
 * User revision: profile/signature input paints changed regions without whole-screen wipes based on typing counts.
 * 用户修订：快刷说明标注棋盘格亚克力，普通与水波纹继续保留灰阶；三种主页面刷新模式均固定底栏。
 * User revision: the fast-mode description identifies checkerboard acrylic; ordinary/water keep grays and all main-screen modes retain navigation.
 * 用户修订：联网升级先画反馈再启动任务；进度只追加黑色段，不擦除已完成段，不累计整页清屏。升级前释放不在显示的封面缓存。
 * User revision: present feedback before starting online work; append black progress without erasing completed segments or counting page cleanup. Release off-screen cover caches before updating.
 * 用户确认：字号并入系统字体并预览；选择字体后询问同步阅读字体，设置按连接/显示/个性化/升级分组。
 * Approved revision: size and preview live with the UI face; ask before syncing the reading face, and group connection/display/personalization/maintenance.
 * 用户修订：设置题头与列表周围留白保持纯白，普通主页切入/周期整理复用书架同轮分区输出；题头柔和，内容白像素只向白擦除，灰阶保留。普通列表滑动使用柔和差分；手动全刷、离散滚动和快刷/水波纹节奏保持。
 * User revision: keep setting chrome/list whitespace white. Ordinary root entry/periodic cleanup reuse simultaneous shelf regions with soft chrome, directional white content and preserved grays. Scroll ordinary lists with soft differences; retain manual full refresh, discrete gestures and fast/ripple pacing.
 * 用户2026-10-20修订：设置二级页常驻灰底栏，内容止于底栏上方，返回清理和不可中断任务守卫保持。
 * User revision2026-10-20: settings children retain gray navigation; content stops above it, reusing back cleanup and noninterruptible-job guards.
 * S31用户修订：设置主列表内容规整为黑白并使用DU20，固定底栏不变；子页的字体/壁纸预览仍保留灰阶。
 * S31 user revision: normalize root settings content to BW and use DU20, retaining fixed navigation and gray font/wallpaper previews in subpages.
 * 用户撤回跟手滚动：三种主页模式统一恢复一次手势推进一段列表并差分刷新的原逻辑，无惯性、浅墨或停稳补刷。
 * User rollback: all main modes return to one discrete list step per gesture with differential updates, without inertia, light motion ink or idle restoration.
 * 用户2026-10-21修订：设置列表滚动保留文字抗锯齿和灰阶头像，撤掉书架额外四相补白，列表仍一次输出且不影响固定底栏。
 * User revision2026-10-21: keep AA text and gray avatars during list scrolls, omit the shelf's four added white phases, and retain one output with fixed navigation.
 */
#if KIIKO_BOARD_METALIO47
#include "app_content_open.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include "esp_heap_caps.h"
#include <dirent.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>

#include "app.h"
#include "app_content_open.h"
#include "app_registry.h"
#include "app_transfer_mode.h"
#include "settings.h"
#include "factory_reset.h"
#include "book_cover_jobs.h"
#if KIIKO_BOARD_METALIO47
#include "sleep.h"
#include "sd_recovery.h"
#else
#endif
#include "lock_pin_flow.h"
#include "ui_pinpad.h"
#include "book_lock_collage.h"
#include "book_lock_bookmark.h"
#include "boot_state.h"
#include "ble_page_turner.h"
#include "read_pico_pmu.h"
#include "read_pico_pmu_protocol.h"
#include "read_pico_transfer.h"
#include "esp_log.h"
#include "ttf_font.h"
#if KIIKO_BOARD_METALIO47
#include "font_filename.h"
#endif
#include "app_font_context.h"
#if KIIKO_BOARD_METALIO47
#include "ui_online_fonts.h"
static ui_online_fonts_t s_online_fonts;
#endif
#include "ui_gesture.h"
#include "ui_kit.h"
#include "ui_text_input.h"
#include "ui_keyboard.h"
#include "ui_nav.h"
#include "ui_wallpaper.h"
#include "ui_avatar.h"
#include "read_pico_search.h"
#include "book_store.h"
#include "book_cover.h"
#include "ota_update.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "display.h"
#include "display_main_waveform.h"
#include "e0470_epaper_waveform.h"
#include "pmu_selftest.h"
#if KIIKO_BOARD_METALIO47
#include "metalio_hw.h"
#else
#include "soc/rtc_cntl_reg.h"
#endif

static void fit_value(char *value, int width);
static void settings_card(uint8_t *fb, EpdRect rect, int radius, uint8_t fill, uint8_t edge);
static void settings_divider(uint8_t *fb, int y, int x, int width);
static void settings_fit_text(char *value, int px, int width);
static char s_notice[96];
typedef enum { SETTINGS_MAIN, SETTINGS_WIFI, SETTINGS_TIME,
               SETTINGS_TIME_EDIT, SETTINGS_SHELF_STYLE, SETTINGS_SYSTEM_FONT,
#if KIIKO_BOARD_METALIO47
               SETTINGS_ONLINE_FONTS,
               SETTINGS_SD_RECOVERY,
#endif
               SETTINGS_SYSTEM_SIZE, SETTINGS_SYSTEM_CONTRAST, SETTINGS_MAIN_REFRESH, SETTINGS_LOCK_STYLE,
               SETTINGS_WALLPAPER, SETTINGS_WALLPAPER_PREVIEW,
               SETTINGS_CONFIG, SETTINGS_UPGRADE, SETTINGS_BOOT, SETTINGS_FACTORY_RESET,
#if KIIKO_BOARD_METALIO47
               SETTINGS_POWER_SLEEP, SETTINGS_AUTO_LOCK, SETTINGS_PROFILE, SETTINGS_AVATAR,
#else
               SETTINGS_POWER_SLEEP, SETTINGS_AUTO_LOCK, SETTINGS_PROFILE, SETTINGS_AVATAR,
#endif
               SETTINGS_BLUETOOTH, SETTINGS_BLE_SCAN,
               SETTINGS_CAT_CONNECT, SETTINGS_CAT_DISPLAY, SETTINGS_CAT_APPEARANCE,
               SETTINGS_CAT_POWER, SETTINGS_CAT_SYSTEM, SETTINGS_CAT_MAINT,
#if KIIKO_BOARD_METALIO47
               SETTINGS_LOCK_PIN, SETTINGS_PIN_ENTRY, SETTINGS_TEXT_EDIT, SETTINGS_FRONTLIGHT,
               SETTINGS_KEY_BINDINGS } settings_page_t;
#else
               SETTINGS_LOCK_PIN, SETTINGS_PIN_ENTRY, SETTINGS_TEXT_EDIT } settings_page_t;
#endif
static settings_page_t s_page;
static settings_page_t s_sub_return_page = SETTINGS_MAIN;
static bool settings_is_category_page(settings_page_t page) {
    return page == SETTINGS_CAT_CONNECT || page == SETTINGS_CAT_DISPLAY ||
           page == SETTINGS_CAT_APPEARANCE || page == SETTINGS_CAT_POWER ||
           page == SETTINGS_CAT_SYSTEM || page == SETTINGS_CAT_MAINT;
}
#if KIIKO_BOARD_METALIO47
static char s_sd_notice[96];
static EpdRect sd_recovery_button(void) { return (EpdRect){54,850,576,78}; }
#endif
static int settings_content_end(void) {
    return UI_NAV_REFRESH_END;
}
static int settings_viewport_end(void) {
    return UI_NAV_TOP;
}
static void settings_navigation(uint8_t *fb) {
#if KIIKO_BOARD_METALIO47
    if(s_page==SETTINGS_ONLINE_FONTS)return;
#endif
    ui_nav_draw(fb,3);
}
static int settings_nav_hit(uint16_t x,uint16_t y) {
    return ui_nav_hit(x,y);
}

static bool s_reset_confirm, s_reset_pending;
static char s_reset_notice[96];
static ui_pinpad_t s_pinpad;
static lock_pin_flow_t s_pinflow;
static bool s_pin_pending;
static unsigned s_pin_failures;
static int64_t s_pin_retry_at;
static void pin_setup_close(void) {
    ui_pinpad_end(&s_pinpad); lock_pin_flow_end(&s_pinflow); s_pin_pending = false;
}
static void pin_setup_open(app_ctx_t *ctx, bool disable) {
    pin_setup_close(); lock_pin_flow_begin(&s_pinflow, disable);
    ui_pinpad_begin(&s_pinpad, ctx->fb, lock_pin_flow_title(&s_pinflow));
    s_pinpad.navigation=true;
    s_page = SETTINGS_PIN_ENTRY;
}
static app_redraw_t pin_paint(app_ctx_t *ctx, EpdRect area) {
    ui_pinpad_paint(ctx->fb, &s_pinpad, area);
#if KIIKO_BOARD_METALIO47
    bool previous=display_system_binary_set(true);
    bool previous_nav=display_system_navigation_set(true);
#endif
    guard_draw_result(ctx->hl, update_display_area_diff_with(ctx->hl, &E0470_WAVEFORM, MODE_GL16, area));
#if KIIKO_BOARD_METALIO47
    display_system_navigation_set(previous_nav);
    display_system_binary_set(previous);
#endif
    return APP_REDRAW_DONE;
}
static app_redraw_t pin_setup_tick(app_ctx_t *ctx) {
    if (s_pinpad.blocked && ctx->now_ms >= s_pin_retry_at) {
        ui_pinpad_reset(&s_pinpad, NULL, "请重新输入");
        return pin_paint(ctx, ui_pinpad_entry_area());
    }
    if (!s_pin_pending) return APP_REDRAW_NONE;
    s_pin_pending = false;
    lock_pin_step_t prior = s_pinflow.step;
    esp_err_t error = lock_pin_flow_input(&s_pinflow, s_pinpad.digits);
    if (error == ESP_OK && s_pinflow.step == PIN_FLOW_DONE) {
        pin_setup_close(); s_page = SETTINGS_LOCK_PIN;
        snprintf(s_notice, sizeof(s_notice), "%s", lock_pin_enabled() ? "锁屏密码已保存" : "锁屏密码已关闭");
        return APP_REDRAW_PAGE;
    }
    const char *notice = error == ESP_OK ? "" : error == ESP_ERR_INVALID_RESPONSE ? "两次输入不同，请重设" :
        error == ESP_ERR_INVALID_ARG ? "原密码不正确，请重试" : "保存失败，请重试";
    ui_pinpad_reset(&s_pinpad, lock_pin_flow_title(&s_pinflow), notice);
    if (error == ESP_ERR_INVALID_ARG && prior == PIN_FLOW_OLD && ++s_pin_failures >= 3) {
        s_pin_failures = 0; s_pin_retry_at = ctx->now_ms + 10000;
        snprintf(s_pinpad.notice, sizeof(s_pinpad.notice), "请等待 10 秒后重试"); s_pinpad.blocked = true;
    }
    return pin_paint(ctx, (EpdRect){122, 218, 440, 247});
}
static int s_style_scroll, s_main_scroll;
// 新样式使用新编号；旧3/4仍退回亚克力，列表保持5。
// New style gets a new ID; retired3/4 still fall back to acrylic and list remains5.
static const uint8_t s_shelf_style_ids[] = {7, 1, 6, 5};
#define SHELF_STYLE_CHOICES 4
static bool s_collage_prepare_pending;
static bool s_scroll_drag_consumed, s_scroll_present_pending;
// 蓝牙翻页器子页：滚动位置、正在学习哪个动作（0 未学，1 上一页，2 下一页）、提示行。
// Bluetooth sub-page: scroll offset, which action is being learned (0 idle, 1 prev, 2 next),
// and a notice line.
static int s_ble_scroll, s_ble_learning;
static char s_ble_notice[64];
static char s_ble_feedback[64];
static int s_font_page, s_wallpaper_page;
static bool s_sync_pending;
static bool s_font_sync_confirm;
static char s_font_sync_path[TTF_FONT_PATH_MAX];
static bool s_config_confirm;
// 屏幕修复：点一下就开始。整屏盲刷要几秒，活儿交给 tick——不能在触摸回调里做。
// Panel repair: one tap starts it. The blind full-screen drive takes seconds, so the work goes to the
// tick rather than a touch callback.
static bool s_panel_repair_pending;
static bool s_boot_pending;
#if KIIKO_BOARD_METALIO47
static bool s_boot_connected;
static char s_boot_notice[96];
#else
#endif
static bool s_upgrade_confirm, s_local_pending, s_upgrade_restart;
static pico_ota_info_t s_local_update;
static char s_upgrade_notice[96];
static EpdRect upgrade_confirm_button(bool accept) {
    return (EpdRect){accept ? 364 : 60, 613, 260, 64};
}
#if KIIKO_BOARD_METALIO47
// 中文：本地TF升级与显示同属UI任务；先归还缓存并关面板轨，再擦写应用槽。
// English: Local TF installation runs on the display's UI task; release caches/rails before flash writes.
static esp_err_t install_local_update(void) {
    if (!(book_cover_jobs_quiesce(2000) && ui_avatar_quiesce(2000))) {
        snprintf(s_upgrade_notice,sizeof(s_upgrade_notice),"封面任务正在收尾，请稍后重试");
        return ESP_ERR_NOT_FINISHED;
    }
    app_home_cover_mode_changed();
    app_book_cover_mode_changed();
    epd_poweroff();
    return pico_ota_install(PICO_OTA_UPDATE_PATH, s_upgrade_notice, sizeof(s_upgrade_notice));
}

#else
#endif
static void upgrade_open(void) {
    (void)pico_ota_inspect(PICO_OTA_UPDATE_PATH, &s_local_update);
    s_upgrade_confirm = s_local_pending = s_upgrade_restart = false;
    s_upgrade_notice[0] = 0;
    s_page = SETTINGS_UPGRADE;
}
static const char *const TAG = "device_settings";
// 主设置始终单行；大字号只改变字形，字体预览单独保留足够空间。
// Main rows never stack; larger glyphs share one centerline, with extra space only in font previews.
static bool settings_stacked(void) { return app_settings_system_font_size() >= 150; }
static int settings_profile_height(void) { return 106; }
static int settings_main_row_height(void) {
    return 82;
}
#define SETTINGS_ROW_H settings_main_row_height()
#define SETTINGS_MAIN_CAT1_ROWS 3
#define SETTINGS_MAIN_CAT2_ROWS 3
#define SETTINGS_MAIN_CAT1_Y (180 + settings_profile_height() + 72)
#define SETTINGS_MAIN_CAT2_Y (SETTINGS_MAIN_CAT1_Y + SETTINGS_MAIN_CAT1_ROWS * SETTINGS_ROW_H + 74)
#define SETTINGS_CAT_CARD_Y 248
// 设置行图标：32 像素盒，在行高 68 里垂直居中；墨色统一，避免一行一个灰度。
// Setting row icons: a 32 px box centred in the 68 px row with one shared ink level.
#define SETTINGS_UNLOCK_ICON 18
#define SETTINGS_ICON_PX 32
#if KIIKO_BOARD_METALIO47
#define SETTINGS_ICON_INK UI_GRAY_BLACK
#else
#define SETTINGS_ICON_INK 0x58
#endif
#define SETTINGS_SCROLL_MAX 0
static char s_editor[96], s_editor_notice[80];
static ui_text_edit_t s_editor_input;
static bool s_editor_signature;
static const char *system_font_label(const char *path) {
    if (!path || !path[0]) return "思源黑体";
    static char stem[TTF_FONT_NAME_MAX];
#if KIIKO_BOARD_METALIO47
    char base[TTF_FONT_PATH_MAX];
    int face_idx = 0;
    ttf_font_split_path(path, base, sizeof(base), &face_idx);
    bool has_idx = ttf_font_path_is_ttc(base) && strcmp(base, path) != 0;
    const char *base_label = NULL;
    for (int i = 0; i < ttf_font_count(); ++i) {
        const ttf_font_item_t *item = ttf_font_item(i);
        if (item && !strcmp(item->path, base)) {
            base_label = ttf_font_localized_name(item->name);
            break;
        }
    }
    if (!base_label) {
        const char *name = strrchr(base, '/');
        name = name ? name + 1 : base;
        if (!font_filename_make(name, stem, sizeof(stem), false))
            snprintf(stem, sizeof(stem), "Font-%08x", (unsigned)font_filename_hash(name));
        if (!strcasecmp(stem, "Hei")) return "思源黑体（TF 卡）";
        base_label = ttf_font_localized_name(stem);
    }
    if (has_idx) {
        char tmp[TTF_FONT_NAME_MAX];
        snprintf(tmp, sizeof(tmp), "%s #%d", base_label, face_idx + 1);
        strlcpy(stem, tmp, sizeof(stem));
        return stem;
    }
    return base_label;
#else
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    snprintf(stem, sizeof(stem), "%s", name);
    size_t len = strlen(stem);
    if (len >= 4 && !strcasecmp(stem + len - 4, ".ttf")) stem[len - 4] = 0;
    if (!strcasecmp(stem, "Hei")) return "思源黑体（TF 卡）";
    return ttf_font_localized_name(stem);
#endif
}
typedef struct {
    EpdRect size, preview;
    int preview_title, font_title, first, row_height, slots;
} system_font_layout_t;
static system_font_layout_t system_font_layout(void) {
#if KIIKO_BOARD_METALIO47
    // 顶部预览保持紧凑，为100%–200%字号统一留四行字体；文字仍按系统字号绘制。
    // Keep previews compact and reserve four font rows at100%–200%, retaining scaled text.
    system_font_layout_t l = {{36,197,612,118},{36,398,612,154},344,580,640,94,4};
#else
    system_font_layout_t l = settings_stacked()
        ? (system_font_layout_t){{36,197,612,183},{36,471,612,216},413,722,785,142,2}
        : (system_font_layout_t){{36,197,612,100},{36,379,612,154},322,560,615,99,4};
#endif
    l.slots=(settings_viewport_end()-42-l.first)/l.row_height;
    return l;
}
static EpdRect system_font_item_rect(int slot) {
    system_font_layout_t l = system_font_layout();
    return (EpdRect){36,l.first + slot * l.row_height,612,l.row_height - 16};
}
#if KIIKO_BOARD_METALIO47
static EpdRect system_font_page_button(bool next) {
    return (EpdRect){next?504:36,settings_viewport_end()-66,144,48};
}
#endif
static EpdRect system_font_sync_button(bool sync) { return (EpdRect){sync ? 351 : 72,683,261,74}; }
static void draw_system_font_sync(uint8_t *fb) {
    // 仅一个有界弹窗，不额外打开阅读字体。/ One bounded dialog; never load the reading face here.
    settings_card(fb,(EpdRect){48,389,588,401},28,UI_GRAY_WHITE,0x58);
    ui_text_fixed_vc(fb,342,448,32,"同步到阅读字体？",EPD_DRAW_ALIGN_CENTER,false);
    char name[80]; snprintf(name,sizeof(name),"已选择「%s」",system_font_label(s_font_sync_path));
    while (ui_text_fixed_width_px(27,name) > 520 && strlen(name) > 6) {
        size_t n = strlen(name) - 1;
        while (n && ((unsigned char)name[n] & 0xc0) == 0x80) --n;
        name[n] = 0;
    }
    ui_text_fixed_vc(fb,342,516,27,name,EPD_DRAW_ALIGN_CENTER,false);
    ui_text_fixed_vc(fb,342,570,24,"是否让阅读正文也使用这个字体？",EPD_DRAW_ALIGN_CENTER,false);
    ui_text_fixed_vc(fb,342,614,23,s_notice[0]?s_notice:"不同步时，保留原来的阅读字体。",EPD_DRAW_ALIGN_CENTER,false);
    for (int i=0;i<2;++i) {
        EpdRect r=system_font_sync_button(i);
        settings_card(fb,r,20,i ? UI_GRAY_BLACK : UI_GRAY_WHITE,0x58);
        ui_text_fixed_vc(fb,r.x+r.width/2,r.y+r.height/2,25,i ? "同步阅读字体" : "仅系统字体",EPD_DRAW_ALIGN_CENTER,i);
    }
}
#if KIIKO_BOARD_METALIO47
typedef enum {
    KEY_PICK_NONE = 0,
    KEY_PICK_AI_SHORT,
    KEY_PICK_AI_LONG,
    KEY_PICK_PWR_SHORT,
    KEY_PICK_PWR_LONG,
} key_picker_kind_t;
static key_picker_kind_t s_key_picker;
typedef struct {
    const char *title;
    const char *const *names;
    int count;
    int current;
} key_picker_spec_t;
static const char *const k_ai_short_names[APP_AI_ACTION_COUNT] = {
    "全刷一次", "书签开关", "前光开关", "返回首页",
    "不设功能", "打开背单词", "打开书架", "锁屏休眠",
    "下翻页", "上翻页",
};
static const char *const k_ai_long_names[APP_AI_LONG_COUNT] = {
    "快捷键菜单", "全刷一次", "前光开关", "返回首页",
    "打开背单词", "打开书架", "锁屏休眠", "不设功能",
};
static const char *const k_pwr_short_names[APP_PWR_SHORT_COUNT] = {
    "锁屏休眠", "前光开关", "全刷一次", "返回首页", "打开背单词",
    "下翻页", "上翻页", "不设功能",
};
static const char *const k_pwr_long_names[APP_PWR_LONG_COUNT] = {
    "电源菜单", "直接关机", "锁屏休眠", "前光开关", "不设功能",
};
static key_picker_spec_t key_picker_spec(key_picker_kind_t kind) {
    switch (kind) {
        case KEY_PICK_AI_SHORT: {
            int cur = (int)app_settings_ai_short();
            return (key_picker_spec_t){"AI 键 · 短按功能", k_ai_short_names, APP_AI_ACTION_COUNT,
                                       (unsigned)cur < APP_AI_ACTION_COUNT ? cur : 0};
        }
        case KEY_PICK_AI_LONG: {
            int cur = (int)app_settings_ai_long();
            return (key_picker_spec_t){"AI 键 · 长按功能", k_ai_long_names, APP_AI_LONG_COUNT,
                                       (unsigned)cur < APP_AI_LONG_COUNT ? cur : 0};
        }
        case KEY_PICK_PWR_SHORT: {
            int cur = (int)app_settings_power_short();
            return (key_picker_spec_t){"电源键 · 短按功能", k_pwr_short_names, APP_PWR_SHORT_COUNT,
                                       (unsigned)cur < APP_PWR_SHORT_COUNT ? cur : 0};
        }
        case KEY_PICK_PWR_LONG: {
            int cur = (int)app_settings_power_long();
            return (key_picker_spec_t){"电源键 · 长按功能", k_pwr_long_names, APP_PWR_LONG_COUNT,
                                       (unsigned)cur < APP_PWR_LONG_COUNT ? cur : 0};
        }
        default:
            return (key_picker_spec_t){NULL, NULL, 0, 0};
    }
}
static void key_picker_layout(int count, EpdRect *card, int *list_y, int *row_h) {
    int rh = count > 8 ? 72 : 78;
    int header_h = 84;
    int h = header_h + count * rh + 18;
    int y = 610 - h / 2;
    if (y < 180) y = 180;
    if (y + h > 1066) y = 1066 - h;
    *card = (EpdRect){64, y, 556, h};
    *list_y = y + header_h;
    *row_h = rh;
}
static void key_picker_apply(key_picker_kind_t kind, int index) {
    if (kind == KEY_PICK_AI_SHORT) (void)app_settings_set_ai_short((app_ai_action_t)index);
    else if (kind == KEY_PICK_AI_LONG) (void)app_settings_set_ai_long((app_ai_long_action_t)index);
    else if (kind == KEY_PICK_PWR_SHORT) (void)app_settings_set_power_short((app_power_short_action_t)index);
    else if (kind == KEY_PICK_PWR_LONG) (void)app_settings_set_power_long((app_power_long_action_t)index);
}
static void draw_key_picker(uint8_t *fb) {
    key_picker_spec_t spec = key_picker_spec(s_key_picker);
    if (!spec.names || spec.count <= 0) return;
    EpdRect card;
    int list_y = 0, row_h = 0;
    key_picker_layout(spec.count, &card, &list_y, &row_h);
    ui_fill_round_rect(fb, (EpdRect){card.x + 8, card.y + 8, card.width, card.height}, 24, UI_GRAY_BLACK);
    ui_fill_round_rect(fb, card, 24, UI_GRAY_WHITE);
    ui_draw_round_rect(fb, card, 24, UI_GRAY_BLACK);
    ui_draw_round_rect(fb, (EpdRect){card.x + 1, card.y + 1, card.width - 2, card.height - 2}, 23, UI_GRAY_BLACK);
    ui_text_vc(fb, card.x + 28, card.y + 42, 26, spec.title, EPD_DRAW_ALIGN_LEFT, false);
    EpdRect close_btn = {card.x + card.width - 104, card.y + 20, 80, 44};
    ui_draw_round_rect(fb, close_btn, 14, UI_GRAY_BLACK);
    ui_text_vc(fb, close_btn.x + close_btn.width / 2, close_btn.y + close_btn.height / 2,
               20, "取消", EPD_DRAW_ALIGN_CENTER, false);
    settings_divider(fb, list_y - 2, card.x + 20, card.width - 40);
    for (int i = 0; i < spec.count; ++i) {
        int ry = list_y + i * row_h;
        int cy = ry + row_h / 2;
        bool active = (i == spec.current);
        if (i > 0 && !active && i - 1 != spec.current)
            settings_divider(fb, ry, card.x + 28, card.width - 56);
        if (active) {
            ui_fill_round_rect(fb, (EpdRect){card.x + 18, ry + 5, card.width - 36, row_h - 10}, 14, UI_GRAY_BLACK);
            ui_text_vc(fb, card.x + 36, cy, 24, spec.names[i], EPD_DRAW_ALIGN_LEFT, true);
            epd_fill_circle(card.x + card.width - 44, cy, 7, UI_GRAY_WHITE, fb);
        } else {
            ui_text_vc(fb, card.x + 36, cy, 24, spec.names[i], EPD_DRAW_ALIGN_LEFT, false);
            epd_draw_circle(card.x + card.width - 44, cy, 7, UI_GRAY_BLACK, fb);
        }
    }
}
#define TTC_PICK_PAGE_ROWS 6
static bool s_ttc_picker_open;
static char s_ttc_picker_file[TTF_FONT_PATH_MAX];
static char s_ttc_face_names[TTF_TTC_MAX_FACES][TTF_FONT_NAME_MAX];
static int s_ttc_face_count;
static int s_ttc_face_page;
static void ttc_picker_layout(EpdRect *card, int *list_y, int *row_h, int *vis_rows, bool *has_pager) {
    bool pager = s_ttc_face_count > TTC_PICK_PAGE_ROWS;
    int rows = pager ? TTC_PICK_PAGE_ROWS : (s_ttc_face_count > 0 ? s_ttc_face_count : 1);
    int rh = 78;
    int header_h = 84;
    int footer_h = pager ? 72 : 18;
    int h = header_h + rows * rh + footer_h;
    int y = 610 - h / 2;
    if (y < 180) y = 180;
    if (y + h > 1066) y = 1066 - h;
    *card = (EpdRect){64, y, 556, h};
    *list_y = y + header_h;
    *row_h = rh;
    *vis_rows = rows;
    *has_pager = pager;
}
static EpdRect ttc_picker_close_btn(EpdRect card) {
    return (EpdRect){card.x + card.width - 104, card.y + 20, 80, 44};
}
static EpdRect ttc_picker_page_btn(EpdRect card, bool next) {
    int y = card.y + card.height - 58;
    return (EpdRect){next ? card.x + card.width - 124 : card.x + 24, y, 100, 42};
}
static void draw_ttc_picker(uint8_t *fb) {
    if (!s_ttc_picker_open || s_ttc_face_count <= 0) return;
    EpdRect card;
    int list_y = 0, row_h = 0, vis_rows = 0;
    bool has_pager = false;
    ttc_picker_layout(&card, &list_y, &row_h, &vis_rows, &has_pager);
    ui_fill_round_rect(fb, (EpdRect){card.x + 8, card.y + 8, card.width, card.height}, 24, UI_GRAY_BLACK);
    ui_fill_round_rect(fb, card, 24, UI_GRAY_WHITE);
    ui_draw_round_rect(fb, card, 24, UI_GRAY_BLACK);
    ui_draw_round_rect(fb, (EpdRect){card.x + 1, card.y + 1, card.width - 2, card.height - 2}, 23, UI_GRAY_BLACK);
    ui_text_fixed_vc(fb, card.x + 28, card.y + 42, 26, "选择合集中的子字体", EPD_DRAW_ALIGN_LEFT, false);
    EpdRect close_btn = ttc_picker_close_btn(card);
    ui_draw_round_rect(fb, close_btn, 14, UI_GRAY_BLACK);
    ui_text_fixed_vc(fb, close_btn.x + close_btn.width / 2, close_btn.y + close_btn.height / 2,
                     20, "取消", EPD_DRAW_ALIGN_CENTER, false);
    settings_divider(fb, list_y - 2, card.x + 20, card.width - 40);
    const char *selected = app_settings_system_font_path();
    int start = s_ttc_face_page * TTC_PICK_PAGE_ROWS;
    int end = start + vis_rows;
    if (end > s_ttc_face_count) end = s_ttc_face_count;
    for (int i = start; i < end; ++i) {
        int slot = i - start;
        int ry = list_y + slot * row_h;
        int cy = ry + row_h / 2;
        char candidate[TTF_FONT_PATH_MAX];
        bool active = ttf_font_format_ttc_path(s_ttc_picker_file, i, candidate, sizeof(candidate)) &&
                      strcmp(selected, candidate) == 0;
        if (slot > 0 && !active) settings_divider(fb, ry, card.x + 28, card.width - 56);
        char label[TTF_FONT_NAME_MAX + 8];
        snprintf(label, sizeof(label), "%d. %s", i + 1, s_ttc_face_names[i]);
        settings_fit_text(label, 24, card.width - 108);
        if (active) {
            ui_fill_round_rect(fb, (EpdRect){card.x + 18, ry + 5, card.width - 36, row_h - 10}, 14, UI_GRAY_BLACK);
            ui_text_fixed_vc(fb, card.x + 36, cy, 24, label, EPD_DRAW_ALIGN_LEFT, true);
            epd_fill_circle(card.x + card.width - 44, cy, 7, UI_GRAY_WHITE, fb);
        } else {
            ui_text_fixed_vc(fb, card.x + 36, cy, 24, label, EPD_DRAW_ALIGN_LEFT, false);
            epd_draw_circle(card.x + card.width - 44, cy, 7, UI_GRAY_BLACK, fb);
        }
    }
    if (has_pager) {
        int pages = (s_ttc_face_count + TTC_PICK_PAGE_ROWS - 1) / TTC_PICK_PAGE_ROWS;
        EpdRect prev_btn = ttc_picker_page_btn(card, false);
        EpdRect next_btn = ttc_picker_page_btn(card, true);
        bool can_prev = s_ttc_face_page > 0;
        bool can_next = s_ttc_face_page + 1 < pages;
        ui_draw_round_rect(fb, prev_btn, 12, can_prev ? UI_GRAY_BLACK : 0xb0);
        ui_text_fixed_vc(fb, prev_btn.x + prev_btn.width / 2, prev_btn.y + prev_btn.height / 2,
                         19, "上一页", EPD_DRAW_ALIGN_CENTER, false);
        ui_draw_round_rect(fb, next_btn, 12, can_next ? UI_GRAY_BLACK : 0xb0);
        ui_text_fixed_vc(fb, next_btn.x + next_btn.width / 2, next_btn.y + next_btn.height / 2,
                         19, "下一页", EPD_DRAW_ALIGN_CENTER, false);
        char pbuf[32];
        snprintf(pbuf, sizeof(pbuf), "%d / %d", s_ttc_face_page + 1, pages);
        ui_text_fixed_vc(fb, card.x + card.width / 2, prev_btn.y + prev_btn.height / 2,
                         19, pbuf, EPD_DRAW_ALIGN_CENTER, false);
    }
}
static app_redraw_t apply_system_font_path(const char *path) {
    snprintf(s_font_sync_path, sizeof(s_font_sync_path), "%s", path ? path : "");
    app_settings_set_system_font_path(s_font_sync_path);
    if (strcmp(app_settings_system_font_path(), s_font_sync_path)) {
        snprintf(s_notice, sizeof(s_notice), "保存失败，请重试");
        return APP_REDRAW_PAGE;
    }
    app_font_activate_system();
    s_notice[0] = 0;
    s_font_sync_confirm = strcmp(app_settings_font_path(), s_font_sync_path) != 0;
    return APP_REDRAW_PAGE;
}
static void format_stats_duration(uint32_t sec, char *out, size_t cap) {
    uint32_t days = sec / 86400u;
    uint32_t hours = (sec % 86400u) / 3600u;
    uint32_t mins = (sec % 3600u) / 60u;
    if (days > 0) snprintf(out, cap, "%u 天 %u 小时", (unsigned)days, (unsigned)hours);
    else if (hours > 0) snprintf(out, cap, "%u 小时 %u 分", (unsigned)hours, (unsigned)mins);
    else if (mins > 0) snprintf(out, cap, "%u 分钟", (unsigned)mins);
    else snprintf(out, cap, "不足 1 分钟");
}
static void draw_battery_stats_card(uint8_t *fb) {
    pmu_battery_stats_t st = {0};
    (void)read_pico_pmu_get_battery_stats(&st);
    char total_str[48], active_str[48];
    if (!st.valid) {
        snprintf(total_str, sizeof(total_str), "待充满后统计");
        snprintf(active_str, sizeof(active_str), "—");
    } else {
        if (st.rtc_valid) format_stats_duration(st.total_sec, total_str, sizeof(total_str));
        else snprintf(total_str, sizeof(total_str), "时钟未同步");
        format_stats_duration(st.active_sec, active_str, sizeof(active_str));
    }
    const int title_y = 698;
    const EpdRect card = {36, 742, 612, 164};
    ui_text_fixed_vc(fb, 42, title_y + 16, 20, "续航统计", EPD_DRAW_ALIGN_LEFT, false);
    settings_card(fb, card, 22, UI_GRAY_WHITE, 0x70);
    ui_text_fixed_vc(fb, 64, card.y + 41, 24, "距上次充满", EPD_DRAW_ALIGN_LEFT, false);
    ui_text_fixed_vc(fb, 620, card.y + 41, 24, total_str, EPD_DRAW_ALIGN_RIGHT, false);
    settings_divider(fb, card.y + 82, 64, 556);
    ui_text_fixed_vc(fb, 64, card.y + 123, 24, "使用时长", EPD_DRAW_ALIGN_LEFT, false);
    ui_text_fixed_vc(fb, 620, card.y + 123, 24, active_str, EPD_DRAW_ALIGN_RIGHT, false);
    const char *hint = st.charging ? "充电中 · 充满后自动重新计时" : "充满后自动重置，锁屏待机不计入使用时长";
    ui_text_fixed_vc(fb, 54, card.y + card.height + 30, 18, hint, EPD_DRAW_ALIGN_LEFT, false);
}
#endif
static int s_year, s_month, s_day, s_hour, s_minute;
#define WALLPAPER_MAX 64
typedef struct { char path[288]; char name[96]; } wallpaper_item_t;
// 壁纸列表放 PSRAM，理由同上。
// The wallpaper list lives in PSRAM for the same reason.
static wallpaper_item_t *s_wallpapers;

static bool wallpapers_alloc(void) {
    if (!s_wallpapers)
        s_wallpapers = heap_caps_calloc(WALLPAPER_MAX, sizeof(wallpaper_item_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return s_wallpapers != NULL;
}
static int s_wallpaper_count;
static int s_wallpaper_selected;
static bool s_wallpaper_confirm, s_wallpaper_preview_ok;
static bool s_bookmark_picker;
static uint8_t *s_bookmark_preview;
static uint8_t *s_bookmark_preview_base;

static void wallpaper_scan_dir(const char *root) {
    if (!wallpapers_alloc()) return;
    DIR *dir = opendir(root);
    if (!dir) return;
    struct dirent *entry;
    while (s_wallpaper_count < WALLPAPER_MAX && (entry = readdir(dir))) {
        if (entry->d_name[0] == '.' || !strncmp(entry->d_name, "._", 2)) continue;
        const char *ext = strrchr(entry->d_name, '.');
        if (!ext || (strcasecmp(ext, ".jpg") && strcasecmp(ext, ".jpeg") && strcasecmp(ext, ".png"))) continue;
        if(s_bookmark_picker && strcasecmp(ext,".png"))continue;
        wallpaper_item_t *item = &s_wallpapers[s_wallpaper_count];
        if (snprintf(item->path, sizeof(item->path), "%s/%s", root, entry->d_name) >= sizeof(item->path)) continue;
        struct stat st;
        if (stat(item->path, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || (uint64_t)st.st_size > BOOK_IMAGE_FILE_MAX) continue;
        size_t name_len = strnlen(entry->d_name, sizeof(item->name) - 1);
        memcpy(item->name, entry->d_name, name_len);
        item->name[name_len] = 0;
        ++s_wallpaper_count;
    }
    closedir(dir);
}
static void bookmark_preview_release(void) {
    free(s_bookmark_preview);s_bookmark_preview=NULL;
    free(s_bookmark_preview_base);s_bookmark_preview_base=NULL;
}
static void bookmark_preview_prepare(const uint8_t *background) {
    free(s_bookmark_preview);s_bookmark_preview=NULL;
    if(!s_bookmark_picker || s_wallpaper_selected<0 || s_wallpaper_selected>=s_wallpaper_count)return;
    const size_t bytes=684u*1216u/2u;
    if(!background || heap_caps_get_free_size(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)<(s_bookmark_preview_base?bytes:2*bytes)+2304u*1024u)return;
    // 一次保存目录画面，切换PNG预览时不反复叠加上一张；离开预览即释放。
    // Save the directory frame once so swiping never nests old PNG previews; release on leaving preview.
    if(!s_bookmark_preview_base){
        s_bookmark_preview_base=heap_caps_malloc(bytes,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        if(s_bookmark_preview_base)memcpy(s_bookmark_preview_base,background,bytes);
    }
    if(!s_bookmark_preview_base)return;
    uint8_t *canvas=heap_caps_malloc(bytes,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(canvas)memcpy(canvas,s_bookmark_preview_base,bytes);
    if(canvas && book_lock_bookmark_draw(canvas,s_wallpapers[s_wallpaper_selected].path))s_bookmark_preview=canvas;
    else free(canvas);
}
static void wallpaper_scan(void) {
    s_wallpaper_count = s_wallpaper_page = 0;
    wallpaper_scan_dir("/sdcard/pictures");
    wallpaper_scan_dir("/sdcard/images");
    wallpaper_scan_dir("/sdcard");
}


static void profile_editor_open(bool signature) {
    s_editor_signature = signature;
    snprintf(s_editor, sizeof(s_editor), "%s", signature ? app_settings_status_signature() : app_settings_device_name());
    ui_text_edit_init(&s_editor_input, s_editor, sizeof(s_editor));
    s_editor_notice[0] = 0;
    ui_keyboard_begin(&s_editor_input, false);
    s_page = SETTINGS_TEXT_EDIT;
}




static int days_in_month(int year, int month) {
    static const int days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (month == 2 && (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0))) return 29;
    return days[month - 1];
}

// 公历日期转 UTC 天数；界面统一按北京时间 UTC+8 编辑。
// Convert a Gregorian date to UTC days; the editor uses Beijing time (UTC+8).
static int64_t civil_days(int year, int month, int day) {
    year -= month <= 2;
    int era = year / 400;
    int yoe = year - era * 400;
    int doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int64_t)era * 146097 + doe - 719468;
}

static void time_open(void) {
    time_t now = time(NULL);
    if (now < 1704067200) {
        const pmu_snapshot_t *pmu = read_pico_pmu_get();
        if (pmu && pmu->time_synced && pmu->unix_sec >= 1704067200) now = pmu->unix_sec;
    }
    if (now < 1704067200) {
        char month[4] = "Jan"; int day = 1, year = 2024;
        if (sscanf(__DATE__, "%3s %d %d", month, &day, &year) != 3) {
            strcpy(month, "Jan"); day = 1; year = 2024;
        }
        static const char *const months[] = {"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
        int m = 1; while (m < 12 && strcmp(month, months[m - 1])) ++m;
        s_year = year; s_month = m; s_day = day; s_hour = s_minute = 0;
    } else {
        struct tm date;
        time_t local = now + 8 * 3600;
        gmtime_r(&local, &date);
        s_year = date.tm_year + 1900; s_month = date.tm_mon + 1; s_day = date.tm_mday;
        s_hour = date.tm_hour; s_minute = date.tm_min;
    }
    s_notice[0] = 0;
    s_page = SETTINGS_TIME_EDIT;
}

static void time_adjust(int field, int step) {
    if (field == 0) s_year = s_year + step > 2099 ? 2024 : s_year + step < 2024 ? 2099 : s_year + step;
    if (field == 1) s_month = s_month + step > 12 ? 1 : s_month + step < 1 ? 12 : s_month + step;
    if (field == 2) s_day = s_day + step > days_in_month(s_year, s_month) ? 1 :
                            s_day + step < 1 ? days_in_month(s_year, s_month) : s_day + step;
    if (field == 3) s_hour = (s_hour + step + 24) % 24;
    if (field == 4) s_minute = (s_minute + step + 60) % 60;
    if (s_day > days_in_month(s_year, s_month)) s_day = days_in_month(s_year, s_month);
}

static bool time_save(void) {
    int64_t epoch = civil_days(s_year, s_month, s_day) * 86400 +
                    s_hour * 3600 + s_minute * 60 - 8 * 3600;
    if (epoch < 1704067200 || epoch > 4102444799LL) return false;
    struct timeval tv = {.tv_sec = (time_t)epoch, .tv_usec = 0};
    if (settimeofday(&tv, NULL)) return false;
    uint8_t payload[4] = {(uint8_t)epoch, (uint8_t)(epoch >> 8),
                          (uint8_t)(epoch >> 16), (uint8_t)(epoch >> 24)};
    esp_err_t err = read_pico_pmu_cmd(PMU_CMD_TIME_SYNC, payload, sizeof(payload));
    if (err == ESP_OK) err = read_pico_pmu_cmd(PMU_CMD_TIME_GET, NULL, 0);
    const pmu_snapshot_t *pmu = read_pico_pmu_get();
    if (err != ESP_OK || !pmu || !pmu->time_synced) {
        snprintf(s_notice, sizeof(s_notice), "系统时间已设置，PMU 同步失败");
        return false;
    }
    snprintf(s_notice, sizeof(s_notice), "时间已保存，并同步到电源管理芯片");
    s_page = SETTINGS_TIME;
    return true;
}

#if KIIKO_BOARD_METALIO47
static bool settings_plain_list(void) {
    return s_page == SETTINGS_MAIN || settings_is_category_page(s_page) ||
           s_page == SETTINGS_BLUETOOTH || s_page == SETTINGS_BLE_SCAN ||
           s_page == SETTINGS_KEY_BINDINGS;
}
#endif
static void settings_card(uint8_t *fb, EpdRect rect, int radius, uint8_t fill, uint8_t edge) {
#if KIIKO_BOARD_METALIO47
    // 只把卡片装饰改成黑白；字缘和头像保持原灰阶。
    // Binarize decoration only; retain glyph and avatar grays.
    if(settings_plain_list()) {
        ui_fill_round_rect(fb,rect,radius,fill<128?UI_GRAY_BLACK:UI_GRAY_WHITE);
        ui_draw_round_rect(fb,rect,radius,UI_GRAY_BLACK);
        ui_draw_round_rect(fb,ui_inset_rect(rect,1),radius>1?radius-1:0,UI_GRAY_BLACK);
        return;
    }
#endif
    ui_fill_round_rect(fb, rect, radius, fill);
    ui_draw_control_frame(fb, rect, radius, edge);
}
static void settings_divider(uint8_t *fb, int y, int x, int width) {
#if KIIKO_BOARD_METALIO47
    if(settings_plain_list()){ui_hairline(fb,y,x,width,UI_GRAY_BLACK);return;}
#endif
    ui_draw_separator(fb, y, x, width, 0x60);
}
static void settings_value(uint8_t *fb,int x,int cy,int px,const char *value) {
    char shown[128]; snprintf(shown,sizeof(shown),"%s",value);
    size_t n=strlen(shown);
    bool arrow=n>=3 && !strcmp(shown+n-3,"›");
    if (arrow) {
        shown[n-=3]=0;
        while (n && shown[n-1]==' ') shown[--n]=0;
        ui_draw_icon(fb,x-4,cy,26,UI_ICON_CHEVRON_RIGHT,UI_GRAY_BLACK);
    }
    ui_text_vc(fb,x-(arrow?28:0),cy,px,shown,EPD_DRAW_ALIGN_RIGHT,false);
}
#if KIIKO_BOARD_METALIO47
static EpdRect pin_grace_row(void) { return (EpdRect){36,606,612,84}; }
#endif
static void row(uint8_t *fb, int y, const char *label, const char *value) {
    ui_text(fb, 54, y + 17, 27, label, EPD_DRAW_ALIGN_LEFT, false);
    settings_value(fb,627,y+20+ui_text_effective_px(21)/2,21,value);
    settings_divider(fb, y + 68, 54, 575);
}
static void section(uint8_t *fb, int y, const char *title) {
    ui_text(fb, 40, y, 22, title, EPD_DRAW_ALIGN_LEFT, false);
}

/* ---- 蓝牙翻页器子页的版式 / Layout of the Bluetooth sub-page ---- */

// 行高比 setting_group 的 68 略大，因为这一页每行右侧常常要放一个按钮。
// Rows are a little taller than setting_group's 68 because these rows often carry a button.
#define BLE_ROW_H 84
// 按钮右缘与 row() 的值右缘对齐；值文字右端再让出按钮宽度，两者不重叠。
// The button's right edge aligns with row()'s value edge; the value text then stops short of the
// button, so the two never overlap.
#define BLE_BTN_W 118
#define BLE_BTN_RIGHT 624
#define BLE_VALUE_RIGHT (BLE_BTN_RIGHT - BLE_BTN_W - 17)

// 渲染和命中测试都调这个函数，两边看到的是同一份坐标——否则会出现「按钮画在这儿、
// 点在别处」，这一页之前就是这么坏的。
// Rendering and hit testing both call this, so they see identical coordinates. Without it a
// control ends up drawn in one place and tapped in another, which is exactly how this page was
// broken before.
typedef struct {
    int toggle_top;                  // 开关卡片顶；-1 表示被学习提示取代 / switch card top, -1 when the learn prompt replaces it
    int status_top;
    int notice_top;                  // -1 表示没有提示 / -1 when absent
    int bonds_title_top;
    int bond_top[BLE_PT_MAX_BONDS];  // 已配对行顶；-1 表示该位不存在 / bonded row tops, -1 when absent
    int bond_rows;
    int scan_entry_top;              // 「扫描设备 ›」入口行顶 / the "scan devices" entry row
    int learn_title_top;
    int learn_top[2];
    int footer_top;
    int content_bottom;              // 内容底，用于滚动上限 / content bottom, for the scroll limit
} ble_layout_t;

static ble_layout_t ble_layout(void) {
    ble_layout_t l;
    memset(&l, 0, sizeof(l));
    int y = 202 - s_ble_scroll;
    l.toggle_top = s_ble_learning || s_ble_feedback[0] ? -1 : y;
    y += 126 + 38;
    l.status_top = y;
    y += BLE_ROW_H + 20;
    l.notice_top = s_ble_notice[0] ? y : -1;
    if (s_ble_notice[0]) y += 38;
    l.bonds_title_top = y;
    y += 38;
    l.bond_rows = (int)ble_pt_bond_count();
    for (int i = 0; i < BLE_PT_MAX_BONDS; ++i)
        l.bond_top[i] = i < l.bond_rows ? y + i * BLE_ROW_H : -1;
    y += (l.bond_rows ? l.bond_rows : 1) * BLE_ROW_H;
    l.scan_entry_top = y + 16;
    y = l.scan_entry_top + BLE_ROW_H + 30;
    l.learn_title_top = y;
    l.learn_top[0] = y + 38;
    l.learn_top[1] = l.learn_top[0] + BLE_ROW_H;
    l.footer_top = l.learn_top[1] + BLE_ROW_H + 25;
    l.content_bottom = l.footer_top + 66;
    return l;
}

// 一行的左标签 + 让出按钮后的右值，外加分隔线。与 row() 同高，但右端不会压到按钮。
// A row's left label plus a right value that stops short of the button, with the usual divider.
// Same height as row(), but the value never runs under the button.
// 学到的键按整帧显示：帧里非零的字节照原样列出来。同一个键每次按下发的字节一样，所以这串
// 标识每次都一样；不同的键只要有一个字节不同，读出来就不同。
// A learned key shows its whole frame: the non-zero bytes, in order. The same key sends the same
// bytes every press, so this identifier never changes, and two keys that differ in any byte read
// differently.
static void format_bound_key(const ble_pt_frame_t *frame, char *out, size_t size) {
    if (!frame || !frame->len) {
        if (size) out[0] = 0;
        return;
    }
    size_t used = 0;
    unsigned shown = 0;
    for (size_t i = 0; i < frame->len && used + 4 < size; ++i) {
        if (!frame->bytes[i]) continue;
        if (shown == 3) {  // 值列只有 140px：最多列 3 个字节，多的用 + 表示 / the value column holds three
            snprintf(out + used, size - used, " +");
            return;
        }
        const int written = snprintf(out + used, size - used, shown ? " %02X" : "%02X", frame->bytes[i]);
        if (written <= 0) break;
        used += (size_t)written;
        ++shown;
    }
    if (!shown) snprintf(out, size, "00");  // 理论上到不了：全零帧不给绑 / unreachable: a zero frame is never bound
}

static void ble_row(uint8_t *fb, int y, const char *label, const char *value) {
    if (y + BLE_ROW_H < 190 || y >= settings_viewport_end()) return;
    settings_card(fb, (EpdRect){36, y, 612, BLE_ROW_H - 8}, 18, UI_GRAY_WHITE, 0x70);
    char name[96]; snprintf(name, sizeof(name), "%s", label);
    fit_value(name, 290);
    ui_text_vc(fb, 60, y + 38, 26, name, EPD_DRAW_ALIGN_LEFT, false);
    if (value && value[0]) {
        char shown[96]; snprintf(shown, sizeof(shown), "%s", value); fit_value(shown, 140);
        settings_value(fb,BLE_VALUE_RIGHT,y+38,21,shown);
    }
}

// 行右侧的按钮。竖直居中于该行，右缘与值文字对齐。
// The button on a row's right: vertically centred in the row, right edge aligned with the value.
static EpdRect ble_button_rect(int row_top) {
    return (EpdRect){BLE_BTN_RIGHT - BLE_BTN_W, row_top + 10, BLE_BTN_W, 56};
}

// 三级页：进页即持续扫描，选中一台连上就退回二级页。列表长了也不影响二级页。
// Third-level page: scanning starts on entry and runs continuously; picking a device connects
// and returns to level two. A long list never affects the page above it.
typedef struct {
    int devices_top;
    int device_rows;
    int status_top;
    int content_bottom;
} ble_scan_layout_t;

// 扫描列表只列真的广播了名字的设备。没有广播名时组件把地址回落成名字，那一行对用户
// 认不出是什么设备，而且地址太长会把信号强度挤掉。
// The scan list shows only devices that actually advertised a name. Without one the component
// falls back to the address: nothing the user can recognise, and long enough to crowd the signal
// strength off the row.
static bool ble_scan_visible(const ble_pt_device_t *dev) {
    return dev != NULL && dev->has_name;
}

static int ble_scan_visible_count(void) {
    int visible = 0;
    const uint8_t count = ble_pt_device_count();
    for (uint8_t i = 0; i < count; ++i) {
        if (ble_scan_visible(ble_pt_device(i))) ++visible;
    }
    return visible;
}

// 取第 row 台有名字的设备；遍历顺序仍是组件的原始顺序。
// The row-th device that has a name; the walk keeps the component's order.
static const ble_pt_device_t *ble_scan_visible_at(int row) {
    if (row < 0) return NULL;
    const uint8_t count = ble_pt_device_count();
    int seen = 0;
    for (uint8_t i = 0; i < count; ++i) {
        const ble_pt_device_t *dev = ble_pt_device(i);
        if (!ble_scan_visible(dev)) continue;
        if (seen++ == row) return dev;
    }
    return NULL;
}

static ble_scan_layout_t ble_scan_layout(void) {
    ble_scan_layout_t l;
    memset(&l, 0, sizeof(l));
    l.status_top = 200;
    l.devices_top = 300;
    l.device_rows = ble_scan_visible_count();
    l.content_bottom = l.devices_top + (l.device_rows ? l.device_rows * BLE_ROW_H : 68) + 40;
    return l;
}
static void back_header(uint8_t *fb, const char *title) {
    ui_nav_back(fb, 36, 79);
    ui_text_vc(fb, 342, 107, 34, title, EPD_DRAW_ALIGN_CENTER, false);
    settings_divider(fb, 174, 36, 612);
}

static void setting_icon(uint8_t *fb, int index, int cx, int cy) {
    // 每个设置项对应一个 Lucide 图标；索引顺序由各分组传入的 icons[] 数组决定。
    // One Lucide icon per setting row; the index order comes from each group's icons[] array.
    static const ui_icon_t icons[] = {
        UI_ICON_WIFI,              // 0 无线连接
        UI_ICON_BLUETOOTH,         // 1 蓝牙
        UI_ICON_TYPE,              // 2 系统字体、阅读操作
        UI_ICON_A_LARGE_SMALL,     // 3 系统字号
        UI_ICON_LIBRARY_BIG,       // 4 书架样式
        UI_ICON_TICKET,            // 5 锁屏样式
        UI_ICON_CLOCK,             // 6 日期与时间
        UI_ICON_CONTRAST,          // 7 系统对比度
        UI_ICON_COPY,              // 8 保存与恢复
        UI_ICON_POWER,             // 9 关机睡眠
        UI_ICON_TEXT_ALIGN_START,  // 10 状态栏签名
        UI_ICON_REFRESH_CW,        // 11 首页强刷
        UI_ICON_DOWNLOAD,          // 12 系统升级
        UI_ICON_CPU,               // 13 BOOT 刷机
        UI_ICON_EYE_CLOSED,        // 14 自动休眠
        UI_ICON_SLIDERS_HORIZONTAL, // 15 主页刷新模式 / Main refresh mode
        UI_ICON_LOCK,              // 16 锁屏密码 / lock screen password
        UI_ICON_ROTATE_CW,         // 17 屏幕修复 / panel repair
        UI_ICON_LOCK,              // 18 双击解锁 / double-press unlock
    };
    if (index < 0 || index >= (int)(sizeof(icons) / sizeof(icons[0]))) return;
    ui_draw_icon(fb, cx, cy, SETTINGS_ICON_PX, icons[index], SETTINGS_ICON_INK);
}

static void settings_fit_text(char *value, int px, int width) {
    while (value[0] && ui_text_fixed_width_px(ui_text_effective_px(px),value)>width) {
        size_t n=strlen(value)-1;while(n&&((unsigned char)value[n]&0xc0)==0x80)--n;value[n]=0;
    }
}
static void fit_value(char *value, int width) { settings_fit_text(value,20,width); }

static void settings_switch(uint8_t *fb, int center_y, bool active) {
    // 灰色轨道在滚动差分扫描下会经过深色相位产生黑闪；纯黑白无灰阶过渡，任何刷新模式都稳定。
    // A gray track transits dark phases under the scroll's differential scan and flashes
    // black; pure black/white holds clean in every refresh mode.
    EpdRect track = {555, center_y - 19, 69, 39};
    if (active) ui_fill_round_rect(fb, track, 19, UI_GRAY_BLACK);
    else {
        ui_fill_round_rect(fb, track, 19, UI_GRAY_WHITE);
        ui_draw_round_rect(fb, track, 19, 0x30);
    }
    int cx = active ? track.x + 49 : track.x + 20;
    epd_fill_circle(cx, track.y + 19, 16, UI_GRAY_WHITE, fb);
    epd_draw_circle(cx, track.y + 19, 16, 0x30, fb);
}

static void setting_group_at(uint8_t *fb, int title_y, const char *title,
                             int card_y, int scroll, int top_clip,
                             const int icons[], const char *const labels[],
                             const char *const values[], int count) {
    const int row_height = SETTINGS_ROW_H;
    title_y -= scroll;
    card_y -= scroll;
    // 屏外的行不测字、不生成字形；保留卡片边界与原滚动坐标。
    // Skip off-screen glyph work while preserving card boundaries and scroll coordinates.
    if (card_y + count * row_height <= top_clip || title_y >= settings_viewport_end()) return;
    if (title_y + ui_text_effective_px(22) > top_clip && title_y < settings_viewport_end())
        ui_text(fb, 42, title_y, 22, title, EPD_DRAW_ALIGN_LEFT, false);
    settings_card(fb, (EpdRect){36, card_y, 612, count * row_height}, 22,
                  UI_GRAY_WHITE, 0x30);
    for (int i = 0; i < count; ++i) {
        int y = card_y + i * row_height;
        if (y + row_height <= top_clip || y >= settings_viewport_end()) continue;
        if (i) settings_divider(fb, y, 88, 544);
        setting_icon(fb, icons[i], 67, y + row_height / 2);
        if (icons[i] == SETTINGS_UNLOCK_ICON) {
            ui_text_vc(fb, 100, y + row_height / 2, 25, labels[i], EPD_DRAW_ALIGN_LEFT, false);
            settings_switch(fb, y + row_height / 2, app_settings_wake_presses() == 2);
            continue;
        }
        char shown[128]; snprintf(shown,sizeof(shown),"%s",values[i]);
        int value_width = 598 - 100 - 44 - ui_text_fixed_width_px(ui_text_effective_px(25),labels[i]);
        if (value_width > 200) value_width = 200;
        if (value_width < 0) value_width = 0;
        fit_value(shown,value_width);
        ui_text_vc(fb,100,y+row_height/2,25,labels[i],EPD_DRAW_ALIGN_LEFT,false);
        if (shown[0]) {
            int tw = ui_text_fixed_width_px(ui_text_effective_px(20), shown);
            int pill_w = tw + 28;
            if (pill_w > 228) pill_w = 228;
            EpdRect pill = {598 - pill_w, y + row_height / 2 - 19, pill_w, 38};
#if KIIKO_BOARD_METALIO47
            if (settings_plain_list()) {
                ui_fill_round_rect(fb, pill, 19, UI_GRAY_WHITE);
                ui_draw_round_rect(fb, pill, 19, 0x30);
            } else {
                ui_fill_round_rect(fb, pill, 19, 0xe8);
            }
#else
            ui_fill_round_rect(fb, pill, 19, 0xe8);
#endif
            ui_text_vc(fb, pill.x + pill.width / 2, y + row_height / 2, 20, shown, EPD_DRAW_ALIGN_CENTER, false);
        }
        // 导航是图标，不依赖用户字体是否包含 › 字形，也不会被截短掉。
        // Navigation is an icon, independent of the font cmap and value truncation.
        ui_draw_icon(fb,625,y+row_height/2,26,UI_ICON_CHEVRON_RIGHT,UI_GRAY_BLACK);
    }
}

static void setting_group(uint8_t *fb, int title_y, const char *title,
                          int card_y, const int icons[], const char *const labels[],
                          const char *const values[], int count) {
    setting_group_at(fb, title_y, title, card_y, s_main_scroll, 160, icons, labels, values, count);
}

static void setting_toggle(uint8_t *fb, int y, const char *title, const char *detail, bool active) {
    settings_card(fb, (EpdRect){36, y, 612, 126}, 22, UI_GRAY_WHITE, 0x70);
    ui_text(fb, 59, y + 24, 27, title, EPD_DRAW_ALIGN_LEFT, false);
    ui_text(fb, 59, y + 75, 19, detail, EPD_DRAW_ALIGN_LEFT, false);
    settings_switch(fb, y + 62, active);
}

static void draw_style_thumbnail(uint8_t *fb, int style, int top) {
    if (top < 242 || top + 170 >= settings_viewport_end()) return;
    if (style == 5) {
        ui_fill_round_rect(fb, (EpdRect){68,top,548,170}, 12, UI_GRAY_WHITE);
        for (int i=0;i<3;++i) {
            int y=top+9+i*52;
            ui_fill_rect_fast((EpdRect){86,y,31,43},i==1?0x80:0x40,fb);
            ui_fill_rect_fast((EpdRect){137,y+6,218,3},0,fb);
            ui_fill_rect_fast((EpdRect){137,y+19,84,2},0x70,fb);
            ui_fill_rect_fast((EpdRect){137,y+34,435,4},0xd0,fb);
            ui_fill_rect_fast((EpdRect){137,y+34,120+i*75,4},0x40,fb);
        }
        return;
    }
    const int left = 99;
    for (int i = 0; i < 3; ++i) {
        int x = left + 20 + i * 155;
        EpdRect cover = {x, top, 116, 145};
        if (style == 7) {
            ui_fill_rect_fast(cover, UI_GRAY_WHITE, fb);
            ui_draw_round_rect(fb, cover, 1, 0x30);
            ui_fill_rect_fast((EpdRect){x + 18, top + 44, 80, 4}, 0x20, fb);
            ui_fill_rect_fast((EpdRect){x + 28, top + 58, 60, 4}, 0x20, fb);
            ui_fill_rect_fast((EpdRect){x + 34, top + 114, 48, 3}, 0x70, fb);
        } else {
            ui_fill_rect_fast(cover, i == 1 ? 0x60 : i == 2 ? 0xa0 : 0x40, fb);
            ui_draw_round_rect(fb, cover, 1, 0x30);
            ui_draw_round_rect(fb, (EpdRect){x + 7, top + 7, 102, 130}, 1, i == 1 ? 0xc0 : 0xe0);
            ui_hairline(fb, top + 47, x + 28, 60, i == 1 ? 0xc0 : 0xe0);
            ui_hairline(fb, top + 54, x + 39, 38, i == 1 ? 0xc0 : 0xe0);
            ui_hairline(fb, top + 111, x + 44, 28, i == 1 ? 0xc0 : 0xe0);
        }
    }
    if (style == 1 || style == 7) {
        ui_fill_rect_fast((EpdRect){left, top + 143, 486, 16}, 0x30, fb);
        ui_hairline(fb, top + 143, left, 486, 0x80);
    } else if (style == 2) {
        ui_draw_acrylic_guard(fb, (EpdRect){left, top + 94, 486, 70});
    } else if (style == 6) {
        ui_draw_liquid_shelf_rail(fb, (EpdRect){left, top + 126, 486, 36});
    }
}

// 仅 82x82 灰阶头像，不缓存整屏或第二份字库；文件变更/拔卡会使缓存失效。
// One 82x82 gray avatar, never a full frame or second font; file changes/removal invalidate it.
static EXT_RAM_BSS_ATTR uint8_t s_avatar_pixels[82*82];
static char s_avatar_path[288];
static bool s_avatar_ready, s_avatar_pending;
static char s_main_wifi[33];
static bool s_main_wifi_saved;
static void render_content(app_ctx_t *ctx, uint8_t *fb) {
#if KIIKO_BOARD_METALIO47
    if(s_page==SETTINGS_ONLINE_FONTS){ui_online_fonts_draw(&s_online_fonts,fb);return;}
    if(s_page==SETTINGS_FRONTLIGHT) {
        epd_fill_rect((EpdRect){0,0,684,1216},UI_GRAY_WHITE,fb); back_header(fb,"前光与振动");
        char value[48]; snprintf(value,sizeof(value),"%u%%",metalio_brightness());
        row(fb,300,"亮度",value); row(fb,390,"降低 10%","增加 10%");
        snprintf(value,sizeof(value),"%u%%",metalio_warmth()); row(fb,530,"暖光比例",value);
        row(fb,620,"冷光","暖光"); row(fb,750,"前光",metalio_frontlight_enabled()?"开启":"关闭");
        row(fb,850,"触摸振动",metalio_haptic_enabled()?"开启":"关闭");
        settings_navigation(fb); return;
    }
#else
#endif
    (void)ctx;
    if (s_page == SETTINGS_PIN_ENTRY) { ui_pinpad_paint(fb, &s_pinpad, ui_pinpad_full()); return; }
    ui_clear_page(fb);
    if (s_page == SETTINGS_FACTORY_RESET) {
        ui_nav_status(fb);
        back_header(fb,"恢复出厂设置");
        ui_text_box(fb,(EpdRect){54,260,576,170},26,
            "重置系统偏好、资料卡、WiFi、蓝牙配对和锁屏密码。",EPD_DRAW_ALIGN_LEFT,false);
        ui_text_box(fb,(EpdRect){54,450,576,170},23,
            "保留书籍、字体、图片、阅读记录和硬件校准。",EPD_DRAW_ALIGN_LEFT,false);
        if(s_reset_confirm)ui_text_box(fb,(EpdRect){54,645,576,80},23,"确认后将恢复默认设置并重启。",EPD_DRAW_ALIGN_LEFT,false);
        if(s_reset_notice[0])ui_text_box(fb,(EpdRect){54,735,576,90},21,s_reset_notice,EPD_DRAW_ALIGN_LEFT,false);
        ui_draw_button(fb,(EpdRect){54,850,576,78},s_reset_pending?"正在恢复…":s_reset_confirm?"确认恢复并重启":"恢复出厂设置",true);
        ui_draw_button(fb,(EpdRect){54,950,576,78},"取消",false);
        settings_navigation(fb);return;
    }

    // 保留 ui_clear_page 的白底，灰阶只由头像、卡片与字形生成。
    // Keep ui_clear_page's white background; avatars, cards and glyphs alone generate grays.
    ui_nav_status(fb);
#if KIIKO_BOARD_METALIO47
    if (s_page == SETTINGS_SD_RECOVERY) {
        back_header(fb,"内存卡恢复");
        ui_text_fixed(fb,54,270,26,"重新检测内存卡与导入字体",EPD_DRAW_ALIGN_LEFT,false);
        ui_text_fixed(fb,54,325,23,"依次尝试降频、单线等兼容方式",EPD_DRAW_ALIGN_LEFT,false);
        ui_text_fixed(fb,54,380,23,"不格式化，不清除书籍和设置",EPD_DRAW_ALIGN_LEFT,false);
        app_sd_recovery_status_t status=app_sd_recovery_status();
        const char *message="挂卡失败或字体未显示时，可手动重试";
        switch(status.phase) {
            case APP_SD_RECOVERY_PREPARE: message="正在释放内存卡资源…";break;
            case APP_SD_RECOVERY_WAIT: message="正在等待存储任务结束…";break;
            case APP_SD_RECOVERY_MOUNT: message="正在重新挂载，请勿拔卡…";break;
            case APP_SD_RECOVERY_FONTS: message="已挂载，正在重新识别字体…";break;
            case APP_SD_RECOVERY_DONE: message="内存卡已恢复挂载";break;
            case APP_SD_RECOVERY_FAILED: message="恢复未完成，可稍后重试";break;
            default: break;
        }
        ui_text_fixed(fb,54,510,25,message,EPD_DRAW_ALIGN_LEFT,false);
        if(status.phase==APP_SD_RECOVERY_DONE) {
            char fonts[64];snprintf(fonts,sizeof(fonts),"已识别 %d 款导入字体",status.fonts);
            ui_text_fixed(fb,54,575,24,fonts,EPD_DRAW_ALIGN_LEFT,false);
            if(!status.selected_font_ready)
                ui_text_fixed(fb,54,635,22,"原选字体未能加载，请重新选择",EPD_DRAW_ALIGN_LEFT,false);
        } else if(status.phase==APP_SD_RECOVERY_FAILED) {
            ui_text_fixed(fb,54,575,21,esp_err_to_name(status.error),EPD_DRAW_ALIGN_LEFT,false);
            ui_text_fixed(fb,54,635,22,"请检查卡是否插好，或更换内存卡",EPD_DRAW_ALIGN_LEFT,false);
        }
        if(s_sd_notice[0])ui_text_box(fb,(EpdRect){54,710,576,110},22,s_sd_notice,EPD_DRAW_ALIGN_LEFT,false);
        ui_draw_button(fb,sd_recovery_button(),app_sd_recovery_busy()?"正在恢复…":"开始恢复",false);
        settings_navigation(fb);return;
    }
#endif
    if (s_page == SETTINGS_LOCK_PIN) {
        back_header(fb, "锁屏密码");
        row(fb, 266, "四位数字密码", !lock_pin_available() ? "暂不可用" : lock_pin_enabled() ? "已开启" : "已关闭");
        if (!lock_pin_available()) ui_text_vc(fb, 342, 408, 24, "锁屏设置暂不可用", EPD_DRAW_ALIGN_CENTER, false);
        else if (lock_pin_enabled()) {
            row(fb, 406, "修改密码", "验证原密码  ›");
            row(fb, 512, "关闭密码", "验证原密码  ›");
#if KIIKO_BOARD_METALIO47
            const unsigned grace=app_settings_pin_grace_code();
            const char *text=grace==1?"5 分钟":grace==2?"1 小时":grace==3?"8 小时":grace==4?"24 小时":"关闭";
            row(fb,pin_grace_row().y+12,"解锁宽限期",text);
#endif
        } else row(fb, 406, "开启密码", "设置四位密码  ›");
#if KIIKO_BOARD_METALIO47
        if(s_notice[0])ui_text_vc(fb,342,730,23,s_notice,EPD_DRAW_ALIGN_CENTER,false);
        ui_text_vc(fb,342,800,21,"修改和关闭密码需验证原密码",EPD_DRAW_ALIGN_CENTER,false);
#else
        if (s_notice[0]) ui_text_vc(fb, 342, 680, 23, s_notice, EPD_DRAW_ALIGN_CENTER, false);
        ui_text_vc(fb, 342, 752, 21, "修改和关闭密码需验证原密码", EPD_DRAW_ALIGN_CENTER, false);
#endif
        settings_navigation(fb); return;
    }
    if (s_page == SETTINGS_PROFILE) {
        back_header(fb, "个人资料");
        ui_text(fb, 42, 214, 21, "自定义名称与头像", EPD_DRAW_ALIGN_LEFT, false);
        row(fb, 266, "设备名称", app_settings_device_name());
        row(fb, 366, "更换头像", app_settings_avatar_path()[0] ? "已选择图片  ›" : "默认图标  ›");
        settings_navigation(fb);
        return;
    }
    if (s_page == SETTINGS_AVATAR) {
        back_header(fb, "选择头像");
        section(fb, 232, "TF 卡 pictures 文件夹中的 JPG / PNG 图片");
        row(fb, 270, "使用默认图标", app_settings_avatar_path()[0] ? "选择  ›" : "当前  ✓");
        if (!s_wallpaper_count) ui_text(fb, 52, 384, 23, "未找到图片，请放入 pictures 文件夹", EPD_DRAW_ALIGN_LEFT, false);
        for (int i = 0; i < 7; ++i) {
            int index = s_wallpaper_page * 7 + i;
            if (index >= s_wallpaper_count) break;
            EpdRect box = {36, 374 + i * 96, 612, 80};
            bool active = !strcmp(s_wallpapers[index].path, app_settings_avatar_path());
            settings_card(fb, box, 17, active ? 0xd0 : UI_GRAY_WHITE, 0x70);
            char name[96]; snprintf(name, sizeof(name), "%s", s_wallpapers[index].name);
            fit_value(name, 490);
            ui_text_vc(fb, 60, box.y + 40, 24, name, EPD_DRAW_ALIGN_LEFT, false);
            if (active) epd_fill_circle(611, box.y + 40, 7, UI_GRAY_BLACK, fb);
        }
        settings_navigation(fb);
        return;
    }
    if (s_page == SETTINGS_TEXT_EDIT) {
        back_header(fb, s_editor_signature ? "状态栏签名" : "设备名称");
        ui_text(fb, 642, 95, 24, "完成", EPD_DRAW_ALIGN_RIGHT, false);
        ui_text(fb, 36, 201, 21, s_editor_signature ? "状态栏中间显示，留空则隐藏" : "显示在设置页的资料卡", EPD_DRAW_ALIGN_LEFT, false);
        ui_text_input_draw(fb, &s_editor_input, (EpdRect){36, 243, 612, 82}, 28, false, NULL);
        if (s_editor_notice[0]) ui_text_fixed_vc(fb, 36, 510, 22, s_editor_notice, EPD_DRAW_ALIGN_LEFT, false);
        ui_keyboard_draw(fb, UI_SYSTEM_KEYBOARD_TOP);
        settings_navigation(fb);
        return;
    }
    if (s_page == SETTINGS_SHELF_STYLE) {
        static const char *const styles[] = {"纯文字书架", "深色书轨", "液态玻璃书架", "列表书架"};
        static const char *const descriptions[] = {"无封面纯文字 · 每页 9 本", "每页 9 本", "薄玻璃挡条 · 每页 9 本", "作者与进度 · 每页 4 本"};
        for (int i = 0; i < SHELF_STYLE_CHOICES; ++i) {
            int y = 263 + i * 253 - s_style_scroll;
            if (y + 230 < 242 || y >= settings_viewport_end()) continue;
            EpdRect card = {36, y, 612, 230};
            int style = s_shelf_style_ids[i];
            bool active = app_settings_shelf_style() == style;
            settings_card(fb, card, 24, active ? 0xd0 : UI_GRAY_WHITE,
                          active ? 0x58 : 0x70);
            draw_style_thumbnail(fb, style, y + 11);
            if (y + 188 >= 242 && y + 222 < settings_viewport_end()) ui_text_box(fb, (EpdRect){68,y+180,230,42}, 23, styles[i], EPD_DRAW_ALIGN_LEFT, false);
            if (y + 192 >= 242 && y + 220 < settings_viewport_end()) ui_text_box(fb, (EpdRect){310,y+184,272,36}, 17, descriptions[i], EPD_DRAW_ALIGN_LEFT, false);
            if (y + 194 >= 242 && y + 220 < settings_viewport_end()) {
                epd_draw_circle(609, y + 207, 13, UI_GRAY_BLACK, fb);
                if (active) epd_fill_circle(609, y + 207, 6, UI_GRAY_BLACK, fb);
            }
        }
        ui_fill_rect_fast((EpdRect){0,0,UI_LOCK_WIDTH,242},UI_GRAY_WHITE,fb);
        ui_fill_rect_fast((EpdRect){0,settings_viewport_end(),UI_LOCK_WIDTH,UI_LOCK_HEIGHT-settings_viewport_end()},UI_GRAY_WHITE,fb);
        ui_nav_status(fb);ui_nav_back(fb,36,79);
        ui_text_vc(fb,342,107,34,"书架样式",EPD_DRAW_ALIGN_CENTER,false);
        ui_text(fb,36,207,23,"选择书架外观与排列方式",EPD_DRAW_ALIGN_LEFT,false);
        settings_navigation(fb);
        return;
    }
    if (s_page == SETTINGS_TIME_EDIT) {
        ui_nav_back(fb, 36, 79);
        ui_text(fb, 36, 151, 47, "日期与时间", EPD_DRAW_ALIGN_LEFT, false);
        ui_text(fb, 36, 216, 23, "北京时间 · UTC+8", EPD_DRAW_ALIGN_LEFT, false);
        ui_hairline(fb, 259, 36, 612, UI_GRAY_LIGHT);
        static const char *const labels[] = {"年", "月", "日", "时", "分"};
        int values[] = {s_year, s_month, s_day, s_hour, s_minute};
        for (int i = 0; i < 5; ++i) {
            int x = 36 + i * 122;
            ui_text(fb, x + 52, 300, 24, labels[i], EPD_DRAW_ALIGN_CENTER, false);
            ui_draw_control_frame(fb, (EpdRect){x, 354, 106, 62}, 8, UI_GRAY_BLACK);
            ui_text_vc(fb, x + 53, 385, 30, "+", EPD_DRAW_ALIGN_CENTER, false);
            char value[8]; snprintf(value, sizeof(value), i == 0 ? "%04d" : "%02d", values[i]);
            ui_text(fb, x + 53, 456, i == 0 ? 34 : 39, value, EPD_DRAW_ALIGN_CENTER, false);
            ui_draw_control_frame(fb, (EpdRect){x, 535, 106, 62}, 8, UI_GRAY_BLACK);
            ui_text_vc(fb, x + 53, 566, 30, "−", EPD_DRAW_ALIGN_CENTER, false);
        }
        ui_text(fb, 36, 649, 23, "点上方 + 或下方 − 调整数字", EPD_DRAW_ALIGN_LEFT, false);
        ui_draw_button(fb, (EpdRect){36, 767, 612, 78}, "保存时间", false);
        ui_draw_button(fb, (EpdRect){36, 874, 612, 78}, "取消", false);
        if (s_notice[0]) ui_text(fb, 36, 996, 22, s_notice, EPD_DRAW_ALIGN_LEFT, false);
        return;
    }
    if (s_page == SETTINGS_WIFI) {
        back_header(fb, "WiFi");
        section(fb, 253, "已保存网络");
        row(fb, 296, s_main_wifi_saved ? s_main_wifi : "尚未配置", s_main_wifi_saved ? "已保存" : "");
        row(fb, 408, "连接或更改网络", "前往传输  ›");
        ui_text(fb, 54, 529, 21, "配网后可在日期与时间中进行 WiFi 对时。", EPD_DRAW_ALIGN_LEFT, false);
        settings_navigation(fb);
        return;
    }
    if (s_page == SETTINGS_SYSTEM_FONT) {
        back_header(fb, "系统字体");
#if KIIKO_BOARD_METALIO47
        ui_online_fonts_draw_entry(fb,79);
#endif
        system_font_layout_t l = system_font_layout();
        settings_card(fb,l.size,22,UI_GRAY_WHITE,0x70);
        char size[16]; snprintf(size,sizeof(size),"%u%%",app_settings_system_font_size());
#if KIIKO_BOARD_METALIO47
        ui_text_vc(fb,60,231,27,"系统字号",EPD_DRAW_ALIGN_LEFT,false);
        ui_text_vc(fb,589,231,27,size,EPD_DRAW_ALIGN_RIGHT,false);
        ui_text_vc(fb,60,285,18,"轻点切换，最大 200%",EPD_DRAW_ALIGN_LEFT,false);
        ui_draw_icon(fb,619,231,28,UI_ICON_ROTATE_CW,0x38);
#else
        if (settings_stacked()) {
            ui_text_vc(fb,60,247,27,"系统字号",EPD_DRAW_ALIGN_LEFT,false);
            ui_text_vc(fb,589,247,27,size,EPD_DRAW_ALIGN_RIGHT,false);
            ui_text_vc(fb,60,328,18,"轻点切换，最大 200%",EPD_DRAW_ALIGN_LEFT,false);
        } else {
            ui_text_vc(fb,58,227,25,"系统字号",EPD_DRAW_ALIGN_LEFT,false);
            ui_text_vc(fb,58,269,18,"轻点切换，最大 200%",EPD_DRAW_ALIGN_LEFT,false);
            ui_text_vc(fb,589,247,26,size,EPD_DRAW_ALIGN_RIGHT,false);
        }
        ui_draw_icon(fb,619,247,28,UI_ICON_ROTATE_CW,0x38);
#endif
        section(fb,l.preview_title,"效果预览");
        settings_card(fb,l.preview,22,UI_GRAY_WHITE,0x70);
#if KIIKO_BOARD_METALIO47
        ui_text_vc(fb,60,l.preview.y+43,29,"阅读，让时间慢下来",EPD_DRAW_ALIGN_LEFT,false);
        ui_text_vc(fb,60,l.preview.y+112,25,"Aa 123",EPD_DRAW_ALIGN_LEFT,false);
#else
        ui_text_vc(fb,60,l.preview.y+(settings_stacked()?68:51),29,"阅读，让时间慢下来",EPD_DRAW_ALIGN_LEFT,false);
        ui_text_vc(fb,60,l.preview.y+(settings_stacked()?151:107),25,"Aa 123",EPD_DRAW_ALIGN_LEFT,false);
#endif
        section(fb,l.font_title,"选择字体");
        const char *selected = app_settings_system_font_path();
        int count = ttf_font_count(), first = s_font_page*l.slots;
#if KIIKO_BOARD_METALIO47
        char total[32];snprintf(total,sizeof(total),"共 %d 款",count+1);
        ui_text_vc(fb,648,l.font_title+ui_text_effective_px(22)/2,18,total,EPD_DRAW_ALIGN_RIGHT,false);
#endif
        for (int slot=0;slot<l.slots && first+slot<=count;++slot) {
            int index=first+slot;
            const ttf_font_item_t *item=index?ttf_font_item(index-1):NULL;
#if KIIKO_BOARD_METALIO47
            bool is_ttc = item && ttf_font_path_is_ttc(item->path);
            bool active = item ? (is_ttc ? ttf_font_same_file(selected, item->path) : !strcmp(selected, item->path))
                               : !selected[0];
#else
            bool active=item?!strcmp(selected,item->path):!selected[0];
#endif
            EpdRect box=system_font_item_rect(slot);
            settings_card(fb,box,20,active?0xe0:UI_GRAY_WHITE,0x70);
            char label[TTF_FONT_NAME_MAX];
#if KIIKO_BOARD_METALIO47
            const char *disp_path = (is_ttc && active) ? selected : (item ? item->path : NULL);
            snprintf(label,sizeof(label),"%s",disp_path?system_font_label(disp_path):"思源黑体（内建）");
            settings_fit_text(label,26,box.width-(is_ttc?166:100));
            ui_text_box(fb,(EpdRect){60,box.y+8,box.width-(is_ttc?166:100),box.height-16},26,label,EPD_DRAW_ALIGN_LEFT,false);
            if (is_ttc) {
                ui_text_fixed_vc(fb, active ? 592 : 620, box.y + box.height / 2, 18,
                                 "合集 ›", EPD_DRAW_ALIGN_RIGHT, false);
            }
#else
            snprintf(label,sizeof(label),"%s",item?system_font_label(item->path):"思源黑体（内建）");
            settings_fit_text(label,26,box.width-100);
            ui_text_vc(fb,60,box.y+box.height/2,26,label,EPD_DRAW_ALIGN_LEFT,false);
#endif
            if (active) epd_fill_circle(613,box.y+box.height/2,6,UI_GRAY_BLACK,fb);
        }
#if KIIKO_BOARD_METALIO47
        char pages[32];
#else
        char pages[24];
#endif
        snprintf(pages,sizeof(pages),"%d / %d",s_font_page+1,(count+l.slots)/l.slots);
#if KIIKO_BOARD_METALIO47
        int page_count=(count+l.slots)/l.slots;
        for(int next=0;next<2;++next) {
            EpdRect r=system_font_page_button(next);
            bool enabled=next?s_font_page+1<page_count:s_font_page>0;
            settings_card(fb,r,18,UI_GRAY_WHITE,enabled?0x50:0xc0);
            ui_draw_icon(fb,r.x+r.width/2,r.y+r.height/2,28,
                next?UI_ICON_CHEVRON_RIGHT:UI_ICON_CHEVRON_LEFT,enabled?UI_GRAY_BLACK:0xc0);
        }
        if(s_notice[0])ui_text_box(fb,(EpdRect){190,settings_viewport_end()-66,304,48},18,s_notice,EPD_DRAW_ALIGN_CENTER,false);
        else ui_text_vc(fb,342,settings_viewport_end()-42,20,pages,EPD_DRAW_ALIGN_CENTER,false);
#else
        ui_text_fixed_vc(fb,648,settings_viewport_end()-16,18,pages,EPD_DRAW_ALIGN_RIGHT,false);
        if (s_notice[0]) ui_text_fixed_vc(fb,42,settings_viewport_end()-16,18,s_notice,EPD_DRAW_ALIGN_LEFT,false);
#endif
        settings_navigation(fb);
#if KIIKO_BOARD_METALIO47
        if (s_ttc_picker_open) draw_ttc_picker(fb);
#endif
        if (s_font_sync_confirm) draw_system_font_sync(fb);
        return;
    }
    if (s_page == SETTINGS_SYSTEM_SIZE) {
        back_header(fb, "系统字号");
        section(fb, 248, "界面文字大小");
        for (int i = 0; i < 11; ++i) {
            int value = 100 + i * 10;
            EpdRect box = {36 + (i % 2) * 316, 298 + (i / 2) * 122, 296, 102};
            bool active = app_settings_system_font_size() == value;
            settings_card(fb, box, 20, active ? 0xd0 : UI_GRAY_WHITE, 0x70);
            char label[48]; snprintf(label, sizeof(label), "%d%%", value);
            ui_text_vc(fb, box.x + 24, box.y + 51, 29, label, EPD_DRAW_ALIGN_LEFT, false);
            if (active) epd_fill_circle(box.x + box.width - 25, box.y + 51, 8, UI_GRAY_BLACK, fb);
        }
        settings_navigation(fb);
        return;
    }
    if (s_page == SETTINGS_MAIN_REFRESH) {
        back_header(fb, "主页刷新模式");
        section(fb, 248, "首页 · 书架 · 文件管理 · 设置");
        const char* names[] = {"普通", "快刷", "水波纹"};
        const char* details[] = {"保留灰阶层次，兼顾画面清晰度", "黑白快刷，亚克力用细棋盘格", "以水波纹切换页面，保留灰阶"};
        for (int i = 0; i < 3; ++i) {
            const EpdRect box = {36, 298 + i * 158, 612, 132};
            const bool active = app_settings_main_refresh_mode() == (app_main_refresh_mode_t)i;
            settings_card(fb, box, 22, active ? 0xd0 : UI_GRAY_WHITE, 0x58);
            ui_text_vc(fb, 64, box.y + 38, 30, names[i], EPD_DRAW_ALIGN_LEFT, false);
            char detail[128]; snprintf(detail, sizeof(detail), "%s", details[i]); fit_value(detail, 498);
            ui_text_vc(fb, 64, box.y + 89, 22, detail, EPD_DRAW_ALIGN_LEFT, false);
            if (active) epd_fill_circle(607, box.y + 38, 8, UI_GRAY_BLACK, fb);
        }
        settings_navigation(fb);
        return;
    }
    if (s_page == SETTINGS_SYSTEM_CONTRAST) {
        back_header(fb, "系统对比度");
        section(fb, 248, "调整系统界面的灰阶层次与清晰度");
        static const char *const names[] = {"柔和", "标准", "清晰", "鲜明", "高对比"};
        for (int i = 0; i < 5; ++i) {
            int value = 100 + i * 10;
            EpdRect box = {36, 298 + i * 116, 612, 90};
            bool active = app_settings_system_contrast() == value;
            settings_card(fb, box, 20, active ? 0xd0 : UI_GRAY_WHITE, 0x70);
            ui_text_vc(fb, 64, box.y + 45, 28, names[i], EPD_DRAW_ALIGN_LEFT, false);
            char shown[16]; snprintf(shown, sizeof(shown), "%d%%", value);
            ui_text_vc(fb, 570, box.y + 45, 22, shown, EPD_DRAW_ALIGN_RIGHT, false);
            if (active) epd_fill_circle(605, box.y + 45, 8, UI_GRAY_BLACK, fb);
        }
        settings_navigation(fb);
        return;
    }
    if (s_page == SETTINGS_LOCK_STYLE) {
        back_header(fb, "锁屏样式");
        section(fb, 248, "选择电源键锁屏后的画面");
        const char *labels[] = {"壁纸锁屏", "阅读票根", "书架拼贴", "透明 PNG 书封", "时钟锁屏"};
        const char *details[] = {
            "使用 TF 卡中的 JPG / PNG 图片",
            "书封、进度和阅读记录",
            "真实封面 · 名称与数量 · 系统字体",
            "当前页面作底 · 白底 PNG 自动去白",
            "每分钟省电局刷 · 不唤醒触摸与 TF 卡",
        };
        const uint8_t values[] = {1, 0, 2, 3, 4};
        for (int i = 0; i < 5; ++i) {
            EpdRect box = {36, 286 + i * 124, 612, 108};
            bool active = app_settings_lock_style() == values[i];
            settings_card(fb, box, 22, active ? 0xd0 : UI_GRAY_WHITE, 0x70);
            ui_text(fb, 64, box.y + 18, 29, labels[i], EPD_DRAW_ALIGN_LEFT, false);
            ui_text(fb, 64, box.y + 64, 19, details[i], EPD_DRAW_ALIGN_LEFT, false);
            if (active) epd_fill_circle(609, box.y + 54, 8, UI_GRAY_BLACK, fb);
        }
        ui_text(fb,54,936,21,"透明书封放入 pictures · 推荐 684 × 1216",EPD_DRAW_ALIGN_LEFT,false);
        if (app_settings_wallpaper_path()[0])
            row(fb, 990, "当前壁纸", strrchr(app_settings_wallpaper_path(), '/') + 1);
        settings_navigation(fb);
        return;
    }
    if (s_page == SETTINGS_WALLPAPER) {
        back_header(fb,s_bookmark_picker?"选择透明书封":"选择壁纸");
        section(fb,244,s_bookmark_picker?"pictures · 透明 PNG · 保留整张画布":"TF 卡图片 · JPG / PNG · 不超过 50 MB");
        if (!s_wallpaper_count)
            ui_text(fb, 54, 325, 25, "未找到图片，请放入 TF 卡的 pictures 文件夹", EPD_DRAW_ALIGN_LEFT, false);
        for (int i = 0; i < 8; ++i) {
            int index = s_wallpaper_page * 8 + i;
            if (index >= s_wallpaper_count) break;
            EpdRect box = {36, 292 + i * 92, 612, 78};
            bool active = !strcmp(s_wallpapers[index].path,s_bookmark_picker?app_settings_bookmark_path():app_settings_wallpaper_path());
            settings_card(fb, box, 18, active ? 0xd0 : UI_GRAY_WHITE, 0x70);
            char name[96]; snprintf(name, sizeof(name), "%s", s_wallpapers[index].name);
            fit_value(name, 490);
            ui_text_vc(fb, 60, box.y + 39, 24, name, EPD_DRAW_ALIGN_LEFT, false);
            if (active) epd_fill_circle(609, box.y + 39, 6, UI_GRAY_BLACK, fb);
        }
        settings_navigation(fb);
        return;
    }
    if (s_page == SETTINGS_WALLPAPER_PREVIEW) {
        back_header(fb,s_bookmark_picker?"预览透明书封":"预览壁纸");
        EpdRect image = {166, 194, 352, 626};
        ui_fill_round_rect(fb, image, 8, UI_GRAY_WHITE);
        s_wallpaper_preview_ok = s_wallpaper_selected >= 0 && s_wallpaper_selected < s_wallpaper_count &&
            (s_bookmark_picker ? s_bookmark_preview != NULL : ui_wallpaper_draw(fb, s_wallpapers[s_wallpaper_selected].path, image));
        if(s_bookmark_picker && s_bookmark_preview)book_lock_bookmark_preview_paint(fb,s_bookmark_preview,image);
        ui_draw_round_rect(fb, image, 8, 0x70);
        if (!s_wallpaper_preview_ok)
            ui_text_vc(fb, 342, 507, 23, s_bookmark_picker?"PNG无法加载，请更换图片":"图片无法预览", EPD_DRAW_ALIGN_CENTER, false);
        if (s_wallpaper_selected >= 0 && s_wallpaper_selected < s_wallpaper_count) {
            char name[96]; snprintf(name, sizeof(name), "%s", s_wallpapers[s_wallpaper_selected].name);
            fit_value(name, 570);
            ui_text_vc(fb, 342, 859, 24, name, EPD_DRAW_ALIGN_CENTER, false);
            char position[40];
            snprintf(position, sizeof(position), "%d / %d · 上下滑动切换", s_wallpaper_selected + 1, s_wallpaper_count);
            ui_text_vc(fb, 342, 908, 20, position, EPD_DRAW_ALIGN_CENTER, false);
        }
        if (s_wallpaper_preview_ok) {
            EpdRect button = {94, 962, 496, 70};
            ui_fill_round_rect(fb, button, 22, 0x30);
            ui_text_vc(fb, 342, 997, 25, s_bookmark_picker?"使用透明书封":"设为锁屏壁纸", EPD_DRAW_ALIGN_CENTER, true);
        }
        if (s_wallpaper_confirm) {
            EpdRect dialog = {68, 435, 548, 306};
            ui_fill_round_rect(fb, dialog, 26, UI_GRAY_WHITE);
            ui_draw_control_frame(fb, dialog, 26, 0x50);
            ui_text_vc(fb, 342, 503, 31, s_bookmark_picker?"开启透明书封锁屏？":"设为壁纸锁屏？", EPD_DRAW_ALIGN_CENTER, false);
            ui_text_vc(fb, 342, 565, 20, s_bookmark_picker?"以锁屏前当前页面为背景":"确认后，短按电源键将显示此图片", EPD_DRAW_ALIGN_CENTER, false);
            EpdRect cancel = {94, 643, 232, 68}, confirm = {358, 643, 232, 68};
            ui_fill_round_rect(fb, cancel, 18, 0xe0);
            ui_fill_round_rect(fb, confirm, 18, 0x30);
            ui_text_vc(fb, 210, 677, 24, "取消", EPD_DRAW_ALIGN_CENTER, false);
            ui_text_vc(fb, 474, 677, 24, "确认", EPD_DRAW_ALIGN_CENTER, true);
        }
        settings_navigation(fb);
        return;
    }
    if (s_page == SETTINGS_TIME) {
        back_header(fb, "日期与时间");
        time_t now = time(NULL);
        char shown[64] = "未设置";
        if (now >= 1704067200) {
            struct tm tm; time_t local = now + 8 * 3600;
            if (gmtime_r(&local, &tm)) snprintf(shown, sizeof(shown), "%04d-%02d-%02d  %02d:%02d",
                tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
        }
        section(fb, 253, "当前时间 · 北京时间");
        row(fb, 296, shown, "");
        row(fb, 407, "通过 WiFi 对时", "立即同步  ›");
        row(fb, 518, "手动设置", "编辑  ›");
        ui_text(fb, 54, 656, 21, "对时成功后由内部时钟持续走时；无需保持联网。", EPD_DRAW_ALIGN_LEFT, false);
        ui_text(fb, 54, 694, 21, "长时间离线可能产生误差，建议定期重新对时。", EPD_DRAW_ALIGN_LEFT, false);
        if (s_notice[0]) ui_text(fb, 54, 772, 22, s_notice, EPD_DRAW_ALIGN_LEFT, false);
        settings_navigation(fb);
        return;
    }
    if (s_page == SETTINGS_AUTO_LOCK) {
        back_header(fb, "自动休眠锁屏");
        section(fb, 228, "无操作后自动锁屏");
        const char *labels[] = {"1 分钟", "10 分钟", "30 分钟", "关闭"};
        const uint8_t values[] = {1, 10, 30, 0};
        for (int i = 0; i < 4; ++i) {
            EpdRect box = {36, 272 + i * 112, 612, 92};
            bool active = app_settings_auto_lock_minutes() == values[i];
            settings_card(fb, box, 20, active ? 0xd0 : UI_GRAY_WHITE, 0x70);
            ui_text_vc(fb, 64, box.y + box.height / 2, 30, labels[i], EPD_DRAW_ALIGN_LEFT, false);
            if (active) epd_fill_circle(609, box.y + box.height / 2, 8, UI_GRAY_BLACK, fb);
        }
        ui_text(fb, 48, 760, 23, "操作后重新计时，传输和升级期间暂停", EPD_DRAW_ALIGN_LEFT, false);
#if KIIKO_BOARD_METALIO47
        ui_text(fb, 48, 810, 23, "省电选项见“关机睡眠”", EPD_DRAW_ALIGN_LEFT, false);
#else
        ui_text(fb, 48, 810, 23, "锁屏先浅睡，10 分钟后进入深睡", EPD_DRAW_ALIGN_LEFT, false);
#endif
        settings_navigation(fb);
        return;
    }
#if KIIKO_BOARD_METALIO47
    if (s_page == SETTINGS_POWER_SLEEP) {
        back_header(fb, "关机睡眠");
        section(fb, 232, "选择短按与自动锁屏后的省电方式");
        const uint8_t modes[] = {
            APP_SHUTDOWN_LIGHT_10M, APP_SHUTDOWN_LIGHT_30M,
            APP_SHUTDOWN_NEVER, APP_SHUTDOWN_IMMEDIATE
        };
        const char *labels[] = {
            "浅睡 10 分钟后关机",
            "浅睡 30 分钟后关机",
            "永不关机（保持浅睡）",
            "彻底断电",
        };
        const char *details[] = {
            "浅睡可唤醒；10 分钟后关机",
            "浅睡可唤醒；30 分钟后关机",
            "持续浅睡待机，按键直接唤醒",
            "立即关机，长按电源键开机",
        };
        uint8_t cur = app_settings_shutdown_mode();
        for (int i = 0; i < 4; ++i) {
            EpdRect box = {36, 286 + i * 116, 612, 102};
            bool active = cur == modes[i];
            settings_card(fb, box, 20, active ? 0xd0 : UI_GRAY_WHITE, 0x70);
            ui_text(fb, 64, box.y + 16, 24, labels[i], EPD_DRAW_ALIGN_LEFT, false);
            ui_text(fb, 64, box.y + 60, 19, details[i], EPD_DRAW_ALIGN_LEFT, false);
            if (active) epd_fill_circle(609, box.y + 51, 8, UI_GRAY_BLACK, fb);
        }
        ui_text(fb, 54, 776, 18, "关机前保存进度并同步 RTC", EPD_DRAW_ALIGN_LEFT, false);
        ui_text(fb, 54, 814, 18, "USB 连接时暂缓休眠", EPD_DRAW_ALIGN_LEFT, false);
        ui_text(fb, 54, 852, 18, "电源菜单滑动关机始终直接断电", EPD_DRAW_ALIGN_LEFT, false);
        settings_navigation(fb);
        return;
    }
#else
    if (s_page == SETTINGS_POWER_SLEEP) {
        back_header(fb, "关机睡眠");
        section(fb, 236, "选择电源菜单中“关机”的方式");
        const char *shutdown_labels[] = {"彻底关机", "先浅睡，10 分钟后深睡"};
        const char *shutdown_details[] = {"完全断电，长按电源键开机",
                                          "锁屏画面保留；深睡后短按电源键开机"};
        for (int i = 0; i < 2; ++i) {
            int y = 278 + i * 136;
            bool active = app_settings_staged_shutdown() == (i == 1);
            settings_card(fb, (EpdRect){36, y, 612, 124}, 22, active ? 0xd0 : UI_GRAY_WHITE, 0x70);
            ui_text(fb, 64, y + 20, 29, shutdown_labels[i], EPD_DRAW_ALIGN_LEFT, false);
            ui_text(fb, 64, y + 72, 20, shutdown_details[i], EPD_DRAW_ALIGN_LEFT, false);
            if (active) epd_fill_circle(609, y + 62, 8, UI_GRAY_BLACK, fb);
        }
        ui_text(fb, 54, 558, 21, "浅睡时按键直接返回，深睡时会重新开机。", EPD_DRAW_ALIGN_LEFT, false);
        ui_text(fb, 54, 594, 21, "锁屏样式同时适用于壁纸与阅读票根。", EPD_DRAW_ALIGN_LEFT, false);
        settings_navigation(fb);
        return;
    }
#endif
    if (s_page == SETTINGS_BOOT) {
        back_header(fb, "电脑刷机");
        settings_card(fb, (EpdRect){36, 254, 612, 298}, 22, UI_GRAY_WHITE, 0x70);
#if KIIKO_BOARD_METALIO47
        ui_text(fb, 60, 288, 29, "准备 BOOT 下载口", EPD_DRAW_ALIGN_LEFT, false);
        ui_text(fb, 60, 350, 22, "用于本机 S31 固件更新或故障恢复", EPD_DRAW_ALIGN_LEFT, false);
        ui_draw_button(fb, (EpdRect){60, 438, 564, 78}, s_boot_pending ? "正在准备" :
            app_download_active() ? "重新恢复下载口" : "恢复下载口", false);
        ui_text(fb, 48, 620, 22, s_boot_notice[0] ? s_boot_notice :
            app_download_active() ? (s_boot_connected ? "USB 已连接，请在电脑点击“检查连接”" :
                "等待 USB 连接，可点击上方按钮重新检测") :
            "连接 USB 后准备下载口，再到电脑检查连接", EPD_DRAW_ALIGN_LEFT, false);
        ui_text(fb, 48, 670, 20, "电脑将触发下载模式；等待时可返回退出。", EPD_DRAW_ALIGN_LEFT, false);
        ui_text(fb, 48, 714, 20, "电脑确认 S31 身份后，才表示进入 ROM。", EPD_DRAW_ALIGN_LEFT, false);
#else
        ui_text(fb, 60, 288, 29, "进入 BOOT 模式", EPD_DRAW_ALIGN_LEFT, false);
        ui_text(fb, 60, 350, 22, "用于官网完整刷机或故障恢复", EPD_DRAW_ALIGN_LEFT, false);
        ui_draw_button(fb, (EpdRect){60, 438, 564, 78}, s_boot_pending ? "正在进入" : "进入 BOOT 模式", false);
        ui_text(fb, 48, 620, 22, "请用 USB 连接电脑，再打开官网刷机页", EPD_DRAW_ALIGN_LEFT, false);
#endif
        settings_navigation(fb); return;
    }
    if (s_page == SETTINGS_UPGRADE) {
        back_header(fb, "系统升级");
        settings_card(fb, (EpdRect){36, 202, 612, 120}, 22, UI_GRAY_WHITE, 0x70);
        ui_text(fb, 60, 224, 22, "当前版本", EPD_DRAW_ALIGN_LEFT, false);
        ui_text(fb, 60, 264, 29, esp_app_get_description()->version, EPD_DRAW_ALIGN_LEFT, false);
        if (s_upgrade_confirm) {
            settings_card(fb, (EpdRect){36, 356, 612, 344}, 22, UI_GRAY_WHITE, 0x70);
            ui_text_fixed(fb, 60, 383, 31, "确认 TF 卡升级", EPD_DRAW_ALIGN_LEFT, false);
            ui_text_fixed(fb, 60, 447, 28, s_local_update.candidate_version, EPD_DRAW_ALIGN_LEFT, false);
            ui_text_fixed(fb, 60, 513, 24, "升级期间请保持供电", EPD_DRAW_ALIGN_LEFT, false);
            ui_text_fixed(fb, 60, 560, 23, "设置、阅读记录与 TF 卡文件保留", EPD_DRAW_ALIGN_LEFT, false);
            ui_draw_button(fb, upgrade_confirm_button(false), "取消", false);
            ui_draw_button(fb, upgrade_confirm_button(true), "确认升级", true);
        } else {
            settings_card(fb, (EpdRect){36, 356, 612, 262}, 22, UI_GRAY_WHITE, 0x70);
            ui_text(fb, 60, 383, 29, "TF 卡升级", EPD_DRAW_ALIGN_LEFT, false);
            ui_text(fb, 60, 433, 23, "升级包放在 TF 卡根目录", EPD_DRAW_ALIGN_LEFT, false);
#if KIIKO_BOARD_METALIO47
            ui_text(fb, 60, 480, 21, s_local_update.ready ? s_local_update.candidate_version : "放入 Metalio-S31-update.bin", EPD_DRAW_ALIGN_LEFT, false);
#else
            ui_text(fb, 60, 480, 21, s_local_update.ready ? s_local_update.candidate_version : "把官网升级包放入 TF 卡根目录", EPD_DRAW_ALIGN_LEFT, false);
#endif
            ui_draw_button(fb, (EpdRect){60, 534, 564, 62}, s_local_pending ? "正在安装，请勿断电" :
                s_local_update.ready ? "安装 TF 卡升级包" : "重新检查 TF 卡", s_local_update.ready);
        }
        if (s_upgrade_notice[0]) ui_text(fb, 48, 650, 21, s_upgrade_notice, EPD_DRAW_ALIGN_LEFT, false);
        ui_text(fb, 48, 703, 20, "首次安装或修复，请通过官网完整刷机", EPD_DRAW_ALIGN_LEFT, false);
        settings_navigation(fb);
        return;
    }
    if (s_page == SETTINGS_CONFIG) {
        back_header(fb, "保存与恢复配置");
        section(fb, 248, "换机或刷机后，快速恢复个性化设置");
        settings_card(fb, (EpdRect){36, 299, 612, 197}, 22, UI_GRAY_WHITE, 0x70);
        ui_text(fb, 60, 326, 26, "TF 卡根目录", EPD_DRAW_ALIGN_LEFT, false);
        ui_text(fb, 60, 377, 23, "配置备份文件", EPD_DRAW_ALIGN_LEFT, false);
        ui_text(fb, 60, 435, 19, "文字排版、设备资料、阅读记录与书签", EPD_DRAW_ALIGN_LEFT, false);
        ui_draw_button(fb, (EpdRect){36, 561, 612, 83}, "保存当前配置到 TF 卡", false);
        ui_draw_button(fb, (EpdRect){36, 681, 612, 83},
                       s_config_confirm ? "再次点按，确认恢复配置" : "从 TF 卡恢复配置", false);
        if (s_notice[0]) ui_text(fb, 48, 819, 21, s_notice, EPD_DRAW_ALIGN_LEFT, false);
        ui_text(fb, 48, 899, 19, "包含阅读记录、设备资料和已存 WiFi。", EPD_DRAW_ALIGN_LEFT, false);
        ui_text(fb, 48, 939, 19, "书籍、字体和图片仍需留在 TF 卡。", EPD_DRAW_ALIGN_LEFT, false);
        ui_text(fb, 48, 979, 19, "备份含 WiFi 密码，请妥善保管 TF 卡。", EPD_DRAW_ALIGN_LEFT, false);
        settings_navigation(fb);
        return;
    }
    if (s_page == SETTINGS_BLE_SCAN) {
        ui_nav_back(fb, 36, 79);
        ui_text_vc(fb, 342, 107, 34, "扫描设备", EPD_DRAW_ALIGN_CENTER, false);
        const ble_scan_layout_t l = ble_scan_layout();
        const int scroll = s_ble_scroll;
        // 持续扫描中：告诉用户正在找，以及找到几台。
        // Continuous scan: say that it is running and how many turned up.
        char head[64];
        if (ble_pt_scanning()) snprintf(head, sizeof(head), "正在搜索…已找到 %u 台", (unsigned)ble_scan_visible_count());
        else snprintf(head, sizeof(head), "扫描已停止");
        ui_text(fb, 44, l.status_top - scroll, 23, head, EPD_DRAW_ALIGN_LEFT, false);
        for (int i = 0; i < l.device_rows; ++i) {
            const ble_pt_device_t *dev = ble_scan_visible_at(i);
            if (!dev) continue;
            char label[48];
            snprintf(label, sizeof(label), "%s", dev->name);
            fit_value(label, 360);
            char value[44];
            snprintf(value, sizeof(value), "%d dBm%s%s", dev->rssi, dev->hid ? " · HID" : "",
                     dev->bonded ? " · 已配对" : "");
            int top = l.devices_top - scroll + i * BLE_ROW_H;
            if (top + BLE_ROW_H >= 190 && top < settings_viewport_end()) {
                settings_card(fb, (EpdRect){36, top, 612, BLE_ROW_H - 8}, 18, UI_GRAY_WHITE, 0x70);
                ui_text(fb, 60, top + 12, 25, label, EPD_DRAW_ALIGN_LEFT, false);
                ui_text(fb, 60, top + 45, 19, value, EPD_DRAW_ALIGN_LEFT, false);
                ui_draw_icon(fb,(624)-8,top + 38,26,UI_ICON_CHEVRON_RIGHT,UI_GRAY_BLACK);
            }
        }
        if (!l.device_rows)
            ui_text(fb, 44, l.devices_top - scroll + 18, 23, "附近还没有发现设备",
                    EPD_DRAW_ALIGN_LEFT, false);
        ui_fill_rect_fast((EpdRect){0, 0, UI_LOCK_WIDTH, 190}, UI_GRAY_WHITE, fb);
        ui_nav_status(fb);
        back_header(fb, "扫描设备");
        settings_navigation(fb);
        return;
    }
    if (s_page == SETTINGS_BLUETOOTH) {
        ui_nav_back(fb, 36, 79);
        ui_text_vc(fb, 342, 107, 34, "蓝牙翻页器", EPD_DRAW_ALIGN_CENTER, false);
        const ble_layout_t l = ble_layout();

        // 学习按键时把提示顶到最上面，用户不用滚回去看。
        // While learning, the prompt is pinned to the top so the user need not scroll back.
        if (s_ble_learning || s_ble_feedback[0]) {
            settings_card(fb, (EpdRect){36, 202 - s_ble_scroll, 612, 126}, 22, 0xd0, 0x58);
            ui_text_vc(fb, 342, 265 - s_ble_scroll, 24,
                       !s_ble_learning ? s_ble_feedback :
                       s_ble_learning == 1 ? "请按翻页器上「上一页」要用的键"
                                           : "请按翻页器上「下一页」要用的键",
                       EPD_DRAW_ALIGN_CENTER, false);
            if (!s_ble_learning)
                ui_text_vc(fb, 342, 305 - s_ble_scroll, 19, "轻点此处返回蓝牙开关", EPD_DRAW_ALIGN_CENTER, false);
        } else {
            setting_toggle(fb, l.toggle_top, "启用蓝牙", "开启后可配对蓝牙翻页器；关闭会释放蓝牙内存",
                           app_settings_ble_turner());
        }

        section(fb, l.status_top - 38, "状态");
        char ble_status[80];
        if (!app_settings_ble_turner()) snprintf(ble_status, sizeof(ble_status), "已关闭");
        else if (!ble_pt_running()) {
#if KIIKO_BOARD_METALIO47
            snprintf(ble_status, sizeof(ble_status), "启动中…");
#else
            read_pico_transfer_status_t network;
            read_pico_transfer_get_status(&network);
            snprintf(ble_status, sizeof(ble_status), network.state != READ_PICO_TRANSFER_STOPPED ? "WiFi 使用中，蓝牙暂停" : "启动中…");
#endif
        }
        else if (ble_pt_connected()) snprintf(ble_status, sizeof(ble_status), "已连接 %s", ble_pt_connected_name());
        else if (ble_pt_connecting()) snprintf(ble_status, sizeof(ble_status), "连接中…");
        else snprintf(ble_status, sizeof(ble_status), "未连接");
        ble_row(fb, l.status_top, "当前", ble_status);
        if (l.notice_top >= 0) ui_text(fb, 44, l.notice_top, 21, s_ble_notice, EPD_DRAW_ALIGN_LEFT, false);

        // 已配对：点行连接，右侧按钮删除。/ Bonded peers: the row connects, the button forgets.
        section(fb, l.bonds_title_top, "已配对");
        if (!l.bond_rows)
            ble_row(fb, l.bonds_title_top + 38, "暂无已配对设备", "");
        for (int i = 0; i < l.bond_rows && i < BLE_PT_MAX_BONDS; ++i) {
            const ble_pt_bond_t *bond = ble_pt_bond((uint8_t)i);
            if (!bond) continue;
            char label[40];
            snprintf(label, sizeof(label), "%s", bond->name[0] ? bond->name : bond->addr);
            fit_value(label, 300);
            const bool live = ble_pt_connected() && !strcmp(ble_pt_connected_name(), bond->name);
            ble_row(fb, l.bond_top[i], label, live ? "已连接" : "连接  ›");
            ui_draw_button(fb, ble_button_rect(l.bond_top[i]), "删除", false);
        }

        ble_row(fb, l.scan_entry_top, "添加翻页器", "扫描设备");
        ui_draw_icon(fb,(624)-8,l.scan_entry_top + 38,26,UI_ICON_CHEVRON_RIGHT,UI_GRAY_BLACK);

        section(fb, l.learn_title_top, "按键映射");
        static const char *const learn_names[] = {"上一页", "下一页"};
        static const ble_pt_action_t learn_actions[] = {BLE_PT_ACTION_PREV, BLE_PT_ACTION_NEXT};
        for (int i = 0; i < 2; ++i) {
            // 学到的键直接显示出来；没学过就走内置映射。
            // Show the learned key itself; with none, the built-in map applies.
            char bound_label[40];
            ble_pt_frame_t bound;
            if (ble_pt_binding(learn_actions[i], &bound)) format_bound_key(&bound, bound_label, sizeof(bound_label));
            else snprintf(bound_label, sizeof(bound_label), "内置按键");
            ble_row(fb, l.learn_top[i], learn_names[i], bound_label);
            ui_draw_button(fb, ble_button_rect(l.learn_top[i]), "学习", false);
        }
        ui_text(fb, 48, l.footer_top, 20, "上下、左右及 PageUp / PageDown 均可翻页", EPD_DRAW_ALIGN_LEFT, false);
        ui_text(fb, 48, l.footer_top + 34, 20, "仅支持 BLE 翻页器，按键只在阅读时生效", EPD_DRAW_ALIGN_LEFT, false);
        ui_fill_rect_fast((EpdRect){0, 0, UI_LOCK_WIDTH, 190}, UI_GRAY_WHITE, fb);
        ui_nav_status(fb);
        back_header(fb, "蓝牙翻页器");
        settings_navigation(fb);
        return;
    }
#if KIIKO_BOARD_METALIO47
    if (s_page == SETTINGS_KEY_BINDINGS) {
        key_picker_spec_t ai_short = key_picker_spec(KEY_PICK_AI_SHORT);
        key_picker_spec_t ai_long = key_picker_spec(KEY_PICK_AI_LONG);
        key_picker_spec_t pwr_short = key_picker_spec(KEY_PICK_PWR_SHORT);
        key_picker_spec_t pwr_long = key_picker_spec(KEY_PICK_PWR_LONG);
        const char *ai_labels[] = {"短按功能", "长按功能"};
        const char *ai_values[] = {
            ai_short.names[ai_short.current],
            ai_long.names[ai_long.current],
        };
        const int ai_icons[] = {15, 15};
        setting_group_at(fb, 200, "AI 键（侧面）", 248, 0, 190, ai_icons, ai_labels, ai_values, 2);

        const char *pwr_labels[] = {"短按功能", "长按功能", "双击唤醒"};
        const char *pwr_values[] = {
            pwr_short.names[pwr_short.current],
            pwr_long.names[pwr_long.current],
            "",
        };
        const int pwr_icons[] = {9, 9, SETTINGS_UNLOCK_ICON};
        setting_group_at(fb, 446, "电源键", 494, 0, 190, pwr_icons, pwr_labels, pwr_values, 3);

        ui_text(fb, 42, 768, 21, "点击对应行从列表选择功能，即时生效", EPD_DRAW_ALIGN_LEFT, false);
        EpdRect rst = {36, 976, 612, 76};
        settings_card(fb, rst, 22, UI_GRAY_WHITE, UI_GRAY_BLACK);
        ui_text_vc(fb, rst.x + rst.width / 2, rst.y + rst.height / 2, 26, "恢复默认按键", EPD_DRAW_ALIGN_CENTER, false);

        ui_fill_rect_fast((EpdRect){0, 0, UI_LOCK_WIDTH, 190}, UI_GRAY_WHITE, fb);
        ui_nav_status(fb);
        back_header(fb, "按键功能");
        if (s_notice[0]) {
            ui_text_vc(fb, 612, 114, 20, s_notice, EPD_DRAW_ALIGN_RIGHT, false);
        }
        if (s_key_picker != KEY_PICK_NONE) draw_key_picker(fb);
        return;
    }
#endif
    if (settings_is_category_page(s_page)) {
        const char *cat_title = "";
        const char *group_title = "";
        const char *labels[6] = {0};
        const char *values[6] = {0};
        int icons[6] = {0};
        int count = 0;

        char wifi[56];
        char font_name[96];
        char contrast[24];
        char idle[24];
        char signature[96];

        if (s_page == SETTINGS_CAT_CONNECT) {
            cat_title = "无线与按键";
            group_title = "连接与输入";
            snprintf(wifi, sizeof(wifi), "%s", s_main_wifi_saved ? s_main_wifi : "未配置");
            labels[count] = "WiFi";
            values[count] = wifi;
            icons[count++] = 0;
            labels[count] = "蓝牙翻页器";
            values[count] = app_settings_ble_turner() ? "已开启" : "已关闭";
            icons[count++] = 1;
#if KIIKO_BOARD_METALIO47
            labels[count] = "按键功能";
            values[count] = "AI 键 · 电源键";
            icons[count++] = 15;
#endif
        } else if (s_page == SETTINGS_CAT_DISPLAY) {
            cat_title = "显示与字体";
            group_title = "屏幕、字体与刷新";
            snprintf(font_name, sizeof(font_name), "%s · %u%%",
                     system_font_label(app_settings_system_font_path()), app_settings_system_font_size());
            snprintf(contrast, sizeof(contrast), "%u%%", app_settings_system_contrast());
#if KIIKO_BOARD_METALIO47
            labels[count] = "前光与振动";
            values[count] = "亮度与色温";
            icons[count++] = 7;
#endif
            labels[count] = "系统字体";
            values[count] = font_name;
            icons[count++] = 2;
            labels[count] = "主页刷新模式";
            values[count] = app_settings_main_refresh_mode() == APP_MAIN_REFRESH_FAST ? "快刷"
                : app_settings_main_refresh_mode() == APP_MAIN_REFRESH_WATER ? "水波纹" : "普通";
            icons[count++] = 15;
            labels[count] = "系统对比度";
            values[count] = contrast;
            icons[count++] = 7;
            labels[count] = "首页强刷";
            values[count] = app_settings_home_full_refresh() ? "开启" : "关闭";
            icons[count++] = 11;
        } else if (s_page == SETTINGS_CAT_APPEARANCE) {
            cat_title = "书架与锁屏";
            group_title = "界面与个性化";
            snprintf(signature, sizeof(signature), "%s",
                     app_settings_status_signature()[0] ? app_settings_status_signature() : "未设置");
            labels[count] = "书架样式";
            values[count] = app_settings_shelf_style() == 5 ? "列表书架"
                : app_settings_shelf_style() == 6 ? "液态玻璃书架"
                : app_settings_shelf_style() == 1 ? "深色书轨" : "纯文字书架";
            icons[count++] = 4;
            labels[count] = "锁屏样式";
            values[count] = app_settings_lock_style() == 4 ? "时钟锁屏"
                : app_settings_lock_style() == 3 ? "透明书封"
                : app_settings_lock_style() == 2 ? "书架拼贴"
                : app_settings_lock_style() == 1 ? "壁纸" : "阅读票根";
            icons[count++] = 5;
            labels[count] = "状态栏签名";
            values[count] = signature;
            icons[count++] = 10;
        } else if (s_page == SETTINGS_CAT_POWER) {
            cat_title = "电源与安全";
            group_title = "休眠、唤醒与密码";
            unsigned minutes = app_settings_auto_lock_minutes();
            if (minutes) snprintf(idle, sizeof(idle), "%u 分钟", minutes);
            else strcpy(idle, "关闭");
#if KIIKO_BOARD_METALIO47
            uint8_t smode = app_settings_shutdown_mode();
            const char *smode_str = smode == APP_SHUTDOWN_IMMEDIATE ? "彻底断电"
                : smode == APP_SHUTDOWN_LIGHT_10M ? "浅睡10分钟"
                : smode == APP_SHUTDOWN_LIGHT_30M ? "浅睡30分钟" : "永不关机";
#else
            const char *smode_str = app_settings_staged_shutdown() ? "先浅后深" : "彻底断电";
#endif
            labels[count] = "关机睡眠";
            values[count] = smode_str;
            icons[count++] = 9;
            labels[count] = "自动休眠锁屏";
            values[count] = idle;
            icons[count++] = 14;
            labels[count] = "双击解锁";
            values[count] = "";
            icons[count++] = SETTINGS_UNLOCK_ICON;
            labels[count] = "锁屏密码";
            values[count] = lock_pin_enabled() ? "已开启" : "已关闭";
            icons[count++] = 16;
#if KIIKO_BOARD_METALIO47
            uint16_t chg_ma = app_settings_charge_current_ma();
            labels[count] = "充电电流";
            values[count] = chg_ma == 500 ? "0.5A" : chg_ma == 1500 ? "1.5A" : "1A";
            icons[count++] = 9;
#endif
        } else if (s_page == SETTINGS_CAT_SYSTEM) {
            cat_title = "时间与更新";
            group_title = "时钟、升级与备份";
            labels[count] = "日期与时间";
            values[count] = "设置";
            icons[count++] = 6;
            labels[count] = "系统升级";
            values[count] = "TF 卡升级";
            icons[count++] = 12;
            labels[count] = "保存与恢复";
            values[count] = "配置";
            icons[count++] = 8;
        } else {
            cat_title = "维护与重置";
            group_title = "恢复与刷机";
#if KIIKO_BOARD_METALIO47
            labels[count] = "内存卡恢复";
            values[count] = "挂卡与字体";
            icons[count++] = 11;
#endif
            labels[count] = "屏幕修复";
            values[count] = "清除条纹";
            icons[count++] = 17;
            labels[count] = "BOOT 刷机";
            values[count] = "电脑刷机";
            icons[count++] = 13;
            labels[count] = "恢复出厂设置";
            values[count] = "重置系统";
            icons[count++] = 11;
        }

        setting_group_at(fb, SETTINGS_CAT_CARD_Y - 49, group_title, SETTINGS_CAT_CARD_Y,
                         0, 190, icons, labels, values, count);
#if KIIKO_BOARD_METALIO47
        if (s_page == SETTINGS_CAT_POWER) draw_battery_stats_card(fb);
#endif
        ui_fill_rect_fast((EpdRect){0, 0, UI_LOCK_WIDTH, 190}, UI_GRAY_WHITE, fb);
        ui_nav_status(fb);
        back_header(fb, cat_title);
        if (s_notice[0]) {
            ui_text_vc(fb, 612, 114, 20, s_notice, EPD_DRAW_ALIGN_RIGHT, false);
        }
        return;
    }

    const int profile_y=180-s_main_scroll, profile_h=settings_profile_height();
    if (profile_y+profile_h>160) {
        settings_card(fb,(EpdRect){36,profile_y,612,profile_h},24,UI_GRAY_WHITE,0x70);
        int avatar_y=profile_y+(profile_h-82)/2;
        bool avatar_ok=s_avatar_ready;
        if (avatar_ok) ui_wallpaper_draw_avatar(fb,s_avatar_pixels,(EpdRect){57,avatar_y,82,82},20);
#if KIIKO_BOARD_METALIO47
        if (app_settings_main_fast_refresh() && avatar_ok) ui_image_bw_rect(fb,(EpdRect){57,avatar_y,82,82});
#endif
        if (!avatar_ok) {
            ui_fill_round_rect(fb,(EpdRect){57,avatar_y,82,82},20,0x30);
            ui_text_fixed_vc(fb,98,avatar_y+41,49,"A",EPD_DRAW_ALIGN_CENTER,true);
        }
        char name[64];snprintf(name,sizeof(name),"%s",app_settings_device_name());
        int width=588-ui_text_fixed_width_px(ui_text_effective_px(20),"编辑")-188;
        while (name[0] && ui_text_fixed_width_px(ui_text_effective_px(32),name)>width) {
            size_t n=strlen(name)-1;while(n&&((unsigned char)name[n]&0xc0)==0x80)--n;name[n]=0;
        }
        ui_text_vc(fb,164,profile_y+53,32,name,EPD_DRAW_ALIGN_LEFT,false);
        ui_text_vc(fb,588,profile_y+53,20,"编辑",EPD_DRAW_ALIGN_RIGHT,false);
        ui_draw_icon(fb,625,profile_y+profile_h/2,26,UI_ICON_CHEVRON_RIGHT,UI_GRAY_BLACK);
    }

    const char *cat1_labels[] = {"无线与按键", "显示与字体", "书架与锁屏"};
    const char *cat1_values[] = {
#if KIIKO_BOARD_METALIO47
        "WiFi · 蓝牙 · 按键",
        "前光 · 字体 · 刷新",
#else
        "WiFi · 蓝牙",
        "字体 · 刷新 · 对比",
#endif
        "样式 · 锁屏 · 签名",
    };
    const int cat1_icons[] = {0, 2, 4};
    setting_group(fb, SETTINGS_MAIN_CAT1_Y - 49, "常用设置", SETTINGS_MAIN_CAT1_Y,
                  cat1_icons, cat1_labels, cat1_values, SETTINGS_MAIN_CAT1_ROWS);

    const char *cat2_labels[] = {"电源与安全", "时间与更新", "维护与重置"};
    const char *cat2_values[] = {
        "睡眠 · 密码 · 唤醒",
        "时间 · 升级 · 备份",
        "修复 · 刷机 · 重置",
    };
    const int cat2_icons[] = {16, 12, 17};
    setting_group(fb, SETTINGS_MAIN_CAT2_Y - 49, "系统与维护", SETTINGS_MAIN_CAT2_Y,
                  cat2_icons, cat2_labels, cat2_values, SETTINGS_MAIN_CAT2_ROWS);
    // 主列表也要有一行提示位：确认、修复结果都写在这里，不然点了没有任何回音。
    // The main list needs a notice line too: confirmation and the repair result land here, or a tap
    // would have no answer at all.
    ui_fill_rect_fast((EpdRect){0,0,UI_LOCK_WIDTH,160},UI_GRAY_WHITE,fb);
    ui_nav_status(fb);
    ui_text(fb, 36, 91, 52, "设置", EPD_DRAW_ALIGN_LEFT, false);
    if (s_notice[0]) {
        const int notice_x=36+2*ui_text_effective_px(52)+24;
        char notice[sizeof(s_notice)];snprintf(notice,sizeof(notice),"%s",s_notice);
        while(notice[0] && ui_text_fixed_width_px(20,notice)>UI_LOCK_WIDTH-notice_x-36) {
            size_t n=strlen(notice)-1;while(n && ((unsigned char)notice[n]&0xc0)==0x80)--n;notice[n]=0;
        }
        ui_text_fixed_vc(fb,notice_x,ui_text_ink_center_y(91,52,"设置"),20,notice,EPD_DRAW_ALIGN_LEFT,false);
    }
    settings_navigation(fb);
#if KIIKO_BOARD_METALIO47
    if(app_settings_main_refresh_mode()==APP_MAIN_REFRESH_NORMAL){
        // 与书架共用逐相输出：状态栏/题头柔和，内容白像素不反向压黑；不影响其他模式。
        // Reuse shelf scan phases: soft status/title and no reverse-blackening on content whites, without changing other modes.
        const EpdRect content={0,160,UI_LOCK_WIDTH,UI_NAV_REFRESH_END-160};
        display_main_transition_gray_bands(&content,1);
    }
#endif
}

#if KIIKO_BOARD_METALIO47
static bool s_lock_style_return;
void app_device_settings_resume_lock_style(void) { s_lock_style_return=true; }
static bool settings_take_lock_style_return(void) {
    bool pending=s_lock_style_return;s_lock_style_return=false;return pending;
}
static app_redraw_t settings_open_lock_images(app_ctx_t *ctx, const char *path, bool transparent) {
    extern const app_desc_t app_image;
    if(!app_image_request_lock_picker(path,transparent)) {
        snprintf(s_notice,sizeof(s_notice),"图片路径无法打开，请重新选择");
        return APP_REDRAW_PAGE;
    }
    ctx->request_app=&app_image;
    return APP_REDRAW_NONE;
}
static bool settings_gray_preview(void) {
    return s_page==SETTINGS_WALLPAPER_PREVIEW||s_page==SETTINGS_SHELF_STYLE;
}
#endif
static void render(app_ctx_t *ctx,uint8_t *fb) {
    render_content(ctx,fb);
#if KIIKO_BOARD_METALIO47
    if(!settings_gray_preview()&&!settings_plain_list())display_monochrome_content(fb);
#endif
    settings_navigation(fb);
}

static void settings_prepare_profile(void) {
    const char *path=app_settings_avatar_path();
    if(pico_boot_recovery()||!path[0]){ui_avatar_request("",60);s_avatar_ready=s_avatar_pending=false;s_avatar_path[0]=0;return;}
    if(strcmp(path,s_avatar_path))s_avatar_ready=false;
    snprintf(s_avatar_path,sizeof(s_avatar_path),"%s",path);
    ui_avatar_request(path,82);
    ui_avatar_state_t state=ui_avatar_poll(path,82,s_avatar_pixels);
    s_avatar_ready=state==UI_AVATAR_READY;s_avatar_pending=state==UI_AVATAR_PENDING;
}
static void on_enter(app_ctx_t *ctx) {
    (void)ctx;
    pin_setup_close();
    s_notice[0] = 0;
    s_ble_feedback[0] = 0;
    s_page = SETTINGS_MAIN;
    s_sub_return_page = SETTINGS_MAIN;
    s_style_scroll = s_main_scroll = s_font_page = s_wallpaper_page = 0;
    s_collage_prepare_pending = false;
    s_scroll_drag_consumed = s_scroll_present_pending = false;
    s_wallpaper_selected = -1;
    s_bookmark_picker=false;bookmark_preview_release();
    s_wallpaper_confirm = s_wallpaper_preview_ok = false;
    s_sync_pending = false;
    s_font_sync_confirm = false; s_font_sync_path[0] = 0;
    s_config_confirm = false;
    s_panel_repair_pending = false;
    s_boot_pending = s_local_pending = s_upgrade_restart = false;
    s_upgrade_confirm = false;
    (void)read_pico_transfer_get_saved_wifi(s_main_wifi,&s_main_wifi_saved);
    settings_prepare_profile();
#if KIIKO_BOARD_METALIO47
    s_key_picker = KEY_PICK_NONE;
    s_ttc_picker_open = false;
    if(settings_take_lock_style_return())s_page=SETTINGS_LOCK_STYLE;
#endif
}

// 主循环主动消费按键；识别不需要再触摸屏幕。/ Consume key edges on ticks without requiring another touch.
static bool ble_receive_feedback(void) {
    ble_pt_event_t unused;
    while (ble_pt_pop_key(&unused)) {}
    bool changed = false;
    ble_pt_raw_t raw;
    while (ble_pt_pop_raw(&raw)) {
        if (!raw.pressed || !ble_pt_connected()) continue;
        if (s_ble_learning) {
            const ble_pt_action_t action = s_ble_learning == 1 ? BLE_PT_ACTION_PREV : BLE_PT_ACTION_NEXT;
            const esp_err_t error = ble_pt_bind(action, &raw.frame);
            snprintf(s_ble_feedback, sizeof(s_ble_feedback), "%s",
                     error == ESP_OK ? (action == BLE_PT_ACTION_PREV ? "识别成功 · 已绑定上一页" : "识别成功 · 已绑定下一页")
                                     : "识别成功 · 绑定保存失败，请重试");
            s_ble_learning = 0;
            s_ble_scroll = 0;
            changed = true;
            // 同一帧的其余字节不得覆盖这次学习结果。/ Drain remaining bytes without overwriting this learned result.
            while (ble_pt_pop_raw(&raw)) {}
            break;
        }
        if (!s_ble_feedback[0]) {
            snprintf(s_ble_feedback, sizeof(s_ble_feedback), "识别成功 · 已收到翻页器按键");
            s_ble_scroll = 0;
            changed = true;
        }
    }
    return changed;
}

static app_redraw_t profile_editor_paint(app_ctx_t *ctx, bool field);
static app_redraw_t reset_tick(void) {
    s_reset_pending=false;
    read_pico_transfer_status_t state;read_pico_transfer_get_status(&state);
    esp_err_t error=ESP_ERR_INVALID_STATE;
    if(state.state!=READ_PICO_TRANSFER_UPLOADING &&
       book_cover_jobs_quiesce(2000) && ui_avatar_quiesce(2000)) {
        ble_pt_cancel_recent();
        error=ble_pt_stop(2000);
        if(error==ESP_OK) {
            read_pico_transfer_stop();
            error=app_factory_reset();
        }
    }
    if(error==ESP_OK) {esp_restart();return APP_REDRAW_NONE;}
    s_reset_confirm=false;
    snprintf(s_reset_notice,sizeof(s_reset_notice),"恢复未完成，请稍后重试：%s",esp_err_to_name(error));
    return APP_REDRAW_PAGE;
}

static app_redraw_t on_tick(app_ctx_t *ctx) {
#if KIIKO_BOARD_METALIO47
    if(s_page==SETTINGS_SD_RECOVERY) {
        if(!app_sd_recovery_tick(ctx->now_ms))return APP_REDRAW_NONE;
        if(!app_sd_recovery_busy())settings_prepare_profile();
        return APP_REDRAW_PAGE;
    }
    if(s_page==SETTINGS_ONLINE_FONTS)return ui_online_fonts_tick(&s_online_fonts,ctx->now_ms);
#endif
    // 屏幕修复：先画最终结果，再在 tick 中整屏恢复；成功后不重复推页。
    // Paint the final notice before the tick's full restoration; do not push the page twice on success.
    if (s_panel_repair_pending) {
        s_panel_repair_pending = false;
        if (s_page != SETTINGS_MAIN) return APP_REDRAW_NONE;
        s_scroll_present_pending = false;
        snprintf(s_notice, sizeof(s_notice), "屏幕修复完成；若条纹仍在可再做一次");
        render(ctx, ctx->fb);
        if (display_panel_repair(ctx->hl) != EPD_DRAW_SUCCESS) {
            snprintf(s_notice, sizeof(s_notice), "屏幕输出未完成，请稍后重试");
            return APP_REDRAW_FULL;
        }
        return APP_REDRAW_DONE;
    }

    if (s_page==SETTINGS_MAIN && s_avatar_pending && !(ctx->touch && ctx->touch->touched)) {
        ui_avatar_state_t state=ui_avatar_poll(s_avatar_path,82,s_avatar_pixels);
        s_avatar_pending=state==UI_AVATAR_PENDING;
        s_avatar_ready=state==UI_AVATAR_READY;
        if (s_avatar_ready && s_main_scroll < 180+settings_profile_height()-160) {
            render(ctx,ctx->fb);
            EpdRect area={57,180-s_main_scroll+(settings_profile_height()-82)/2,82,82};
            if (area.y<160) { area.height-=160-area.y; area.y=160; }
            if(area.height>0)guard_draw_result(ctx->hl,update_display_area_diff_with(ctx->hl,
#if KIIKO_BOARD_METALIO47
                display_main_bw_waveform(),MODE_DU,area));
#else
                app_settings_main_refresh_mode()==APP_MAIN_REFRESH_NORMAL?display_main_normal_waveform():display_main_gray_waveform(),MODE_GL16,area));
#endif
            return APP_REDRAW_DONE;
        }
    }
    if(s_reset_pending && s_page==SETTINGS_FACTORY_RESET)return reset_tick();
    if (s_page == SETTINGS_PIN_ENTRY) return pin_setup_tick(ctx);
#if KIIKO_BOARD_METALIO47
    // 选择拼贴只保存样式；实际锁屏按原有缓存路径生成，不在设置tick里阻塞导航。
    // Selecting collage saves its style only; build through the existing lock/cache path without blocking settings navigation.
#else
    if (s_collage_prepare_pending && s_page == SETTINGS_LOCK_STYLE) {
        s_collage_prepare_pending = false;
        // 先让选中反馈可见，再生成卡上缓存；render 本身只绘图。
        // Show selection feedback first, then prepare the SD cache; render stays paint-only.
        const size_t bytes = UI_LOCK_WIDTH * UI_LOCK_HEIGHT / 2u;
        size_t available = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        uint8_t *preview = available > bytes + 1024u * 1024u
            ? heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
        if (preview) {
            app_lock_font_t saved;
            app_font_begin_lock(&saved);
            (void)book_lock_collage_draw(preview);
            app_font_end_lock(&saved);
            free(preview);
        }
        return APP_REDRAW_NONE;
    }
#endif

    if (s_page == SETTINGS_TEXT_EDIT) {
        if (ctx->consumed) return APP_REDRAW_NONE;
        bool held = !ctx->released && ctx->touch && ctx->touch->touched && ctx->touch->count == 1;
        if (ui_keyboard_hold_tick(held, ctx->touch ? ctx->touch->x : 0,
            ctx->touch ? ctx->touch->y : 0, ctx->now_ms) == UI_KEYBOARD_CHANGED) return profile_editor_paint(ctx, false);
        return ui_keyboard_idle_tick(ctx->touch && ctx->touch->touched, ctx->now_ms) == UI_KEYBOARD_CHANGED
            ? profile_editor_paint(ctx, false) : APP_REDRAW_NONE;
    }
    if (s_page == SETTINGS_BLUETOOTH && ble_receive_feedback()) return APP_REDRAW_PAGE;
    // 蓝牙启动失败的原因转成提示。放在这里而不是 render()：render 必须是纯绘制，
    // 而 take_* 会清空状态。
    // Fold a Bluetooth start failure into the notice here rather than in render(), which must
    // stay pure, and because take_* clears the state.
    // 蓝牙页要跟着栈的状态重绘：开关拨开后栈是异步起来的，配对表、扫描结果和连接状态
    // 都在页面画完以后才变。不重绘的话用户看到的永远是进页那一刻的快照，只能退出去再进来。
    // The Bluetooth pages redraw with the stack: enabling it starts it asynchronously, and the
    // bond list, scan results and link state all change after the page was painted. Without a
    // poll the user only ever sees the snapshot from when they entered, and has to leave and
    // come back.
    if (s_page == SETTINGS_BLUETOOTH || s_page == SETTINGS_BLE_SCAN) {
        static uint32_t ble_seen;
        const uint32_t sig = (app_settings_ble_turner() ? 1u : 0u) | (ble_pt_running() ? 2u : 0u) |
                             (ble_pt_connected() ? 4u : 0u) | (ble_pt_connecting() ? 8u : 0u) |
                             (ble_pt_scanning() ? 16u : 0u) |
                             ((uint32_t)ble_pt_bond_count() << 8) |
                             ((uint32_t)ble_scan_visible_count() << 16);
        if (sig != ble_seen) {
            ble_seen = sig;
            return APP_REDRAW_PAGE;
        }
    }
    if (s_page == SETTINGS_BLUETOOTH && !s_ble_notice[0]) {
        char why[64];
        if (ble_pt_take_start_failure(why, sizeof(why))) {
            snprintf(s_ble_notice, sizeof(s_ble_notice), "%s", why);
            return APP_REDRAW_PAGE;
        }
    }

    (void)ctx;
    if (s_boot_pending) {
        s_boot_pending = false;
#if KIIKO_BOARD_METALIO47
        esp_err_t err=app_enter_download();
        s_boot_connected=metalio_download_connected();
        if (err==ESP_OK) s_boot_notice[0]=0;
        else snprintf(s_boot_notice,sizeof(s_boot_notice),err==ESP_ERR_NOT_FINISHED ?
            "存储或传输正在使用，请稍后重试" : "BOOT 切换失败：%s",esp_err_to_name(err));
        return APP_REDRAW_PAGE;
    }
    if (s_page==SETTINGS_BOOT && app_download_active()) {
        const bool connected=metalio_download_connected();
        if (connected!=s_boot_connected) { s_boot_connected=connected; return APP_REDRAW_PAGE; }
#else
        pmu_selftest_prepare_powerdown();
        uint8_t req[2] = {0, 0};
        esp_err_t error = read_pico_pmu_cmd(PMU_CMD_HOST_REQUEST_RESET, req, sizeof(req));
        if (error != ESP_OK) ESP_LOGW(TAG, "BOOT PMU notice: %s", esp_err_to_name(error));
        REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
        esp_restart(); return APP_REDRAW_NONE;
#endif
    }
    if (s_upgrade_restart) { s_upgrade_restart = false; esp_restart(); return APP_REDRAW_NONE; }
    if (s_page == SETTINGS_UPGRADE) {
        if (s_local_pending) {
            s_local_pending = false;
#if KIIKO_BOARD_METALIO47
            esp_err_t error = install_local_update();
#else
            esp_err_t error = pico_ota_install(PICO_OTA_UPDATE_PATH, s_upgrade_notice, sizeof(s_upgrade_notice));
#endif
            s_upgrade_restart = error == ESP_OK;
            return APP_REDRAW_PAGE;
        }
        return APP_REDRAW_NONE;
    }
    if (!s_sync_pending) return APP_REDRAW_NONE;
    s_sync_pending = false;
    uint32_t utc = 0;
    read_pico_transfer_status_t network = {0};
    read_pico_transfer_get_status(&network);
    esp_err_t err = read_pico_transfer_sync_time(&utc);
    bool network_time_received = err == ESP_OK;
    if (network_time_received) {
        // 临时 WiFi 收尾可能耗时；写入 PMU 时取当前 S3 时间，避免回写旧秒数。
        // Temporary WiFi teardown takes time; seed the PMU from the current S3 clock.
        utc = (uint32_t)time(NULL);
        uint8_t payload[4] = {(uint8_t)utc, (uint8_t)(utc >> 8), (uint8_t)(utc >> 16), (uint8_t)(utc >> 24)};
        err = read_pico_pmu_cmd(PMU_CMD_TIME_SYNC, payload, sizeof(payload));
        if (err == ESP_OK) err = read_pico_pmu_cmd(PMU_CMD_TIME_GET, NULL, 0);
        if (err == ESP_OK) {
            const pmu_snapshot_t *pmu = read_pico_pmu_get();
            if (!pmu || !pmu->time_synced || pmu->unix_sec < utc || pmu->unix_sec - utc > 10)
                err = ESP_ERR_INVALID_RESPONSE;
        }
    }
    ESP_LOGI(TAG, "time sync network=%d ready=%d utc=%lu result=%s",
             network.mode, network.network_ready, (unsigned long)utc, esp_err_to_name(err));
    const char *notice = err == ESP_OK ? "WiFi 对时完成，内部时钟已接管" :
        network_time_received ? "已获取网络时间，内部时钟写入失败" :
        err == ESP_ERR_NOT_FOUND ? "请先在 WiFi 设置中配置网络" :
        err == ESP_ERR_INVALID_STATE ? "WiFi 尚未连接，请稍后再试" :
        err == ESP_ERR_TIMEOUT ? "网络对时超时，请检查网络后重试" :
        "网络对时失败，请检查网络后重试";
    snprintf(s_notice, sizeof(s_notice), "%s", notice);
    return APP_REDRAW_PAGE;
}

static EpdRect s_input_area;
static bool s_input_layout, s_input_settle;
static app_redraw_t profile_editor_paint(app_ctx_t *ctx, bool field) {
    ui_keyboard_update_t update = ui_keyboard_update(ctx->fb, UI_SYSTEM_KEYBOARD_TOP, (EpdRect){36, 243, 612, 82}, 28, false, NULL, field);
    s_input_area = update.area; s_input_layout = update.layout; s_input_settle = update.settle;
    return update.area.width ? APP_REDRAW_AREA : APP_REDRAW_NONE;
}
static app_redraw_t profile_editor_gesture(app_ctx_t *ctx, const ui_gesture_event_t *ev) {
    if (ev->type == UI_GESTURE_PRESS)
        return ui_keyboard_press(ev->x0, ev->y0, UI_SYSTEM_KEYBOARD_TOP, ctx->now_ms) ? profile_editor_paint(ctx, false) : APP_REDRAW_NONE;
    bool feedback = ev->type != UI_GESTURE_LONG_PRESS && ui_keyboard_release();
    if (ev->type == UI_GESTURE_SWIPE_L || ev->type == UI_GESTURE_SWIPE_R) {
        bool page = ui_keyboard_page(ev->type == UI_GESTURE_SWIPE_L ? 1 : -1);
        return (page || feedback) ? profile_editor_paint(ctx, false) : APP_REDRAW_NONE;
    }
    if (ev->type != UI_GESTURE_TAP) return feedback ? profile_editor_paint(ctx, false) : APP_REDRAW_NONE;
    int x = ev->x0, y = ev->y0;
    if (y < 160) {
        if (x < 160) { ui_keyboard_end(); s_page = s_editor_signature ? s_sub_return_page : SETTINGS_PROFILE; return APP_REDRAW_PAGE; }
        if (x > 510) goto save_text;
    }
    if (ui_text_input_tap(&s_editor_input, (EpdRect){36, 243, 612, 82}, 28,
                          false, NULL, x, y)) return profile_editor_paint(ctx, true);
    ui_keyboard_result_t result = ui_keyboard_tap(x, y, UI_SYSTEM_KEYBOARD_TOP, esp_timer_get_time() / 1000);
    if (result == UI_KEYBOARD_DONE) goto save_text;
    return result == UI_KEYBOARD_CHANGED ? profile_editor_paint(ctx, false) : APP_REDRAW_NONE;
save_text:
    if (ui_keyboard_pending()) {
        snprintf(s_editor_notice, sizeof(s_editor_notice), "请先选择候选字");
        return APP_REDRAW_PAGE;
    }
    if (s_editor_signature) app_settings_set_status_signature(s_editor);
    else if (s_editor[0]) app_settings_set_device_name(s_editor);
    else { snprintf(s_editor_notice, sizeof(s_editor_notice), "设备名称不能为空"); return APP_REDRAW_PAGE; }
    const char *saved = s_editor_signature ? app_settings_status_signature() : app_settings_device_name();
    if (strcmp(saved, s_editor)) {
        snprintf(s_editor_notice, sizeof(s_editor_notice), "保存失败，请检查设置存储空间");
        return APP_REDRAW_PAGE;
    }
    ui_keyboard_end();
    s_page = s_editor_signature ? s_sub_return_page : SETTINGS_PROFILE;
    return APP_REDRAW_PAGE;
}

// 越过阈值按段推进，一次手势只更新一次，松手不再播放惯性。
// Advance one discrete step after crossing the threshold, with one update per gesture and no release inertia.
static app_redraw_t scroll_gesture(const ui_gesture_event_t *ev, int *offset, int limit, bool *handled) {
    *handled = ev->type != UI_GESTURE_TAP || s_scroll_drag_consumed;
    if (ev->type == UI_GESTURE_PRESS) {
        s_scroll_drag_consumed = false;
        return APP_REDRAW_NONE;
    }
    if (ev->type == UI_GESTURE_TAP || ev->type == UI_GESTURE_CANCEL) {
        s_scroll_drag_consumed = false;
        return APP_REDRAW_NONE;
    }
    if (ev->type != UI_GESTURE_MOVE && ev->type != UI_GESTURE_SWIPE_U && ev->type != UI_GESTURE_SWIPE_D)
        return APP_REDRAW_NONE;
    if (ev->y0 < (s_page == SETTINGS_MAIN ? 160 : 190) || ev->y0 >= settings_viewport_end())
        return APP_REDRAW_NONE;
    if (s_scroll_drag_consumed) {
        if (ev->type != UI_GESTURE_MOVE) s_scroll_drag_consumed = false;
        return APP_REDRAW_NONE;
    }
    int dy = (int)ev->y - ev->y0, dx = (int)ev->x - ev->x0;
    int distance = abs(dy);
    if (ev->type == UI_GESTURE_MOVE && (distance < 108 || distance <= abs(dx))) return APP_REDRAW_NONE;
    int step = distance < 204 ? 204 : distance > 450 ? 450 : distance;
    bool up = ev->type == UI_GESTURE_SWIPE_U || (ev->type == UI_GESTURE_MOVE && dy < 0);
    int next = *offset + (up ? step : -step);
    if (limit < 0) limit = 0;
    if (next < 0) next = 0;
    if (next > limit) next = limit;
    if (ev->type == UI_GESTURE_MOVE) s_scroll_drag_consumed = true;
    if (next == *offset) return APP_REDRAW_NONE;
    *offset = next;
    s_scroll_present_pending = true;
    return APP_REDRAW_AREA;
}

static app_redraw_t reset_gesture(app_ctx_t *ctx,const ui_gesture_event_t *ev) {
    if(ev->type!=UI_GESTURE_TAP || s_reset_pending)return APP_REDRAW_NONE;
    int tab=settings_nav_hit(ev->x0,ev->y0);
    if(tab>=0){s_reset_confirm=false;ui_nav_request(ctx,tab);return APP_REDRAW_NONE;}
    if((ev->y0<190 && ev->x0<170)||ui_rect_hit((EpdRect){54,950,576,78},ev->x0,ev->y0)) {
        s_reset_confirm=false;s_page=s_sub_return_page;return APP_REDRAW_PAGE;
    }
    if(ui_rect_hit((EpdRect){54,850,576,78},ev->x0,ev->y0)) {
        s_reset_notice[0]=0;
        if(s_reset_confirm)s_reset_pending=true;
        else s_reset_confirm=true;
        return APP_REDRAW_PAGE;
    }
    return APP_REDRAW_NONE;
}

#if KIIKO_BOARD_METALIO47
static app_redraw_t sd_recovery_gesture(app_ctx_t *ctx,const ui_gesture_event_t *ev) {
    if(app_sd_recovery_busy() || ev->type!=UI_GESTURE_TAP)return APP_REDRAW_NONE;
    if(ui_rect_hit(sd_recovery_button(),ev->x0,ev->y0)) {
        esp_err_t error=app_sd_recovery_begin(ctx->now_ms);
        snprintf(s_sd_notice,sizeof(s_sd_notice),"%s",error==ESP_OK?"":
            "请先退出传书、USB读卡和升级，再重试");
        return APP_REDRAW_PAGE;
    }
    if(ev->y0<190 && ev->x0<170) {s_page=s_sub_return_page;settings_prepare_profile();return APP_REDRAW_PAGE;}
    int tab=settings_nav_hit(ev->x0,ev->y0);
    if(tab>=0)ui_nav_request(ctx,tab);
    return APP_REDRAW_NONE;
}
#endif

static app_redraw_t on_gesture(app_ctx_t *ctx, const ui_gesture_event_t *ev) {
#if KIIKO_BOARD_METALIO47
    if(app_sd_recovery_busy())return APP_REDRAW_NONE;
    if(s_page==SETTINGS_SD_RECOVERY)return sd_recovery_gesture(ctx,ev);
    if(s_page==SETTINGS_ONLINE_FONTS){
        app_redraw_t redraw=ui_online_fonts_gesture(&s_online_fonts,ev);
        if(s_online_fonts.closed){online_font_cancel_join();ttf_font_scan();s_font_page=0;s_page=SETTINGS_SYSTEM_FONT;}
        return redraw;
    }
    if(s_page==SETTINGS_SYSTEM_FONT&&!s_font_sync_confirm&&!s_ttc_picker_open&&ev->type==UI_GESTURE_TAP&&
       ui_rect_hit(ui_online_fonts_entry_rect(79),ev->x0,ev->y0)){
        ui_online_fonts_open(&s_online_fonts,false);s_page=SETTINGS_ONLINE_FONTS;return APP_REDRAW_PAGE;
    }
    if (s_page == SETTINGS_SYSTEM_FONT && s_ttc_picker_open) {
        if (ev->type != UI_GESTURE_TAP) return APP_REDRAW_NONE;
        EpdRect card;
        int list_y = 0, row_h = 0, vis_rows = 0;
        bool has_pager = false;
        ttc_picker_layout(&card, &list_y, &row_h, &vis_rows, &has_pager);
        if (!ui_rect_hit(card, ev->x0, ev->y0) ||
            ui_rect_hit(ttc_picker_close_btn(card), ev->x0, ev->y0)) {
            s_ttc_picker_open = false;
            return APP_REDRAW_PAGE;
        }
        if (has_pager) {
            int pages = (s_ttc_face_count + TTC_PICK_PAGE_ROWS - 1) / TTC_PICK_PAGE_ROWS;
            if (ui_rect_hit(ttc_picker_page_btn(card, false), ev->x0, ev->y0)) {
                if (s_ttc_face_page > 0) { --s_ttc_face_page; return APP_REDRAW_PAGE; }
                return APP_REDRAW_NONE;
            }
            if (ui_rect_hit(ttc_picker_page_btn(card, true), ev->x0, ev->y0)) {
                if (s_ttc_face_page + 1 < pages) { ++s_ttc_face_page; return APP_REDRAW_PAGE; }
                return APP_REDRAW_NONE;
            }
        }
        int start = s_ttc_face_page * TTC_PICK_PAGE_ROWS;
        for (int slot = 0; slot < vis_rows && start + slot < s_ttc_face_count; ++slot) {
            EpdRect row_box = {card.x + 12, list_y + slot * row_h, card.width - 24, row_h};
            if (!ui_rect_hit(row_box, ev->x0, ev->y0)) continue;
            char spec[TTF_FONT_PATH_MAX];
            if (!ttf_font_format_ttc_path(s_ttc_picker_file, start + slot, spec, sizeof(spec))) {
                snprintf(s_notice, sizeof(s_notice), "字体路径过长");
                s_ttc_picker_open = false;
                return APP_REDRAW_PAGE;
            }
            s_ttc_picker_open = false;
            return apply_system_font_path(spec);
        }
        return APP_REDRAW_NONE;
    }
#endif
    if (s_page==SETTINGS_SYSTEM_FONT && s_font_sync_confirm) {
        if (ev->type!=UI_GESTURE_TAP) return APP_REDRAW_NONE;
        for (int i=0;i<2;++i) {
            if (!ui_rect_hit(system_font_sync_button(i),ev->x0,ev->y0)) continue;
            if (i) {
                app_settings_set_font_path(s_font_sync_path);
                if (strcmp(app_settings_font_path(),s_font_sync_path)) {
                    snprintf(s_notice,sizeof(s_notice),"保存失败，请重试");return APP_REDRAW_PAGE;
                }
            }
            s_notice[0]=0;s_font_sync_confirm=false;return APP_REDRAW_PAGE;
        }
        return APP_REDRAW_NONE;
    }
    if (s_page == SETTINGS_PIN_ENTRY) {
        EpdRect dirty; ui_pin_result_t result = ui_pinpad_handle(&s_pinpad, ev, &dirty);
        if (result == UI_PIN_CANCEL) { pin_setup_close(); s_page = SETTINGS_LOCK_PIN; return APP_REDRAW_PAGE; }
        if (result == UI_PIN_COMPLETE) s_pin_pending = true;
        if (result == UI_PIN_NONE) return APP_REDRAW_NONE;
        ui_pinpad_paint_input(ctx->fb, &s_pinpad);
        guard_draw_result(ctx->hl, update_display_area_diff_with(ctx->hl, &E0470_FOLLOW_WAVEFORM, MODE_DU, dirty));
        return APP_REDRAW_DONE;
    }
    if (s_page == SETTINGS_LOCK_PIN && ev->type == UI_GESTURE_TAP && lock_pin_available() &&
        (ui_rect_hit((EpdRect){36,406,612,70},ev->x0,ev->y0) ||
         (lock_pin_enabled() && ui_rect_hit((EpdRect){36,512,612,70},ev->x0,ev->y0)))) {
        if (ctx->now_ms < s_pin_retry_at) { snprintf(s_notice, sizeof(s_notice), "请等待后重试"); return APP_REDRAW_PAGE; }
        pin_setup_open(ctx, ev->y0 >= 512); return APP_REDRAW_PAGE;
    }

#if KIIKO_BOARD_METALIO47
    if(s_page==SETTINGS_LOCK_PIN && ev->type==UI_GESTURE_TAP && lock_pin_available() && lock_pin_enabled() &&
       ui_rect_hit(pin_grace_row(),ev->x0,ev->y0)) {
        app_settings_set_pin_grace_code((app_settings_pin_grace_code()+1)%5);
        return APP_REDRAW_PAGE;
    }
#endif

    if (s_page == SETTINGS_BOOT) {
        if (ev->type != UI_GESTURE_TAP || s_boot_pending) return APP_REDRAW_NONE;
#if KIIKO_BOARD_METALIO47
        if (ev->y0 < 190 && ev->x0 < 170) { app_cancel_download(); s_page = s_sub_return_page; (void)read_pico_transfer_get_saved_wifi(s_main_wifi,&s_main_wifi_saved); settings_prepare_profile(); return APP_REDRAW_PAGE; }
        if (ui_rect_hit((EpdRect){60, 438, 564, 78}, ev->x0, ev->y0)) { s_boot_notice[0]=0; s_boot_pending = true; return APP_REDRAW_PAGE; }
#else
        if (ev->y0 < 190 && ev->x0 < 170) { s_page = s_sub_return_page; (void)read_pico_transfer_get_saved_wifi(s_main_wifi,&s_main_wifi_saved); settings_prepare_profile(); return APP_REDRAW_PAGE; }
        if (ui_rect_hit((EpdRect){60, 438, 564, 78}, ev->x0, ev->y0)) { s_boot_pending = true; return APP_REDRAW_PAGE; }
#endif
        int tab = settings_nav_hit(ev->x0, ev->y0);
        if (tab >= 0) ui_nav_request(ctx, tab);
        return APP_REDRAW_NONE;
    }
    if (s_page == SETTINGS_UPGRADE) {
        if (ev->type != UI_GESTURE_TAP || s_local_pending || s_upgrade_restart) return APP_REDRAW_NONE;
        int y = ev->y0;
        if (y < 190 && ev->x0 < 170) {
            if (s_upgrade_confirm) s_upgrade_confirm = false;
            else s_page = s_sub_return_page;
            return APP_REDRAW_PAGE;
        }
        int tab = settings_nav_hit(ev->x0, y);
        if (tab >= 0) { ui_nav_request(ctx, tab); return APP_REDRAW_NONE; }
        if (s_upgrade_confirm) {
            bool accept = ui_rect_hit(upgrade_confirm_button(true), ev->x0, y);
            if (accept || ui_rect_hit(upgrade_confirm_button(false), ev->x0, y)) {
                s_upgrade_confirm = false;
                if (accept) s_local_pending = true;
                return APP_REDRAW_PAGE;
            }
            return APP_REDRAW_NONE;
        }
        if (ev->x0 < 60 || ev->x0 >= 624) return APP_REDRAW_NONE;
        if (y >= 534 && y < 596) {
            s_upgrade_notice[0] = 0;
            (void)pico_ota_inspect(PICO_OTA_UPDATE_PATH, &s_local_update);
            if (s_local_update.ready) s_upgrade_confirm = true;
            else snprintf(s_upgrade_notice, sizeof(s_upgrade_notice), "%s", s_local_update.message);
            return APP_REDRAW_PAGE;
        }
        return APP_REDRAW_NONE;
    }
    if(s_page==SETTINGS_FACTORY_RESET)return reset_gesture(ctx,ev);
    if (s_page == SETTINGS_TEXT_EDIT) return profile_editor_gesture(ctx, ev);
    if (s_page == SETTINGS_BLUETOOTH || s_page == SETTINGS_BLE_SCAN || s_page == SETTINGS_SHELF_STYLE) {
        int limit = 0;
        int *offset = &s_ble_scroll;
        if (s_page == SETTINGS_SHELF_STYLE) {
            limit=263+SHELF_STYLE_CHOICES*253-23-settings_viewport_end()+12;
            offset=&s_style_scroll;
        } else {
            int bottom = s_page == SETTINGS_BLUETOOTH ? ble_layout().content_bottom + s_ble_scroll : ble_scan_layout().content_bottom;
            limit = bottom - settings_content_end() + 12;
            offset = &s_ble_scroll;
        }
        bool handled;
        app_redraw_t redraw = scroll_gesture(ev, offset, limit, &handled);
        if (handled) return redraw;
    }

    if (s_page == SETTINGS_AVATAR && (ev->type == UI_GESTURE_SWIPE_U || ev->type == UI_GESTURE_SWIPE_D)) {
        int pages = (s_wallpaper_count + 6) / 7;
        int old = s_wallpaper_page;
        if (ev->type == UI_GESTURE_SWIPE_U && s_wallpaper_page + 1 < pages) ++s_wallpaper_page;
        if (ev->type == UI_GESTURE_SWIPE_D && s_wallpaper_page > 0) --s_wallpaper_page;
        if (s_wallpaper_page == old) return APP_REDRAW_NONE;
        s_scroll_present_pending = true;
        return APP_REDRAW_AREA;
    }
    if (s_page == SETTINGS_WALLPAPER_PREVIEW && !s_wallpaper_confirm &&
        (ev->type == UI_GESTURE_SWIPE_U || ev->type == UI_GESTURE_SWIPE_D)) {
        int next = s_wallpaper_selected + (ev->type == UI_GESTURE_SWIPE_U ? 1 : -1);
        if (next < 0 || next >= s_wallpaper_count) return APP_REDRAW_NONE;
        s_wallpaper_selected = next;
        bookmark_preview_prepare(ctx->fb);
        s_wallpaper_page = next / 8;
        return APP_REDRAW_PAGE;
    }
    if ((s_page == SETTINGS_SYSTEM_FONT || s_page == SETTINGS_WALLPAPER) &&
        (ev->type == UI_GESTURE_SWIPE_U || ev->type == UI_GESTURE_SWIPE_D)) {
        int *page = s_page == SETTINGS_SYSTEM_FONT ? &s_font_page : &s_wallpaper_page;
        int count = s_page == SETTINGS_SYSTEM_FONT ? ttf_font_count() + 1 : s_wallpaper_count;
        int slots=s_page==SETTINGS_SYSTEM_FONT?system_font_layout().slots:8;
        int pages = count > 0 ? (count + slots - 1) / slots : 1;
        int old = *page;
        if (ev->type == UI_GESTURE_SWIPE_U && *page + 1 < pages) ++*page;
        if (ev->type == UI_GESTURE_SWIPE_D && *page > 0) --*page;
        if (*page == old) return APP_REDRAW_NONE;
        s_scroll_present_pending = true;
        return APP_REDRAW_AREA;
    }
    if (ev->type != UI_GESTURE_TAP) return APP_REDRAW_NONE;
    if (s_page == SETTINGS_WALLPAPER_PREVIEW && s_wallpaper_confirm) {
        if (ev->y0 >= 643 && ev->y0 < 711 && ev->x0 >= 358 && ev->x0 < 590) {
            const char *path = s_wallpapers[s_wallpaper_selected].path;
            if(s_bookmark_picker)app_settings_set_bookmark_path(path);
            else app_settings_set_wallpaper_path(path);
            if (!strcmp(s_bookmark_picker?app_settings_bookmark_path():app_settings_wallpaper_path(), path)) {
                app_settings_set_lock_style(s_bookmark_picker?3:1);
                s_page = SETTINGS_LOCK_STYLE;
                bookmark_preview_release();
            }
        }
        s_wallpaper_confirm = false;
        return APP_REDRAW_PAGE;
    }
    if (s_page == SETTINGS_TIME_EDIT) {
        if (ev->y0 < 190) { s_page = SETTINGS_TIME; return APP_REDRAW_PAGE; }
        if (ev->y0 >= 354 && ev->y0 < 597) {
            int field = (ev->x0 - 36) / 122;
            if (ev->x0 >= 36 && field >= 0 && field < 5 && (ev->x0 - 36) % 122 < 106) {
                if (ev->y0 < 416) time_adjust(field, 1);
                else if (ev->y0 >= 535) time_adjust(field, -1);
                else return APP_REDRAW_NONE;
                return APP_REDRAW_PAGE;
            }
        }
        if (ev->y0 >= 767 && ev->y0 < 845) { (void)time_save(); return APP_REDRAW_PAGE; }
        if (ev->y0 >= 874 && ev->y0 < 952) { s_page = SETTINGS_TIME; return APP_REDRAW_PAGE; }
        return APP_REDRAW_NONE;
    }
    int tab = settings_nav_hit(ev->x0, ev->y0);
    if (tab >= 0) { ui_nav_request(ctx, tab); return APP_REDRAW_NONE; }
    int y = ev->y0;
#if KIIKO_BOARD_METALIO47
    if(s_page==SETTINGS_FRONTLIGHT) {
        if(y<190) { s_page=s_sub_return_page; return APP_REDRAW_PAGE; }
        unsigned brightness=metalio_brightness(), warmth=metalio_warmth();
        if(y>=390 && y<458) brightness=ev->x0<342?(brightness>=10?brightness-10:0):(brightness<=90?brightness+10:100);
        else if(y>=620 && y<688) warmth=ev->x0<342?(warmth>=10?warmth-10:0):(warmth<=90?warmth+10:100);
        else if(y>=750 && y<818) { metalio_frontlight_toggle(); return APP_REDRAW_PAGE; }
        else if(y>=850 && y<918) { metalio_haptic_set_enabled(!metalio_haptic_enabled()); return APP_REDRAW_PAGE; }
        else return APP_REDRAW_NONE;
        metalio_frontlight_save(brightness,warmth); return APP_REDRAW_PAGE;
    }
#else
#endif
    if (s_page == SETTINGS_PROFILE) {
        if (y < 190) { s_page = SETTINGS_MAIN; (void)read_pico_transfer_get_saved_wifi(s_main_wifi,&s_main_wifi_saved); settings_prepare_profile(); return APP_REDRAW_PAGE; }
        if (y >= 266 && y < 350) { profile_editor_open(false); return APP_REDRAW_PAGE; }
        if (y >= 366 && y < 450) { s_bookmark_picker=false;wallpaper_scan(); s_page = SETTINGS_AVATAR; return APP_REDRAW_PAGE; }
        return APP_REDRAW_NONE;
    }
    if (s_page == SETTINGS_AVATAR) {
        if (y < 190) { s_page = SETTINGS_PROFILE; return APP_REDRAW_PAGE; }
        if (y >= 270 && y < 354) { app_settings_set_avatar_path(""); s_page = SETTINGS_PROFILE; return APP_REDRAW_PAGE; }
        if (y >= 374 && y < 1046) {
            int i = (y - 374) / 96, index = s_wallpaper_page * 7 + i;
            if (index >= 0 && index < s_wallpaper_count && (y - 374) % 96 < 80) {
                app_settings_set_avatar_path(s_wallpapers[index].path);
                s_page = SETTINGS_PROFILE;
                return APP_REDRAW_PAGE;
            }
        }
        return APP_REDRAW_NONE;
    }
    if (s_page == SETTINGS_WALLPAPER_PREVIEW) {
        if (y < 190) { bookmark_preview_release(); s_page = SETTINGS_WALLPAPER; return APP_REDRAW_PAGE; }
        if (s_wallpaper_preview_ok && y >= 194 && y < 1032) {
            s_wallpaper_confirm = true;
            return APP_REDRAW_PAGE;
        }
        return APP_REDRAW_NONE;
    }
    if (s_page == SETTINGS_WALLPAPER && y < 190) {
        s_page = SETTINGS_LOCK_STYLE;
        return APP_REDRAW_PAGE;
    }
    if (s_page == SETTINGS_SHELF_STYLE) {
        if (y < 190) { s_page = s_sub_return_page; (void)read_pico_transfer_get_saved_wifi(s_main_wifi,&s_main_wifi_saved); settings_prepare_profile(); return APP_REDRAW_PAGE; }
        for (int i = 0; i < SHELF_STYLE_CHOICES; ++i) {
            if (y >= 242 && y >= 263 + i * 253 - s_style_scroll && y < 493 + i * 253 - s_style_scroll && y < settings_viewport_end() && ev->x0 >= 36 && ev->x0 < 648) {
                app_settings_set_shelf_style(s_shelf_style_ids[i]);
                s_page = s_sub_return_page;
                return APP_REDRAW_PAGE;
            }
        }
        return APP_REDRAW_NONE;
    }
    if (s_page == SETTINGS_BLE_SCAN && y < 190) {
        ble_pt_scan_stop(); s_page = SETTINGS_BLUETOOTH; s_ble_scroll = 0; return APP_REDRAW_PAGE;
    }
    if (settings_is_category_page(s_page) && y < 190) {
        s_notice[0] = 0;
        s_page = SETTINGS_MAIN;
        (void)read_pico_transfer_get_saved_wifi(s_main_wifi, &s_main_wifi_saved);
        settings_prepare_profile();
        return APP_REDRAW_PAGE;
    }
    if (s_page != SETTINGS_MAIN && y < 190) { s_page = s_sub_return_page; (void)read_pico_transfer_get_saved_wifi(s_main_wifi,&s_main_wifi_saved); settings_prepare_profile(); return APP_REDRAW_PAGE; }
    if (s_page == SETTINGS_LOCK_PIN) return APP_REDRAW_NONE;
    if (s_page == SETTINGS_AUTO_LOCK) {
        const uint8_t values[] = {1, 10, 30, 0};
        for (int i = 0; i < 4; ++i) if (ui_rect_hit((EpdRect){36, 272 + i * 112, 612, 92}, ev->x0, y)) {
            app_settings_set_auto_lock_minutes(values[i]);
            return APP_REDRAW_PAGE;
        }
        return APP_REDRAW_NONE;
    }

    if (s_page == SETTINGS_WIFI) {
        if (y >= 408 && y < 478) {
            extern const app_desc_t app_transfer;
            app_transfer_request_wifi_setup();
            ctx->request_app = &app_transfer;
        }
        return APP_REDRAW_NONE;
    }
    if (s_page == SETTINGS_SYSTEM_FONT) {
        system_font_layout_t l=system_font_layout();
        if (ui_rect_hit(l.size,ev->x0,y)) {
            unsigned prior=app_settings_system_font_size();
            unsigned next=prior>=200?100:prior+10;
            app_settings_set_system_font_size(next);
            if (app_settings_system_font_size()!=next) {
                snprintf(s_notice,sizeof(s_notice),"保存失败，请重试");return APP_REDRAW_PAGE;
            }
            s_font_page=0;
            if (s_main_scroll>SETTINGS_SCROLL_MAX) s_main_scroll=SETTINGS_SCROLL_MAX;
            ui_text_set_system_scale(true);s_notice[0]=0;return APP_REDRAW_PAGE;
        }
#if KIIKO_BOARD_METALIO47
        for(int next=0;next<2;++next)if(ui_rect_hit(system_font_page_button(next),ev->x0,y)) {
            int pages=(ttf_font_count()+l.slots)/l.slots;
            int page=s_font_page+(next?1:-1);
            if(page<0||page>=pages)return APP_REDRAW_NONE;
            s_font_page=page;s_scroll_present_pending=true;return APP_REDRAW_AREA;
        }
#endif
        for (int slot=0;slot<l.slots;++slot) {
            if (!ui_rect_hit(system_font_item_rect(slot),ev->x0,y)) continue;
            int index=s_font_page*l.slots+slot;
            if (index>ttf_font_count()) return APP_REDRAW_NONE;
            const ttf_font_item_t *item=index?ttf_font_item(index-1):NULL;
            if (index && !item) return APP_REDRAW_NONE;
#if KIIKO_BOARD_METALIO47
            if (item && ttf_font_path_is_ttc(item->path)) {
                int found = ttf_ttc_list_faces(item->path, s_ttc_face_names, TTF_TTC_MAX_FACES);
                if (found <= 0) {
                    snprintf(s_notice, sizeof(s_notice), "字体合集读取失败");
                    return APP_REDRAW_PAGE;
                }
                if (found == 1) {
                    char spec[TTF_FONT_PATH_MAX];
                    if (!ttf_font_format_ttc_path(item->path, 0, spec, sizeof(spec))) {
                        snprintf(s_notice, sizeof(s_notice), "字体路径过长");
                        return APP_REDRAW_PAGE;
                    }
                    return apply_system_font_path(spec);
                }
                snprintf(s_ttc_picker_file, sizeof(s_ttc_picker_file), "%s", item->path);
                s_ttc_face_count = found;
                s_ttc_face_page = 0;
                const char *cur = app_settings_system_font_path();
                if (ttf_font_same_file(cur, item->path)) {
                    int cur_idx = 0;
                    ttf_font_split_path(cur, NULL, 0, &cur_idx);
                    if (cur_idx >= 0 && cur_idx < found) {
                        s_ttc_face_page = cur_idx / TTC_PICK_PAGE_ROWS;
                    }
                }
                s_ttc_picker_open = true;
                s_notice[0] = 0;
                return APP_REDRAW_PAGE;
            }
            return apply_system_font_path(item ? item->path : "");
#else
            snprintf(s_font_sync_path,sizeof(s_font_sync_path),"%s",item?item->path:"");
            app_settings_set_system_font_path(s_font_sync_path);
            if (strcmp(app_settings_system_font_path(),s_font_sync_path)) {
                snprintf(s_notice,sizeof(s_notice),"保存失败，请重试");return APP_REDRAW_PAGE;
            }
            app_font_activate_system();s_notice[0]=0;
            s_font_sync_confirm=strcmp(app_settings_font_path(),s_font_sync_path)!=0;
            return APP_REDRAW_PAGE;
#endif
        }
        return APP_REDRAW_NONE;
    }
    if (s_page == SETTINGS_MAIN_REFRESH) {
        for (int i = 0; i < 3; ++i) {
            if (!ui_rect_hit((EpdRect){36, 298 + i * 158, 612, 132}, ev->x0, y)) continue;
            app_settings_set_main_refresh_mode((app_main_refresh_mode_t)i);
            return APP_REDRAW_PAGE;
        }
        return APP_REDRAW_NONE;
    }
    if (s_page == SETTINGS_SYSTEM_SIZE) {
        for (int index = 0; index < 11; ++index) {
            EpdRect box = {36 + (index % 2) * 316, 298 + (index / 2) * 122, 296, 102};
            if (!ui_rect_hit(box, ev->x0, y)) continue;
            app_settings_set_system_font_size((uint8_t)(100 + index * 10));
            ui_text_set_system_scale(true);
            return APP_REDRAW_PAGE;
        }
        return APP_REDRAW_NONE;
    }
    if (s_page == SETTINGS_SYSTEM_CONTRAST) {
        if (y < 298 || y >= 878) return APP_REDRAW_NONE;
        int index = (y - 298) / 116;
        app_settings_set_system_contrast((uint8_t)(100 + index * 10));
        return APP_REDRAW_PAGE;
    }
    if (s_page == SETTINGS_LOCK_STYLE) {
        if (y >= 286 && y < 394) {
#if KIIKO_BOARD_METALIO47
            return settings_open_lock_images(ctx,NULL,false);
#else
            s_bookmark_picker=false;wallpaper_scan();
            s_page = SETTINGS_WALLPAPER;
            return APP_REDRAW_PAGE;
#endif
        }
        if (y >= 410 && y < 518) {
            app_settings_set_lock_style(0);
            return APP_REDRAW_PAGE;
        }
        if (y >= 534 && y < 642) {
            app_settings_set_lock_style(2);
#if KIIKO_BOARD_METALIO47
#else
            s_collage_prepare_pending = true;
#endif
            return APP_REDRAW_PAGE;
        }
        if (y >= 658 && y < 766) {
#if KIIKO_BOARD_METALIO47
            return settings_open_lock_images(ctx,NULL,true);
#else
            s_bookmark_picker=true;wallpaper_scan();s_page=SETTINGS_WALLPAPER;
            return APP_REDRAW_PAGE;
#endif
        }
        if (y >= 782 && y < 890) {
            app_settings_set_lock_style(4);
            return APP_REDRAW_PAGE;
        }
        if (y >= 990 && app_settings_wallpaper_path()[0]) {
#if KIIKO_BOARD_METALIO47
            return settings_open_lock_images(ctx,NULL,false);
#else
            s_bookmark_picker=false;wallpaper_scan();
            s_page = SETTINGS_WALLPAPER;
            return APP_REDRAW_PAGE;
#endif
        }
        return APP_REDRAW_NONE;
    }
    if (s_page == SETTINGS_WALLPAPER) {
        if (y < 292 || y >= 1028) return APP_REDRAW_NONE;
        int index = s_wallpaper_page * 8 + (y - 292) / 92;
        if (index >= s_wallpaper_count) return APP_REDRAW_NONE;
#if KIIKO_BOARD_METALIO47
        return settings_open_lock_images(ctx,s_wallpapers[index].path,s_bookmark_picker);
#else
        s_wallpaper_selected = index;
        bookmark_preview_prepare(ctx->fb);
        s_wallpaper_confirm = false;
        s_page = SETTINGS_WALLPAPER_PREVIEW;
        return APP_REDRAW_PAGE;
#endif
    }
    if (s_page == SETTINGS_TIME) {
        if (y >= 407 && y < 477) {
            s_notice[0] = 0; s_sync_pending = true;
            snprintf(s_notice, sizeof(s_notice), "正在获取网络时间…");
            return APP_REDRAW_PAGE;
        }
        if (y >= 518 && y < 588) { time_open(); return APP_REDRAW_PAGE; }
        return APP_REDRAW_NONE;
    }
#if KIIKO_BOARD_METALIO47
    if (s_page == SETTINGS_POWER_SLEEP) {
        const uint8_t modes[] = {
            APP_SHUTDOWN_LIGHT_10M, APP_SHUTDOWN_LIGHT_30M,
            APP_SHUTDOWN_NEVER, APP_SHUTDOWN_IMMEDIATE
        };
        for (int i = 0; i < 4; ++i) {
            if (ui_rect_hit((EpdRect){36, 286 + i * 116, 612, 102}, ev->x0, ev->y0)) {
                app_settings_set_shutdown_mode(modes[i]);
                return APP_REDRAW_PAGE;
            }
        }
        return APP_REDRAW_NONE;
    }
#else
    if (s_page == SETTINGS_POWER_SLEEP) {
        if (y >= 278 && y < 402) {
            app_settings_set_staged_shutdown(false);
            return APP_REDRAW_PAGE;
        }
        if (y >= 414 && y < 538) {
            app_settings_set_staged_shutdown(true);
            return APP_REDRAW_PAGE;
        }
        return APP_REDRAW_NONE;
    }
#endif
    if (s_page == SETTINGS_CONFIG) {
        if (y >= 561 && y < 644) {
            s_config_confirm = false;
            esp_err_t err = app_settings_backup_save();
            snprintf(s_notice, sizeof(s_notice), "%s",
                     err == ESP_OK ? "已保存到 TF 卡根目录" :
                     err == ESP_ERR_INVALID_STATE ? "未识别到 TF 卡，请插卡后重试" :
                     "保存失败，请检查 TF 卡剩余空间");
            return APP_REDRAW_PAGE;
        }
        if (y >= 681 && y < 764) {
            if (!s_config_confirm) {
                s_config_confirm = true;
                snprintf(s_notice, sizeof(s_notice), "恢复将覆盖当前设置，请再点按一次确认");
                return APP_REDRAW_PAGE;
            }
            s_config_confirm = false;
            esp_err_t err = app_settings_backup_restore();
            if (err == ESP_OK) {
                ttf_font_scan();
                app_font_activate_system();
                ui_text_set_system_scale(true);
                // 阅读记录恢复后令首页和书架重新取进度、时长与排序。
                // Rebuild home and shelf caches after restoring reading records.
                book_store_notify_changed();
            }
            char saved_ssid[33] = {0};
            bool wifi_saved = false;
            if (err == ESP_OK)
                (void)read_pico_transfer_get_saved_wifi(saved_ssid, &wifi_saved);
            snprintf(s_notice, sizeof(s_notice), "%s",
                     err == ESP_OK ? (wifi_saved ? "配置与阅读记录已恢复；WiFi 请重新连接" :
                                                   "配置与阅读记录已恢复") :
                     err == ESP_ERR_INVALID_STATE ? "未识别到 TF 卡，请插卡后重试" :
                     err == ESP_ERR_NOT_FOUND ? "未找到配置备份文件" :
                     err == ESP_ERR_INVALID_RESPONSE ? "配置文件损坏或版本不兼容" :
                     "恢复未完成，请重试");
            return APP_REDRAW_PAGE;
        }
        return APP_REDRAW_NONE;
    }
    if (s_page == SETTINGS_BLUETOOTH) {
        const ble_layout_t l = ble_layout();
        if (ev->type != UI_GESTURE_TAP) return APP_REDRAW_NONE;
        // 版式给的是屏幕坐标（已减去滚动量），所以这里直接用 y 比，不再加 scroll。
        // The layout yields screen coordinates (scroll already subtracted), so compare y directly.
        const int ty = y;

        // 学习时轻点取消；识别结果轻点后返回开关。/ Tap to cancel learning or dismiss the received-key result.
        if (s_ble_learning) {
            s_ble_learning = 0;
            snprintf(s_ble_notice, sizeof(s_ble_notice), "已取消学习");
            return APP_REDRAW_PAGE;
        }
        if (s_ble_feedback[0] && ty >= 202 - s_ble_scroll && ty < 328 - s_ble_scroll) {
            s_ble_feedback[0] = 0;
            return APP_REDRAW_PAGE;
        }
        if (ty < 160 || ty >= settings_viewport_end()) return APP_REDRAW_NONE;

        if (l.toggle_top >= 0 && ty >= l.toggle_top && ty < l.toggle_top + 126) {
            app_settings_set_ble_turner(!app_settings_ble_turner());
            // 明确关掉时把失败计数和原因一起清掉：否则自锁之后用户没有重试的途径。
            // Switching it off explicitly clears the failure count and reason; without this a
            // self-locked stack leaves the user no way to try again.
            if (!app_settings_ble_turner()) ble_pt_reset_failure();
            snprintf(s_ble_notice, sizeof(s_ble_notice), "%s",
                     app_settings_ble_turner() ? "已开启，正在等待设备" : "已关闭，蓝牙内存已释放");
            return APP_REDRAW_PAGE;
        }
        if (ty >= l.scan_entry_top && ty < l.scan_entry_top + BLE_ROW_H) {
            if (!app_settings_ble_turner() || !ble_pt_running()) {
                snprintf(s_ble_notice, sizeof(s_ble_notice), "请先开启蓝牙翻页器"); return APP_REDRAW_PAGE;
            }
            // 进扫描页就开持续扫描，离页时停掉。/ Scan continuously while the page is open.
            ble_pt_scan_start(BLE_PT_SCAN_FOREVER);
            s_ble_scroll = 0;
            s_ble_notice[0] = 0;
            s_page = SETTINGS_BLE_SCAN;
            return APP_REDRAW_PAGE;
        }
        for (int i = 0; i < 2; ++i) {
            const EpdRect btn = ble_button_rect(l.learn_top[i]);
            // 命中判定必须同时比 x：按钮的纵向范围几乎覆盖整行，只比 y 会让整行都算按钮。
            // The hit test needs the horizontal test too: the button's vertical span covers almost
            // the whole row, so comparing y alone makes the entire row count as the button.
            if (ev->x0 >= btn.x && ev->x0 < btn.x + btn.width && ty >= btn.y && ty < btn.y + btn.height) {
                if (!ble_pt_connected()) {
                    snprintf(s_ble_notice, sizeof(s_ble_notice), "请先连接翻页器再学习按键");
                    return APP_REDRAW_PAGE;
                }
                ble_pt_raw_t stale;
                while (ble_pt_pop_raw(&stale)) {}
                // 把此刻那一帧当基准：点「学习」时用户还没按键，外设发的就是静止帧。有些遥控器
                // 的静止帧带着非零常量，不这样标一下，那串常量会被当成一次按下学进去。
                // Pin the frame present now as the baseline: the user has not pressed yet, so what the
                // remote sends is its resting frame. Some remotes keep non-zero constants there, and
                // without this the constants get learned as if they were a press.
                ble_pt_learn_begin();
                s_ble_feedback[0] = s_ble_notice[0] = 0;
                s_ble_learning = i + 1;
                s_ble_scroll = 0;
                return APP_REDRAW_PAGE;
            }
        }
        // 已配对行：右侧按钮忘记，行本身连接。/ Bonded rows: the button forgets, the row connects.
        for (int i = 0; i < l.bond_rows && i < BLE_PT_MAX_BONDS; ++i) {
            const ble_pt_bond_t *bond = ble_pt_bond((uint8_t)i);
            if (!bond) continue;
            const EpdRect btn = ble_button_rect(l.bond_top[i]);
            if (ev->x0 >= btn.x && ev->x0 < btn.x + btn.width && ty >= btn.y && ty < btn.y + btn.height) {
#if KIIKO_BOARD_METALIO47
                const esp_err_t forgotten=ble_pt_forget(bond->addr);
                snprintf(s_ble_notice,sizeof(s_ble_notice),"%s",forgotten==ESP_OK?"已删除该配对":
                    forgotten==ESP_ERR_INVALID_STATE?"请先开启蓝牙，再删除配对":"删除失败，请重试");
#else
                if (ble_pt_connected()) ble_pt_disconnect();
                ble_pt_forget(bond->addr);
                snprintf(s_ble_notice, sizeof(s_ble_notice), "已删除该配对");
#endif
                return APP_REDRAW_PAGE;
            }
            if (ty >= l.bond_top[i] && ty < l.bond_top[i] + BLE_ROW_H) {
                if (ble_pt_connected() || ble_pt_connecting()) ble_pt_disconnect();
                snprintf(s_ble_notice, sizeof(s_ble_notice),
                         ble_pt_connect(bond->addr) == ESP_OK ? "正在连接…" : "连接失败，请重试");
                return APP_REDRAW_PAGE;
            }
        }
        return APP_REDRAW_NONE;
    }
    if (s_page == SETTINGS_BLE_SCAN) {
        const ble_scan_layout_t l = ble_scan_layout();
        if (ev->type != UI_GESTURE_TAP) return APP_REDRAW_NONE;
        if (y < 160 || y >= settings_viewport_end()) return APP_REDRAW_NONE;
        const int ty = y + s_ble_scroll;
        // 选一台就连，连上后退回二级页。扫描在离页时停。
        // Picking one connects, then returns to level two; scanning stops on the way out.
        for (int i = 0; i < l.device_rows; ++i) {
            const ble_pt_device_t *dev = ble_scan_visible_at(i);
            if (!dev) continue;
            const int top = l.devices_top + i * BLE_ROW_H;
            if (ty < top || ty >= top + BLE_ROW_H) continue;
            ble_pt_scan_stop();
            if (ble_pt_connected() || ble_pt_connecting()) ble_pt_disconnect();
            snprintf(s_ble_notice, sizeof(s_ble_notice),
                     ble_pt_connect(dev->addr) == ESP_OK ? "正在连接…" : "连接失败，请重试");
            s_page = SETTINGS_BLUETOOTH;
            s_ble_scroll = 0;
            return APP_REDRAW_PAGE;
        }
        return APP_REDRAW_NONE;
    }
#if KIIKO_BOARD_METALIO47
    if (s_page == SETTINGS_KEY_BINDINGS) {
        if (s_key_picker != KEY_PICK_NONE) {
            if (ev->type != UI_GESTURE_TAP) return APP_REDRAW_NONE;
            key_picker_spec_t spec = key_picker_spec(s_key_picker);
            EpdRect card;
            int list_y = 0, row_h = 0;
            key_picker_layout(spec.count, &card, &list_y, &row_h);
            if (!ui_rect_hit(card, ev->x0, y) ||
                ui_rect_hit((EpdRect){card.x + card.width - 124, card.y, 124, 84}, ev->x0, y)) {
                s_key_picker = KEY_PICK_NONE;
                return APP_REDRAW_PAGE;
            }
            for (int i = 0; i < spec.count; ++i) {
                if (y >= list_y + i * row_h && y < list_y + (i + 1) * row_h) {
                    key_picker_apply(s_key_picker, i);
                    s_key_picker = KEY_PICK_NONE;
                    s_notice[0] = 0;
                    return APP_REDRAW_PAGE;
                }
            }
            return APP_REDRAW_NONE;
        }
        if (y < 190) { s_page = s_sub_return_page; s_key_picker = KEY_PICK_NONE; s_notice[0] = 0; return APP_REDRAW_PAGE; }
        if (ev->x0 < 36 || ev->x0 >= 648) return APP_REDRAW_NONE;
        if (y >= 248 && y < 248 + 2 * SETTINGS_ROW_H) {
            int row = (y - 248) / SETTINGS_ROW_H;
            s_key_picker = row == 0 ? KEY_PICK_AI_SHORT : KEY_PICK_AI_LONG;
            s_notice[0] = 0;
            return APP_REDRAW_PAGE;
        }
        if (y >= 494 && y < 494 + 3 * SETTINGS_ROW_H) {
            int row = (y - 494) / SETTINGS_ROW_H;
            if (row == 0) s_key_picker = KEY_PICK_PWR_SHORT;
            else if (row == 1) s_key_picker = KEY_PICK_PWR_LONG;
            else app_settings_set_wake_presses(app_settings_wake_presses() == 2 ? 1 : 2);
            s_notice[0] = 0;
            return APP_REDRAW_PAGE;
        }
        if (y >= 976 && y < 1052) {
            (void)app_settings_set_ai_short(APP_AI_REFRESH);
            (void)app_settings_set_ai_long(APP_AI_LONG_MENU);
            (void)app_settings_set_power_short(APP_PWR_SHORT_LOCK);
            (void)app_settings_set_power_long(APP_PWR_LONG_MENU);
            app_settings_set_wake_presses(1);
            snprintf(s_notice, sizeof(s_notice), "已恢复默认按键");
            return APP_REDRAW_PAGE;
        }
        return APP_REDRAW_NONE;
    }
#endif
    if (settings_is_category_page(s_page)) {
        if (y < 190 || y >= UI_NAV_TOP || ev->x0 < 36 || ev->x0 >= 648) return APP_REDRAW_NONE;
        if (y < SETTINGS_CAT_CARD_Y) return APP_REDRAW_NONE;
        int row = (y - SETTINGS_CAT_CARD_Y) / SETTINGS_ROW_H;
        s_sub_return_page = s_page;
        if (s_page == SETTINGS_CAT_CONNECT) {
#if KIIKO_BOARD_METALIO47
            if (row >= 3) return APP_REDRAW_NONE;
#else
            if (row >= 2) return APP_REDRAW_NONE;
#endif
            if (row == 0) {
                extern const app_desc_t app_transfer;
                app_transfer_request_wifi_setup();
                ctx->request_app = &app_transfer;
                return APP_REDRAW_NONE;
            }
            if (row == 1) {
                s_page = SETTINGS_BLUETOOTH; s_ble_scroll = s_ble_learning = 0;
                s_ble_notice[0] = s_ble_feedback[0] = 0;
                ble_pt_raw_t unused; while (ble_pt_pop_raw(&unused)) {}
                return APP_REDRAW_PAGE;
            }
#if KIIKO_BOARD_METALIO47
            s_page = SETTINGS_KEY_BINDINGS; s_key_picker = KEY_PICK_NONE; s_notice[0] = 0;
#endif
            return APP_REDRAW_PAGE;
        }
        if (s_page == SETTINGS_CAT_DISPLAY) {
#if KIIKO_BOARD_METALIO47
            if (row >= 5) return APP_REDRAW_NONE;
            if (row == 0) { s_page = SETTINGS_FRONTLIGHT; return APP_REDRAW_PAGE; }
            --row;
#else
            if (row >= 4) return APP_REDRAW_NONE;
#endif
            if (row == 0) { ttf_font_scan(); s_font_page = 0; s_notice[0] = 0; s_page = SETTINGS_SYSTEM_FONT; }
            else if (row == 1) s_page = SETTINGS_MAIN_REFRESH;
            else if (row == 2) s_page = SETTINGS_SYSTEM_CONTRAST;
            else app_settings_set_home_full_refresh(!app_settings_home_full_refresh());
            return APP_REDRAW_PAGE;
        }
        if (s_page == SETTINGS_CAT_APPEARANCE) {
            if (row >= 3) return APP_REDRAW_NONE;
            if (row == 0) { s_page = SETTINGS_SHELF_STYLE; s_style_scroll = 0; }
            else if (row == 1) s_page = SETTINGS_LOCK_STYLE;
            else profile_editor_open(true);
            return APP_REDRAW_PAGE;
        }
        if (s_page == SETTINGS_CAT_POWER) {
#if KIIKO_BOARD_METALIO47
            if (row >= 5) return APP_REDRAW_NONE;
#else
            if (row >= 4) return APP_REDRAW_NONE;
#endif
            if (row == 0) s_page = SETTINGS_POWER_SLEEP;
            else if (row == 1) s_page = SETTINGS_AUTO_LOCK;
            else if (row == 2) app_settings_set_wake_presses(app_settings_wake_presses() == 2 ? 1 : 2);
            else if (row == 3) { s_page = SETTINGS_LOCK_PIN; s_notice[0] = 0; }
#if KIIKO_BOARD_METALIO47
            else {
                uint16_t cur = app_settings_charge_current_ma();
                uint16_t next = cur == 500 ? 1000 : (cur == 1000 ? 1500 : 500);
                app_settings_set_charge_current_ma(next);
                (void)read_pico_pmu_set_charge_current_ma(next);
            }
#endif
            return APP_REDRAW_PAGE;
        }
        if (s_page == SETTINGS_CAT_SYSTEM) {
            if (row >= 3) return APP_REDRAW_NONE;
            if (row == 0) s_page = SETTINGS_TIME;
            else if (row == 1) upgrade_open();
            else { s_page = SETTINGS_CONFIG; s_config_confirm = false; s_notice[0] = 0; }
            return APP_REDRAW_PAGE;
        }
        if (s_page == SETTINGS_CAT_MAINT) {
#if KIIKO_BOARD_METALIO47
            if (row >= 4) return APP_REDRAW_NONE;
            if (row == 0) { s_page = SETTINGS_SD_RECOVERY; s_sd_notice[0] = 0; return APP_REDRAW_PAGE; }
            --row;
#else
            if (row >= 3) return APP_REDRAW_NONE;
#endif
            if (row == 0) {
                s_panel_repair_pending = true;
                snprintf(s_notice, sizeof(s_notice), "屏幕修复中…");
                return APP_REDRAW_PAGE;
            }
            if (row == 1) { s_boot_pending = false; s_boot_notice[0] = 0; s_page = SETTINGS_BOOT; }
            else { s_page = SETTINGS_FACTORY_RESET; s_reset_confirm = s_reset_pending = false; s_reset_notice[0] = 0; }
            return APP_REDRAW_PAGE;
        }
        return APP_REDRAW_NONE;
    }
    if (y < 160 || y >= UI_NAV_TOP || ev->x0 < 36 || ev->x0 >= 648) return APP_REDRAW_NONE;
    y += s_main_scroll;
    if (y >= 180 && y < 180 + settings_profile_height()) {
        s_sub_return_page = SETTINGS_MAIN;
        s_page = SETTINGS_PROFILE;
        return APP_REDRAW_PAGE;
    }
    if (y >= SETTINGS_MAIN_CAT1_Y && y < SETTINGS_MAIN_CAT1_Y + SETTINGS_MAIN_CAT1_ROWS * SETTINGS_ROW_H) {
        int row = (y - SETTINGS_MAIN_CAT1_Y) / SETTINGS_ROW_H;
        s_notice[0] = 0;
        if (row == 0) s_page = SETTINGS_CAT_CONNECT;
        else if (row == 1) s_page = SETTINGS_CAT_DISPLAY;
        else s_page = SETTINGS_CAT_APPEARANCE;
        return APP_REDRAW_PAGE;
    }
    if (y >= SETTINGS_MAIN_CAT2_Y && y < SETTINGS_MAIN_CAT2_Y + SETTINGS_MAIN_CAT2_ROWS * SETTINGS_ROW_H) {
        int row = (y - SETTINGS_MAIN_CAT2_Y) / SETTINGS_ROW_H;
        s_notice[0] = 0;
        if (row == 0) s_page = SETTINGS_CAT_POWER;
        else if (row == 1) s_page = SETTINGS_CAT_SYSTEM;
        else s_page = SETTINGS_CAT_MAINT;
        return APP_REDRAW_PAGE;
    }
    return APP_REDRAW_NONE;
}

static app_redraw_t on_key(app_ctx_t *ctx, int key) {
#if KIIKO_BOARD_METALIO47
    if(app_sd_recovery_busy())return APP_REDRAW_NONE;
    if(s_page==SETTINGS_ONLINE_FONTS){
        ui_online_fonts_close(&s_online_fonts);ttf_font_scan();s_font_page=0;s_page=SETTINGS_SYSTEM_FONT;
        return APP_REDRAW_PAGE;
    }
#endif
    s_reset_confirm=s_reset_pending=false;
#if KIIKO_BOARD_METALIO47
    if (s_page==SETTINGS_BOOT) { s_boot_pending=false; app_cancel_download(); }
    if (s_key_picker != KEY_PICK_NONE) {
        s_key_picker = KEY_PICK_NONE;
        if (key != 1) return APP_REDRAW_PAGE;
    }
    if (s_ttc_picker_open) {
        s_ttc_picker_open = false;
        if (key != 1) return APP_REDRAW_PAGE;
    }
#else
#endif
    if(s_font_sync_confirm) {
        s_font_sync_confirm=false;s_notice[0]=0;
        if(key!=1)return APP_REDRAW_PAGE;
    }
    if (s_page == SETTINGS_PIN_ENTRY) { pin_setup_close(); s_page = SETTINGS_LOCK_PIN; return APP_REDRAW_PAGE; }
    if (s_page == SETTINGS_UPGRADE) {
        if (s_local_pending || s_upgrade_restart) return APP_REDRAW_NONE;
        s_upgrade_confirm = false;
    }
    if (s_page == SETTINGS_BLE_SCAN) {
        ble_pt_scan_stop();
        if (key != 1) { s_page = SETTINGS_BLUETOOTH; s_ble_scroll = 0; return APP_REDRAW_PAGE; }
    }
    if (key == 1) { ui_nav_request(ctx, 0); return APP_REDRAW_NONE; }
    if (s_page == SETTINGS_WALLPAPER_PREVIEW) {
        if (s_wallpaper_confirm) s_wallpaper_confirm = false;
        else { bookmark_preview_release(); s_page = SETTINGS_WALLPAPER; }
        return APP_REDRAW_PAGE;
    }
    if (s_page == SETTINGS_WALLPAPER) { s_page = SETTINGS_LOCK_STYLE; return APP_REDRAW_PAGE; }
    if (s_page == SETTINGS_AVATAR) { s_page = SETTINGS_PROFILE; return APP_REDRAW_PAGE; }
    if (s_page == SETTINGS_TEXT_EDIT) { ui_keyboard_end(); s_page = s_editor_signature ? s_sub_return_page : SETTINGS_PROFILE; return APP_REDRAW_PAGE; }
    if (s_page == SETTINGS_PROFILE) { s_page = SETTINGS_MAIN; (void)read_pico_transfer_get_saved_wifi(s_main_wifi,&s_main_wifi_saved); settings_prepare_profile(); return APP_REDRAW_PAGE; }
    if (s_page == SETTINGS_TIME_EDIT) { s_page = SETTINGS_TIME; return APP_REDRAW_PAGE; }
    if (settings_is_category_page(s_page)) { s_notice[0] = 0; s_page = SETTINGS_MAIN; (void)read_pico_transfer_get_saved_wifi(s_main_wifi,&s_main_wifi_saved); settings_prepare_profile(); return APP_REDRAW_PAGE; }
    if (s_page != SETTINGS_MAIN) { s_page = s_sub_return_page; (void)read_pico_transfer_get_saved_wifi(s_main_wifi,&s_main_wifi_saved); settings_prepare_profile(); return APP_REDRAW_PAGE; }
    ui_nav_request(ctx, 0);
    return APP_REDRAW_NONE;
}
static void settings_exit(app_ctx_t *ctx) {
#if KIIKO_BOARD_METALIO47
    if(s_page==SETTINGS_ONLINE_FONTS)ui_online_fonts_close(&s_online_fonts);
#endif
    s_reset_confirm=s_reset_pending=false;
#if KIIKO_BOARD_METALIO47
    s_boot_pending=false; app_cancel_download();
    s_key_picker = KEY_PICK_NONE;
    s_ttc_picker_open = false;
#else
#endif
    bookmark_preview_release();s_bookmark_picker=false;
    s_font_sync_confirm=false;s_font_sync_path[0]=0;
    pin_setup_close();
    s_collage_prepare_pending = false;
    (void)ctx; ui_keyboard_end(); ble_pt_scan_stop(); s_ble_learning = 0;
}
static void on_before_lock(app_ctx_t *ctx) {
#if KIIKO_BOARD_METALIO47
    if(s_page==SETTINGS_ONLINE_FONTS){ui_online_fonts_close(&s_online_fonts);ttf_font_scan();s_font_page=0;s_page=SETTINGS_SYSTEM_FONT;}
#endif
    s_reset_confirm=s_reset_pending=false;
#if KIIKO_BOARD_METALIO47
    s_boot_pending=false; app_cancel_download();
    s_key_picker = KEY_PICK_NONE;
    s_ttc_picker_open = false;
#else
#endif
    s_font_sync_confirm=false;s_font_sync_path[0]=0;
    if (s_page == SETTINGS_PIN_ENTRY) { pin_setup_close(); s_page = SETTINGS_LOCK_PIN; }
    (void)ctx; ble_pt_scan_stop(); s_ble_learning = 0;
    (void)ble_pt_stop(2000);
}
static bool no_menu_handle(app_ctx_t *ctx) { (void)ctx; return false; }
static void settings_media_lost(app_ctx_t *ctx) {
#if KIIKO_BOARD_METALIO47
    if(s_page==SETTINGS_ONLINE_FONTS){ui_online_fonts_close(&s_online_fonts);s_page=SETTINGS_SYSTEM_FONT;s_font_page=0;}
    s_ttc_picker_open = false;
#endif
    bookmark_preview_release();
    (void)ctx; s_avatar_ready=s_avatar_pending=false; s_avatar_path[0]=0;
}
static void settings_media_ready(app_ctx_t *ctx) { (void)ctx; settings_prepare_profile(); }
static bool settings_edge_back(app_ctx_t *ctx) {
    (void)ctx;
#if KIIKO_BOARD_METALIO47
    if(app_sd_recovery_busy() || s_key_picker != KEY_PICK_NONE || s_ttc_picker_open)return false;
#endif
    return s_page != SETTINGS_MAIN && !s_reset_pending && !s_local_pending &&
        !s_upgrade_restart && !s_pin_pending && !s_font_sync_confirm;
}
static bool settings_back_swipe_area(app_ctx_t *ctx,const ui_gesture_event_t *event) {
    (void)ctx;
    return s_page!=SETTINGS_TEXT_EDIT || event->y0<UI_SYSTEM_KEYBOARD_TOP;
}
static bool main_page_visible(app_ctx_t *ctx) { (void)ctx; return s_page == SETTINGS_MAIN; }
static bool settings_navigation_enabled(app_ctx_t *ctx) {
    (void)ctx;
#if KIIKO_BOARD_METALIO47
    if(app_sd_recovery_busy())return false;
    if(s_page==SETTINGS_ONLINE_FONTS)return false;
#endif
    return !s_reset_pending && !s_local_pending && !s_upgrade_restart && !s_pin_pending && !s_boot_pending;
}
#if KIIKO_BOARD_METALIO47
static bool settings_grayscale_ui(app_ctx_t *ctx) {
    (void)ctx;return settings_plain_list()||settings_gray_preview();
}
#endif
static bool settings_present(app_ctx_t *ctx, app_redraw_t redraw) {
#if KIIKO_BOARD_METALIO47
    if(settings_plain_list()&&(redraw==APP_REDRAW_PAGE||redraw==APP_REDRAW_FULL)) {
        // 进页与滚动保留相同字缘灰阶；根页切换由外层六/八相许可负责，不叠加列表尾段。
        // Entry and scroll retain the same glyph grays; root scope owns six/eight drives without stacking the list tail.
        const bool binary=display_system_binary_set(false);
        display_main_transition_cancel();s_scroll_present_pending=false;
        render(ctx,ctx->fb);
        const EpdRect area={0,0,UI_LOCK_WIDTH,UI_NAV_MARKER_SCAN_END};
        guard_draw_result(ctx->hl,redraw==APP_REDRAW_FULL?update_display_full(ctx->hl):
            s_page==SETTINGS_MAIN&&app_settings_main_refresh_mode()==APP_MAIN_REFRESH_WATER?
                update_display_main_turn(ctx->hl,area,E0470_TURN_RTL):
                update_display_area_diff_with(ctx->hl,display_main_normal_waveform(),MODE_GL16,area));
        display_system_binary_set(binary);
        return true;
    }
    if(s_page==SETTINGS_ONLINE_FONTS)return ui_online_fonts_present(&s_online_fonts,ctx,redraw);
    if(settings_gray_preview()&&(redraw==APP_REDRAW_PAGE||redraw==APP_REDRAW_FULL||redraw==APP_REDRAW_AREA)){
        if(ctx->request_app)return true;
        // 壁纸/透明书封及书架样式预览不继承系统二值化；同轮输出完整灰阶，退出后恢复原策略。
        // Wallpaper/transparent-cover/shelf previews bypass system thresholding; present full grays once and restore policy afterward.
        const bool binary=display_system_binary_set(false);
        display_main_transition_cancel();s_scroll_present_pending=false;
        render(ctx,ctx->fb);
        guard_draw_result(ctx->hl,redraw==APP_REDRAW_FULL?update_display_full(ctx->hl):
            update_display_area_full_with(ctx->hl,&E0470_FULL_WAVEFORM,MODE_GL16,
                (EpdRect){0,0,UI_LOCK_WIDTH,UI_LOCK_HEIGHT}));
        display_system_binary_set(binary);
        return true;
    }
#endif
    if (s_page == SETTINGS_PIN_ENTRY && (redraw == APP_REDRAW_PAGE || redraw == APP_REDRAW_FULL)) {
        display_main_transition_cancel(); render(ctx, ctx->fb);
        guard_draw_result(ctx->hl, update_display_area_diff_with(ctx->hl, &E0470_WAVEFORM, MODE_GL16, (EpdRect){0,0,UI_LOCK_WIDTH,UI_NAV_REFRESH_END}));
        return true;
    }
    if (redraw == APP_REDRAW_AREA && s_page == SETTINGS_TEXT_EDIT) {
        if (s_input_settle) {
            guard_draw_result(ctx->hl, update_display_area_full_with(ctx->hl, &E0470_WAVEFORM, MODE_GL16, s_input_area));
            s_input_settle = false;
            return true;
        }
        guard_draw_result(ctx->hl, update_display_area_diff_with(ctx->hl,
            s_input_layout ? &E0470_WAVEFORM : &E0470_FOLLOW_WAVEFORM,
            s_input_layout ? MODE_GL16 : MODE_DU, s_input_area));
        return true;
    }
    if (redraw == APP_REDRAW_AREA && s_scroll_present_pending &&
        (s_page == SETTINGS_BLUETOOTH || s_page == SETTINGS_BLE_SCAN ||
         s_page == SETTINGS_SHELF_STYLE || s_page == SETTINGS_SYSTEM_FONT ||
         s_page == SETTINGS_WALLPAPER || s_page == SETTINGS_AVATAR)) {
        s_scroll_present_pending = false;
        render(ctx, ctx->fb);
        int top = s_page == SETTINGS_MAIN ? 160 : s_page == SETTINGS_SHELF_STYLE ? 242 : 190;
        EpdRect area = {0, top, UI_LOCK_WIDTH, settings_content_end() - top};
#if KIIKO_BOARD_METALIO47
        // 列表独立累计真实滚动；到期用原厂区域清理替换当次输出，不叠加松手/空闲补刷。
        // Accrue changed list scrolls independently; replace a due output with native regional cleanup, never release/idle settling.
        const bool binary=display_system_binary_set(false);
        display_main_transition_cancel();
        guard_draw_result(ctx->hl,update_display_settings_list(ctx->hl,(unsigned)s_page+1,area));
        display_system_binary_set(binary);
#else
        // 列表仅一次短灰阶差分；保留抗锯齿目标，取消主页替换、清白预刷与松手补刷。
        // Present the list once with short gray differences; retain AA targets without main substitution, white prepasses or release settling.
        display_main_transition_cancel();
        const EpdWaveform *wave=display_settings_scroll_waveform();
        guard_draw_result(ctx->hl, update_display_area_diff_with(ctx->hl,wave,MODE_DU,area));
#endif
        return true;
    }
    if (s_page != SETTINGS_UPGRADE) return false;
    if (redraw == APP_REDRAW_PAGE) {
        display_main_transition_cancel();
        render(ctx, ctx->fb);
        guard_draw_result(ctx->hl, update_display_area_diff_with(ctx->hl, &E0470_WAVEFORM,
                          MODE_GL16, (EpdRect){0, 0, UI_LOCK_WIDTH, settings_content_end()}));
        return true;
    }
    return false;
}

const app_desc_t app_device_settings = {
#if KIIKO_BOARD_METALIO47
    .binary_ui = true,
    .grayscale_ui = settings_grayscale_ui,
#else
    .binary_ui = false,
#endif
    .title = "设置 Settings", .detail = "显示、连接与设备", .enter_full = false,
    .owns_keys = true, .menu_handle_enabled = no_menu_handle,
    .main_page_visible = main_page_visible, .edge_back_enabled = settings_edge_back,
    .back_swipe_area=settings_back_swipe_area,
    .persistent_navigation=true,.navigation_enabled=settings_navigation_enabled,
    .on_enter = on_enter, .on_exit = settings_exit, .on_before_lock = on_before_lock, .render = render, .on_tick = on_tick, .on_gesture = on_gesture, .on_key = on_key,
    .present = settings_present, .on_media_lost=settings_media_lost, .on_media_ready=settings_media_ready,
};
