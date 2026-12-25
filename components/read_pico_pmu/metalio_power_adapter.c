/* SPDX-License-Identifier: Apache-2.0
 * 中文：BQ27220、PCF8563 和电源键接入 RC90，不访问 CW32 寄存器。
 * English: BQ27220, PCF8563 and the power key adapt RC90 without CW32 access.
 */
#include "read_pico_pmu.h"
#include "power_double_click.h"
#include "metalio_hw.h"
#include "esp_system.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>
#include <time.h>
#include <string.h>
static pmu_snapshot_t state;
static bool ready,held,long_sent,candidate;
static bool keys_paused;
static uint32_t key_epoch;
static uint32_t s_lock_key_serial;
static int64_t candidate_since,down_since,battery_at;
static bool charger_initialized;
static int64_t charger_retry_at,charge_valid_at;
static read_pico_pmu_key_action_t action;
static power_double_click_t s_wake_click;
static TaskHandle_t key_task;
static portMUX_TYPE key_lock=portMUX_INITIALIZER_UNLOCKED;
static unsigned unbcd(unsigned v) { return (v&15)>9 || (v>>4)>9 ? 255 : (v>>4)*10+(v&15); }
static unsigned bcd(unsigned v) { return (v/10<<4)|(v%10); }
static esp_err_t rtc_read(void) {
    uint8_t regs[9]; esp_err_t err=metalio_read(0x51,0,regs,sizeof(regs)); state.time_ok=false; state.time_synced=0;
    const uint8_t *r=regs+2;
    if (err!=ESP_OK) return err;
    if ((regs[0]&0x20) || (r[0]&0x80)) return ESP_ERR_INVALID_STATE;
    struct tm t={.tm_sec=unbcd(r[0]&0x7f),.tm_min=unbcd(r[1]&0x7f),.tm_hour=unbcd(r[2]&0x3f),
        .tm_mday=unbcd(r[3]&0x3f),.tm_mon=unbcd(r[5]&0x1f)-1,.tm_year=100+unbcd(r[6]),.tm_isdst=0};
    if (t.tm_sec>59 || t.tm_min>59 || t.tm_hour>23 || t.tm_mday<1 || t.tm_mday>31 || t.tm_mon<0 || t.tm_mon>11) return ESP_ERR_INVALID_RESPONSE;
    if (t.tm_year>199) return ESP_ERR_INVALID_RESPONSE;
    const struct tm requested=t;
    time_t sec=timegm(&t); if (sec<946684800 || sec>4102444799LL) return ESP_ERR_INVALID_STATE;
    // timegm会归一化2月31日，RTC坏日期必须拒绝。/ Reject calendar normalization of invalid RTC dates.
    if (t.tm_mday!=requested.tm_mday || t.tm_mon!=requested.tm_mon || t.tm_year!=requested.tm_year)
        return ESP_ERR_INVALID_RESPONSE;
    state.unix_sec=(uint32_t)sec; state.time_synced=1; state.time_ok=true; return ESP_OK;
}
static esp_err_t rtc_write(uint32_t sec) {
    time_t seconds=sec; struct tm t; gmtime_r(&seconds,&t);
    if (t.tm_year<100 || t.tm_year>199) return ESP_ERR_INVALID_ARG;
    uint8_t bytes[]={bcd(t.tm_sec),bcd(t.tm_min),bcd(t.tm_hour),bcd(t.tm_mday),t.tm_wday,bcd(t.tm_mon+1),bcd(t.tm_year-100)};
    uint8_t ctrl;
    esp_err_t err=metalio_read(0x51,0,&ctrl,1); if(err!=ESP_OK) return err;
    // 写时暂时停表，完成或失败都恢复振荡器；保留其他控制位。
    // Stop briefly for the write, then restore the oscillator on success or failure, preserving other control bits.
    err=metalio_write8(0x51,0,ctrl|0x20); if(err!=ESP_OK) return err;
    esp_err_t written=metalio_write(0x51,2,bytes,sizeof(bytes));
    esp_err_t resumed=metalio_write8(0x51,0,ctrl&~0x20);
    err=written!=ESP_OK?written:resumed;
    if(err==ESP_OK) err=rtc_read();
    ESP_LOGI("metalio_rtc","sync utc=%lu oscillator=%s result=%s",(unsigned long)sec,
        resumed==ESP_OK?"running":"unknown",esp_err_to_name(err));
    return err;
}
static void keys(void) {
    portENTER_CRITICAL(&key_lock);
    bool paused=keys_paused; uint32_t epoch=key_epoch;
    portEXIT_CRITICAL(&key_lock);
    if (paused) return;
    // 独立GPIO先采样，扩展口读错不吞AI键；暂停事务仍由epoch及清队列保护。
    // Sample the dedicated pin before I2C, so a failed expander read cannot swallow AI input.
    bool ai_down=gpio_get_level(GPIO_NUM_61)==0;
    portENTER_CRITICAL(&key_lock);
    if(!keys_paused&&epoch==key_epoch)metalio_ai_sample(ai_down,esp_timer_get_time()/1000);
    portEXIT_CRITICAL(&key_lock);
    uint16_t inputs;
    if (metalio_io_read(&inputs)!=ESP_OK) return;
    int64_t now=esp_timer_get_time()/1000; bool down=!(inputs&(1u<<15));
    portENTER_CRITICAL(&key_lock);
    if (keys_paused || epoch!=key_epoch) { portEXIT_CRITICAL(&key_lock); return; }
    if (down!=candidate) { candidate=down; candidate_since=now; }
    if (candidate!=held && now-candidate_since>=25) {
        held=candidate;
        if (held) { down_since=now; long_sent=false; }
        else if (!long_sent && now-down_since>=25) {
            action=READ_PICO_PMU_KEY_SHORT;
            ++s_lock_key_serial;
            power_double_click_push(&s_wake_click,(uint32_t)now);
        }
    }
    if (held && !long_sent && now-down_since>=700) { action=READ_PICO_PMU_KEY_LONG; s_wake_click=(power_double_click_t){0}; long_sent=true; }
    state.key_state=held?1:0;
    portEXIT_CRITICAL(&key_lock);
    metalio_volume_sample(inputs,now);
}
// 仅观察真实去抖短按，不消费双击或清空队列。/ Observe debounced short releases without consuming wake clicks.
uint32_t read_pico_pmu_lock_key_serial(void) {
    portENTER_CRITICAL(&key_lock);
    uint32_t serial=s_lock_key_serial;
    portEXIT_CRITICAL(&key_lock);
    return serial;
}
static atomic_bool s_bq_configuring;
static atomic_bool s_bq_chip_soc;
static atomic_bool s_bq_deferred_uv;
static int64_t s_bq_retry_at_us;
static int s_chip_shown_pct = -1;
static int64_t s_chip_step_us;

esp_err_t read_pico_pmu_keys_pause(void) {
    portENTER_CRITICAL(&key_lock);
    bool can_pause=ready && !held && !candidate && action==READ_PICO_PMU_KEY_NONE &&
        !atomic_load(&s_bq_configuring);
    if (can_pause) { keys_paused=true; ++key_epoch; }
    portEXIT_CRITICAL(&key_lock);
    if(can_pause)metalio_ai_clear();
    return can_pause?ESP_OK:ESP_ERR_INVALID_STATE;
}
void read_pico_pmu_keys_resume(void) {
    metalio_ai_clear();
    // 改方向后须两次稳定低电平才承接按住；单次毛刺/读错不能在松开时伪造解锁。
    // Require two stable low samples after direction restore; a glitch/read fault must not synthesize an unlock on release.
    vTaskDelay(pdMS_TO_TICKS(20));
    uint16_t inputs=0xffff; bool valid=metalio_io_read(&inputs)==ESP_OK;
    vTaskDelay(pdMS_TO_TICKS(30));
    uint16_t again=0xffff; bool valid_again=metalio_io_read(&again)==ESP_OK;
    int64_t now=esp_timer_get_time()/1000;
    portENTER_CRITICAL(&key_lock);
    held=candidate=valid && valid_again && !(inputs&(1u<<15)) && !(again&(1u<<15));
    down_since=held?(now-30):now; candidate_since=now; long_sent=false;
    state.key_state=held?1:0;
    ++key_epoch; keys_paused=false;
    portEXIT_CRITICAL(&key_lock);
}
static void key_feed(void *arg) {
    (void)arg;
    int64_t last_io_us = 0;
    int64_t last_active_us = esp_timer_get_time();
    for (;;) {
        const int64_t now = esp_timer_get_time();
        portENTER_CRITICAL(&key_lock);
        const bool busy = held || candidate || keys_paused;
        portEXIT_CRITICAL(&key_lock);
        const bool ai_low = gpio_get_level(GPIO_NUM_61) == 0;
        const bool ioe_low = gpio_get_level(GPIO_NUM_2) == 0;
        if (busy || ai_low || ioe_low) last_active_us = now;
        const bool active = (now - last_active_us) < INT64_C(1500000);
        if (active || (now - last_io_us) >= INT64_C(100000)) {
            keys();
            last_io_us = now;
        }
        vTaskDelay(pdMS_TO_TICKS(active ? 10 : 25));
    }
}
// 原厂浅睡把EXT1解释为P17按键；TF恢复前按键已松开时仍保留一次短按。
// Vendor light sleep identifies EXT1 as P17; retain one short click when it was released before media restoration.
void read_pico_pmu_latch_power_wakeup(void) {
    portENTER_CRITICAL(&key_lock);
    if (!keys_paused && !held && action==READ_PICO_PMU_KEY_NONE) {
        action=READ_PICO_PMU_KEY_SHORT;
        ++s_lock_key_serial;
        power_double_click_push(&s_wake_click,(uint32_t)(esp_timer_get_time()/1000));
    }
    portEXIT_CRITICAL(&key_lock);
}
#define CX_ADDR                 0x6bu
#define CX_VREG_TARGET_MV       4400u
#define CX_UV_SHUTDOWN_MV       3100u
#define CX_REG_ICHG_LO          0x02u
#define CX_REG_ICHG_HI          0x03u
#define CX_REG_VREG_LO          0x04u
#define CX_REG_VREG_HI          0x05u
#define CX_REG_IINDPM_LO        0x06u
#define CX_REG_IINDPM_HI        0x07u
#define CX_REG_IPRECHG_LO       0x10u
#define CX_REG_IPRECHG_HI       0x11u
#define CX_REG_ITERM_LO         0x12u
#define CX_REG_ITERM_HI         0x13u
#define CX_REG_CHG_CTRL0        0x14u
#define CX_REG_CHG_TMR          0x15u
#define CX_REG_CHG_CTRL1        0x16u
#define CX_REG_CHG_CTRL3        0x18u
#define CX_REG_STATUS1          0x1Eu
#define CX_REG_PART_INFO        0x38u
#define CX_REG_UNLOCK           0x70u

static uint32_t s_charge_current_ma = 1000;
static int s_en_term_state = -1;
static bool s_kick_pending = false;
static int64_t s_kick_off_us, s_last_kick_us, s_last_chg_us;

static esp_err_t charger_update_bits(uint8_t reg, uint8_t mask, uint8_t shift, uint8_t field) {
    uint8_t cur = 0;
    esp_err_t err = metalio_read(CX_ADDR, reg, &cur, 1);
    if (err != ESP_OK) return err;
    uint8_t m = (uint8_t)(mask << shift);
    uint8_t next = (uint8_t)((cur & (uint8_t)~m) | ((field << shift) & m));
    if (next == cur) return ESP_OK;
    return metalio_write8(CX_ADDR, reg, next);
}

static esp_err_t charger_set_vreg_mv(uint32_t mv) {
    if (mv < 3840u) mv = 3840u;
    if (mv > 4800u) mv = 4800u;
    uint32_t code = mv / 10u;
    esp_err_t err = charger_update_bits(CX_REG_VREG_LO, 0x1Fu, 3, (uint8_t)(code & 0x1Fu));
    if (err == ESP_OK) err = charger_update_bits(CX_REG_VREG_HI, 0x0Fu, 0, (uint8_t)((code >> 5) & 0x0Fu));
    return err;
}

static esp_err_t charger_set_iindpm_ma(uint32_t ma) {
    if (ma < 100u) ma = 100u;
    if (ma > 3000u) ma = 3000u;
    uint32_t code = ma / 20u;
    if (code < 5u) code = 5u;
    if (code > 150u) code = 150u;
    esp_err_t err = charger_update_bits(CX_REG_IINDPM_LO, 0x0Fu, 4, (uint8_t)(code & 0x0Fu));
    if (err == ESP_OK) err = charger_update_bits(CX_REG_IINDPM_HI, 0x0Fu, 0, (uint8_t)((code >> 4) & 0x0Fu));
    return err;
}

static esp_err_t charger_set_ichg_ma(uint32_t ma) {
    if (ma < 80u) ma = 80u;
    if (ma > 3040u) ma = 3040u;
    uint32_t code = ma / 80u;
    if (code < 1u) code = 1u;
    if (code > 38u) code = 38u;
    uint32_t applied = code * 80u;
    esp_err_t err = charger_update_bits(CX_REG_ICHG_LO, 0x03u, 6, (uint8_t)(code & 0x03u));
    if (err == ESP_OK) err = charger_update_bits(CX_REG_ICHG_HI, 0x0Fu, 0, (uint8_t)((code >> 2) & 0x0Fu));
    if (err == ESP_OK) err = charger_set_iindpm_ma(applied);
    return err;
}

static esp_err_t charger_set_en_term(bool enable) {
    return charger_update_bits(CX_REG_CHG_CTRL0, 0x01u, 2, enable ? 1u : 0u);
}

static void charger_unlock_private(bool enable) {
    if (!enable) {
        (void)metalio_write8(CX_ADDR, CX_REG_UNLOCK, 0x00u);
        return;
    }
    for (int i = 0; i < 10; ++i) {
        (void)metalio_write8(CX_ADDR, CX_REG_UNLOCK, 0x00u);
        (void)metalio_write8(CX_ADDR, CX_REG_UNLOCK, 0x50u);
        (void)metalio_write8(CX_ADDR, CX_REG_UNLOCK, 0x57u);
        (void)metalio_write8(CX_ADDR, CX_REG_UNLOCK, 0x44u);
        uint8_t v = 0;
        if (metalio_read(CX_ADDR, CX_REG_UNLOCK, &v, 1) == ESP_OK && v == 0x03u) return;
    }
    ESP_LOGW("metalio_power", "CX25601N private unlock failed");
}

static esp_err_t charger_enter_batfet_shutdown(void) {
    esp_err_t err = metalio_write8(CX_ADDR, CX_REG_CHG_CTRL3, 0x01u);
    if (err == ESP_OK) ESP_LOGW("metalio_power", "CX25601N REG0x18=0x01 (BATFET shutdown)");
    return err;
}

static esp_err_t charger_init(void) {
    uint8_t part = 0;
    esp_err_t err = metalio_read(CX_ADDR, CX_REG_PART_INFO, &part, 1);
    // 对齐官方 cx25601n hw_init_defaults：关闭 DPDM、解除 OTG/HIZ/WDT、设 4.4V VREG 与 60mA ITERM。
    if (err == ESP_OK) err = charger_update_bits(CX_REG_CHG_CTRL3, 0x01u, 6, 0u);
    if (err == ESP_OK) err = charger_update_bits(CX_REG_CHG_TMR, 0x01u, 6, 0u);
    if (err == ESP_OK) err = charger_update_bits(CX_REG_CHG_CTRL1, 0x01u, 4, 0u);
    if (err == ESP_OK) err = charger_update_bits(CX_REG_CHG_CTRL1, 0x03u, 0, 0u);
    if (err == ESP_OK) err = charger_update_bits(CX_REG_IPRECHG_LO, 0x0Fu, 4, 0x0Cu);
    if (err == ESP_OK) err = charger_update_bits(CX_REG_IPRECHG_HI, 0x01u, 0, 0x00u);
    if (err == ESP_OK) err = charger_update_bits(CX_REG_ITERM_LO, 0x1Fu, 3, 0x06u);
    if (err == ESP_OK) err = charger_update_bits(CX_REG_ITERM_HI, 0x01u, 0, 0x00u);
    if (err == ESP_OK) err = charger_set_vreg_mv(CX_VREG_TARGET_MV);
    if (err == ESP_OK) err = charger_set_ichg_ma(s_charge_current_ma);
    if (err == ESP_OK) {
        charger_unlock_private(true);
        (void)metalio_write8(CX_ADDR, 0x86u, 0x06u);
        (void)metalio_write8(CX_ADDR, 0x3Au, 0x10u);
        (void)metalio_write8(CX_ADDR, 0x46u, 0x20u);
        charger_unlock_private(false);
        (void)charger_update_bits(CX_REG_CHG_CTRL0, 0x01u, 0, 1u);
        (void)charger_update_bits(CX_REG_CHG_CTRL3, 0x01u, 2, 0u);
        (void)charger_update_bits(0x1Au, 0x01u, 7, 1u);
        (void)charger_update_bits(0x23u, 0x07u, 2, 0x07u);
        (void)charger_update_bits(0x24u, 0x01u, 3, 1u);
        err = charger_update_bits(CX_REG_CHG_CTRL1, 0x01u, 5, 1u);
    }
    s_en_term_state = -1;
    charger_initialized = (err == ESP_OK);
    ESP_LOGI("metalio_power", "CX25601N init=%s part=%02x vreg=%u ichg=%lu",
             esp_err_to_name(err), err == ESP_OK ? part : 0,
             CX_VREG_TARGET_MV, (unsigned long)s_charge_current_ma);
    return err;
}

esp_err_t read_pico_pmu_set_charge_current_ma(uint32_t ma) {
    if (ma < 80u) ma = 80u;
    if (ma > 3040u) ma = 3040u;
    s_charge_current_ma = ma;
    if (!charger_initialized) return ESP_OK;
    return charger_set_ichg_ma(s_charge_current_ma);
}

#define BQ_ADDR             0x55u
#define BQ_DESIGN_CAP_MAH   2000u
#define BQ_FACTORY_CAP_MAH  3000u
#define BQ_CONFIG_VER       1
#define BQ_REG_VOLTAGE      0x08u
#define BQ_REG_BATT_STATUS  0x0Au
#define BQ_REG_CURRENT      0x0Cu
#define BQ_REG_REM_CAP      0x10u
#define BQ_REG_FCC          0x12u
#define BQ_REG_SOC          0x2Cu
#define BQ_REG_OP_STATUS    0x3Au
#define BQ_REG_DESIGN_CAP   0x3Cu
#define BQ_OP_CFGUPDATE     (1u << 10)
#define BQ_OP_SEC_MASK      (3u << 1)
#define BQ_OP_INITCOMP      (1u << 5)
#define BQ_OP_SUSPENDED     (BQ_OP_CFGUPDATE | 1u)
#define BQ_STAT_BATTPRES    (1u << 3)

static bool bq_read_u16(uint8_t reg, uint16_t *out) {
    uint8_t buf[2] = {0};
    if (metalio_read(BQ_ADDR, reg, buf, sizeof(buf)) != ESP_OK) return false;
    *out = (uint16_t)(buf[0] | ((uint16_t)buf[1] << 8));
    return true;
}

static bool bq_write_word(uint8_t reg, uint16_t value) {
    uint8_t data[2] = {(uint8_t)(value & 0xffu), (uint8_t)(value >> 8)};
    if (metalio_write(BQ_ADDR, reg, data, sizeof(data)) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(10));
    return true;
}

static bool bq_wait_op_status(uint16_t mask, uint16_t expected, uint16_t *status) {
    for (int i = 0; i <= 10; ++i) {
        if (i > 0) vTaskDelay(pdMS_TO_TICKS(500));
        if (!bq_read_u16(BQ_REG_OP_STATUS, status)) return false;
        if ((*status & mask) == expected) return true;
    }
    return false;
}

static bool bq_update_data_word(uint16_t address, uint16_t value) {
    if (!bq_write_word(0x3Eu, address)) return false;
    uint8_t block[36];
    if (metalio_read(BQ_ADDR, 0x3Eu, block, sizeof(block)) != ESP_OK ||
        block[0] != (address & 0xffu) || block[1] != (address >> 8) ||
        block[35] < 6u || block[35] > sizeof(block)) {
        return false;
    }
    uint8_t sum = 0;
    for (unsigned i = 0; i < block[35] - 2u; ++i) sum += block[i];
    if ((uint8_t)(sum + block[34]) != 0xffu) return false;
    if (((uint16_t)(block[2] << 8) | block[3]) == value) return true;
    block[2] = (uint8_t)(value >> 8);
    block[3] = (uint8_t)(value & 0xffu);
    if (metalio_write(BQ_ADDR, 0x3Eu, block, 4) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(10));
    uint8_t checksum = (uint8_t)(0xffu - (block[0] + block[1] + block[2] + block[3]));
    if (!bq_write_word(0x60u, (uint16_t)checksum | (6u << 8))) return false;
    vTaskDelay(pdMS_TO_TICKS(100));
    uint8_t verify[4] = {0};
    if (!bq_write_word(0x3Eu, address) || metalio_read(BQ_ADDR, 0x3Eu, verify, sizeof(verify)) != ESP_OK ||
        verify[0] != block[0] || verify[1] != block[1] ||
        (((uint16_t)verify[2] << 8) | verify[3]) != value) {
        return false;
    }
    return true;
}

static bool bq_configure(void) {
    uint16_t mv = 0;
    if (bq_read_u16(BQ_REG_VOLTAGE, &mv) && mv >= 2500u && mv <= 5000u && mv <= CX_UV_SHUTDOWN_MV) {
        atomic_store(&s_bq_deferred_uv, true);
        return false;
    }
    uint16_t status = 0, fcc = 0, design = 0;
    if (!bq_read_u16(BQ_REG_OP_STATUS, &status)) return false;
    if ((status & BQ_OP_CFGUPDATE) &&
        (!bq_write_word(0x00u, 0x0092u) || !bq_wait_op_status(BQ_OP_CFGUPDATE, 0u, &status))) {
        return false;
    }
    if (!(status & BQ_OP_INITCOMP) &&
        !bq_wait_op_status(BQ_OP_INITCOMP, BQ_OP_INITCOMP, &status)) {
        return false;
    }
    if (!bq_read_u16(BQ_REG_FCC, &fcc) || !bq_read_u16(BQ_REG_DESIGN_CAP, &design)) return false;

    uint8_t init_u8 = 0;
    int32_t ver_i32 = 0;
    nvs_handle_t h;
    if (nvs_open("bq27220", NVS_READWRITE, &h) != ESP_OK) return false;
    (void)nvs_get_u8(h, "fcc_init", &init_u8);
    (void)nvs_get_i32(h, "config_ver", &ver_i32);
    const bool initialized = (init_u8 != 0);
    if (ver_i32 == BQ_CONFIG_VER && initialized && design == BQ_DESIGN_CAP_MAH && fcc != 0u &&
        (status & (BQ_OP_SEC_MASK | BQ_OP_SUSPENDED)) == BQ_OP_SEC_MASK) {
        nvs_close(h);
        ESP_LOGI("metalio_power", "BQ27220 config retained design=%u fcc=%u", design, fcc);
        return true;
    }
    if (ver_i32 != 0) {
        (void)nvs_erase_key(h, "config_ver");
        (void)nvs_commit(h);
    }

    const bool seed_fcc = (fcc == BQ_FACTORY_CAP_MAH) &&
        (design == BQ_FACTORY_CAP_MAH || (!initialized && design == BQ_DESIGN_CAP_MAH));
    bool access = true;
    if ((status & BQ_OP_SEC_MASK) == BQ_OP_SEC_MASK) {
        access = false;
        for (int i = 0; i < 17; ++i) {
            if (!bq_write_word(0x00u, 0x0414u) || !bq_write_word(0x00u, 0x3672u)) break;
            vTaskDelay(pdMS_TO_TICKS(500));
            if (!bq_read_u16(BQ_REG_OP_STATUS, &status)) break;
            uint16_t sec = status & BQ_OP_SEC_MASK;
            if (sec == (2u << 1) || sec == (1u << 1)) { access = true; break; }
        }
    }
    if (access && (status & BQ_OP_SEC_MASK) != (1u << 1)) {
        access = bq_write_word(0x00u, 0xffffu) && bq_write_word(0x00u, 0xffffu) &&
                 bq_wait_op_status(BQ_OP_SEC_MASK, 1u << 1, &status);
    }
    const bool entered = access && bq_write_word(0x00u, 0x0090u);
    if (access) vTaskDelay(pdMS_TO_TICKS(2000));
    const bool updated = entered && bq_wait_op_status(BQ_OP_CFGUPDATE, BQ_OP_CFGUPDATE, &status) &&
                         (!seed_fcc || bq_update_data_word(0x929Du, BQ_DESIGN_CAP_MAH)) &&
                         bq_update_data_word(0x929Fu, BQ_DESIGN_CAP_MAH) &&
                         bq_update_data_word(0x91FDu, 4400u) &&
                         bq_update_data_word(0x92A5u, 100u);
    const bool reinit = updated && seed_fcc;
    const bool exited = !access || (bq_write_word(0x00u, reinit ? 0x0091u : 0x0092u) &&
                                    bq_wait_op_status(BQ_OP_CFGUPDATE, 0u, &status) &&
                                    (!reinit || bq_wait_op_status(BQ_OP_INITCOMP, BQ_OP_INITCOMP, &status)));
    const bool sealed = bq_write_word(0x00u, 0x0030u) &&
                        bq_wait_op_status(BQ_OP_SEC_MASK, BQ_OP_SEC_MASK, &status);
    bool ok = updated && exited && sealed &&
              bq_read_u16(BQ_REG_DESIGN_CAP, &design) && design == BQ_DESIGN_CAP_MAH &&
              bq_read_u16(BQ_REG_FCC, &fcc) && fcc != 0u && (!seed_fcc || fcc == BQ_DESIGN_CAP_MAH);
    if (ok) {
        if (!initialized) (void)nvs_set_u8(h, "fcc_init", 1u);
        (void)nvs_set_i32(h, "config_ver", BQ_CONFIG_VER);
        (void)nvs_commit(h);
        ESP_LOGI("metalio_power", "BQ27220 config verified design=%u fcc=%u", design, fcc);
    } else {
        ESP_LOGW("metalio_power", "BQ27220 config failed updated=%d exited=%d sealed=%d design=%u fcc=%u",
                 updated, exited, sealed, design, fcc);
    }
    nvs_close(h);
    return ok;
}

static void bq_cfg_task(void *arg) {
    (void)arg;
    bool ok = bq_configure();
    atomic_store(&s_bq_chip_soc, ok);
    s_bq_retry_at_us = ok ? 0 : (esp_timer_get_time() + INT64_C(30000000));
    atomic_store(&s_bq_configuring, false);
    vTaskDelete(NULL);
}

static void bq_start_config_async(void) {
    portENTER_CRITICAL(&key_lock);
    bool paused = keys_paused;
    portEXIT_CRITICAL(&key_lock);
    if (paused || atomic_load(&s_bq_configuring)) return;
    int64_t now = esp_timer_get_time();
    if (s_bq_retry_at_us && now < s_bq_retry_at_us) return;
    atomic_store(&s_bq_configuring, true);
    if (xTaskCreate(bq_cfg_task, "bq_cfg", 4096, NULL, 2, NULL) != pdPASS) {
        atomic_store(&s_bq_configuring, false);
        s_bq_retry_at_us = now + INT64_C(30000000);
    }
}

#define METALIO_BAT_RINT_MOHM       90
#define METALIO_BAT_FCC_DEFAULT_MAH 1870u
#define METALIO_BAT_FCC_MIN_MAH     1200u
#define METALIO_BAT_FCC_MAX_MAH     2400u
#define METALIO_BAT_FULL_CONFIRM_MV 4300u
#define METALIO_BAT_FULL_TERM_MV    4250u
#define METALIO_BAT_FULL_EXIT_MV    4200u
#define METALIO_BAT_FULL_HOLD_US    INT64_C(30000000)
#define METALIO_BAT_FULL_TERM_US    INT64_C(15000000)
#define METALIO_BAT_STEP_US         INT64_C(15000000)
#define METALIO_BAT_NVS_MAGIC       UINT32_C(0x4D474132)

// Resting OCV curve for 424860-2000 4.4V cell (1870mAh): vendor discharge curve + ~0.2C resting offset
static const uint16_t k_metalio_ocv_mv[11] = {
    3335, 3516, 3600, 3660, 3700, 3740, 3795, 3866, 3957, 4060, 4270
};

typedef struct {
    uint32_t magic;
    uint16_t fcc_mah;
    uint16_t soc_permille;
    int16_t shown_pct;
    uint8_t full_confirmed;
    uint8_t reserved;
    uint32_t saved_unix;
} metalio_gauge_nvs_t;

static struct {
    bool initialized, full_confirmed, nvs_loaded, learn_active;
    uint16_t fcc_mah;
    int64_t rem_mas;
    int64_t learn_discharged_mas;
    int shown_pct, last_saved_pct, charge_dir;
    int64_t last_sample_us, last_step_us, full_above_since_us, last_nvs_save_us;
    metalio_gauge_nvs_t nvs_boot;
} s_gauge = {
    .fcc_mah = METALIO_BAT_FCC_DEFAULT_MAH,
    .shown_pct = -1,
    .last_saved_pct = -1,
};

static uint16_t metalio_ocv_to_permille(int ocv_mv) {
    if (ocv_mv <= (int)k_metalio_ocv_mv[0]) return 0;
    for (unsigned i = 1; i < 11u; ++i) {
        if (ocv_mv <= (int)k_metalio_ocv_mv[i]) {
            int lo = (int)k_metalio_ocv_mv[i - 1];
            int hi = (int)k_metalio_ocv_mv[i];
            return (uint16_t)((i - 1u) * 100u + (unsigned)(((int32_t)(ocv_mv - lo) * 100) / (hi - lo)));
        }
    }
    return 1000;
}

static void metalio_gauge_nvs_load(void) {
    s_gauge.fcc_mah = METALIO_BAT_FCC_DEFAULT_MAH;
    s_gauge.nvs_loaded = false;
    nvs_handle_t h;
    if (nvs_open("mt_gauge", NVS_READONLY, &h) != ESP_OK) return;
    metalio_gauge_nvs_t snap = {0};
    size_t len = sizeof(snap);
    esp_err_t err = nvs_get_blob(h, "state", &snap, &len);
    nvs_close(h);
    if (err != ESP_OK || len != sizeof(snap) || snap.magic != METALIO_BAT_NVS_MAGIC) return;
    if (snap.fcc_mah >= METALIO_BAT_FCC_MIN_MAH && snap.fcc_mah <= METALIO_BAT_FCC_MAX_MAH) {
        s_gauge.fcc_mah = snap.fcc_mah;
    }
    if (snap.soc_permille <= 1000u && snap.shown_pct >= 0 && snap.shown_pct <= 100) {
        s_gauge.nvs_boot = snap;
        s_gauge.nvs_loaded = true;
        s_gauge.last_saved_pct = snap.shown_pct;
    }
}

static void metalio_gauge_nvs_save(bool force, int64_t now) {
    if (!s_gauge.initialized || s_gauge.shown_pct < 0) return;
    int delta = s_gauge.last_saved_pct >= 0 ? (s_gauge.shown_pct - s_gauge.last_saved_pct) : 100;
    if (delta < 0) delta = -delta;
    if (!force && (delta < 2 || (now - s_gauge.last_nvs_save_us < INT64_C(120000000)))) return;

    int64_t fcc_mas = (int64_t)s_gauge.fcc_mah * 3600LL;
    int64_t pm = (s_gauge.rem_mas * 1000LL + fcc_mas / 2LL) / fcc_mas;
    if (pm < 0) pm = 0;
    if (pm > 1000) pm = 1000;
    time_t ux = time(NULL);
    metalio_gauge_nvs_t snap = {
        .magic = METALIO_BAT_NVS_MAGIC,
        .fcc_mah = s_gauge.fcc_mah,
        .soc_permille = (uint16_t)pm,
        .shown_pct = (int16_t)s_gauge.shown_pct,
        .full_confirmed = s_gauge.full_confirmed ? 1u : 0u,
        .reserved = 0u,
        .saved_unix = (ux >= 1700000000) ? (uint32_t)ux : 0u,
    };
    nvs_handle_t h;
    if (nvs_open("mt_gauge", NVS_READWRITE, &h) != ESP_OK) return;
    esp_err_t err = nvs_set_blob(h, "state", &snap, sizeof(snap));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) {
        s_gauge.last_saved_pct = s_gauge.shown_pct;
        s_gauge.last_nvs_save_us = now;
    }
}

#define METALIO_STATS_NVS_MAGIC  UINT32_C(0x4D425331)
#define METALIO_RTC_VALID_MIN    UINT32_C(1700000000)
#define METALIO_RTC_VALID_MAX    UINT32_C(4102444799)
#define METALIO_STATS_SAVE_US    INT64_C(300000000)

typedef struct {
    uint32_t magic;
    uint32_t last_full_utc;
    uint32_t active_sec;
    uint8_t valid;
    uint8_t saw_non_full;
    uint16_t reserved;
} metalio_bat_stats_nvs_t;

static struct {
    bool loaded;
    bool valid;
    bool saw_non_full;
    bool active;
    uint32_t last_full_utc;
    uint32_t active_sec;
    uint32_t last_saved_active_sec;
    uint32_t last_saved_full_utc;
    uint8_t last_saved_valid;
    uint8_t last_saved_saw_non_full;
    int64_t active_since_us;
    int64_t last_save_us;
} s_bstats;

static portMUX_TYPE s_bstats_lock = portMUX_INITIALIZER_UNLOCKED;

static uint32_t metalio_stats_now_utc(void) {
    time_t ux = time(NULL);
    if (ux >= (time_t)METALIO_RTC_VALID_MIN && ux <= (time_t)METALIO_RTC_VALID_MAX) {
        return (uint32_t)ux;
    }
    if (state.time_ok && state.unix_sec >= METALIO_RTC_VALID_MIN && state.unix_sec <= METALIO_RTC_VALID_MAX) {
        return state.unix_sec;
    }
    return 0u;
}

static void metalio_bstats_load(void) {
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_bstats_lock);
    s_bstats.loaded = true;
    s_bstats.active = true;
    s_bstats.active_since_us = now;
    s_bstats.last_save_us = now;
    portEXIT_CRITICAL(&s_bstats_lock);

    nvs_handle_t h;
    if (nvs_open("mt_gauge", NVS_READONLY, &h) != ESP_OK) return;
    metalio_bat_stats_nvs_t snap = {0};
    size_t len = sizeof(snap);
    esp_err_t err = nvs_get_blob(h, "bstats", &snap, &len);
    nvs_close(h);
    if (err != ESP_OK || len != sizeof(snap) || snap.magic != METALIO_STATS_NVS_MAGIC) return;

    portENTER_CRITICAL(&s_bstats_lock);
    s_bstats.valid = (snap.valid != 0u);
    s_bstats.saw_non_full = (snap.saw_non_full != 0u);
    s_bstats.last_full_utc = (snap.last_full_utc >= METALIO_RTC_VALID_MIN &&
                              snap.last_full_utc <= METALIO_RTC_VALID_MAX) ? snap.last_full_utc : 0u;
    s_bstats.active_sec = snap.active_sec;
    s_bstats.last_saved_active_sec = snap.active_sec;
    s_bstats.last_saved_full_utc = s_bstats.last_full_utc;
    s_bstats.last_saved_valid = s_bstats.valid ? 1u : 0u;
    s_bstats.last_saved_saw_non_full = s_bstats.saw_non_full ? 1u : 0u;
    portEXIT_CRITICAL(&s_bstats_lock);
}

static void metalio_bstats_settle_locked(int64_t now) {
    if (!s_bstats.active || s_bstats.active_since_us <= 0 || now <= s_bstats.active_since_us) {
        if (s_bstats.active) s_bstats.active_since_us = now;
        return;
    }
    int64_t elapsed_us = now - s_bstats.active_since_us;
    if (elapsed_us >= INT64_C(1000000)) {
        uint64_t add_sec = (uint64_t)(elapsed_us / INT64_C(1000000));
        if (s_bstats.valid) {
            uint64_t total = (uint64_t)s_bstats.active_sec + add_sec;
            s_bstats.active_sec = (total > UINT32_MAX) ? UINT32_MAX : (uint32_t)total;
        }
        s_bstats.active_since_us += (int64_t)(add_sec * UINT64_C(1000000));
    }
}

static void metalio_bstats_save(bool force, int64_t now) {
    metalio_bat_stats_nvs_t snap = {0};
    bool need_save = false;
    portENTER_CRITICAL(&s_bstats_lock);
    if (!s_bstats.loaded) {
        portEXIT_CRITICAL(&s_bstats_lock);
        return;
    }
    metalio_bstats_settle_locked(now);
    const uint8_t cur_valid = s_bstats.valid ? 1u : 0u;
    const uint8_t cur_non_full = s_bstats.saw_non_full ? 1u : 0u;
    const bool meta_changed = (cur_valid != s_bstats.last_saved_valid) ||
                              (cur_non_full != s_bstats.last_saved_saw_non_full) ||
                              (s_bstats.last_full_utc != s_bstats.last_saved_full_utc);
    const bool sec_changed = (s_bstats.active_sec != s_bstats.last_saved_active_sec);
    if ((force && (meta_changed || sec_changed)) ||
        (meta_changed) ||
        (sec_changed && (now - s_bstats.last_save_us >= METALIO_STATS_SAVE_US))) {
        snap.magic = METALIO_STATS_NVS_MAGIC;
        snap.last_full_utc = s_bstats.last_full_utc;
        snap.active_sec = s_bstats.active_sec;
        snap.valid = cur_valid;
        snap.saw_non_full = cur_non_full;
        need_save = true;
    }
    portEXIT_CRITICAL(&s_bstats_lock);
    if (!need_save) return;

    nvs_handle_t h;
    if (nvs_open("mt_gauge", NVS_READWRITE, &h) != ESP_OK) return;
    esp_err_t err = nvs_set_blob(h, "bstats", &snap, sizeof(snap));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) {
        portENTER_CRITICAL(&s_bstats_lock);
        s_bstats.last_saved_valid = snap.valid;
        s_bstats.last_saved_saw_non_full = snap.saw_non_full;
        s_bstats.last_saved_full_utc = snap.last_full_utc;
        s_bstats.last_saved_active_sec = snap.active_sec;
        s_bstats.last_save_us = now;
        portEXIT_CRITICAL(&s_bstats_lock);
    }
}

static void metalio_bstats_note_battery(int pct, bool full_event, int64_t now) {
    bool should_reset = false;
    bool should_save_non_full = false;
    bool should_periodic_save = false;
    uint32_t reset_utc = 0u;
    uint32_t now_utc = full_event ? metalio_stats_now_utc() : 0u;
    portENTER_CRITICAL(&s_bstats_lock);
    if (s_bstats.loaded) {
        metalio_bstats_settle_locked(now);
        if (pct >= 0 && pct <= 97 && !s_bstats.saw_non_full) {
            s_bstats.saw_non_full = true;
            should_save_non_full = true;
        }
        if (full_event && (!s_bstats.valid || s_bstats.saw_non_full)) {
            s_bstats.valid = true;
            s_bstats.saw_non_full = false;
            s_bstats.last_full_utc = now_utc;
            s_bstats.active_sec = 0u;
            if (s_bstats.active) s_bstats.active_since_us = now;
            reset_utc = now_utc;
            should_reset = true;
        } else if (s_bstats.valid && s_bstats.active &&
                   (now - s_bstats.last_save_us >= METALIO_STATS_SAVE_US)) {
            should_periodic_save = true;
        }
    }
    portEXIT_CRITICAL(&s_bstats_lock);

    if (should_reset) {
        ESP_LOGI("metalio_power", "battery stats reset at full utc=%u", (unsigned)reset_utc);
        metalio_bstats_save(true, now);
    } else if (should_save_non_full) {
        metalio_bstats_save(true, now);
    } else if (should_periodic_save) {
        metalio_bstats_save(false, now);
    }
}

void read_pico_pmu_stats_set_active(bool active) {
    int64_t now = esp_timer_get_time();
    bool was_active = false;
    portENTER_CRITICAL(&s_bstats_lock);
    if (!s_bstats.loaded) {
        portEXIT_CRITICAL(&s_bstats_lock);
        return;
    }
    was_active = s_bstats.active;
    if (active == was_active) {
        portEXIT_CRITICAL(&s_bstats_lock);
        return;
    }
    if (was_active) metalio_bstats_settle_locked(now);
    s_bstats.active = active;
    s_bstats.active_since_us = active ? now : 0;
    portEXIT_CRITICAL(&s_bstats_lock);
    if (was_active && !active) metalio_bstats_save(true, now);
}

void read_pico_pmu_stats_flush(void) {
    metalio_bstats_save(true, esp_timer_get_time());
}

bool read_pico_pmu_get_battery_stats(pmu_battery_stats_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    int64_t now = esp_timer_get_time();
    uint32_t now_utc = metalio_stats_now_utc();
    portENTER_CRITICAL(&s_bstats_lock);
    if (s_bstats.loaded) {
        metalio_bstats_settle_locked(now);
        out->valid = s_bstats.valid;
        out->last_full_utc = s_bstats.last_full_utc;
        out->active_sec = s_bstats.active_sec;
    }
    portEXIT_CRITICAL(&s_bstats_lock);
    if (out->valid && out->last_full_utc >= METALIO_RTC_VALID_MIN &&
        now_utc >= out->last_full_utc && now_utc <= METALIO_RTC_VALID_MAX) {
        out->rtc_valid = true;
        out->total_sec = now_utc - out->last_full_utc;
    }
    out->charging = pmu_battery_charging(&state);
    return out->valid;
}

static int metalio_gauge_update(unsigned mv, bool current_ok, int current_ma,
                                bool raw_charging, bool discharging,
                                bool vbus_present, bool charger_term_full, int64_t now) {
    int ir_mv = current_ok ? ((current_ma * METALIO_BAT_RINT_MOHM) / 1000) : 0;
    int v_ocv = (int)mv - ir_mv;
    if (v_ocv < 2500) v_ocv = 2500;
    if (v_ocv > 5000) v_ocv = 5000;

    uint16_t ocv_pm = metalio_ocv_to_permille(v_ocv);
    int64_t fcc_mas = (int64_t)s_gauge.fcc_mah * 3600LL;
    int64_t ocv_mas = ((int64_t)ocv_pm * fcc_mas) / 1000LL;

    if (!s_gauge.initialized) {
        int ocv_delta = (int)s_gauge.nvs_boot.soc_permille - (int)ocv_pm;
        if (ocv_delta < 0) ocv_delta = -ocv_delta;
        if (s_gauge.nvs_loaded && ocv_delta <= 120) {
            int64_t init_pm = ((int64_t)s_gauge.nvs_boot.soc_permille * 2LL + (int64_t)ocv_pm) / 3LL;
            s_gauge.rem_mas = (init_pm * fcc_mas) / 1000LL;
            s_gauge.shown_pct = s_gauge.nvs_boot.shown_pct;
            if (s_gauge.nvs_boot.full_confirmed && mv >= METALIO_BAT_FULL_EXIT_MV) {
                s_gauge.full_confirmed = true;
            }
        } else {
            s_gauge.rem_mas = ocv_mas;
            s_gauge.shown_pct = (int)((ocv_pm + 5u) / 10u);
            if (s_gauge.shown_pct >= 100) s_gauge.shown_pct = 99;
        }
        s_gauge.initialized = true;
        s_gauge.last_sample_us = now;
        s_gauge.last_step_us = now;
        s_gauge.charge_dir = raw_charging ? 1 : (discharging ? -1 : 0);
        return s_gauge.shown_pct;
    }

    int64_t elapsed = now - s_gauge.last_sample_us;
    s_gauge.last_sample_us = now;

    if (elapsed > 0 && elapsed <= INT64_C(35000000) && current_ok) {
        int eff_ma = (current_ma > 3 || current_ma < -3) ? current_ma : 0;
        int64_t delta_mas = ((int64_t)eff_ma * elapsed) / INT64_C(1000000);
        s_gauge.rem_mas += delta_mas;
        if (s_gauge.rem_mas < 0) s_gauge.rem_mas = 0;
        if (s_gauge.rem_mas > fcc_mas) s_gauge.rem_mas = fcc_mas;
        if (s_gauge.learn_active) {
            if (raw_charging) s_gauge.learn_active = false;
            else if (eff_ma < -5) s_gauge.learn_discharged_mas += ((int64_t)(-eff_ma) * elapsed) / INT64_C(1000000);
        }
    }

    int abs_ma = current_ok ? (current_ma < 0 ? -current_ma : current_ma) : 100;
    int gain_pm;
    if (elapsed >= INT64_C(300000000)) {
        gain_pm = (abs_ma <= 120) ? 650 : 350;
        int64_t diff = ocv_mas - s_gauge.rem_mas;
        if (diff < 0) diff = -diff;
        if (diff > (fcc_mas * 15LL) / 100LL) {
            s_gauge.rem_mas = ocv_mas;
            s_gauge.shown_pct = -1;
            gain_pm = 0;
        }
    } else if (elapsed >= INT64_C(30000000)) {
        gain_pm = (abs_ma <= 120) ? 250 : 120;
    } else {
        gain_pm = (abs_ma > 300) ? 5 : (abs_ma > 60) ? 10 : 25;
    }
    if (v_ocv <= 3335 && gain_pm > 0 && gain_pm < 120) gain_pm = 120;
    if (gain_pm > 0) {
        s_gauge.rem_mas += ((ocv_mas - s_gauge.rem_mas) * (int64_t)gain_pm) / 1000LL;
        if (s_gauge.rem_mas < 0) s_gauge.rem_mas = 0;
        if (s_gauge.rem_mas > fcc_mas) s_gauge.rem_mas = fcc_mas;
    }

    if (elapsed > INT64_C(70000000)) s_gauge.full_above_since_us = 0;
    const bool high_v_full = (mv >= METALIO_BAT_FULL_CONFIRM_MV);
    const bool term_v_full = charger_term_full && (mv >= METALIO_BAT_FULL_TERM_MV);
    if (high_v_full || term_v_full) {
        if (s_gauge.full_above_since_us == 0) s_gauge.full_above_since_us = now;
        const int64_t hold_us = term_v_full ? METALIO_BAT_FULL_TERM_US : METALIO_BAT_FULL_HOLD_US;
        if (now - s_gauge.full_above_since_us >= hold_us) {
            bool newly_full = !s_gauge.full_confirmed;
            s_gauge.full_confirmed = true;
            s_gauge.rem_mas = fcc_mas;
            if (newly_full) {
                s_gauge.learn_active = true;
                s_gauge.learn_discharged_mas = 0;
                metalio_gauge_nvs_save(true, now);
            }
        }
    } else {
        s_gauge.full_above_since_us = 0;
    }
    if (!high_v_full && !term_v_full && (discharging || !vbus_present) &&
        (s_gauge.rem_mas <= (fcc_mas * 990LL) / 1000LL ||
         (mv < METALIO_BAT_FULL_EXIT_MV && v_ocv < 4190))) {
        s_gauge.full_confirmed = false;
    }

    if (s_gauge.learn_active && !raw_charging && v_ocv <= 3516) {
        int64_t est_mah = (s_gauge.learn_discharged_mas * 1000LL) / (900LL * 3600LL);
        if (est_mah >= (int64_t)METALIO_BAT_FCC_MIN_MAH && est_mah <= (int64_t)METALIO_BAT_FCC_MAX_MAH) {
            s_gauge.fcc_mah = (uint16_t)(((int64_t)s_gauge.fcc_mah * 3LL + est_mah + 2LL) / 4LL);
            fcc_mas = (int64_t)s_gauge.fcc_mah * 3600LL;
            s_gauge.rem_mas = ((int64_t)ocv_pm * fcc_mas) / 1000LL;
            metalio_gauge_nvs_save(true, now);
        }
        s_gauge.learn_active = false;
    }

    int target = (int)((s_gauge.rem_mas * 100LL + fcc_mas / 2LL) / fcc_mas);
    if (target < 0) target = 0;
    if (target > 100) target = 100;
    if (target >= 100 && !s_gauge.full_confirmed) target = 99;
    if (s_gauge.full_confirmed) target = 100;

    int dir = raw_charging ? 1 : (discharging ? -1 : 0);
    if (s_gauge.shown_pct >= 0 && dir != s_gauge.charge_dir) {
        s_gauge.last_step_us = now;
        s_gauge.charge_dir = dir;
    } else if (s_gauge.shown_pct < 0) {
        s_gauge.charge_dir = dir;
    }

    if (s_gauge.shown_pct < 0) {
        s_gauge.shown_pct = target;
        s_gauge.last_step_us = now;
    } else if (now - s_gauge.last_step_us >= METALIO_BAT_STEP_US) {
        int max_step = (elapsed >= INT64_C(30000000)) ? (int)(elapsed / INT64_C(30000000)) : 1;
        if (max_step < 1) max_step = 1;
        if (max_step > 5) max_step = 5;
        if (raw_charging || s_gauge.full_confirmed) {
            if (target > s_gauge.shown_pct) {
                int d = target - s_gauge.shown_pct;
                s_gauge.shown_pct += (d < max_step) ? d : max_step;
                s_gauge.last_step_us = now;
            }
        } else {
            if (target < s_gauge.shown_pct) {
                int d = s_gauge.shown_pct - target;
                s_gauge.shown_pct -= (d < max_step) ? d : max_step;
                s_gauge.last_step_us = now;
            }
        }
    }
    const bool reached_100 = (s_gauge.shown_pct == 100 && s_gauge.last_saved_pct < 100);
    metalio_gauge_nvs_save(reached_100, now);
    return s_gauge.shown_pct;
}

static void battery(void) {
    int64_t now=esp_timer_get_time(); if (battery_at && now-battery_at<2000000) return;
    battery_at=now;
    if (!charger_initialized && now>=charger_retry_at) {
        (void)charger_init(); charger_retry_at=now+30000000;
    }
    if (s_kick_pending && now - s_kick_off_us >= 200000) {
        (void)charger_update_bits(CX_REG_CHG_CTRL1, 0x01u, 4, 0u);
        (void)charger_update_bits(CX_REG_CHG_CTRL1, 0x01u, 5, 1u);
        s_kick_pending = false;
    }

    const bool was_charging=(state.flags&PMU_STATUS_CHARGING_ACTIVE)!=0;
    const bool had_valid=(state.flags&PMU_STATUS_BATTERY_VALID)!=0;
    const uint16_t prev_mv=state.battery_mv;
    const uint16_t prev_soc_pm=state.soc_permille;
    static int64_t s_bat_valid_at;
    unsigned mv = 0;
    bool mv_ok = false;
    bool current_ok = false;
    int current_ma = 0;
    bool used_chip_soc = false;
    int chip_pct = -1;
    int raw_bq_soc = -1;
    uint16_t raw_bq_fcc = 0;

    if (atomic_load(&s_bq_configuring)) {
        if (had_valid) {
            mv = state.battery_mv;
            mv_ok = (mv >= 2500u && mv <= 5000u);
            chip_pct = (int)(state.soc_permille / 10u);
            used_chip_soc = atomic_load(&s_bq_chip_soc);
        }
    } else if (atomic_load(&s_bq_chip_soc)) {
        uint8_t data[BQ_REG_DESIGN_CAP - BQ_REG_VOLTAGE + 2];
        if (metalio_read(BQ_ADDR, BQ_REG_VOLTAGE, data, sizeof(data)) == ESP_OK) {
            uint16_t raw_mv = (uint16_t)(data[0] | ((uint16_t)data[1] << 8));
            uint16_t batt_stat = (uint16_t)(data[BQ_REG_BATT_STATUS - BQ_REG_VOLTAGE] |
                                            ((uint16_t)data[BQ_REG_BATT_STATUS - BQ_REG_VOLTAGE + 1] << 8));
            current_ma = (int16_t)(data[BQ_REG_CURRENT - BQ_REG_VOLTAGE] |
                                   ((uint16_t)data[BQ_REG_CURRENT - BQ_REG_VOLTAGE + 1] << 8));
            current_ok = true;
            uint16_t fcc = (uint16_t)(data[BQ_REG_FCC - BQ_REG_VOLTAGE] |
                                      ((uint16_t)data[BQ_REG_FCC - BQ_REG_VOLTAGE + 1] << 8));
            uint16_t soc = (uint16_t)(data[BQ_REG_SOC - BQ_REG_VOLTAGE] |
                                      ((uint16_t)data[BQ_REG_SOC - BQ_REG_VOLTAGE + 1] << 8));
            uint16_t op_stat = (uint16_t)(data[BQ_REG_OP_STATUS - BQ_REG_VOLTAGE] |
                                          ((uint16_t)data[BQ_REG_OP_STATUS - BQ_REG_VOLTAGE + 1] << 8));
            uint16_t design = (uint16_t)(data[BQ_REG_DESIGN_CAP - BQ_REG_VOLTAGE] |
                                         ((uint16_t)data[BQ_REG_DESIGN_CAP - BQ_REG_VOLTAGE + 1] << 8));
            if (raw_mv >= 2500u && raw_mv <= 5000u) { mv = raw_mv; mv_ok = true; }
            raw_bq_soc = (int)soc;
            raw_bq_fcc = fcc;
            const bool gauging = (batt_stat & BQ_STAT_BATTPRES) &&
                                 (op_stat & BQ_OP_INITCOMP) && !(op_stat & BQ_OP_SUSPENDED);
            if (gauging && design != BQ_DESIGN_CAP_MAH) {
                ESP_LOGW("metalio_power", "BQ27220 design mismatch (%u), reconfiguring", design);
                atomic_store(&s_bq_chip_soc, false);
                s_bq_retry_at_us = 0;
                bq_start_config_async();
            } else if (mv_ok && gauging && soc <= 100u && fcc != 0u) {
                int64_t step_elapsed = s_chip_step_us ? (now - s_chip_step_us) : 0;
                if (s_chip_shown_pct < 0 || (int)soc > s_chip_shown_pct ||
                    step_elapsed >= INT64_C(300000000)) {
                    s_chip_shown_pct = (int)soc;
                    s_chip_step_us = now;
                } else if ((int)soc < s_chip_shown_pct && step_elapsed >= INT64_C(30000000)) {
                    int max_step = (int)(step_elapsed / INT64_C(30000000));
                    int diff = s_chip_shown_pct - (int)soc;
                    s_chip_shown_pct -= (diff < max_step) ? diff : max_step;
                    s_chip_step_us = now;
                }
                chip_pct = s_chip_shown_pct;
                used_chip_soc = true;
                int64_t fcc_mas = (int64_t)s_gauge.fcc_mah * 3600LL;
                s_gauge.initialized = true;
                s_gauge.rem_mas = ((int64_t)chip_pct * fcc_mas) / 100LL;
                s_gauge.shown_pct = chip_pct;
                s_gauge.last_sample_us = now;
                s_gauge.last_step_us = now;
            }
        }
    } else {
        uint8_t r[2];
        if (metalio_read(BQ_ADDR, BQ_REG_VOLTAGE, r, 2) == ESP_OK) {
            mv = (unsigned)r[0] | ((unsigned)r[1] << 8);
            if (mv >= 2500u && mv <= 5000u) mv_ok = true;
        }
        // 官方BQ27220说明：0x0C为有符号mA，±5mA死区；VBUS_STAT因关闭DPDM不能判断插电。
        // Vendor BQ27220 guidance:0x0C is signed mA with a±5mA deadband; disabled DPDM makes VBUS_STAT unsuitable for detecting input.
        current_ok = metalio_read(BQ_ADDR, BQ_REG_CURRENT, r, 2) == ESP_OK;
        current_ma = current_ok ? (int16_t)((unsigned)r[0] | ((unsigned)r[1] << 8)) : 0;
        if (atomic_load(&s_bq_deferred_uv) && mv_ok && mv > 3300u) {
            atomic_store(&s_bq_deferred_uv, false);
            s_bq_retry_at_us = 0;
            bq_start_config_async();
        } else if (!atomic_load(&s_bq_deferred_uv) && s_bq_retry_at_us && now >= s_bq_retry_at_us) {
            bq_start_config_async();
        }
    }

    state.flags &= ~(PMU_STATUS_BATTERY_VALID|PMU_STATUS_CHARGING_ACTIVE); state.quick_ok=false;
    uint8_t charger=0,control=0,otg=0;
    const bool status_ok=metalio_read(CX_ADDR,CX_REG_STATUS1,&charger,1)==ESP_OK;
    const bool control_ok=metalio_read(CX_ADDR,CX_REG_CHG_CTRL1,&control,1)==ESP_OK;
    const bool otg_ok=metalio_read(CX_ADDR,CX_REG_CHG_CTRL3,&otg,1)==ESP_OK;
    const bool charger_ok=status_ok&&control_ok&&otg_ok;
    const bool disabled=(control_ok&&!(control&0x20u))||(otg_ok&&(otg&0x40u));
    const unsigned vbus_src = charger_ok ? (unsigned)(charger & 7u) : 0u;
    const unsigned chg_stat = charger_ok ? (unsigned)((charger >> 3) & 3u) : 0u;
    const bool vbus_present = charger_ok && !disabled && vbus_src != 0u && vbus_src != 7u;

    bool known=true,charging=false;
    if (s_kick_pending) charging = was_charging;
    else if (disabled) charging=false;
    else if (current_ok && current_ma > 5) charging=true;
    else if (charger_ok && chg_stat != 0u) charging=true;
    else if (current_ok && current_ma < -5) charging=false;
    else if (charger_ok) charging=false;
    else if (!current_ok) known=false;
    if (known) charge_valid_at=now;
    else charging=was_charging&&charge_valid_at&&now-charge_valid_at<6000000;
    if (charging) s_last_chg_us = now;

    // 对齐官方 charger_vreg_task：动态管理 EN_TERM，未到 4.4V 提前停充时非阻塞再充 kick。
    if (charger_initialized && charger_ok && !disabled && mv_ok && !s_kick_pending) {
        const bool want_en_term = (mv >= CX_VREG_TARGET_MV);
        if (s_en_term_state != (int)want_en_term && charger_set_en_term(want_en_term) == ESP_OK) {
            s_en_term_state = want_en_term ? 1 : 0;
        }
        const bool recent_chg = vbus_present || was_charging ||
            (s_last_chg_us && now - s_last_chg_us < INT64_C(120000000));
        if (chg_stat == 0u && mv < CX_VREG_TARGET_MV && current_ok &&
            current_ma >= -5 && current_ma < 5 && recent_chg &&
            (!s_last_kick_us || now - s_last_kick_us >= INT64_C(30000000))) {
            ESP_LOGI("metalio_power", "CX25601N kick recharge mv=%u < %u", mv, CX_VREG_TARGET_MV);
            (void)charger_set_vreg_mv(CX_VREG_TARGET_MV);
            if (charger_set_en_term(false) == ESP_OK) s_en_term_state = 0;
            (void)charger_update_bits(CX_REG_CHG_CTRL1, 0x01u, 5, 0u);
            (void)charger_update_bits(CX_REG_CHG_CTRL1, 0x01u, 4, 0u);
            s_kick_pending = true;
            s_kick_off_us = now;
            s_last_kick_us = now;
            charging = true;
        }
    }

    const bool zero_current_done = chg_stat == 0u && current_ok &&
        current_ma >= -5 && current_ma <= 5 &&
        (s_gauge.charge_dir > 0 || s_gauge.shown_pct >= 93);
    const bool charger_term_full = vbus_present && zero_current_done;

    int pct = -1;
    if (mv_ok) {
        if (used_chip_soc) {
            pct = chip_pct;
            metalio_gauge_nvs_save(false, now);
        } else {
            const bool raw_charging = current_ok ? (current_ma > 5) : charging;
            const bool discharging = current_ok ? (current_ma < -5) : !charging;
            pct = metalio_gauge_update(mv, current_ok, current_ma, raw_charging, discharging,
                                       vbus_present, charger_term_full, now);
        }
        state.battery_mv = (uint16_t)mv;
        state.soc_permille = (uint16_t)(pct * 10);
        state.flags |= PMU_STATUS_BATTERY_VALID;
        s_bat_valid_at = now;
    } else {
        s_gauge.full_above_since_us = 0;
        if (had_valid && s_bat_valid_at && now - s_bat_valid_at < INT64_C(30000000)) {
            state.battery_mv = prev_mv;
            state.soc_permille = prev_soc_pm;
            state.flags |= PMU_STATUS_BATTERY_VALID;
            pct = (int)(prev_soc_pm / 10u);
        }
    }
    const bool ui_charging = (current_ok ? (current_ma > 5 || (charger_ok && chg_stat != 0u)) : charging) &&
                             (pct < 100);
    if (mv_ok && pct >= 0) {
        const bool full_event = (pct == 100) &&
            (vbus_present || charging || (!used_chip_soc && s_gauge.full_confirmed));
        metalio_bstats_note_battery(pct, full_event, now);
    }
    state.charge_state=known?(charging?PMU_CHARGE_CHARGING:PMU_CHARGE_NOT_CHARGING):PMU_CHARGE_UNKNOWN;
    if(ui_charging)state.flags|=PMU_STATUS_CHARGING_ACTIVE;
    state.status_ok=(state.flags&PMU_STATUS_BATTERY_VALID)!=0 || charger_ok || current_ok || (!known&&ui_charging);

    static unsigned s_uv_hits = 0;
    if (mv_ok && !vbus_present && !charging && (!current_ok || current_ma <= 5) &&
        (mv <= CX_UV_SHUTDOWN_MV || (used_chip_soc && pct == 0))) {
        if (++s_uv_hits >= 3) {
            ESP_LOGW("metalio_power", "UV protect shutdown mv=%u pct=%d", mv, pct);
            if (s_gauge.initialized) metalio_gauge_nvs_save(true, now);
            metalio_frontlight(0, 50);
            metalio_tps_off();
            if (charger_enter_batfet_shutdown() != ESP_OK) metalio_poweroff();
        }
    } else {
        s_uv_hits = 0;
    }

    // 单次I2C失败仅短暂保留已确认图标；明确拔电/停止/OTG立即清除，六秒内无有效依据则过期。
    // Briefly retain a confirmed icon through an I2C fault; explicit discharge/disable/OTG clears it immediately, and evidence expires within six seconds.
    static uint32_t previous=UINT32_MAX;
    static int prev_logged_pct = -2;
    const uint32_t status=(charger_ok?(uint32_t)charger|((uint32_t)control<<8)|((uint32_t)otg<<16):0x00ffffffu)|
        (ui_charging?0x01000000u:0)|(current_ok?0x02000000u:0)|(used_chip_soc?0x04000000u:0);
    int pct_diff = (prev_logged_pct >= 0 && pct >= 0) ? (pct - prev_logged_pct) : 0;
    if (pct_diff < 0) pct_diff = -pct_diff;
    if(status!=previous || (mv_ok && pct_diff >= 5)){
        previous=status;
        prev_logged_pct=pct;
        ESP_LOGI("metalio_power","battery valid=%u mode=%s mv=%u soc=%u raw_soc=%d fcc=%u current=%s/%d mA charging=%u charger=%s status=%02x control=%02x otg=%02x",
            (unsigned)((state.flags&PMU_STATUS_BATTERY_VALID)!=0),used_chip_soc?"chip":"sw",
            state.battery_mv,state.soc_permille,raw_bq_soc,(unsigned)raw_bq_fcc,
            current_ok?"valid":"unavailable",current_ma,(unsigned)ui_charging,
            charger_ok?"online":"unavailable",charger,control,otg);
    }
}
esp_err_t read_pico_pmu_init(i2c_master_bus_handle_t bus,const read_pico_pmu_config_t *cfg) {
    (void)bus;(void)cfg; ready=metalio_ioe()!=NULL; state.present=ready;
    if (ready) {
        held=candidate=metalio_key_down();
        down_since=candidate_since=esp_timer_get_time()/1000;
        metalio_gauge_nvs_load();
        metalio_bstats_load();
        (void)rtc_read();
        battery();
        bq_start_config_async();
    }
    if (ready && !key_task && xTaskCreate(key_feed,"metalio_keys",2048,NULL,5,&key_task)!=pdPASS) ready=false;
    return ready?ESP_OK:ESP_ERR_INVALID_STATE;
}
esp_err_t read_pico_pmu_deinit(void) { if(key_task) {vTaskDelete(key_task);key_task=NULL;} ready=false; return ESP_OK; }
bool read_pico_pmu_ready(void) { return ready; }
const pmu_snapshot_t *read_pico_pmu_get(void) { return &state; }
esp_err_t read_pico_pmu_poll(void) { if (!ready) return ESP_ERR_INVALID_STATE; battery(); return ESP_OK; }
esp_err_t read_pico_pmu_refresh(void) { esp_err_t e=read_pico_pmu_poll(); (void)rtc_read(); return e; }
esp_err_t read_pico_pmu_cmd(uint16_t code,const uint8_t *p,uint8_t n) {
    if (code==PMU_CMD_TIME_GET) return rtc_read();
    if (code==PMU_CMD_TIME_SYNC && p && n==4) return rtc_write((uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24);
    if (code==PMU_CMD_HOST_READY) return ESP_OK;
    return ESP_ERR_NOT_SUPPORTED;
}
esp_err_t read_pico_pmu_vcom_get(int *mv) { if (!mv) return ESP_ERR_INVALID_ARG; *mv=1200; return ESP_OK; }
esp_err_t read_pico_pmu_vcom_set(int mv) { (void)mv; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t read_pico_pmu_uid_get(uint8_t out[PMU_CHIP_UID_LEN]) {
    uint8_t uid[PMU_CHIP_UID_LEN]={'M','E','T','A','L','I'};
    esp_err_t err=esp_efuse_mac_get_default(uid+PMU_CHIP_UID_LEN-6);
    if (err==ESP_OK) { memcpy(state.uid,uid,sizeof(uid)); state.uid_ok=true; if(out)memcpy(out,uid,sizeof(uid)); }
    return err;
}
esp_err_t read_pico_pmu_event_ack(uint16_t id) { (void)id; return ESP_OK; }
esp_err_t read_pico_pmu_action(uint8_t a,uint16_t delay,uint16_t reason) { (void)a;(void)delay;(void)reason; return ESP_ERR_NOT_SUPPORTED; }
void read_pico_pmu_drain_events(void) { metalio_volume_clear();
    metalio_ai_clear(); portENTER_CRITICAL(&key_lock); action=READ_PICO_PMU_KEY_NONE; s_wake_click=(power_double_click_t){0}; portEXIT_CRITICAL(&key_lock); }
read_pico_pmu_key_action_t read_pico_pmu_take_key_action(void) {
    portENTER_CRITICAL(&key_lock);
    read_pico_pmu_key_action_t a=action; action=READ_PICO_PMU_KEY_NONE;s_wake_click=(power_double_click_t){0};
    portEXIT_CRITICAL(&key_lock); return a;
}
bool read_pico_pmu_take_key_short(void) { return read_pico_pmu_take_key_action()==READ_PICO_PMU_KEY_SHORT; }
bool read_pico_pmu_take_key_wakeup(void) {
    portENTER_CRITICAL(&key_lock);
    // S31后台已记录去抖短按/长按；持有电平不是新动作，否则锁屏长按会再次唤醒。
    // The S31 sampler queues debounced clicks/holds; a held level is not a new wake action.
    bool wake=power_double_click_take(&s_wake_click); action=READ_PICO_PMU_KEY_NONE;
    portEXIT_CRITICAL(&key_lock); return wake;
}
// 单击模式仍只消费已去抖的新动作；绝不使用当前 held 电平。
// Single-press mode consumes debounced actions, never the current held level.
bool read_pico_pmu_take_key_wakeup_single(void) {
    portENTER_CRITICAL(&key_lock);
    bool wake=action==READ_PICO_PMU_KEY_SHORT || action==READ_PICO_PMU_KEY_LONG;
    action=READ_PICO_PMU_KEY_NONE; s_wake_click=(power_double_click_t){0};
    portEXIT_CRITICAL(&key_lock);
    return wake;
}
esp_err_t read_pico_pmu_report_sleep(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t read_pico_pmu_report_ready(void) { return ready?ESP_OK:ESP_ERR_INVALID_STATE; }
esp_err_t read_pico_pmu_power_off(void) {
    if (s_gauge.initialized) metalio_gauge_nvs_save(true, esp_timer_get_time());
    read_pico_pmu_stats_flush();
    metalio_poweroff();
    return ESP_OK;
}
const char *pmu_power_name(uint8_t v) { (void)v; return "Metalio"; }
const char *pmu_charge_name(uint8_t v) { return v==PMU_CHARGE_CHARGING?"charging":v==PMU_CHARGE_NOT_CHARGING?"idle":"unknown"; }
const char *pmu_event_name(uint8_t v) { (void)v; return "Metalio"; }
const char *pmu_status_name(uint16_t v) { (void)v; return "Metalio"; }
const char *pmu_led_name(uint8_t v) { (void)v; return "unsupported"; }
const char *pmu_action_name(uint8_t v) { (void)v; return "unsupported"; }
uint16_t pmu_crc16_ccitt_false(const uint8_t *data,uint16_t length) {
    uint16_t crc=0xffff;
    for (unsigned i=0;i<length;i++) { crc^=(uint16_t)data[i]<<8; for (unsigned b=0;b<8;b++) crc=(crc&0x8000)?(crc<<1)^0x1021:crc<<1; }
    return crc;
}
