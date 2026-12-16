/* SPDX-License-Identifier: Apache-2.0
 * 中文：FT6336U 转为 RC90 事件，后台保存短按以跨越刷屏等待。
 * English: FT6336U feeds RC90 events; retain short taps across display updates.
 */
#include "cst836u.h"
#include "metalio_hw.h"
#include "metalio_touch_decode.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <stdlib.h>
#include <string.h>
struct cst836u_dev_t {
    cst836u_config_t cfg; cst836u_mode_t mode; TaskHandle_t task;
    portMUX_TYPE lock; cst836u_touch_t sample,press; bool pending_press; esp_err_t error;
    SemaphoreHandle_t io_lock;
    bool irq_ready;
};
static void touch_isr(void *arg) {
    cst836u_handle_t h=arg;
    BaseType_t higher=pdFALSE;
    if (h->task) vTaskNotifyGiveFromISR(h->task,&higher);
    if (higher) portYIELD_FROM_ISR();
}
static void fill_touch_points(cst836u_touch_t *out,const metalio_touch_point_t *points,unsigned count) {
    for (unsigned i=0;i<count;i++) {
        out->points[out->count++]=(cst836u_point_t){.active=true,.id=points[i].id,
            .event=points[i].event,.x=points[i].x,.y=points[i].y};
    }
    out->touched=out->count>0;
    if (out->touched) { out->x=out->points[0].x; out->y=out->points[0].y; }
}
static esp_err_t sample_ft(cst836u_handle_t h,cst836u_touch_t *t) {
    memset(t,0,sizeof(*t));
    esp_err_t err=metalio_read(0x38,0x00,t->raw,sizeof(t->raw));
    if (err!=ESP_OK) return err;
    unsigned count=0;
    metalio_touch_point_t points[2];
    if (!metalio_touch_decode(t->raw,sizeof(t->raw),points,&count)) return ESP_ERR_INVALID_RESPONSE;
    fill_touch_points(t,points,count);
    (void)h; return ESP_OK;
}
static bool extract_lift_tap(const uint8_t *raw, size_t size, cst836u_touch_t *out) {
    unsigned count=0;
    metalio_touch_point_t points[2];
    if (!out || !metalio_touch_decode_lift(raw,size,points,&count) || count==0) return false;
    memset(out,0,sizeof(*out));
    fill_touch_points(out,points,count);
    memcpy(out->raw,raw,size>sizeof(out->raw)?sizeof(out->raw):size);
    return true;
}
static void feed(void *arg) {
    cst836u_handle_t h=arg;
    int64_t last_touch_us = esp_timer_get_time();
    for (;;) {
        cst836u_touch_t t={0}, lift_tap={0};
        bool captured_lift=false;
        // 模式切换与采样串行，不能在写入深睡后又发出一次I2C读取。
        // Serialize sampling and mode changes: never read I2C after committing touch sleep.
        xSemaphoreTake(h->io_lock,portMAX_DELAY);
        bool normal=h->mode==CST836U_MODE_NORMAL;
        esp_err_t err=normal?sample_ft(h,&t):ESP_OK;
        portENTER_CRITICAL(&h->lock);
        bool was_down=h->sample.touched;
        if (err==ESP_OK) {
            if (t.touched && !was_down) { h->press=t; h->pending_press=true; }
            else if (!t.touched && !was_down && !h->pending_press &&
                     extract_lift_tap(t.raw,sizeof(t.raw),&lift_tap)) {
                // 极轻触碰若采样时已到 Lift Up (event=1)，按首包短按补录以免漏翻页。
                // Capture a brief light tap that already reached Lift Up (event=1) before sampling.
                h->press=lift_tap;
                h->pending_press=true;
                captured_lift=true;
            }
            h->sample=t;
        }
        h->error=err;
        portEXIT_CRITICAL(&h->lock);
        xSemaphoreGive(h->io_lock);
        if (err==ESP_OK && t.touched && !was_down) {
            unsigned rx=((t.raw[3]&15)<<8)|t.raw[4], ry=((t.raw[5]&15)<<8)|t.raw[6];
            ESP_LOGI("metalio_touch","press raw=(%u,%u) screen=(%u,%u)",rx,ry,t.x,t.y);
        } else if (captured_lift) {
            unsigned rx=((lift_tap.raw[3]&15)<<8)|lift_tap.raw[4], ry=((lift_tap.raw[5]&15)<<8)|lift_tap.raw[6];
            ESP_LOGI("metalio_touch","lift-tap raw=(%u,%u) screen=(%u,%u)",rx,ry,lift_tap.x,lift_tap.y);
        }
        if (t.touched || captured_lift || err != ESP_OK) last_touch_us = esp_timer_get_time();
        // 原厂irq+feed：空闲20ms兜底防漏边沿，静止超2s且IRQ可用放宽到200ms；按住/INT低/读取失败10ms续采；深睡才无限等待。
        // Vendor irq+feed: 20ms idle fallback, relaxing to 200ms after 2s idle with IRQ active; 10ms on contact/low-IRQ/error; infinite only in deep sleep.
        bool retry=normal && (t.touched || err!=ESP_OK || !h->irq_ready ||
                    gpio_get_level(h->cfg.int_gpio)==0);
        bool idle = normal && !retry && h->irq_ready && (esp_timer_get_time() - last_touch_us >= INT64_C(2000000));
        ulTaskNotifyTake(pdTRUE,!normal ? portMAX_DELAY : pdMS_TO_TICKS(retry ? 10 : (idle ? 200 : 20)));
    }
}
esp_err_t cst836u_init(i2c_master_bus_handle_t bus,const cst836u_config_t *cfg,cst836u_handle_t *out) {
    (void)bus;
    if (!cfg || !out) return ESP_ERR_INVALID_ARG;
    cst836u_handle_t h=calloc(1,sizeof(*h)); if (!h) return ESP_ERR_NO_MEM;
    h->lock=(portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED; h->cfg=*cfg; h->error=ESP_OK;
    h->io_lock=xSemaphoreCreateMutex();
    if (!h->io_lock) { free(h); return ESP_ERR_NO_MEM; }
    esp_err_t err=ESP_OK;
    if (cfg->reset_fn && (err=cfg->reset_fn())!=ESP_OK) goto fail;
    uint8_t id=0;
    err=metalio_read(0x38,0xa3,&id,1);
    if (err!=ESP_OK) goto fail;
    if (id!=0x64) { err=ESP_ERR_INVALID_RESPONSE; goto fail; }
    err=metalio_write8(0x38,0xa4,0); if (err!=ESP_OK) goto fail;
    uint8_t fw=0,id2=0;
    esp_err_t fw_err=metalio_read(0x38,0xa6,&fw,1);
    esp_err_t id2_err=metalio_read(0x38,0x9f,&id2,1);
    // 只读识别；未确认供应商模组型号时绝不擦写触控芯片。
    // Read-only identification: never erase touch firmware without a confirmed supplier module.
    ESP_LOGI("metalio_touch","FT6336U id=%02x fw=%02x(%d) secondary=%02x(%d) Y offset=0",id,fw,(int)fw_err,id2,(int)id2_err);
    if (cfg->int_gpio!=GPIO_NUM_NC) {
        gpio_config_t irq={.pin_bit_mask=1ULL<<cfg->int_gpio,.mode=GPIO_MODE_INPUT,
            .pull_up_en=GPIO_PULLUP_ENABLE,.intr_type=GPIO_INTR_NEGEDGE};
        esp_err_t setup=gpio_config(&irq);
        if (setup==ESP_OK) {
            setup=gpio_install_isr_service(0);
            if (setup==ESP_OK || setup==ESP_ERR_INVALID_STATE)
                setup=gpio_isr_handler_add(cfg->int_gpio,touch_isr,h);
        }
        h->irq_ready=setup==ESP_OK;
        if (!h->irq_ready) ESP_LOGW("metalio_touch","IRQ unavailable (%d); using 10ms polling",(int)setup);
    }
    if (xTaskCreate(feed,"ft6336_feed",3072,h,5,&h->task)!=pdPASS) {
        err=ESP_ERR_NO_MEM; goto fail;
    }
    *out=h; return ESP_OK;
fail:
    if (h->irq_ready) { gpio_intr_disable(cfg->int_gpio); gpio_isr_handler_remove(cfg->int_gpio); }
    vSemaphoreDelete(h->io_lock); free(h); return err;
}
esp_err_t cst836u_read(cst836u_handle_t h,cst836u_touch_t *out) {
    if (!h || !out) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&h->lock); *out=h->pending_press?h->press:h->sample;
    h->pending_press=false; esp_err_t err=h->error; portEXIT_CRITICAL(&h->lock); return err;
}
esp_err_t cst836u_deinit(cst836u_handle_t h) {
    if (h) {
        if (h->irq_ready) { gpio_intr_disable(h->cfg.int_gpio); gpio_isr_handler_remove(h->cfg.int_gpio); }
        vTaskDelete(h->task); vSemaphoreDelete(h->io_lock); free(h);
    }
    return ESP_OK;
}
esp_err_t cst836u_get_info(cst836u_handle_t h,cst836u_info_t *i) {
    if (!h || !i) return ESP_ERR_INVALID_ARG;
    memset(i,0,sizeof(*i)); esp_err_t err=metalio_read(0x38,0xa3,&i->id,1);
    if (err==ESP_OK) err=metalio_read(0x38,0xa6,&i->fw,1);
    i->type=0x6336; return err;
}
esp_err_t cst836u_set_mode(cst836u_handle_t h,cst836u_mode_t mode) {
    if (!h) return ESP_ERR_INVALID_ARG;
    if (mode!=CST836U_MODE_NORMAL && mode!=CST836U_MODE_DEEPSLEEP) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(h->io_lock,portMAX_DELAY);
    esp_err_t err=metalio_write8(0x38,0xa5,mode==CST836U_MODE_DEEPSLEEP?3:0);
    if (err==ESP_OK) {
        portENTER_CRITICAL(&h->lock);
        h->mode=mode; h->sample=(cst836u_touch_t){0}; h->pending_press=false;
        portEXIT_CRITICAL(&h->lock);
    }
    xSemaphoreGive(h->io_lock);
    if (err==ESP_OK) xTaskNotifyGive(h->task);
    return err;
}
cst836u_mode_t cst836u_get_mode(cst836u_handle_t h) {
    if (!h) return CST836U_MODE_DEEPSLEEP;
    portENTER_CRITICAL(&h->lock); cst836u_mode_t mode=h->mode; portEXIT_CRITICAL(&h->lock); return mode;
}
esp_err_t cst836u_reset(cst836u_handle_t h) {
    return cst836u_wake(h);
}
esp_err_t cst836u_wake(cst836u_handle_t h) {
    if (!h || !h->cfg.reset_fn) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(h->io_lock,portMAX_DELAY);
    esp_err_t err=h->cfg.reset_fn();
    if (err==ESP_OK) err=metalio_write8(0x38,0xa4,0);
    if (err==ESP_OK) {
        portENTER_CRITICAL(&h->lock);
        h->mode=CST836U_MODE_NORMAL; h->sample=(cst836u_touch_t){0};h->pending_press=false;
        portEXIT_CRITICAL(&h->lock);
    }
    xSemaphoreGive(h->io_lock);
    if (err==ESP_OK) xTaskNotifyGive(h->task);
    return err;
}
int cst836u_int_level(cst836u_handle_t h) { return h?gpio_get_level(h->cfg.int_gpio):1; }
bool cst836u_int_asserted(cst836u_handle_t h) { return cst836u_int_level(h)==0; }
gpio_num_t cst836u_int_gpio(cst836u_handle_t h) { return h?h->cfg.int_gpio:GPIO_NUM_NC; }
const char *cst836u_mode_name(cst836u_mode_t mode) { return mode==CST836U_MODE_DEEPSLEEP?"sleep":"normal"; }
const char *cst836u_event_name(uint8_t event) { return event==0?"down":event==1?"up":event==2?"contact":"reserved"; }
