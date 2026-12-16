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
esp_err_t read_pico_pmu_keys_pause(void) {
    portENTER_CRITICAL(&key_lock);
    bool can_pause=ready && !held && !candidate && action==READ_PICO_PMU_KEY_NONE;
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
    down_since=candidate_since=now; long_sent=false;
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
static esp_err_t charger_update(uint8_t reg,uint8_t mask,uint8_t value) {
    uint8_t previous;
    esp_err_t err=metalio_read(0x6b,reg,&previous,1);
    if (err!=ESP_OK) return err;
    const uint8_t next=(previous&~mask)|(value&mask);
    if (next!=previous) err=metalio_write8(0x6b,reg,next);
    uint8_t verified;
    if (err==ESP_OK) err=metalio_read(0x6b,reg,&verified,1);
    if (err==ESP_OK && (verified&mask)!=(next&mask)) err=ESP_ERR_INVALID_RESPONSE;
    return err;
}
static esp_err_t charger_init(void) {
    uint8_t part;
    esp_err_t err=metalio_read(0x6b,0x38,&part,1);
    // 原厂cx25601n hw_init_defaults/enable_charge/enable_otg的公开控制位。
    // Public control bits from reference cx25601n hw_init_defaults/enable_charge/enable_otg.
    // 保留既有电压、电流、终止阈值与私有寄存器，只解除OTG/HIZ并开启无看门狗充电。
    // Preserve voltage/current/termination/private registers; exit OTG/HIZ and enable charging without its watchdog.
    if (err==ESP_OK) err=charger_update(0x18,0x40,0);
    if (err==ESP_OK) err=charger_update(0x16,0x33,0x20);
    charger_initialized=err==ESP_OK;
    ESP_LOGI("metalio_power","CX25601N init=%s part=%02x",esp_err_to_name(err),err==ESP_OK?part:0);
    return err;
}
#define BQ27220_ADDR                 0x55u
#define BQ27220_REG_CTRL             0x00u
#define BQ27220_REG_VOLT             0x08u
#define BQ27220_REG_CURR             0x0Cu
#define BQ27220_REG_FCC              0x12u
#define BQ27220_REG_SOC              0x2Cu
#define BQ27220_REG_OP_STATUS        0x3Au
#define BQ27220_REG_DESIGN_CAP       0x3Cu
#define BQ27220_REG_MAC              0x3Eu
#define BQ27220_REG_MAC_DATA         0x40u
#define BQ27220_REG_MAC_SUM          0x60u

#define BQ27220_SUBCMD_SEALED        0x0030u
#define BQ27220_SUBCMD_ENTER_CFG     0x0090u
#define BQ27220_SUBCMD_EXIT_REINIT   0x0091u
#define BQ27220_SUBCMD_EXIT_CFG      0x0092u
#define BQ27220_UNSEAL_KEY1          0x0414u
#define BQ27220_UNSEAL_KEY2          0x3672u
#define BQ27220_FULL_ACCESS_KEY      0xFFFFu

// OperationStatus (0x3A, 16-bit LE): SEC=bits[2:1] (1=FullAccess,2=Unsealed,3=Sealed),
// INITCOMP=bit5 (0x0020), CFGUPDATE=bit10 (0x0400).
#define BQ27220_OP_SEC(op)           (((op) >> 1) & 0x03u)
#define BQ27220_OP_INITCOMP          0x0020u
#define BQ27220_OP_CFGUPDATE         0x0400u

// Data Memory addresses (TI SLUUBD4; 2-byte values stored Big-Endian):
#define BQ27220_DM_CHARGING_VOLT     0x91FDu // 4400 mV
#define BQ27220_DM_FCC               0x929Du // 2000 mAh
#define BQ27220_DM_DESIGN_CAP        0x929Fu // 2000 mAh
#define BQ27220_DM_DESIGN_VOLT       0x92A3u // 3850 mV
#define BQ27220_DM_CHARGE_TERM_VOLT  0x92A5u // 100 mV taper window -> 4300 mV threshold
#define BQ27220_DM_FIXED_EDV0        0x92B4u // 3350 mV (0%)
#define BQ27220_DM_FIXED_EDV1        0x92B7u // 3460 mV (3%)
#define BQ27220_DM_FIXED_EDV2        0x92BAu // 3540 mV (7%)

#define METALIO_BQ_DESIGN_CAP_MAH    2000u
#define METALIO_BQ_FCC_MIN_MAH       1200u
#define METALIO_BQ_FCC_MAX_MAH       2400u
#define METALIO_BQ_CFG_VER           1u

static esp_err_t bq27220_read_u16(uint8_t reg, uint16_t *out) {
    uint8_t r[2] = {0};
    esp_err_t err = metalio_read(BQ27220_ADDR, reg, r, 2);
    if (err == ESP_OK && out) *out = (uint16_t)r[0] | ((uint16_t)r[1] << 8);
    return err;
}

static esp_err_t bq27220_ctrl_write(uint16_t subcmd) {
    const uint8_t b[2] = {(uint8_t)(subcmd & 0xFFu), (uint8_t)(subcmd >> 8)};
    return metalio_write(BQ27220_ADDR, BQ27220_REG_CTRL, b, 2);
}

static esp_err_t bq27220_dm_write_u16(uint16_t addr, uint16_t val) {
    const uint8_t buf[4] = {
        (uint8_t)(addr & 0xFFu),
        (uint8_t)(addr >> 8),
        (uint8_t)(val >> 8),
        (uint8_t)(val & 0xFFu),
    };
    esp_err_t err = metalio_write(BQ27220_ADDR, BQ27220_REG_MAC, buf, 4);
    if (err != ESP_OK) return err;
    const uint8_t sum = (uint8_t)(buf[0] + buf[1] + buf[2] + buf[3]);
    const uint8_t tail[2] = {(uint8_t)(0xFFu - sum), 6u};
    err = metalio_write(BQ27220_ADDR, BQ27220_REG_MAC_SUM, tail, 2);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(20));

    err = metalio_write(BQ27220_ADDR, BQ27220_REG_MAC, buf, 2);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(5));
    uint8_t rb[2] = {0};
    err = metalio_read(BQ27220_ADDR, BQ27220_REG_MAC_DATA, rb, 2);
    if (err != ESP_OK) return err;
    const uint16_t got = ((uint16_t)rb[0] << 8) | rb[1];
    if (got != val) {
        ESP_LOGW("metalio_power", "BQ27220 DM verify failed addr=0x%04x want=%u got=%u",
                 addr, val, got);
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

static uint8_t bq27220_nvs_cfg_ver_get(void) {
    nvs_handle_t h;
    if (nvs_open("mt_gauge", NVS_READONLY, &h) != ESP_OK) return 0;
    uint8_t ver = 0;
    if (nvs_get_u8(h, "bq_cfg_v", &ver) != ESP_OK) ver = 0;
    nvs_close(h);
    return ver;
}

static void bq27220_nvs_cfg_ver_set(uint8_t ver) {
    nvs_handle_t h;
    if (nvs_open("mt_gauge", NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_u8(h, "bq_cfg_v", ver) == ESP_OK) (void)nvs_commit(h);
    nvs_close(h);
}

static esp_err_t bq27220_configure(void) {
    uint16_t op = 0;
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < 10; ++i) {
        err = bq27220_read_u16(BQ27220_REG_OP_STATUS, &op);
        if (err == ESP_OK && (op & BQ27220_OP_INITCOMP) != 0) break;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (err != ESP_OK) {
        ESP_LOGW("metalio_power", "BQ27220 op_status read failed err=%s", esp_err_to_name(err));
        return err;
    }

    uint16_t design_cap = 0, fcc = 0;
    if (!(op & BQ27220_OP_CFGUPDATE) &&
        bq27220_read_u16(BQ27220_REG_DESIGN_CAP, &design_cap) == ESP_OK &&
        bq27220_read_u16(BQ27220_REG_FCC, &fcc) == ESP_OK &&
        design_cap == METALIO_BQ_DESIGN_CAP_MAH &&
        fcc >= METALIO_BQ_FCC_MIN_MAH && fcc <= METALIO_BQ_FCC_MAX_MAH &&
        bq27220_nvs_cfg_ver_get() == METALIO_BQ_CFG_VER) {
        ESP_LOGI("metalio_power", "BQ27220 ready design=%u fcc=%u", design_cap, fcc);
        return ESP_OK;
    }

    bool touched_security = false;
    bool in_cfg = (op & BQ27220_OP_CFGUPDATE) != 0;

    if (BQ27220_OP_SEC(op) == 3u) {
        err = bq27220_ctrl_write(BQ27220_UNSEAL_KEY1);
        if (err == ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(5));
            err = bq27220_ctrl_write(BQ27220_UNSEAL_KEY2);
        }
        if (err != ESP_OK) goto cleanup;
        touched_security = true;
        vTaskDelay(pdMS_TO_TICKS(10));
        err = bq27220_read_u16(BQ27220_REG_OP_STATUS, &op);
        if (err != ESP_OK || BQ27220_OP_SEC(op) == 3u) {
            ESP_LOGW("metalio_power", "BQ27220 unseal failed op=0x%04x", op);
            if (err == ESP_OK) err = ESP_ERR_INVALID_STATE;
            goto cleanup;
        }
    }

    if (BQ27220_OP_SEC(op) == 2u) {
        err = bq27220_ctrl_write(BQ27220_FULL_ACCESS_KEY);
        if (err == ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(5));
            err = bq27220_ctrl_write(BQ27220_FULL_ACCESS_KEY);
        }
        if (err != ESP_OK) goto cleanup;
        touched_security = true;
        vTaskDelay(pdMS_TO_TICKS(10));
        err = bq27220_read_u16(BQ27220_REG_OP_STATUS, &op);
        if (err != ESP_OK || BQ27220_OP_SEC(op) != 1u) {
            ESP_LOGW("metalio_power", "BQ27220 full_access failed op=0x%04x", op);
            if (err == ESP_OK) err = ESP_ERR_INVALID_STATE;
            goto cleanup;
        }
    }

    if (!in_cfg) {
        err = bq27220_ctrl_write(BQ27220_SUBCMD_ENTER_CFG);
        if (err != ESP_OK) goto cleanup;
        for (int i = 0; i < 30; ++i) {
            vTaskDelay(pdMS_TO_TICKS(50));
            err = bq27220_read_u16(BQ27220_REG_OP_STATUS, &op);
            if (err == ESP_OK && (op & BQ27220_OP_CFGUPDATE) != 0) {
                in_cfg = true;
                break;
            }
        }
        if (!in_cfg) {
            ESP_LOGW("metalio_power", "BQ27220 enter_cfg timeout op=0x%04x", op);
            if (err == ESP_OK) err = ESP_ERR_TIMEOUT;
            goto cleanup;
        }
    }

    static const struct {
        uint16_t addr;
        uint16_t val;
    } k_params[] = {
        {BQ27220_DM_CHARGING_VOLT,    4400u},
        {BQ27220_DM_FCC,              METALIO_BQ_DESIGN_CAP_MAH},
        {BQ27220_DM_DESIGN_CAP,       METALIO_BQ_DESIGN_CAP_MAH},
        {BQ27220_DM_DESIGN_VOLT,      3850u},
        {BQ27220_DM_CHARGE_TERM_VOLT, 100u},
        {BQ27220_DM_FIXED_EDV0,       3350u},
        {BQ27220_DM_FIXED_EDV1,       3460u},
        {BQ27220_DM_FIXED_EDV2,       3540u},
    };
    for (size_t i = 0; i < sizeof(k_params) / sizeof(k_params[0]); ++i) {
        err = bq27220_dm_write_u16(k_params[i].addr, k_params[i].val);
        if (err != ESP_OK) goto cleanup;
    }

cleanup:
    if (in_cfg) {
        const uint16_t exit_cmd = (err == ESP_OK) ? BQ27220_SUBCMD_EXIT_REINIT : BQ27220_SUBCMD_EXIT_CFG;
        esp_err_t exit_err = bq27220_ctrl_write(exit_cmd);
        bool exited = false;
        if (exit_err == ESP_OK) {
            for (int i = 0; i < 30; ++i) {
                vTaskDelay(pdMS_TO_TICKS(50));
                if (bq27220_read_u16(BQ27220_REG_OP_STATUS, &op) == ESP_OK &&
                    !(op & BQ27220_OP_CFGUPDATE) && (op & BQ27220_OP_INITCOMP)) {
                    exited = true;
                    break;
                }
            }
        }
        if (!exited) {
            ESP_LOGW("metalio_power", "BQ27220 exit_cfg failed op=0x%04x err=%s",
                     op, esp_err_to_name(exit_err));
            if (err == ESP_OK) err = (exit_err != ESP_OK) ? exit_err : ESP_ERR_TIMEOUT;
        }
    }
    if (touched_security || BQ27220_OP_SEC(op) != 3u) {
        (void)bq27220_ctrl_write(BQ27220_SUBCMD_SEALED);
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (err == ESP_OK) {
        design_cap = 0;
        fcc = 0;
        if (bq27220_read_u16(BQ27220_REG_DESIGN_CAP, &design_cap) == ESP_OK &&
            bq27220_read_u16(BQ27220_REG_FCC, &fcc) == ESP_OK &&
            design_cap == METALIO_BQ_DESIGN_CAP_MAH &&
            fcc >= METALIO_BQ_FCC_MIN_MAH && fcc <= METALIO_BQ_FCC_MAX_MAH) {
            bq27220_nvs_cfg_ver_set(METALIO_BQ_CFG_VER);
            ESP_LOGI("metalio_power",
                     "BQ27220 configured design=%u fcc=%u charging_mv=4400 window_mv=100",
                     design_cap, fcc);
        } else {
            ESP_LOGW("metalio_power", "BQ27220 verify_fcc failed design=%u fcc=%u",
                     design_cap, fcc);
            err = ESP_ERR_INVALID_RESPONSE;
        }
    }
    return err;
}

static void battery(void) {
    int64_t now=esp_timer_get_time(); if (battery_at && now-battery_at<2000000) return;
    battery_at=now;
    if (!charger_initialized && now>=charger_retry_at) {
        (void)charger_init(); charger_retry_at=now+30000000;
    }
    const bool was_charging=(state.flags&PMU_STATUS_CHARGING_ACTIVE)!=0;
    uint8_t r[2]; state.flags &= ~(PMU_STATUS_BATTERY_VALID|PMU_STATUS_CHARGING_ACTIVE); state.quick_ok=false;
    unsigned mv = 0, soc = 0;
    bool mv_ok = false, soc_ok = false;
    if (metalio_read(0x55,0x08,r,2)==ESP_OK) {
        mv = (unsigned)r[0] | ((unsigned)r[1] << 8);
        if (mv >= 2500u && mv <= 5000u) mv_ok = true;
    }
    if (metalio_read(0x55,0x2c,r,2)==ESP_OK) {
        soc = (unsigned)r[0] | ((unsigned)r[1] << 8);
        if (soc <= 100u) soc_ok = true;
    }
    if (mv_ok && soc_ok) {
        state.battery_mv = (uint16_t)mv;
        state.soc_permille = (uint16_t)(soc * 10u);
        state.flags |= PMU_STATUS_BATTERY_VALID;
    }
    // 官方BQ27220说明：0x0C为有符号mA，±5mA死区；VBUS_STAT因关闭DPDM不能判断插电。
    // Vendor BQ27220 guidance:0x0C is signed mA with a±5mA deadband; disabled DPDM makes VBUS_STAT unsuitable for detecting input.
    const bool current_ok=metalio_read(0x55,0x0c,r,2)==ESP_OK;
    const int current_ma=current_ok?(int16_t)((unsigned)r[0]|(unsigned)r[1]<<8):0;
    uint8_t charger=0,control=0,otg=0;
    const bool status_ok=metalio_read(0x6b,0x1e,&charger,1)==ESP_OK;
    const bool control_ok=metalio_read(0x6b,0x16,&control,1)==ESP_OK;
    const bool otg_ok=metalio_read(0x6b,0x18,&otg,1)==ESP_OK;
    const bool charger_ok=status_ok&&control_ok&&otg_ok;
    const bool disabled=(control_ok&&!(control&0x20))||(otg_ok&&(otg&0x40));
    bool known=true,charging=false;
    if(disabled)charging=false;
    else if(charger_ok&&((charger>>3)&3)!=0)charging=true;
    else if(current_ok&&current_ma>5)charging=true;
    else if(current_ok&&current_ma< -5)charging=false;
    else if(charger_ok)charging=((charger>>3)&3)!=0;
    else if(!current_ok)known=false;
    if(known)charge_valid_at=now;
    else charging=was_charging&&charge_valid_at&&now-charge_valid_at<6000000;

    state.charge_state=known?(charging?PMU_CHARGE_CHARGING:PMU_CHARGE_NOT_CHARGING):PMU_CHARGE_UNKNOWN;
    if(charging)state.flags|=PMU_STATUS_CHARGING_ACTIVE;
    state.status_ok=(state.flags&PMU_STATUS_BATTERY_VALID)!=0 || charger_ok || current_ok || (!known&&charging);
    // 单次I2C失败仅短暂保留已确认图标；明确拔电/停止/OTG立即清除，六秒内无有效依据则过期。
    // Briefly retain a confirmed icon through an I2C fault; explicit discharge/disable/OTG clears it immediately, and evidence expires within six seconds.
    static uint32_t previous=UINT32_MAX;
    const uint32_t status=(charger_ok?(uint32_t)charger|((uint32_t)control<<8)|((uint32_t)otg<<16):0x00ffffffu)|
        (charging?0x01000000u:0)|(current_ok?0x02000000u:0);
    if(status!=previous){
        previous=status;
        ESP_LOGI("metalio_power","battery valid=%u mv=%u soc=%u current=%s/%d mA charging=%u charger=%s status=%02x control=%02x otg=%02x",
            (unsigned)((state.flags&PMU_STATUS_BATTERY_VALID)!=0),state.battery_mv,state.soc_permille,
            current_ok?"valid":"unavailable",current_ma,(unsigned)charging,
            charger_ok?"online":"unavailable",charger,control,otg);
    }
}
esp_err_t read_pico_pmu_init(i2c_master_bus_handle_t bus,const read_pico_pmu_config_t *cfg) {
    (void)bus;(void)cfg; ready=metalio_ioe()!=NULL; state.present=ready;
    if (ready) { held=candidate=metalio_key_down(); down_since=candidate_since=esp_timer_get_time()/1000; (void)bq27220_configure(); battery(); (void)rtc_read(); }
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
