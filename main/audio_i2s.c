/*
 * audio_i2s.c - I2S0 TX + MAX98357A 播放任务
 *
 * 关键设计：
 *   1. 通道一直保持 enable，切歌时只停/建播放任务，避免反复 enable/disable 爆音。
 *   2. DMA 欠载由 auto_clear 自动补 0，不会把上一轮残留数据重复播放。
 *   3. 解码器在拿到首帧信息后调用 audio_i2s_request_format()，
 *      本任务的上下文里完成 disable → reconfig_std_clock → enable。
 *   4. 始终输出立体声：单声道 PCM 由解码任务上混为 L=R，MAX98357A 取任一
 *      slot 都能得到完整声音。这样 WS 周期恒为 32 bit，兼容性最好。
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_task_wdt.h"

#include "app_config.h"
#include "audio_i2s.h"

static const char *TAG = "audio_i2s";

#define BIT_TASK_EXIT BIT0

static i2s_chan_handle_t  s_tx;
static EventGroupHandle_t s_eg;
static TaskHandle_t       s_task;
static audio_buffer_t     s_pcm;

static audio_i2s_finished_cb_t s_finished_cb;
static void                   *s_finished_user;

static volatile bool     s_stop;
static volatile bool     s_paused;
static volatile bool     s_eos;
static volatile bool     s_eos_notified;
static volatile bool     s_running;
static volatile uint32_t s_req_rate;
static volatile uint8_t  s_req_ch;
static volatile bool     s_req_pending;
static volatile uint32_t s_cur_rate;
static volatile uint8_t  s_cur_ch;
static volatile uint32_t s_underruns;
static volatile uint32_t s_bytes_written;
static volatile uint8_t  s_volume = APP_VOLUME_DEFAULT;
static volatile int32_t  s_gain_q8 = (APP_VOLUME_DEFAULT * 256) / 100;
static volatile int32_t  s_fade_q15 = 32768;
static volatile int32_t  s_fade_step;

static inline void apply_fade(int16_t *p, size_t bytes)
{
    int32_t f    = s_fade_q15;
    int32_t step = s_fade_step;
    if (f == 32768 && step == 0) {
        return;
    }
    size_t n = bytes / sizeof(int16_t);
    for (size_t i = 0; i < n; i++) {
        p[i] = (int16_t)(((int32_t)p[i] * f) >> 15);
        f += step;
        if (f <= 0) {
            f = 0;
            step = 0;
        } else if (f >= 32768) {
            f = 32768;
            step = 0;
        }
    }
    s_fade_q15  = f;
    s_fade_step = step;
}

static inline void apply_volume(int16_t *p, size_t bytes)
{
    size_t  n = bytes / sizeof(int16_t);
    int32_t g = s_gain_q8;
    if (g == 256) {
        return;  /* 100%，原样输出 */
    }
    for (size_t i = 0; i < n; i++) {
        int32_t x = ((int32_t)p[i] * g) >> 8;
        if (x > 32767) {
            x = 32767;
        } else if (x < -32768) {
            x = -32768;
        }
        p[i] = (int16_t)x;
    }
}

void audio_i2s_set_volume(uint8_t volume)
{
    if (volume > 100) {
        volume = 100;
    }
    s_volume  = volume;
    s_gain_q8 = ((int32_t)volume * 256 + 50) / 100;
}

uint8_t audio_i2s_get_volume(void)
{
    return s_volume;
}

void audio_i2s_fade_out(uint32_t ms)
{
    uint32_t rate = s_cur_rate ? s_cur_rate : APP_DEFAULT_SAMPLE_RATE;
    int32_t  samples = (int32_t)((uint64_t)rate * ms / 1000);
    if (samples < 1) {
        samples = 1;
    }
    s_fade_step = -(32768 / samples);
    if (s_fade_step == 0) {
        s_fade_step = -1;
    }
}

void audio_i2s_fade_in(uint32_t ms)
{
    uint32_t rate = s_cur_rate ? s_cur_rate : APP_DEFAULT_SAMPLE_RATE;
    int32_t  samples = (int32_t)((uint64_t)rate * ms / 1000);
    if (samples < 1) {
        samples = 1;
    }
    s_fade_q15  = 0;
    s_fade_step = 32768 / samples;
    if (s_fade_step == 0) {
        s_fade_step = 1;
    }
}

static void amp_sd_init(void)
{
#if (APP_PIN_AMP_SD >= 0)
    /* 历史配置：GPIO8 已不再连接 SD（SD 现在由电阻分压固定声道，
     * 见 说明.md 2.1.1）。这里仍配置 GPIO8 为输出，仅为兼容旧固件；
     * 未接负载，无副作用。 */
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << APP_PIN_AMP_SD,
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));
    /* 先保持低（功放关断），等 I2S 时钟就绪后再拉高，
     * 与已实测出声的 esp32s3-net-music-player 的 amp_init/amp_on 时序一致。 */
    ESP_ERROR_CHECK(gpio_set_level((gpio_num_t)APP_PIN_AMP_SD, 0));
    ESP_LOGI(TAG, "MAX98357A SD_MODE on GPIO%d, initially low (amp off)",
             (int)APP_PIN_AMP_SD);
#else
    ESP_LOGI(TAG, "MAX98357A SD_MODE not driven by GPIO (tie it to 3.3V)");
#endif
}

esp_err_t audio_i2s_init(void)
{
    if (s_tx != NULL) {
        return ESP_OK;
    }

    amp_sd_init();

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(APP_I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.auto_clear        = true;              /* 欠载时 DMA 输出 0 */
    chan_cfg.dma_desc_num      = APP_I2S_DMA_DESC_NUM;
    chan_cfg.dma_frame_num     = APP_I2S_DMA_FRAME_NUM;

    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx, NULL), TAG,
                        "i2s_new_channel failed");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(APP_DEFAULT_SAMPLE_RATE),
#if APP_I2S_USE_LEFT_JUSTIFIED
        /* 左对齐（LJ/MSB）。实测这批 MAX98357A 用 Philips 会出噪音。 */
        .slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                   I2S_SLOT_MODE_STEREO),
#else
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
#endif
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = (gpio_num_t)APP_PIN_I2S_BCLK,
            .ws   = (gpio_num_t)APP_PIN_I2S_WS,
            .dout = (gpio_num_t)APP_PIN_I2S_DOUT,
            .din  = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv   = false,
            },
        },
    };

    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx, &std_cfg), TAG,
                        "i2s_channel_init_std_mode failed");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx), TAG, "i2s_channel_enable failed");

#if (APP_PIN_AMP_SD >= 0)
    /* 历史配置：GPIO8 已不接 SD，实际 SD 电压由电阻分压决定；
     * 这里的拉高只影响未连接的 GPIO8，不会改变功放状态。 */
    ESP_ERROR_CHECK(gpio_set_level((gpio_num_t)APP_PIN_AMP_SD, 1));
    ESP_LOGI(TAG, "MAX98357A SD_MODE on GPIO%d = high (amp on)", (int)APP_PIN_AMP_SD);
#endif

    s_eg = xEventGroupCreate();
    if (s_eg == NULL) {
        ESP_LOGE(TAG, "event group alloc failed");
        return ESP_ERR_NO_MEM;
    }

    s_cur_rate = APP_DEFAULT_SAMPLE_RATE;
    s_cur_ch   = 2;

    ESP_LOGI(TAG, "I2S%d TX ready: %u Hz / %d bit / stereo, %s, BCLK=%d WS=%d DIN=%d",
             (int)APP_I2S_PORT, (unsigned)s_cur_rate, APP_BITS_PER_SAMPLE,
             APP_I2S_USE_LEFT_JUSTIFIED ? "left-justified" : "philips",
             (int)APP_PIN_I2S_BCLK, (int)APP_PIN_I2S_WS, (int)APP_PIN_I2S_DOUT);
    return ESP_OK;
}

static void audio_i2s_callback(audio_i2s_finished_cb_t cb, void *user)
{
    if (cb) {
        cb(user);
    }
}

static void apply_pending_format(void)
{
    if (!s_req_pending || s_tx == NULL) {
        return;
    }
    s_req_pending = false;

    uint32_t rate = s_req_rate;
    uint8_t  ch   = s_req_ch;
    if (rate == 0) {
        rate = APP_DEFAULT_SAMPLE_RATE;
    }
    if (ch != 1 && ch != 2) {
        ch = 2;
    }
    if (rate == s_cur_rate && ch == s_cur_ch) {
        return;
    }

    esp_err_t err = i2s_channel_disable(s_tx);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "disable for reconfig failed: %s", esp_err_to_name(err));
    }

    i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate);
    err = i2s_channel_reconfig_std_clock(s_tx, &clk_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "reconfig clock to %u Hz failed: %s", (unsigned)rate,
                 esp_err_to_name(err));
    }

    esp_err_t en = i2s_channel_enable(s_tx);
    if (en != ESP_OK) {
        ESP_LOGE(TAG, "re-enable I2S failed: %s", esp_err_to_name(en));
    }

    if (err == ESP_OK && en == ESP_OK) {
        s_cur_rate = rate;
        s_cur_ch   = ch;
        ESP_LOGI(TAG, "format switched to %u Hz / %u ch (PCM stays stereo)",
                 (unsigned)rate, (unsigned)ch);
    }
}

static void audio_i2s_task(void *arg)
{
    (void)arg;

    uint8_t *buf = heap_caps_malloc(APP_I2S_CHUNK_BYTES,
                                    MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        ESP_LOGE(TAG, "no internal RAM for I2S chunk (%d B)", APP_I2S_CHUNK_BYTES);
        s_running = false;
        xEventGroupSetBits(s_eg, BIT_TASK_EXIT);
        vTaskDelete(NULL);
        return;
    }
    if (esp_task_wdt_add(NULL) != ESP_OK) {
        ESP_LOGW(TAG, "i2s WDT subscribe failed");
    }

    ESP_LOGI(TAG, "playback task started (chunk=%d B, dma=%d x %d frames)",
             APP_I2S_CHUNK_BYTES, APP_I2S_DMA_DESC_NUM, APP_I2S_DMA_FRAME_NUM);

    while (!s_stop) {
        esp_task_wdt_reset();
        apply_pending_format();

        if (s_paused) {
            vTaskDelay(pdMS_TO_TICKS(APP_PAUSE_POLL_MS));
            continue;
        }

        size_t got = audio_buffer_read(s_pcm, buf, APP_I2S_CHUNK_BYTES, 200);
        if (got == 0) {
            if (s_eos && !s_eos_notified) {
                s_eos_notified = true;
                ESP_LOGI(TAG, "PCM drained, song finished (underruns=%u, %u B written)",
                         (unsigned)s_underruns, (unsigned)s_bytes_written);
                audio_i2s_callback(s_finished_cb, s_finished_user);
            } else if (!s_eos) {
                s_underruns++;
            }
            continue;  /* read 本身已等 200 ms，这里不再额外延时 */
        }

        /* PCM 是 16 bit 立体声 = 4 字节/帧，写 I2S 必须按帧对齐 */
        size_t n = got & ~(size_t)3;
        if (n == 0) {
            continue;
        }

        /* 先淡入淡出，再应用软件音量 */
        apply_fade((int16_t *)buf, n);
        apply_volume((int16_t *)buf, n);

        size_t off = 0;
        while (off < n && !s_stop) {
            size_t    written = 0;
            esp_err_t err = i2s_channel_write(s_tx, buf + off, n - off, &written,
                                              pdMS_TO_TICKS(200));
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "i2s_channel_write: %s (off=%u/%u)",
                         esp_err_to_name(err), (unsigned)off, (unsigned)n);
                break;
            }
            if (written == 0) {
                break;
            }
            off += written;
            s_bytes_written += written;
        }
    }

    heap_caps_free(buf);
    ESP_LOGI(TAG, "playback task stopped");
    esp_task_wdt_delete(NULL);
    s_running = false;
    xEventGroupSetBits(s_eg, BIT_TASK_EXIT);
    vTaskDelete(NULL);
}

esp_err_t audio_i2s_start(audio_buffer_t pcm, uint32_t sample_rate,
                          audio_i2s_finished_cb_t finished_cb, void *user)
{
    if (s_tx == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (pcm == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_running) {
        return ESP_ERR_INVALID_STATE;
    }

    s_pcm            = pcm;
    s_finished_cb    = finished_cb;
    s_finished_user  = user;
    s_stop           = false;
    s_paused         = false;
    s_eos            = false;
    s_eos_notified   = false;
    s_bytes_written  = 0;
    s_underruns      = 0;

    s_req_rate    = sample_rate ? sample_rate : APP_DEFAULT_SAMPLE_RATE;
    s_req_ch      = 2;
    s_req_pending = (s_req_rate != s_cur_rate);

    xEventGroupClearBits(s_eg, BIT_TASK_EXIT);
    s_running = true;

    BaseType_t ok = xTaskCreatePinnedToCore(audio_i2s_task, "audio_i2s",
                                            APP_STACK_I2S, NULL, APP_PRIO_I2S,
                                            &s_task, APP_CORE_1);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "create playback task failed");
        s_running = false;
        s_task    = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t audio_i2s_stop(void)
{
    if (s_eg == NULL) {
        return ESP_OK;
    }
    s_stop = true;
    if (s_task != NULL) {
        EventBits_t bits = xEventGroupWaitBits(s_eg, BIT_TASK_EXIT, pdTRUE, pdFALSE,
                                               pdMS_TO_TICKS(3000));
        if ((bits & BIT_TASK_EXIT) == 0) {
            ESP_LOGW(TAG, "playback task did not exit in time");
        }
        s_task = NULL;
    }
    s_running = false;
    return ESP_OK;
}

esp_err_t audio_i2s_request_format(uint32_t sample_rate, uint8_t channels)
{
    if (sample_rate < 8000 || sample_rate > 192000) {
        return ESP_ERR_INVALID_ARG;
    }
    if (channels != 1 && channels != 2) {
        return ESP_ERR_INVALID_ARG;
    }
    s_req_rate    = sample_rate;
    s_req_ch      = channels;
    s_req_pending = true;
    return ESP_OK;
}

void audio_i2s_set_paused(bool paused)
{
    s_paused = paused;
}

bool audio_i2s_is_paused(void)
{
    return s_paused;
}

void audio_i2s_set_eos(bool eos)
{
    s_eos = eos;
    if (!eos) {
        s_eos_notified = false;
    }
}

esp_err_t audio_i2s_write_raw(const void *data, size_t len, size_t *written,
                              uint32_t timeout_ms)
{
    if (s_tx == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2s_channel_write(s_tx, data, len, written, timeout_ms);
}

esp_err_t audio_i2s_set_slot_format(bool left_justified)
{
    if (s_tx == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = i2s_channel_disable(s_tx);
    if (err != ESP_OK) {
        return err;
    }

    i2s_std_slot_config_t slot_cfg;
    if (left_justified) {
        slot_cfg = (i2s_std_slot_config_t)
            I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                            I2S_SLOT_MODE_STEREO);
    } else {
        slot_cfg = (i2s_std_slot_config_t)
            I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                I2S_SLOT_MODE_STEREO);
    }

    err = i2s_channel_reconfig_std_slot(s_tx, &slot_cfg);
    esp_err_t en = i2s_channel_enable(s_tx);
    if (err != ESP_OK) {
        return err;
    }
    return en;
}

uint32_t audio_i2s_underrun_count(void) { return s_underruns; }
uint32_t audio_i2s_bytes_written(void) { return s_bytes_written; }
uint32_t audio_i2s_current_rate(void) { return s_cur_rate; }
uint8_t  audio_i2s_current_channels(void) { return s_cur_ch; }
bool     audio_i2s_task_running(void) { return s_running; }