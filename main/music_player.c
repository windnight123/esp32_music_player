/*
 * music_player.c - 播放器状态机
 *
 * 线程模型：
 *   - 本文件的 player_task 独占“切歌/暂停/停止”等控制流；
 *   - HTTP / 解码 / I2S 三个任务通过回调只往队列里投事件，绝不阻塞；
 *   - 每首歌有一个递增的 generation，回调携带启动时的 generation，
 *     播放器丢弃旧代回调，避免切歌瞬间的迟到事件把新歌停掉。
 */
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "cJSON.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_task_wdt.h"

#include "app_config.h"
#include "mem_pool.h"
#include "audio_buffer.h"
#include "audio_proc.h"
#include "audio_i2s.h"
#include "mp3_decoder.h"
#include "music_http.h"
#include "music_player.h"
#include "player_error.h"
#include "server_health.h"
#include "settings.h"
#include "wifi_manager.h"

static const char *TAG = "player";

typedef struct {
    char     name[APP_SONG_NAME_MAX];
    char     url[APP_SONG_URL_MAX];
    uint32_t size;
} song_t;

typedef enum {
    MSG_START = 0,
    MSG_PLAY_INDEX,
    MSG_PAUSE,
    MSG_RESUME,
    MSG_STOP,
    MSG_NEXT,
    MSG_PREV,
    MSG_REFRESH,
    MSG_HTTP_DONE,
    MSG_DECODE_DONE,
    MSG_PLAYBACK_DONE,
    MSG_SERVER_ONLINE,
    MSG_SEEK,
    MSG_RESUME_LAST,
} player_msg_type_t;

typedef struct {
    uint8_t  type;
    int32_t  arg;
    int32_t  arg2;
    uint32_t gen;
} player_msg_t;

static QueueHandle_t     s_q;
static TaskHandle_t      s_task;
static SemaphoreHandle_t s_lock;
static bool              s_task_started;

static audio_buffer_t s_mp3;
static audio_buffer_t s_pcm;
static uint8_t       *s_prefix_buf;   /* WAV/FLAC 续播头临时缓冲（PSRAM） */

static song_t s_songs[APP_PLAYLIST_MAX];
static int    s_count;
static int    s_index = -1;          /* 0-based */
static size_t s_pause_offset;        /* 暂停时记录，继续用 Range 续流 */

static volatile uint32_t      s_gen;
static volatile player_state_t s_state = PLAYER_STATE_IDLE;
static uint32_t               s_autonext_errors;
static int                    s_stream_retries;
static bool                   s_server_hold;

static bool     s_have_saved_pos;
static int      s_saved_index;
static size_t   s_saved_offset;
static char     s_saved_url[APP_SONG_URL_MAX];
static int      s_resume_index = -1;
static size_t   s_resume_offset;
static bool     s_resume_available;
static TickType_t s_last_pos_save;

/* ---------------- 小工具 ---------------- */

static esp_err_t post_msg(uint8_t type, int32_t arg, int32_t arg2, uint32_t gen)
{
    if (s_q == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    player_msg_t m = {
        .type = type,
        .arg  = arg,
        .arg2 = arg2,
        .gen  = gen,
    };
    if (xQueueSend(s_q, &m, 0) != pdTRUE) {
        ESP_LOGW(TAG, "event queue full, drop type=%u", type);
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

static void copy_string(char *dst, size_t cap, const char *src)
{
    if (cap == 0) {
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static bool codec_is_seekable(const char *name)
{
    const char *dot = name ? strrchr(name, '.') : NULL;
    if (dot == NULL) {
        return false;
    }
    return strcasecmp(dot, ".mp3") == 0 ||
           strcasecmp(dot, ".wav") == 0 ||
           strcasecmp(dot, ".flac") == 0;
}

/* WAV/FLAC 从中间字节重开时必须先补容器头 */
static bool codec_needs_prefix(const char *name)
{
    const char *dot = name ? strrchr(name, '.') : NULL;
    if (dot == NULL) {
        return false;
    }
    return strcasecmp(dot, ".wav") == 0 || strcasecmp(dot, ".flac") == 0;
}

static esp_audio_simple_dec_type_t codec_type_for_name(const char *name)
{
    const char *dot = name ? strrchr(name, '.') : NULL;
    if (dot == NULL) {
        return ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    }
    if (strcasecmp(dot, ".flac") == 0) {
        return ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC;
    }
    if (strcasecmp(dot, ".aac") == 0) {
        return ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
    }
    if (strcasecmp(dot, ".m4a") == 0) {
        return ESP_AUDIO_SIMPLE_DEC_TYPE_M4A;
    }
    if (strcasecmp(dot, ".ogg") == 0) {
        return ESP_AUDIO_SIMPLE_DEC_TYPE_OGG;
    }
    if (strcasecmp(dot, ".wav") == 0) {
        return ESP_AUDIO_SIMPLE_DEC_TYPE_WAV;
    }
    return ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
}

static void build_stream_url(const song_t *s, char *out, size_t out_size)
{
    if (strncmp(s->url, "http://", 7) == 0 || strncmp(s->url, "https://", 8) == 0) {
        snprintf(out, out_size, "%s", s->url);
    } else {
        snprintf(out, out_size, "http://%s:%d%s", APP_MUSIC_SERVER_HOST,
                 APP_MUSIC_SERVER_PORT, s->url);
    }
}

/* ---------------- 三个任务的回调（只投事件） ---------------- */

static void on_http_done(esp_err_t result, int http_status, size_t bytes, void *user)
{
    uint32_t gen = (uint32_t)(uintptr_t)user;
    ESP_LOGI(TAG, "HTTP done: %s, status=%d, %u B", esp_err_to_name(result),
             http_status, (unsigned)bytes);
    post_msg(MSG_HTTP_DONE, (int32_t)result, http_status, gen);
}

static void on_format(uint32_t sample_rate, uint8_t channels, uint8_t bits, void *user)
{
    (void)user;
    (void)bits;
    esp_err_t err = audio_i2s_request_format(sample_rate, channels);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "request I2S format %u/%u failed: %s", (unsigned)sample_rate,
                 channels, esp_err_to_name(err));
    }
    if (s_state == PLAYER_STATE_BUFFERING) {
        s_state = PLAYER_STATE_PLAYING;
    }
}

static void on_decode_done(esp_err_t result, uint32_t frames, void *user)
{
    uint32_t gen = (uint32_t)(uintptr_t)user;
    ESP_LOGI(TAG, "decode done: %s, frames=%u", esp_err_to_name(result),
             (unsigned)frames);
    post_msg(MSG_DECODE_DONE, (int32_t)result, (int32_t)frames, gen);
}

static void on_playback_done(void *user)
{
    uint32_t gen = (uint32_t)(uintptr_t)user;
    ESP_LOGI(TAG, "playback done");
    post_msg(MSG_PLAYBACK_DONE, 0, 0, gen);
}

/* ---------------- 播放流水线 ---------------- */

static void stop_pipeline(void)
{
    if (s_state == PLAYER_STATE_PLAYING || s_state == PLAYER_STATE_BUFFERING) {
        audio_i2s_fade_out(APP_FADE_MS);
        vTaskDelay(pdMS_TO_TICKS(APP_FADE_MS + 20));
    }
    s_state = PLAYER_STATE_STOPPING;

    music_http_stop();
    esp_task_wdt_reset();
    mp3_decoder_stop();
    esp_task_wdt_reset();
    audio_i2s_stop();
    esp_task_wdt_reset();

    if (s_pcm) {
        audio_buffer_flush(s_pcm);
    }
    if (s_mp3) {
        audio_buffer_flush(s_mp3);
    }
    audio_i2s_set_eos(false);
    audio_i2s_set_paused(false);
    mp3_decoder_set_paused(false);
}

static void fail_player(player_error_code_t code, int detail, const char *source);

static void auto_next(bool ok)
{
    if (s_count <= 0) {
        s_state = PLAYER_STATE_IDLE;
        return;
    }
    if (!ok) {
        s_autonext_errors++;
        if (s_autonext_errors >= 3 || s_count == 1) {
            ESP_LOGE(TAG, "playback failed %u times, stop", (unsigned)s_autonext_errors);
            fail_player(PLAYER_ERROR_AUDIO, (int)s_autonext_errors, "auto_next");
            return;
        }
    } else {
        s_autonext_errors = 0;
    }

    int next = (s_index + 1) % s_count;
    ESP_LOGI(TAG, "auto next -> #%d (%s)", next + 1, s_songs[next].name);
    post_msg(MSG_PLAY_INDEX, next + 1, 0, s_gen);
}

static void fail_player(player_error_code_t code, int detail, const char *source)
{
    player_error_set(code, detail, source);
    s_state = PLAYER_STATE_ERROR;
}

static esp_err_t start_song_at(int index, size_t offset)
{
    if (index < 0 || index >= s_count) {
        return ESP_ERR_INVALID_ARG;
    }

    player_error_clear();
    stop_pipeline();

    /* 服务器已离线：不启动 HTTP，直接保留位置等待恢复 */
    if (server_health_get() == SERVER_STATE_OFFLINE) {
        s_gen++;
        s_index = index;
        s_pause_offset = offset;
        s_server_hold = true;
        player_error_set(PLAYER_ERROR_SERVER, 0, "server");
        s_state = PLAYER_STATE_PAUSED;
        ESP_LOGW(TAG, "server offline, deferred play #%d at offset=%u",
                 index + 1, (unsigned)offset);
        return ESP_OK;
    }

    s_pause_offset = 0;

    s_index = index;
    s_last_pos_save = xTaskGetTickCount();
    uint32_t gen = ++s_gen;
    void *gen_ptr = (void *)(uintptr_t)gen;

    char url[APP_SONG_URL_MAX + 64];
    build_stream_url(&s_songs[index], url, sizeof(url));

    /* WAV/FLAC 续播：先取容器头，再把它与 Range 数据拼成可解码的流 */
    size_t         http_offset = offset;
    const uint8_t *prefix      = NULL;
    size_t         prefix_len  = 0;
    if (offset > 0 && codec_needs_prefix(s_songs[index].name)) {
        esp_task_wdt_reset();
        size_t got = 0;
        esp_err_t perr = (s_prefix_buf != NULL)
            ? music_http_fetch_prefix(url, s_prefix_buf, APP_CONTAINER_PREFIX_MAX, &got)
            : ESP_ERR_NO_MEM;
        ESP_LOGI(TAG, "container prefix: fetch=%s got=%u", esp_err_to_name(perr),
                 (unsigned)got);

        bool ok = false;
        if (perr == ESP_OK) {
            container_info_t ci;
            esp_err_t cerr = container_prefix_parse(s_prefix_buf, got, &ci);
            ESP_LOGI(TAG, "container prefix: parse=%s type=%d len=%u data=%u",
                     esp_err_to_name(cerr), (int)ci.type, (unsigned)ci.prefix_len,
                     (unsigned)ci.data_offset);
            if (cerr == ESP_OK) {
                size_t out_len = 0;
                size_t start   = offset;
                esp_err_t berr = container_prefix_build_resume(&ci, s_prefix_buf, got,
                                                  s_songs[index].size, offset,
                                                  s_prefix_buf, APP_CONTAINER_PREFIX_MAX,
                                                  &out_len, &start);
                ESP_LOGI(TAG, "container prefix: build=%s out=%u start=%u",
                         esp_err_to_name(berr), (unsigned)out_len, (unsigned)start);
                if (berr == ESP_OK && out_len > 0) {
                    prefix      = s_prefix_buf;
                    prefix_len  = out_len;
                    http_offset = start;
                    ok          = true;
                }
            }
        }
        if (!ok) {
            ESP_LOGW(TAG, "container prefix unavailable, restart from beginning");
            http_offset = 0;
        }
    }

    ESP_LOGI(TAG, "=== play #%d/%d: %s", index + 1, s_count, s_songs[index].name);
    if (http_offset > 0) {
        ESP_LOGI(TAG, "    url: %s, offset=%u%s", url, (unsigned)http_offset,
                 prefix_len ? " (+container header)" : "");
    } else {
        ESP_LOGI(TAG, "    url: %s", url);
    }

    s_state = PLAYER_STATE_BUFFERING;

    esp_err_t err = audio_i2s_start(s_pcm, APP_DEFAULT_SAMPLE_RATE,
                                    on_playback_done, gen_ptr);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "audio_i2s_start failed: %s", esp_err_to_name(err));
        fail_player(PLAYER_ERROR_AUDIO, (int)err, "i2s");
        return err;
    }
    audio_i2s_fade_in(APP_FADE_MS);

    esp_audio_simple_dec_type_t dec_type = codec_type_for_name(s_songs[index].name);
    ESP_LOGI(TAG, "    codec: %s", esp_audio_simple_dec_get_name(dec_type));

    err = mp3_decoder_start(s_mp3, s_pcm, dec_type,
                            on_format, on_decode_done, gen_ptr);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mp3_decoder_start failed: %s", esp_err_to_name(err));
        stop_pipeline();
        fail_player(PLAYER_ERROR_DECODE, (int)err, "decoder");
        return err;
    }
    mp3_decoder_set_eos(false);

    err = music_http_start_ex(url, s_mp3, s_songs[index].size, http_offset,
                              prefix, prefix_len, on_http_done, gen_ptr);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "music_http_start failed: %s", esp_err_to_name(err));
        stop_pipeline();
        fail_player(PLAYER_ERROR_HTTP, (int)err, "http_start");
        return err;
    }

    return ESP_OK;
}

static esp_err_t start_song(int index)
{
    /* 正常选曲/自动下一首：清空流重试计数与错误 */
    player_error_clear();
    s_stream_retries = 0;
    s_server_hold = false;
    s_resume_available = false;
    return start_song_at(index, 0);
}

/* ---------------- 歌曲列表 ---------------- */

static void save_current_position(void)
{
    if (s_index < 0 || s_count <= 0) {
        return;
    }
    size_t pos = 0;
    if (codec_is_seekable(s_songs[s_index].name)) {
        pos = music_player_position_bytes();
        if (pos > s_songs[s_index].size) {
            pos = s_songs[s_index].size;
        }
    }
    settings_save_position(s_index, pos, s_songs[s_index].url);
}

static void match_saved_position(void)
{
    if (!s_have_saved_pos || s_state != PLAYER_STATE_IDLE || s_count <= 0) {
        return;
    }
    for (int i = 0; i < s_count; i++) {
        if (strcmp(s_songs[i].url, s_saved_url) == 0) {
            size_t off = s_saved_offset;
            if (off >= s_songs[i].size) {
                off = s_songs[i].size ? s_songs[i].size - 1 : 0;
            }
            s_resume_index    = i;
            s_resume_offset   = off;
            s_resume_available = true;
            ESP_LOGI(TAG, "resume available: #%d %s at %u B",
                     i + 1, s_songs[i].name, (unsigned)off);
            return;
        }
    }
    ESP_LOGW(TAG, "saved song not in playlist anymore, clearing resume");
    settings_clear_position();
    s_have_saved_pos    = false;
    s_resume_available  = false;
}

static esp_err_t fetch_playlist(void)
{
    char url[160];
    snprintf(url, sizeof(url), "http://%s:%d%s", APP_MUSIC_SERVER_HOST,
             APP_MUSIC_SERVER_PORT, APP_MUSIC_API_PATH);

    char *json = heap_caps_malloc(APP_PLAYLIST_JSON_MAX,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (json == NULL) {
        json = heap_caps_malloc(APP_PLAYLIST_JSON_MAX,
                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (json == NULL) {
        ESP_LOGE(TAG, "no memory for playlist JSON (%d B)", APP_PLAYLIST_JSON_MAX);
        return ESP_ERR_NO_MEM;
    }

    size_t len = 0;
    esp_err_t err = music_http_get_text(url, json, APP_PLAYLIST_JSON_MAX, &len);
    if (err != ESP_OK) {
        heap_caps_free(json);
        return err;
    }

    cJSON *root = cJSON_Parse(json);
    heap_caps_free(json);
    if (root == NULL) {
        ESP_LOGE(TAG, "playlist JSON parse failed");
        return ESP_ERR_INVALID_RESPONSE;
    }

    cJSON *songs = root;
    if (cJSON_IsObject(root)) {
        songs = cJSON_GetObjectItemCaseSensitive(root, "songs");
    }
    if (!cJSON_IsArray(songs)) {
        ESP_LOGE(TAG, "playlist JSON has no \"songs\" array");
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }

    /* 临时歌曲表不能放栈上：64 × sizeof(song_t) ≈ 25 KB，会直接写穿
     * player 任务栈并破坏 FreeRTOS 堆/延时链表（本工程实测崩溃根因）。 */
    song_t *tmp = heap_caps_malloc(sizeof(song_t) * APP_PLAYLIST_MAX,
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (tmp == NULL) {
        tmp = heap_caps_malloc(sizeof(song_t) * APP_PLAYLIST_MAX,
                               MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (tmp == NULL) {
        ESP_LOGE(TAG, "no memory for playlist temp table (%u B)",
                 (unsigned)(sizeof(song_t) * APP_PLAYLIST_MAX));
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    int    n = 0;
    cJSON *it = NULL;
    cJSON_ArrayForEach(it, songs) {
        if (n >= APP_PLAYLIST_MAX) {
            ESP_LOGW(TAG, "playlist truncated at %d songs", APP_PLAYLIST_MAX);
            break;
        }
        cJSON *ju = cJSON_GetObjectItemCaseSensitive(it, "url");
        cJSON *jn = cJSON_GetObjectItemCaseSensitive(it, "name");
        cJSON *js = cJSON_GetObjectItemCaseSensitive(it, "size");
        if (!cJSON_IsString(ju) || ju->valuestring == NULL) {
            continue;
        }
        memset(&tmp[n], 0, sizeof(tmp[n]));
        copy_string(tmp[n].url, sizeof(tmp[n].url), ju->valuestring);
        if (cJSON_IsString(jn) && jn->valuestring != NULL) {
            copy_string(tmp[n].name, sizeof(tmp[n].name), jn->valuestring);
        } else {
            const char *slash = strrchr(tmp[n].url, '/');
            copy_string(tmp[n].name, sizeof(tmp[n].name),
                        slash ? slash + 1 : tmp[n].url);
        }
        if (cJSON_IsNumber(js)) {
            tmp[n].size = (uint32_t)js->valuedouble;
        }
        n++;
    }
    cJSON_Delete(root);

    if (n == 0) {
        ESP_LOGE(TAG, "playlist is empty (server dir has no mp3?)");
        heap_caps_free(tmp);
        return ESP_ERR_NOT_FOUND;
    }

    /* 记录刷新前的当前曲目（按 URL），刷新后尽量保持同一首 */
    char cur_url[APP_SONG_URL_MAX] = {0};
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_index >= 0 && s_index < s_count) {
        copy_string(cur_url, sizeof(cur_url), s_songs[s_index].url);
    }
    xSemaphoreGive(s_lock);

    int new_index = -1;
    if (cur_url[0] != '\0') {
        for (int i = 0; i < n; i++) {
            if (strcmp(tmp[i].url, cur_url) == 0) {
                new_index = i;
                break;
            }
        }
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(s_songs, tmp, sizeof(song_t) * (size_t)n);
    s_count = n;
    if (new_index >= 0) {
        s_index = new_index;
    } else if (s_index >= s_count) {
        s_index = s_count - 1;
    }
    xSemaphoreGive(s_lock);

    match_saved_position();

    ESP_LOGI(TAG, "playlist loaded: %d song(s)", n);
    for (int i = 0; i < n; i++) {
        ESP_LOGI(TAG, "  %d. %s (%u B)", i + 1, tmp[i].name, (unsigned)tmp[i].size);
    }
    heap_caps_free(tmp);
    mem_pool_dump();
    return ESP_OK;
}

/* ---------------- 播放器任务 ---------------- */

static void player_task(void *arg)
{
    (void)arg;
    if (esp_task_wdt_add(NULL) != ESP_OK) {
        ESP_LOGW(TAG, "player WDT subscribe failed");
    }
    ESP_LOGI(TAG, "player task started");

    for (;;) {
        esp_task_wdt_reset();
        player_msg_t m;
        if (xQueueReceive(s_q, &m, pdMS_TO_TICKS(1000)) != pdTRUE) {
            if (s_state == PLAYER_STATE_PLAYING) {
                TickType_t now = xTaskGetTickCount();
                if (now - s_last_pos_save >= pdMS_TO_TICKS(60000)) {
                    save_current_position();
                    s_last_pos_save = now;
                }
            }
            continue;
        }

        switch (m.type) {
        case MSG_START: {
            ESP_LOGI(TAG, "MSG_START: playlist count=%d", s_count);
            int retry = 0;
            while (s_count == 0 && retry < 3) {
                if (fetch_playlist() == ESP_OK) {
                    break;
                }
                retry++;
                ESP_LOGW(TAG, "fetch playlist failed, retry %d/3 in 1 s", retry);
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
            if (s_count > 0) {
                start_song(0);
            } else {
                fail_player(PLAYER_ERROR_SERVER, 0, "playlist");
                ESP_LOGE(TAG, "no playlist, check server %s:%d and Wi-Fi",
                         APP_MUSIC_SERVER_HOST, APP_MUSIC_SERVER_PORT);
            }
            break;
        }

        case MSG_PLAY_INDEX:
            if (m.arg >= 1 && m.arg <= s_count) {
                start_song(m.arg - 1);
            } else {
                ESP_LOGW(TAG, "song index %d out of range (1..%d)", (int)m.arg, s_count);
            }
            break;

        case MSG_PAUSE:
            if (s_state == PLAYER_STATE_PLAYING || s_state == PLAYER_STATE_BUFFERING) {
                /* 先估算已消费到的字节位置，再彻底停流；
                 * 不把 HTTP 连接挂着，避免缓冲满后 read 超时把整首判失败。 */
                size_t received = music_http_bytes_received();
                size_t unread   = music_player_mp3_available();
                size_t offset   = received > unread ? received - unread : 0;
                if (offset > 8192) {
                    offset -= 8192;   /* 回退一点，避开半帧/解码器内部缓存 */
                } else {
                    offset = 0;
                }
                if (s_index >= 0 && offset >= s_songs[s_index].size) {
                    offset = 0;
                }
                if (s_index >= 0 && !codec_is_seekable(s_songs[s_index].name)) {
                    offset = 0;   /* 非 MP3 无法从任意字节可靠续播 */
                }
                ESP_LOGI(TAG, "pausing at offset=%u (recv=%u unread=%u)",
                         (unsigned)offset, (unsigned)received, (unsigned)unread);
                s_pause_offset = offset;
                if (s_index >= 0) {
                    settings_save_position(s_index, offset, s_songs[s_index].url);
                }
                stop_pipeline();
                s_state = PLAYER_STATE_PAUSED;
                ESP_LOGI(TAG, "paused");
            }
            break;

        case MSG_RESUME:
            if (s_state == PLAYER_STATE_PAUSED) {
                s_server_hold = false;
                player_error_clear();
                size_t offset = s_pause_offset;
                s_pause_offset = 0;
                ESP_LOGI(TAG, "resuming at offset=%u", (unsigned)offset);
                if (start_song_at(s_index, offset) != ESP_OK) {
                    fail_player(PLAYER_ERROR_HTTP, 0, "resume");
                }
            }
            break;

        case MSG_STOP:
            player_error_clear();
            if (s_index >= 0) {
                save_current_position();
            }
            s_pause_offset = 0;
            s_server_hold = false;
            stop_pipeline();
            s_state = PLAYER_STATE_IDLE;
            ESP_LOGI(TAG, "stopped");
            break;

        case MSG_NEXT:
            if (s_count > 0) {
                start_song((s_index + 1) % s_count);
            }
            break;

        case MSG_PREV:
            if (s_count > 0) {
                start_song((s_index - 1 + s_count) % s_count);
            }
            break;

        case MSG_REFRESH:
            fetch_playlist();
            break;

        case MSG_HTTP_DONE:
            if (m.gen != s_gen) {
                break;  /* 旧歌的迟到事件 */
            }
            if (m.arg == ESP_OK) {
                mp3_decoder_set_eos(true);
            } else {
                /* 统一按“已消费位置”估算，供重试/服务器离线保留 */
                size_t received = music_http_bytes_received();
                size_t unread   = music_player_mp3_available();
                size_t offset   = received > unread ? received - unread : 0;
                if (offset > 8192) {
                    offset -= 8192;
                } else {
                    offset = 0;
                }
                if (!codec_is_seekable(s_songs[s_index].name)) {
                    offset = 0;   /* 非 MP3 只能从头重试 */
                }

                if (s_stream_retries < 2 && s_index >= 0 &&
                    offset < s_songs[s_index].size) {
                    s_stream_retries++;
                    ESP_LOGW(TAG, "HTTP failed at %u B, retry %d/2 from offset=%u",
                             (unsigned)received, s_stream_retries, (unsigned)offset);
                    if (start_song_at(s_index, offset) != ESP_OK) {
                        stop_pipeline();
                        fail_player(PLAYER_ERROR_HTTP, 0, "retry");
                        auto_next(false);
                    }
                } else if (server_health_get() == SERVER_STATE_OFFLINE &&
                           s_index >= 0 && offset < s_songs[s_index].size) {
                    /* 服务器离线：保留位置、不 auto-next；恢复后从 offset 续播 */
                    s_server_hold = true;
                    s_pause_offset = offset;
                    player_error_set(PLAYER_ERROR_SERVER, 0, "server");
                    stop_pipeline();
                    s_state = PLAYER_STATE_PAUSED;
                    ESP_LOGW(TAG, "server offline, hold at offset=%u",
                             (unsigned)offset);
                } else {
                    ESP_LOGE(TAG, "HTTP failed (%s, status=%d), skip this song",
                             esp_err_to_name((esp_err_t)m.arg), (int)m.arg2);
                    stop_pipeline();
                    fail_player(PLAYER_ERROR_HTTP, (int)m.arg2, "stream");
                    auto_next(false);
                }
            }
            break;

        case MSG_DECODE_DONE:
            if (m.gen != s_gen) {
                break;
            }
            if (m.arg == ESP_OK) {
                audio_i2s_set_eos(true);
            } else {
                ESP_LOGE(TAG, "decode failed (%s), skip this song",
                         esp_err_to_name((esp_err_t)m.arg));
                stop_pipeline();
                fail_player(PLAYER_ERROR_DECODE, (int)m.arg, "decoder");
                auto_next(false);
            }
            break;

        case MSG_PLAYBACK_DONE:
            if (m.gen != s_gen) {
                break;
            }
            stop_pipeline();
            s_autonext_errors = 0;
            auto_next(true);
            break;

        case MSG_SERVER_ONLINE:
            if (s_server_hold && s_state == PLAYER_STATE_PAUSED && s_index >= 0) {
                size_t offset = s_pause_offset;
                s_server_hold = false;
                ESP_LOGI(TAG, "server online, resuming from offset=%u",
                         (unsigned)offset);
                if (start_song_at(s_index, offset) != ESP_OK) {
                    stop_pipeline();
                    fail_player(PLAYER_ERROR_HTTP, 0, "server_resume");
                }
            }
            break;

        case MSG_SEEK:
            if (s_index >= 0 && s_count > 0) {
                size_t target = (uint32_t)m.arg;
                if (target >= s_songs[s_index].size) {
                    target = s_songs[s_index].size ? s_songs[s_index].size - 1 : 0;
                }
                if (s_state == PLAYER_STATE_PLAYING ||
                    s_state == PLAYER_STATE_BUFFERING) {
                    ESP_LOGI(TAG, "seek to %u B", (unsigned)target);
                    start_song_at(s_index, target);
                } else if (s_state == PLAYER_STATE_PAUSED) {
                    s_pause_offset = target;
                    settings_save_position(s_index, target, s_songs[s_index].url);
                    ESP_LOGI(TAG, "seek (paused) to %u B", (unsigned)target);
                }
            }
            break;

        case MSG_RESUME_LAST:
            if (s_resume_available && s_resume_index >= 0 &&
                s_resume_index < s_count) {
                int    idx = s_resume_index;
                size_t off = s_resume_offset;
                s_resume_available = false;
                ESP_LOGI(TAG, "resume last: #%d offset=%u", idx + 1,
                         (unsigned)off);
                if (start_song_at(idx, off) != ESP_OK) {
                    fail_player(PLAYER_ERROR_HTTP, 0, "resume_last");
                }
            }
            break;

        default:
            break;
        }
    }
}

/* ---------------- 对外接口 ---------------- */

esp_err_t music_player_init(void)
{
    if (s_q != NULL) {
        return ESP_OK;
    }

    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_q = xQueueCreate(16, sizeof(player_msg_t));
    if (s_q == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = audio_buffer_create(&s_mp3, APP_MP3_RING_BYTES, "mp3_ring");
    if (err != ESP_OK) {
        return err;
    }
    err = audio_buffer_create(&s_pcm, APP_PCM_RING_BYTES, "pcm_ring");
    if (err != ESP_OK) {
        return err;
    }
    err = audio_i2s_init();
    if (err != ESP_OK) {
        return err;
    }

    s_prefix_buf = heap_caps_malloc(APP_CONTAINER_PREFIX_MAX,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_prefix_buf == NULL) {
        s_prefix_buf = heap_caps_malloc(APP_CONTAINER_PREFIX_MAX,
                                        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (s_prefix_buf == NULL) {
        ESP_LOGW(TAG, "no RAM for container prefix buffer");
    }

    ESP_LOGI(TAG, "player initialized");

    settings_position_t saved;
    if (settings_load_position(&saved) == ESP_OK) {
        s_saved_index  = saved.index;
        s_saved_offset = saved.offset;
        copy_string(s_saved_url, sizeof(s_saved_url), saved.url);
        s_have_saved_pos = true;
        ESP_LOGI(TAG, "saved position: #%d offset=%u", saved.index + 1,
                 (unsigned)saved.offset);
    }
    return ESP_OK;
}

static esp_err_t ensure_player_task(void)
{
    if (s_q == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_task_started) {
        BaseType_t ok = xTaskCreatePinnedToCore(player_task, "player",
                                                APP_STACK_PLAYER, NULL,
                                                APP_PRIO_PLAYER, &s_task,
                                                APP_CORE_0);
        if (ok != pdPASS) {
            ESP_LOGE(TAG, "create player task failed");
            return ESP_ERR_NO_MEM;
        }
        s_task_started = true;
    }
    return ESP_OK;
}

esp_err_t music_player_start(void)
{
    esp_err_t err = ensure_player_task();
    if (err != ESP_OK) {
        return err;
    }
    return post_msg(MSG_START, 0, 0, s_gen);
}

esp_err_t music_player_start_idle(void)
{
    esp_err_t err = ensure_player_task();
    if (err != ESP_OK) {
        return err;
    }
    /* 只拉列表，不进入 start_song；状态保持 IDLE */
    return post_msg(MSG_REFRESH, 0, 0, s_gen);
}

esp_err_t music_player_play_index(int index)
{
    return post_msg(MSG_PLAY_INDEX, index, 0, s_gen);
}

esp_err_t music_player_pause(void)  { return post_msg(MSG_PAUSE, 0, 0, s_gen); }
esp_err_t music_player_resume(void) { return post_msg(MSG_RESUME, 0, 0, s_gen); }
esp_err_t music_player_stop(void)   { return post_msg(MSG_STOP, 0, 0, s_gen); }
esp_err_t music_player_next(void)   { return post_msg(MSG_NEXT, 0, 0, s_gen); }
esp_err_t music_player_prev(void)   { return post_msg(MSG_PREV, 0, 0, s_gen); }
esp_err_t music_player_refresh_playlist(void)
{
    return post_msg(MSG_REFRESH, 0, 0, s_gen);
}

void music_player_on_server_online(void)
{
    player_error_clear();
    if (s_server_hold) {
        post_msg(MSG_SERVER_ONLINE, 0, 0, s_gen);
    } else if (s_count == 0) {
        /* 启动时服务器恰好离线：恢复在线后只刷新列表，不自动播放 */
        post_msg(MSG_REFRESH, 0, 0, s_gen);
    }
}

void music_player_on_server_offline(void)
{
    ESP_LOGW(TAG, "server offline notified");
    player_error_set(PLAYER_ERROR_SERVER, 0, "server");
}

esp_err_t music_player_seek_bytes(size_t offset)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int    idx  = s_index;
    size_t size = (idx >= 0 && idx < s_count) ? s_songs[idx].size : 0;
    bool   seekable = (idx >= 0 && idx < s_count) &&
                      codec_is_seekable(s_songs[idx].name);
    xSemaphoreGive(s_lock);
    if (size == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!seekable) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (offset >= size) {
        offset = size - 1;
    }
    return post_msg(MSG_SEEK, (int32_t)offset, 0, s_gen);
}

bool music_player_seek_supported(void)
{
    if (s_lock == NULL) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = s_index >= 0 && s_index < s_count &&
              codec_is_seekable(s_songs[s_index].name);
    xSemaphoreGive(s_lock);
    return ok;
}

esp_err_t music_player_seek_ratio(double ratio)
{
    if (ratio < 0.0) {
        ratio = 0.0;
    } else if (ratio > 1.0) {
        ratio = 1.0;
    }
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int    idx  = s_index;
    size_t size = (idx >= 0 && idx < s_count) ? s_songs[idx].size : 0;
    xSemaphoreGive(s_lock);
    if (size == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    size_t offset = (size_t)(ratio * (double)(size - 1));
    return music_player_seek_bytes(offset);
}

bool music_player_has_resume(void)
{
    return s_resume_available;
}

esp_err_t music_player_resume_last(void)
{
    if (!s_resume_available) {
        return ESP_ERR_NOT_FOUND;
    }
    return post_msg(MSG_RESUME_LAST, 0, 0, s_gen);
}

const char *music_player_resume_name(void)
{
    if (!s_resume_available || s_resume_index < 0 || s_resume_index >= s_count) {
        return "";
    }
    return s_songs[s_resume_index].name;
}

int music_player_resume_index(void)
{
    if (!s_resume_available || s_resume_index < 0) {
        return 0;
    }
    return s_resume_index + 1;
}

size_t music_player_resume_offset(void)
{
    return s_resume_available ? s_resume_offset : 0;
}

size_t music_player_position_bytes(void)
{
    if (s_index < 0 || s_index >= s_count) {
        return 0;
    }
    if (s_state == PLAYER_STATE_PAUSED) {
        return s_pause_offset;
    }
    if (s_state == PLAYER_STATE_PLAYING || s_state == PLAYER_STATE_BUFFERING) {
        size_t received = music_http_bytes_received();
        size_t unread   = music_player_mp3_available();
        size_t pos      = received > unread ? received - unread : 0;
        if (pos > s_songs[s_index].size) {
            pos = s_songs[s_index].size;
        }
        return pos;
    }
    return 0;
}

int music_player_playlist_count(void)
{
    if (s_lock == NULL) {
        return 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = s_count;
    xSemaphoreGive(s_lock);
    return n;
}

int music_player_current_index(void)
{
    if (s_lock == NULL) {
        return 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int idx = (s_index >= 0 && s_index < s_count) ? s_index + 1 : 0;
    xSemaphoreGive(s_lock);
    return idx;
}

const char *music_player_song_name(int index)
{
    /* CLI 单线程使用；返回内部指针，切歌/刷新后才可能失效 */
    if (s_lock == NULL) {
        return "";
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const char *name = "";
    if (index >= 1 && index <= s_count) {
        name = s_songs[index - 1].name;
    }
    xSemaphoreGive(s_lock);
    return name;
}

const char *music_player_state_str(void)
{
    switch (s_state) {
    case PLAYER_STATE_IDLE:      return "IDLE";
    case PLAYER_STATE_BUFFERING: return "BUFFERING";
    case PLAYER_STATE_PLAYING:   return "PLAYING";
    case PLAYER_STATE_PAUSED:    return "PAUSED";
    case PLAYER_STATE_STOPPING:  return "STOPPING";
    case PLAYER_STATE_ERROR:     return "ERROR";
    default:                     return "UNKNOWN";
    }
}

void music_player_print_status(void)
{
    int idx = music_player_current_index();
    printf("\r\n===== Player status =====\r\n");
    printf("state          : %s\r\n", music_player_state_str());
    printf("volume         : %u / 100\r\n", (unsigned)audio_i2s_get_volume());
    printf("wifi           : %s, ip=%s, rssi=%d dBm\r\n",
           wifi_manager_is_connected() ? "connected" : "disconnected",
           wifi_manager_get_ip(), wifi_manager_get_rssi());
    printf("track          : %d/%d %s\r\n", idx, music_player_playlist_count(),
           idx ? music_player_song_name(idx) : "(none)");
    printf("http           : %s, %u / %lld B, status=%d\r\n",
           music_http_is_running() ? "running" : "idle",
           (unsigned)music_http_bytes_received(),
           (long long)music_http_content_length(), music_http_last_status());
    printf("mp3 ring       : %u / %u B\r\n",
           (unsigned)audio_buffer_available(s_mp3),
           (unsigned)audio_buffer_capacity(s_mp3));
    printf("pcm ring       : %u / %u B\r\n",
           (unsigned)audio_buffer_available(s_pcm),
           (unsigned)audio_buffer_capacity(s_pcm));
    printf("decoder        : %s, frames=%u, errors=%u\r\n",
           mp3_decoder_is_running() ? "running" : "idle",
           (unsigned)mp3_decoder_frames(), (unsigned)mp3_decoder_errors());
    player_error_info_t ei = player_error_get();
    printf("error          : %s (%s), source=%s, detail=%d, retryable=%d\r\n",
           player_error_code_str(ei.code), player_error_text(ei.code),
           ei.source[0] ? ei.source : "-", ei.detail, ei.retryable ? 1 : 0);
    printf("i2s            : %s, %u Hz, underruns=%u, %u B written\r\n",
           audio_i2s_task_running() ? "running" : "idle",
           (unsigned)audio_i2s_current_rate(),
           (unsigned)audio_i2s_underrun_count(),
           (unsigned)audio_i2s_bytes_written());
    printf("heap           : int free=%u largest=%u, psram free=%u\r\n",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    printf("=========================\r\n");
}

void music_player_print_playlist(void)
{
    int n = music_player_playlist_count();
    printf("\r\n===== Playlist (%d) =====\r\n", n);
    for (int i = 1; i <= n; i++) {
        printf("%s%2d. %s\r\n", (i == music_player_current_index()) ? "-> " : "   ",
               i, music_player_song_name(i));
    }
    printf("=========================\r\n");
}

size_t music_player_mp3_available(void)
{
    return s_mp3 ? audio_buffer_available(s_mp3) : 0;
}

size_t music_player_mp3_capacity(void)
{
    return s_mp3 ? audio_buffer_capacity(s_mp3) : 0;
}

size_t music_player_pcm_available(void)
{
    return s_pcm ? audio_buffer_available(s_pcm) : 0;
}

size_t music_player_pcm_capacity(void)
{
    return s_pcm ? audio_buffer_capacity(s_pcm) : 0;
}