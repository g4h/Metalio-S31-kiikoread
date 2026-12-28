/* SPDX-License-Identifier: Apache-2.0
 * Ported from Metalio-E-INK4-Plus (metalio_audio.cc / bt_audio_codec.cc) to pure C.
 */
#include "metalio_audio_s31.h"
#include "metalio_hw.h"

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "soc/soc_caps.h"

#include <stdatomic.h>
#include <string.h>

#include "../../main/anki/anki_adpcm.h"

#define TAG "metalio_audio"

#define AUDIO_PIN_BCLK GPIO_NUM_42
#define AUDIO_PIN_WS   GPIO_NUM_43
#define AUDIO_PIN_DOUT GPIO_NUM_44
#define AUDIO_PIN_DIN  GPIO_NUM_45
#define BT_UART_TX_PIN GPIO_NUM_39
#define BT_UART_RX_PIN GPIO_NUM_38
#define BT_UART_NUM    UART_NUM_1
#define TCA_PA_EN_PIN  4   /* P0.4 NS4150B CTRL */
#define TCA_BT_PWR_PIN 12  /* P1.4 BT+PA shared power */

#define AUDIO_SAMPLE_RATE 16000
#define AUDIO_DMA_FRAMES  240
#define AUDIO_CHUNK_BYTES 128 /* 256 samples per chunk */
#define AUDIO_MAX_CLIP_BYTES (256 * 1024)

static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_hw_lock;
static TaskHandle_t s_task;
static i2s_chan_handle_t s_tx_chan;
static bool s_uart_ready;
static bool s_bt_mode_ready;
static bool s_i2s_ready;

static atomic_bool s_stop_req;
static atomic_bool s_playing;
static atomic_int s_volume = 80;

static uint8_t *s_pending_buf;
static size_t s_pending_len;
static int16_t s_pcm[AUDIO_CHUNK_BYTES * 2];
static int32_t s_stereo[AUDIO_CHUNK_BYTES * 4];

static bool audio_wait_abortable(int total_ms) {
    for (int elapsed = 0; elapsed < total_ms; elapsed += 50) {
        if (atomic_load(&s_stop_req)) return false;
        int slice = total_ms - elapsed;
        vTaskDelay(pdMS_TO_TICKS(slice > 50 ? 50 : slice));
    }
    return !atomic_load(&s_stop_req);
}

static bool uart_wait_mode1_ack(int timeout_ms) {
    uint8_t rx[128];
    char line[128];
    size_t pos = 0;
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (esp_timer_get_time() < deadline) {
        if (atomic_load(&s_stop_req)) return false;
        int n = uart_read_bytes(BT_UART_NUM, rx, sizeof(rx), pdMS_TO_TICKS(20));
        if (n <= 0) continue;
        for (int i = 0; i < n; ++i) {
            uint8_t c = rx[i];
            if (c == '\r' || c == '\n') {
                line[pos] = 0;
                if (strstr(line, "SET MODE 1") != NULL) return true;
                if (strstr(line, "ERROR") || strstr(line, "FAIL")) return false;
                pos = 0;
            } else if (c >= 32 && c < 127 && pos + 1 < sizeof(line)) {
                line[pos++] = (char)c;
            }
        }
    }
    return false;
}

static bool ensure_bt_mode_locked(void) {
    if (s_bt_mode_ready) return true;
    (void)metalio_io_set(TCA_PA_EN_PIN, false);
    (void)metalio_io_set(TCA_BT_PWR_PIN, true);
    if (!s_uart_ready) {
        uart_config_t cfg = {
            .baud_rate = 115200,
            .data_bits = UART_DATA_8_BITS,
            .parity = UART_PARITY_DISABLE,
            .stop_bits = UART_STOP_BITS_1,
            .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
            .source_clk = UART_SCLK_DEFAULT,
        };
        if (uart_driver_install(BT_UART_NUM, 512, 0, 0, NULL, 0) != ESP_OK ||
            uart_param_config(BT_UART_NUM, &cfg) != ESP_OK ||
            uart_set_pin(BT_UART_NUM, BT_UART_TX_PIN, BT_UART_RX_PIN,
                         UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK) {
            ESP_LOGE(TAG, "BT UART init failed");
            return false;
        }
        s_uart_ready = true;
    }

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (atomic_load(&s_stop_req)) return false;
        uart_flush_input(BT_UART_NUM);
        uart_write_bytes(BT_UART_NUM, "AT+RX=2\r\n", 9);
        if (!audio_wait_abortable(700)) return false;
        uart_flush_input(BT_UART_NUM);
        uart_write_bytes(BT_UART_NUM, "AT+MODE=1\r\n", 11);
        if (uart_wait_mode1_ack(1000)) {
            s_bt_mode_ready = true;
            ESP_LOGI(TAG, "BT audio chip mode 1 ready");
            return true;
        }
        ESP_LOGW(TAG, "BT mode 1 ack retry (%d/2)", attempt + 1);
        if (!audio_wait_abortable(300)) return false;
    }
    return false;
}

static void release_i2s_locked(void) {
    (void)metalio_io_set(TCA_PA_EN_PIN, false);
    if (s_tx_chan) {
        if (s_i2s_ready) {
            (void)i2s_channel_disable(s_tx_chan);
        }
        (void)i2s_del_channel(s_tx_chan);
        s_tx_chan = NULL;
    }
    s_i2s_ready = false;
}

static bool ensure_i2s_locked(void) {
    if (s_i2s_ready && s_tx_chan) return true;
    i2s_chan_config_t chan_cfg = {
        .id = I2S_NUM_0,
        .role = I2S_ROLE_SLAVE,
        .dma_desc_num = 4,
        .dma_frame_num = AUDIO_DMA_FRAMES,
        .auto_clear_after_cb = true,
        .auto_clear_before_cb = false,
        .allow_pd = false,
        .intr_priority = 0,
        .tx_destination = I2S_DESTINATION_DMA,
        .rx_destination = I2S_DESTINATION_DMA,
    };
    if (i2s_new_channel(&chan_cfg, &s_tx_chan, NULL) != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel failed");
        s_tx_chan = NULL;
        return false;
    }
    i2s_std_config_t std_cfg = {0};
    std_cfg.clk_cfg.sample_rate_hz = AUDIO_SAMPLE_RATE;
    std_cfg.clk_cfg.clk_src = I2S_CLK_SRC_DEFAULT;
#if SOC_I2S_HW_VERSION_2
    std_cfg.clk_cfg.ext_clk_freq_hz = 0;
#endif
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    std_cfg.slot_cfg.data_bit_width = I2S_DATA_BIT_WIDTH_32BIT;
    std_cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO;
    std_cfg.slot_cfg.slot_mode = I2S_SLOT_MODE_STEREO;
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
    std_cfg.slot_cfg.ws_width = I2S_DATA_BIT_WIDTH_32BIT;
    std_cfg.slot_cfg.ws_pol = false;
    std_cfg.slot_cfg.bit_shift = true;
#if SOC_I2S_HW_VERSION_2
    std_cfg.slot_cfg.left_align = true;
    std_cfg.slot_cfg.big_endian = false;
    std_cfg.slot_cfg.bit_order_lsb = false;
#endif
    std_cfg.gpio_cfg.mclk = I2S_GPIO_UNUSED;
    std_cfg.gpio_cfg.bclk = AUDIO_PIN_BCLK;
    std_cfg.gpio_cfg.ws = AUDIO_PIN_WS;
    std_cfg.gpio_cfg.dout = AUDIO_PIN_DOUT;
    std_cfg.gpio_cfg.din = AUDIO_PIN_DIN;

    if (i2s_channel_init_std_mode(s_tx_chan, &std_cfg) != ESP_OK ||
        i2s_channel_enable(s_tx_chan) != ESP_OK) {
        ESP_LOGE(TAG, "i2s std init/enable failed");
        release_i2s_locked();
        return false;
    }
    s_i2s_ready = true;
    return true;
}

static int32_t volume_scale_q16(int vol) {
    if (vol <= 0) return 0;
    if (vol >= 100) return 65536;
    return (int32_t)(((int64_t)vol * vol * 65536) / 10000);
}

static void audio_worker(void *arg) {
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        uint8_t *buf = s_pending_buf;
        size_t len = s_pending_len;
        s_pending_buf = NULL;
        s_pending_len = 0;
        if (!buf || len <= 4) {
            xSemaphoreGive(s_lock);
            heap_caps_free(buf);
            atomic_store(&s_playing, false);
            continue;
        }
        atomic_store(&s_stop_req, false);
        atomic_store(&s_playing, true);
        xSemaphoreGive(s_lock);

        xSemaphoreTake(s_hw_lock, portMAX_DELAY);
        bool hw_ok = !atomic_load(&s_stop_req) && ensure_bt_mode_locked() && ensure_i2s_locked();
        if (hw_ok) {
            anki_adpcm_state_t st;
            anki_adpcm_init(&st, buf);
            (void)metalio_io_set(TCA_PA_EN_PIN, true);
            size_t pos = 4;
            while (pos < len && !atomic_load(&s_stop_req)) {
                size_t chunk = len - pos;
                if (chunk > AUDIO_CHUNK_BYTES) chunk = AUDIO_CHUNK_BYTES;
                size_t samples = anki_adpcm_decode_chunk(&st, buf + pos, chunk, s_pcm);
                pos += chunk;
                int32_t scale = volume_scale_q16(atomic_load(&s_volume));
                for (size_t i = 0; i < samples; ++i) {
                    int64_t v = (int64_t)s_pcm[i] * scale;
                    int32_t s32 = v > INT32_MAX ? INT32_MAX : (v < INT32_MIN ? INT32_MIN : (int32_t)v);
                    s_stereo[i * 2] = s32;
                    s_stereo[i * 2 + 1] = s32;
                }
                size_t written = 0;
                esp_err_t err = i2s_channel_write(s_tx_chan, s_stereo, samples * 2 * sizeof(int32_t),
                                                  &written, pdMS_TO_TICKS(250));
                if (err != ESP_OK) {
                    ESP_LOGW(TAG, "i2s write err: %s", esp_err_to_name(err));
                    break;
                }
            }
            /* Short zero tail so DMA flushes cleanly before muting PA. */
            memset(s_stereo, 0, sizeof(s_stereo));
            size_t z_written = 0;
            (void)i2s_channel_write(s_tx_chan, s_stereo, sizeof(s_stereo), &z_written, pdMS_TO_TICKS(100));
            (void)metalio_io_set(TCA_PA_EN_PIN, false);
        }
        xSemaphoreGive(s_hw_lock);
        heap_caps_free(buf);
        atomic_store(&s_playing, false);
    }
}

static bool ensure_worker(void) {
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        if (!s_lock) return false;
    }
    if (!s_hw_lock) {
        s_hw_lock = xSemaphoreCreateMutex();
        if (!s_hw_lock) return false;
    }
    if (!s_task) {
        if (xTaskCreatePinnedToCore(audio_worker, "anki_audio", 4096, NULL, 4, &s_task, 0) != pdPASS) {
            s_task = NULL;
            return false;
        }
    }
    return true;
}

bool metalio_audio_play_adpcm(const uint8_t *data, size_t len) {
    if (!data || len <= 4 || len > AUDIO_MAX_CLIP_BYTES) return false;
    if (!ensure_worker()) return false;
    uint8_t *copy = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!copy) return false;
    memcpy(copy, data, len);

    atomic_store(&s_stop_req, true);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    heap_caps_free(s_pending_buf);
    s_pending_buf = copy;
    s_pending_len = len;
    atomic_store(&s_stop_req, false);
    xSemaphoreGive(s_lock);
    xTaskNotifyGive(s_task);
    return true;
}

void metalio_audio_stop(void) {
    atomic_store(&s_stop_req, true);
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    heap_caps_free(s_pending_buf);
    s_pending_buf = NULL;
    s_pending_len = 0;
    (void)metalio_io_set(TCA_PA_EN_PIN, false);
    xSemaphoreGive(s_lock);
}

void metalio_audio_release(void) {
    atomic_store(&s_stop_req, true);
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        heap_caps_free(s_pending_buf);
        s_pending_buf = NULL;
        s_pending_len = 0;
        xSemaphoreGive(s_lock);
    }
    if (s_hw_lock && xSemaphoreTake(s_hw_lock, pdMS_TO_TICKS(600)) == pdTRUE) {
        release_i2s_locked();
        xSemaphoreGive(s_hw_lock);
    } else {
        (void)metalio_io_set(TCA_PA_EN_PIN, false);
        if (s_hw_lock) ESP_LOGW(TAG, "audio release timed out waiting for worker");
    }
}

bool metalio_audio_busy(void) {
    return atomic_load(&s_playing);
}

void metalio_audio_set_volume(int vol) {
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    atomic_store(&s_volume, vol);
}

int metalio_audio_get_volume(void) {
    return atomic_load(&s_volume);
}
