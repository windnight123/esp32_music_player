/*
 * mp3_decoder.c - 压缩音频 -> 16 bit 立体声 PCM 解码任务
 *
 * 解码器：esp_audio_codec 的 esp_audio_simple_dec（parser 模式，输入可任意长度）。
 * 支持 MP3/FLAC/AAC/M4A/OGG/WAV；位深 8/16/24/32 统一转 16 bit，单声道上混 L=R。
 * OGG 原生 parser 在分块流式输入下有局限；服务器默认把 .ogg 转成 MP3 兼容项。
 * 输出采样率保持 8 kHz–96 kHz 原生值；超出范围的极端采样率用整数倍重采样兜底（R1）。
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_task_wdt.h"

#include "esp_audio_dec_default.h"
#include "esp_audio_simple_dec_default.h"
#include "esp_audio_simple_dec.h"

#include "audio_proc.h"
#include "mem_pool.h"

#include "app_config.h"
#include "mp3_decoder.h"

static const char *TAG = "mp3_dec";

#define RS_CHUNK_IN 128
#define RS_MAX_OUT  4096

static TaskHandle_t s_task;
static audio_buffer_t s_mp3;
static audio_buffer_t s_pcm;
static mp3_decoder_format_cb_t s_format_cb;
static mp3_decoder_done_cb_t   s_done_cb;
static void *s_user;

static volatile bool     s_stop;
static volatile bool     s_paused;
static volatile bool     s_eos;
static volatile bool     s_running;
static volatile uint32_t s_frames;
static volatile uint32_t s_errors;
static bool              s_registered;
static bool              s_simple_registered;
static esp_audio_simple_dec_type_t s_dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;

static resampler_t s_rs;
static bool        s_rs_on;

static void *dec_buf_alloc(size_t sz, bool *from_pool)
{
    *from_pool = false;
    void *p = mem_pool_alloc_bytes(sz, 0);
    if (p != NULL) {
        *from_pool = true;
        return p;
    }
    p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = heap_caps_malloc(sz, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    return p;
}

static void *dec_buf_replace(void *old, bool old_pool, size_t sz, bool *new_pool)
{
    void *p = dec_buf_alloc(sz, new_pool);
    if (p == NULL) {
        *new_pool = old_pool;
        return NULL;
    }
    if (old != NULL) {
        if (old_pool) mem_pool_free_bytes(old);
        else          heap_caps_free(old);
    }
    return p;
}

/* 把统一格式的 16 bit 立体声写入 PCM 环；返回 false 表示被 stop 打断。 */
static bool write_all(const uint8_t *data, size_t len)
{
    size_t off = 0;
    while (off < len && !s_stop) {
        if (s_paused) {
            vTaskDelay(pdMS_TO_TICKS(20));
            esp_task_wdt_reset();
            continue;
        }
        size_t w = audio_buffer_write(s_pcm, data + off, len - off, 200);
        if (w == 0) {
            esp_task_wdt_reset();
            continue;
        }
        off += w;
    }
    return off == len;
}

typedef struct {
    uint8_t *conv;
    size_t   conv_bytes;
    bool     conv_pool;
    int16_t *rs_out;
    bool     rs_pool;
    uint32_t frames;
    uint32_t in_rate;
    uint32_t out_rate;
    uint8_t  bits;
    uint8_t  ch;
} out_ctx_t;

/* 极端采样率兜底：>96k 反复减半，<8k 反复加倍，保证整数倍且落在 8k–96k。 */
static esp_err_t pick_out_rate(uint32_t rate, uint32_t *out_rate)
{
    uint32_t r = rate ? rate : APP_DEFAULT_SAMPLE_RATE;
    while (r > 96000) {
        if (r & 1u) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        r /= 2;
    }
    while (r < 8000) {
        r *= 2;
        if (r > 96000) {
            return ESP_ERR_NOT_SUPPORTED;
        }
    }
    *out_rate = r;
    return ESP_OK;
}

static esp_err_t config_format(out_ctx_t *o, uint32_t rate, uint8_t ch, uint8_t bits)
{
    if (ch != 1 && ch != 2) {
        ESP_LOGE(TAG, "unsupported channel count %u", ch);
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (bits != 8 && bits != 16 && bits != 24 && bits != 32) {
        ESP_LOGE(TAG, "unsupported PCM depth %u", bits);
        return ESP_ERR_NOT_SUPPORTED;
    }

    uint32_t out_rate = 0;
    esp_err_t err = pick_out_rate(rate, &out_rate);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "unsupported sample rate %u Hz", (unsigned)rate);
        return err;
    }

    if (rate == 0) {
        rate = out_rate;
    }

    if (rate != o->in_rate || out_rate != o->out_rate) {
        s_rs_on = (rate != out_rate);
        if (s_rs_on) {
            err = resampler_init(&s_rs, rate, out_rate);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "resampler %u -> %u failed: %s", (unsigned)rate,
                         (unsigned)out_rate, esp_err_to_name(err));
                return err;
            }
            ESP_LOGW(TAG, "resampling %u -> %u Hz", (unsigned)rate, (unsigned)out_rate);
        }
        o->in_rate  = rate;
        o->out_rate = out_rate;
        ESP_LOGI(TAG, "stream format: %u Hz, %u ch, %u bit (out %u Hz)",
                 (unsigned)rate, ch, bits, (unsigned)out_rate);
        if (s_format_cb) {
            s_format_cb(out_rate, 2, 16, s_user);
        }
    }
    o->bits = bits;
    o->ch   = ch;
    return ESP_OK;
}

static esp_err_t feed_pcm(out_ctx_t *o, const uint8_t *pcm, size_t bytes)
{
    size_t bps = o->bits / 8;
    if (bps == 0 || o->ch == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t frames_in = bytes / (bps * o->ch);
    if (frames_in == 0) {
        return ESP_OK;
    }

    size_t need = frames_in * 4;
    if (need > o->conv_bytes) {
        bool np = false;
        uint8_t *p = dec_buf_replace(o->conv, o->conv_pool, need, &np);
        if (p == NULL) {
            ESP_LOGE(TAG, "grow convert buffer to %u failed", (unsigned)need);
            return ESP_ERR_NO_MEM;
        }
        o->conv      = p;
        o->conv_bytes = need;
        o->conv_pool  = np;
    }

    size_t got = 0;
    esp_err_t err = pcm_to_s16_stereo(pcm, bytes, o->bits, o->ch,
                                      (int16_t *)o->conv, frames_in, &got);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "pcm convert failed: %s", esp_err_to_name(err));
        return err;
    }

    if (!s_rs_on) {
        if (!write_all(o->conv, got * 4)) {
            return ESP_ERR_INVALID_STATE;
        }
        o->frames += got;
        return ESP_OK;
    }

    if (o->rs_out == NULL) {
        o->rs_out = dec_buf_alloc(RS_MAX_OUT * 2 * sizeof(int16_t), &o->rs_pool);
        if (o->rs_out == NULL) {
            ESP_LOGE(TAG, "no RAM for resampler output");
            return ESP_ERR_NO_MEM;
        }
    }

    size_t off = 0;
    while (off < got && !s_stop) {
        size_t chunk = got - off;
        if (chunk > RS_CHUNK_IN) {
            chunk = RS_CHUNK_IN;
        }
        size_t n = resampler_process(&s_rs, (int16_t *)o->conv + off * 2, chunk,
                                     o->rs_out, RS_MAX_OUT);
        if (n > 0) {
            if (!write_all((uint8_t *)o->rs_out, n * 4)) {
                return ESP_ERR_INVALID_STATE;
            }
            o->frames += n;
        }
        off += chunk;
    }
    return ESP_OK;
}

static void decoder_task(void *arg)
{
    (void)arg;

    esp_audio_simple_dec_handle_t dec = NULL;
    uint8_t *in_buf  = NULL;
    uint8_t *out_buf = NULL;
    size_t   out_cap = APP_DECODE_OUT_BYTES;
    bool     in_pool = false, out_pool = false;

    out_ctx_t ctx = { 0 };
    esp_err_t result = ESP_OK;
    uint32_t  err_count = 0;
    uint32_t  consecutive_err = 0;

    s_rs_on = false;
    s_frames = 0;
    s_errors = 0;

    if (esp_task_wdt_add(NULL) != ESP_OK) {
        ESP_LOGW(TAG, "task WDT subscribe failed (already added?)");
    }

    if (!s_registered) {
        esp_audio_err_t r = esp_audio_dec_register_default();
        if (r != ESP_AUDIO_ERR_OK && r != ESP_AUDIO_ERR_ALREADY_EXIST) {
            ESP_LOGE(TAG, "esp_audio_dec_register_default failed: %d", r);
        } else {
            s_registered = true;
        }
    }
    /* 容器 parser（WAV/M4A/OGG/TS）由 simple decoder 自己的注册表管理，
     * 只注册底层解码器是不够的。 */
    if (!s_simple_registered) {
        esp_audio_err_t r = esp_audio_simple_dec_register_default();
        if (r != ESP_AUDIO_ERR_OK && r != ESP_AUDIO_ERR_ALREADY_EXIST) {
            ESP_LOGE(TAG, "esp_audio_simple_dec_register_default failed: %d", r);
        } else {
            s_simple_registered = true;
        }
    }

    esp_audio_simple_dec_cfg_t cfg = {
        .dec_type      = s_dec_type,
        .dec_cfg       = NULL,
        .cfg_size      = 0,
        .use_frame_dec = false,
    };
    esp_audio_err_t aerr = esp_audio_simple_dec_open(&cfg, &dec);
    if (aerr != ESP_AUDIO_ERR_OK || dec == NULL) {
        ESP_LOGE(TAG, "simple_dec_open(%s) failed: %d",
                 esp_audio_simple_dec_get_name(s_dec_type), aerr);
        result = ESP_FAIL;
        goto done;
    }

    in_buf = dec_buf_alloc(APP_DECODE_IN_BYTES, &in_pool);
    out_buf = dec_buf_alloc(out_cap, &out_pool);
    if (in_buf == NULL || out_buf == NULL) {
        ESP_LOGE(TAG, "decoder buffers alloc failed");
        result = ESP_ERR_NO_MEM;
        goto done;
    }

    ESP_LOGI(TAG, "decoder started (in=%d out=%d)", APP_DECODE_IN_BYTES,
             APP_DECODE_OUT_BYTES);

    size_t pending = 0;   /* in_buf 中尚未被 parser 消费的字节 */

    while (!s_stop) {
        esp_task_wdt_reset();
        if (s_paused) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        /* 关键：把未消费字节保留下来，追加新数据后再交给 parser。
         * 否则跨块/跨页的 OGG 页或大帧永远凑不齐，会被丢弃。 */
        size_t space = APP_DECODE_IN_BYTES - pending;
        if (space > 0) {
            pending += audio_buffer_read(s_mp3, in_buf + pending, space, 100);
        }

        if (pending == 0) {
            if (s_eos) {
                esp_audio_simple_dec_raw_t raw = {
                    .buffer        = in_buf,
                    .len           = 0,
                    .eos           = true,
                    .consumed      = 0,
                    .frame_recover = ESP_AUDIO_SIMPLE_DEC_RECOVERY_NONE,
                };
                /* 持续排空 parser 缓存的包；固定 4 次会把短 OGG 截断。 */
                for (int i = 0; i < 100000 && !s_stop; i++) {
                    esp_task_wdt_reset();
                    esp_audio_simple_dec_out_t frame = {
                        .buffer       = out_buf,
                        .len          = out_cap,
                        .needed_size  = 0,
                        .decoded_size = 0,
                    };
                    aerr = esp_audio_simple_dec_process(dec, &raw, &frame);
                    if (frame.decoded_size > 0) {
                        if (ctx.bits == 0) {
                            ctx.bits = 16; ctx.ch = 2;
                            ctx.in_rate = ctx.out_rate = APP_DEFAULT_SAMPLE_RATE;
                        }
                        esp_err_t e = feed_pcm(&ctx, out_buf, frame.decoded_size);
                        if (e != ESP_OK) { result = e; goto done; }
                    }
                    if (frame.decoded_size == 0) {
                        break;
                    }
                    if (aerr != ESP_AUDIO_ERR_OK && aerr != ESP_AUDIO_ERR_DATA_LACK) {
                        break;
                    }
                }
                ESP_LOGI(TAG, "eos flush done (ret=%d, frames=%u)", aerr,
                         (unsigned)ctx.frames);
                break;
            }
            continue;
        }

        /* 数据块始终 eos=false：eos 只通过最后的空输入 flush 传给 parser。
         * 若把 eos 和尚未消费完的数据一起传，OGG parser 会把当前页当流尾。 */
        esp_audio_simple_dec_raw_t raw = {
            .buffer        = in_buf,
            .len           = pending,
            .eos           = false,
            .consumed      = 0,
            .frame_recover = ESP_AUDIO_SIMPLE_DEC_RECOVERY_NONE,
        };
        bool progressed = false;

        while (raw.len > 0 && !s_stop) {
            esp_audio_simple_dec_out_t frame = {
                .buffer       = out_buf,
                .len          = out_cap,
                .needed_size  = 0,
                .decoded_size = 0,
            };
            aerr = esp_audio_simple_dec_process(dec, &raw, &frame);

            if (aerr == ESP_AUDIO_ERR_OK) {
                consecutive_err = 0;
                if (frame.decoded_size > out_cap) {
                    ESP_LOGE(TAG, "decoder reported %u B > out buffer %u B",
                             (unsigned)frame.decoded_size, (unsigned)out_cap);
                    result = ESP_ERR_INVALID_SIZE;
                    goto done;
                }
                if (frame.decoded_size > 0) {
                    esp_audio_simple_dec_info_t info = { 0 };
                    uint32_t rate = ctx.in_rate ? ctx.in_rate : APP_DEFAULT_SAMPLE_RATE;
                    uint8_t  ch   = ctx.ch ? ctx.ch : 2;
                    uint8_t  bits = ctx.bits ? ctx.bits : 16;
                    if (esp_audio_simple_dec_get_info(dec, &info) == ESP_AUDIO_ERR_OK) {
                        rate = info.sample_rate ? info.sample_rate : rate;
                        ch   = info.channel ? info.channel : ch;
                        bits = info.bits_per_sample ? info.bits_per_sample : bits;
                    }
                    esp_err_t e = config_format(&ctx, rate, ch, bits);
                    if (e != ESP_OK) { result = e; goto done; }
                    e = feed_pcm(&ctx, out_buf, frame.decoded_size);
                    if (e != ESP_OK) { result = e; goto done; }
                    s_frames = ctx.frames;
                }

                if (raw.consumed == 0) {
                    break;
                }
                raw.buffer += raw.consumed;
                raw.len    -= raw.consumed;
                progressed = true;
            } else if (aerr == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                if (frame.needed_size > out_cap) {
                    bool new_pool = false;
                    uint8_t *p = dec_buf_replace(out_buf, out_pool,
                                                 frame.needed_size, &new_pool);
                    if (p == NULL) {
                        ESP_LOGE(TAG, "grow decode out to %u failed",
                                 (unsigned)frame.needed_size);
                        result = ESP_ERR_NO_MEM;
                        goto done;
                    }
                    out_buf = p;
                    out_pool = new_pool;
                    out_cap = frame.needed_size;
                    ESP_LOGI(TAG, "decode out grown to %u B", (unsigned)out_cap);
                    progressed = true;
                } else {
                    break;
                }
            } else if (aerr == ESP_AUDIO_ERR_DATA_LACK) {
                break;
            } else {
                err_count++;
                s_errors = err_count;
                consecutive_err++;
                ESP_LOGW(TAG, "decode error %d (consecutive=%u, consumed=%u)",
                         aerr, (unsigned)consecutive_err, (unsigned)raw.consumed);
                if (raw.consumed > 0) {
                    raw.buffer += raw.consumed;
                    raw.len    -= raw.consumed;
                } else if (raw.len > 0) {
                    raw.buffer += 1;
                    raw.len    -= 1;
                } else {
                    break;
                }
                progressed = true;
                if (consecutive_err >= APP_DECODE_MAX_CONSECUTIVE_ERR) {
                    ESP_LOGE(TAG, "too many consecutive decode errors, abort song");
                    result = ESP_FAIL;
                    goto done;
                }
            }
        }

        pending = raw.len;
        if (pending > 0 && raw.buffer != in_buf) {
            memmove(in_buf, raw.buffer, pending);
        }
        if (s_eos && pending > 0 && !progressed) {
            ESP_LOGW(TAG, "eos with %u pending bytes unread, dropping",
                     (unsigned)pending);
            pending = 0;
        }
        if (pending == APP_DECODE_IN_BYTES && !progressed) {
            ESP_LOGW(TAG, "decoder input stalled with full buffer, drop 1 byte");
            memmove(in_buf, in_buf + 1, pending - 1);
            pending--;
        }
    }

done:
    if (dec != NULL) {
        esp_audio_simple_dec_close(dec);
    }
    if (in_buf) {
        if (in_pool) mem_pool_free_bytes(in_buf);
        else         heap_caps_free(in_buf);
    }
    if (out_buf) {
        if (out_pool) mem_pool_free_bytes(out_buf);
        else          heap_caps_free(out_buf);
    }
    if (ctx.conv) {
        if (ctx.conv_pool) mem_pool_free_bytes(ctx.conv);
        else               heap_caps_free(ctx.conv);
    }
    if (ctx.rs_out) {
        if (ctx.rs_pool) mem_pool_free_bytes(ctx.rs_out);
        else            heap_caps_free(ctx.rs_out);
    }

    ESP_LOGI(TAG, "decoder stopped: result=%s, frames=%u, errors=%u",
             esp_err_to_name(result), (unsigned)ctx.frames, (unsigned)err_count);

    esp_task_wdt_delete(NULL);
    s_frames = ctx.frames;
    s_running = false;
    if (s_done_cb && !s_stop) {
        s_done_cb(result, ctx.frames, s_user);
    }
    vTaskDelete(NULL);
}

esp_err_t mp3_decoder_start(audio_buffer_t mp3, audio_buffer_t pcm,
                            esp_audio_simple_dec_type_t dec_type,
                            mp3_decoder_format_cb_t format_cb,
                            mp3_decoder_done_cb_t done_cb, void *user)
{
    if (mp3 == NULL || pcm == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_running) {
        return ESP_ERR_INVALID_STATE;
    }

    s_dec_type  = dec_type;
    s_mp3       = mp3;
    s_pcm       = pcm;
    s_format_cb = format_cb;
    s_done_cb   = done_cb;
    s_user      = user;
    s_stop      = false;
    s_paused    = false;
    s_eos       = false;
    s_frames    = 0;
    s_errors    = 0;

    s_running = true;
    BaseType_t ok = xTaskCreatePinnedToCore(decoder_task, "mp3_dec",
                                            APP_STACK_DECODE, NULL, APP_PRIO_DECODE,
                                            &s_task, APP_CORE_1);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "create decoder task failed");
        s_running = false;
        s_task    = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t mp3_decoder_stop(void)
{
    s_stop = true;
    if (s_task != NULL) {
        for (int i = 0; i < 300 && s_running; i++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (s_running) {
            ESP_LOGW(TAG, "decoder task did not exit in time");
        }
        s_task = NULL;
    }
    return ESP_OK;
}

void mp3_decoder_set_eos(bool eos)
{
    s_eos = eos;
}

void mp3_decoder_set_paused(bool paused)
{
    s_paused = paused;
}

bool     mp3_decoder_is_running(void) { return s_running; }
uint32_t mp3_decoder_frames(void)     { return s_frames; }
uint32_t mp3_decoder_errors(void)     { return s_errors; }
