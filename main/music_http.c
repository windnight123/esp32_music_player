/*
 * music_http.c - 流式 HTTP 下载（单条长连接）
 *
 * 设计：
 *   - 一条 HTTP 连接从头读到尾，边读边写 MP3 环；暂停续播用 Range 从偏移重开；
 *   - MP3 环满时 HTTP 任务等待（形成 TCP 背压），不会把整首读进内存；
 *   - 读取块 4 KB，取消检查及时，STOP/切歌响应快。
 *
 * 为什么不用“每 64 KB Range 新建连接”：
 *   每次重连都会在 lwIP 留下 TIME_WAIT socket，而 CONFIG_LWIP_MAX_SOCKETS=10；
 *   连续几块后 socket 耗尽，播放会随机中断在 327 KB / 1.5 MB 等位置。
 *   单连接没有这个问题。服务器仍支持 Range，只是当前客户端不需要。
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"

#include "app_config.h"
#include "mem_pool.h"
#include "music_http.h"

static const char *TAG = "music_http";

#define BIT_HTTP_EXIT BIT0

static EventGroupHandle_t   s_eg;
static TaskHandle_t         s_task;
static audio_buffer_t       s_buf;
static music_http_done_cb_t s_done_cb;
static void                *s_user;
static char                 s_url[APP_SONG_URL_MAX];
static size_t               s_total_size;
static size_t               s_start_offset;
static uint8_t             *s_prefix;
static size_t               s_prefix_len;

static volatile bool    s_running;
static volatile bool    s_cancel;
static volatile bool    s_stuck;
static volatile size_t  s_received;
static volatile int64_t s_content_len;
static volatile int     s_status;

/* ---------------- 文本 GET（歌曲列表） ---------------- */

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
    bool   overflow;
} text_sink_t;

static esp_err_t text_event_handler(esp_http_client_event_t *ev)
{
    text_sink_t *sink = (text_sink_t *)ev->user_data;
    if (sink == NULL) {
        return ESP_OK;
    }
    if (ev->event_id == HTTP_EVENT_ON_DATA && ev->data != NULL && ev->data_len > 0) {
        size_t n = (size_t)ev->data_len;
        if (sink->len + n < sink->cap) {
            memcpy(sink->buf + sink->len, ev->data, n);
            sink->len += n;
        } else {
            sink->overflow = true;
        }
    }
    return ESP_OK;
}

esp_err_t music_http_get_text(const char *url, char *out, size_t out_size,
                              size_t *out_len)
{
    if (url == NULL || out == NULL || out_size < 2) {
        return ESP_ERR_INVALID_ARG;
    }
    out[0] = '\0';

    text_sink_t sink = {
        .buf      = out,
        .cap      = out_size - 1,
        .len      = 0,
        .overflow = false,
    };

    esp_http_client_config_t cfg = {
        .url           = url,
        .timeout_ms    = APP_HTTP_CONNECT_TIMEOUT_MS,
        .buffer_size   = 1024,
        .event_handler = text_event_handler,
        .user_data     = &sink,
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        ESP_LOGE(TAG, "http client init failed for %s", url);
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GET %s failed: %s", url, esp_err_to_name(err));
        return err;
    }
    if (status < 200 || status >= 300) {
        ESP_LOGE(TAG, "GET %s -> HTTP %d", url, status);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (sink.overflow) {
        ESP_LOGE(TAG, "response larger than %u B, increase APP_PLAYLIST_JSON_MAX",
                 (unsigned)out_size);
        return ESP_ERR_INVALID_SIZE;
    }

    out[sink.len] = '\0';
    if (out_len != NULL) {
        *out_len = sink.len;
    }
    ESP_LOGI(TAG, "GET %s -> %u B", url, (unsigned)sink.len);
    return ESP_OK;
}

/* ---------------- 容器头同步读取 ---------------- */

typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   len;
} bin_sink_t;

static esp_err_t prefix_event(esp_http_client_event_t *ev)
{
    if (ev->event_id == HTTP_EVENT_ON_DATA && ev->data != NULL && ev->data_len > 0) {
        bin_sink_t *sink = (bin_sink_t *)ev->user_data;
        size_t n = (size_t)ev->data_len;
        if (n > sink->cap - sink->len) {
            n = sink->cap - sink->len;
        }
        if (n > 0) {
            memcpy(sink->buf + sink->len, ev->data, n);
            sink->len += n;
        }
    }
    return ESP_OK;
}

esp_err_t music_http_fetch_prefix(const char *url, uint8_t *buf, size_t cap,
                                  size_t *out_len)
{
    if (url == NULL || buf == NULL || out_len == NULL || cap < 4) {
        return ESP_ERR_INVALID_ARG;
    }
    bin_sink_t sink = { .buf = buf, .cap = cap, .len = 0 };
    esp_http_client_config_t cfg = {
        .url           = url,
        .timeout_ms    = 2000,
        .buffer_size   = 1024,
        .event_handler = prefix_event,
        .user_data     = &sink,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        return ESP_ERR_NO_MEM;
    }
    char range[48];
    snprintf(range, sizeof(range), "bytes=0-%u", (unsigned)(cap - 1));
    esp_http_client_set_header(client, "Range", range);
    esp_http_client_set_method(client, HTTP_METHOD_GET);
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "prefix fetch failed: %s", esp_err_to_name(err));
        return err;
    }
    if (status != 200 && status != 206) {
        ESP_LOGW(TAG, "prefix fetch HTTP %d", status);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (sink.len < 4) {
        return ESP_ERR_INVALID_SIZE;
    }
    *out_len = sink.len;
    return ESP_OK;
}

/* ---------------- 单连接流式下载 ---------------- */

static void http_stream_task(void *arg)
{
    (void)arg;

    esp_err_t result = ESP_FAIL;
    int       status = 0;
    size_t    total  = 0;
    char     *rx     = NULL;
    esp_http_client_handle_t client = NULL;
    TickType_t t_start = xTaskGetTickCount();
    bool       rx_pool = false;

    rx = mem_pool_alloc_bytes(APP_HTTP_RX_BYTES, 0);
    if (rx != NULL) {
        rx_pool = true;
    } else {
        rx = heap_caps_malloc(APP_HTTP_RX_BYTES,
                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (rx == NULL) {
            rx = heap_caps_malloc(APP_HTTP_RX_BYTES,
                                  MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
    }
    if (rx == NULL) {
        ESP_LOGE(TAG, "no RAM for HTTP RX buffer");
        result = ESP_ERR_NO_MEM;
        goto done;
    }

    /* 续播：先把容器头写入 MP3 环，解码器从有效头开始解析 */
    if (s_prefix != NULL && s_prefix_len > 0) {
        size_t off = 0;
        while (off < s_prefix_len && !s_cancel) {
            size_t n = audio_buffer_write(s_buf, s_prefix + off, s_prefix_len - off,
                                          APP_MP3_WRITE_TIMEOUT_MS);
            if (n == 0) {
                continue;
            }
            off += n;
        }
        if (off != s_prefix_len) {
            result = ESP_ERR_INVALID_STATE;
            goto done;
        }
    }

    esp_http_client_config_t cfg = {
        .url               = s_url,
        .timeout_ms        = APP_HTTP_READ_TIMEOUT_MS,
        .buffer_size       = APP_HTTP_RX_BYTES,
        .buffer_size_tx    = 1024,
        .keep_alive_enable = false,
    };

    client = esp_http_client_init(&cfg);
    if (client == NULL) {
        ESP_LOGE(TAG, "http client init failed");
        result = ESP_ERR_NO_MEM;
        goto done;
    }

    esp_http_client_set_method(client, HTTP_METHOD_GET);
    esp_http_client_set_header(client, "Accept", "audio/mpeg");
    if (s_start_offset > 0) {
        char range[48];
        snprintf(range, sizeof(range), "bytes=%u-", (unsigned)s_start_offset);
        esp_http_client_set_header(client, "Range", range);
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "open %s failed: %s", s_url, esp_err_to_name(err));
        result = err;
        goto cleanup;
    }

    int64_t content_len = esp_http_client_fetch_headers(client);
    status = esp_http_client_get_status_code(client);
    s_status = status;

    if (s_start_offset > 0) {
        if (status != 206) {
            ESP_LOGE(TAG, "server ignored Range (HTTP %d), offset=%u",
                     status, (unsigned)s_start_offset);
            result = ESP_ERR_INVALID_RESPONSE;
            goto cleanup;
        }
    } else if (status != 200 && status != 206) {
        ESP_LOGE(TAG, "HTTP %d for %s", status, s_url);
        result = ESP_ERR_INVALID_RESPONSE;
        goto cleanup;
    }
    if (s_total_size == 0 && content_len > 0) {
        s_total_size = (size_t)content_len;
    }
    s_content_len = (int64_t)s_total_size;
    total = s_start_offset;
    s_received = total;
    ESP_LOGI(TAG, "streaming: %s, HTTP %d, %u B, offset=%u", s_url, status,
             (unsigned)s_total_size, (unsigned)s_start_offset);

    for (;;) {
        if ((xTaskGetTickCount() - t_start) >
            pdMS_TO_TICKS(APP_HTTP_TOTAL_TIMEOUT_MS)) {
            ESP_LOGE(TAG, "stream total timeout after %u B", (unsigned)total);
            result = ESP_ERR_TIMEOUT;
            goto cleanup;
        }
        if (s_cancel) {
            ESP_LOGI(TAG, "cancelled after %u B", (unsigned)total);
            result = ESP_ERR_INVALID_STATE;
            goto cleanup;
        }

        int r = esp_http_client_read(client, rx, APP_HTTP_RX_BYTES);
        if (r < 0) {
            ESP_LOGE(TAG, "read failed: %d (after %u B)", r, (unsigned)total);
            result = ESP_FAIL;
            goto cleanup;
        }
        if (r == 0) {
            result = ESP_OK;
            break;
        }

        int off = 0;
        while (off < r) {
            if (s_cancel) {
                result = ESP_ERR_INVALID_STATE;
                goto cleanup;
            }
            size_t n = audio_buffer_write(s_buf, rx + off, (size_t)(r - off),
                                          APP_MP3_WRITE_TIMEOUT_MS);
            if (n == 0) {
                /* MP3 环满：等解码消费；同时形成 TCP 背压 */
                continue;
            }
            off += (int)n;
            total += n;
            s_received = total;
        }

        if (total % (256 * 1024) < (size_t)APP_HTTP_RX_BYTES ||
            (s_total_size > 0 && total >= s_total_size)) {
            ESP_LOGI(TAG, "progress: %u / %u B", (unsigned)total,
                     (unsigned)s_total_size);
        }
    }

    if (!s_cancel && s_total_size > 0 && total < s_total_size) {
        ESP_LOGW(TAG, "connection ended early: %u / %u B", (unsigned)total,
                 (unsigned)s_total_size);
        result = ESP_FAIL;
    }

cleanup:
    if (client != NULL) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
done:
    if (rx != NULL) {
        if (rx_pool) {
            mem_pool_free_bytes(rx);
        } else {
            heap_caps_free(rx);
        }
    }

    s_running = false;
    s_stuck   = false;

    ESP_LOGI(TAG, "stream finished: %s, %u B", esp_err_to_name(result),
             (unsigned)total);

    if (!s_cancel && s_done_cb != NULL) {
        s_done_cb(result, s_status, total, s_user);
    }
    xEventGroupSetBits(s_eg, BIT_HTTP_EXIT);
    vTaskDelete(NULL);
}

esp_err_t music_http_start_ex(const char *url, audio_buffer_t mp3_buf,
                              size_t total_size, size_t start_offset,
                              const uint8_t *prefix, size_t prefix_len,
                              music_http_done_cb_t done_cb, void *user)
{
    if (url == NULL || mp3_buf == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (prefix_len > 0 && (prefix == NULL || prefix_len > APP_CONTAINER_PREFIX_MAX)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_running || s_stuck) {
        return ESP_ERR_INVALID_STATE;
    }
    if (strlen(url) >= sizeof(s_url)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_eg == NULL) {
        s_eg = xEventGroupCreate();
        if (s_eg == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    if (total_size > 0 && start_offset >= total_size) {
        start_offset = 0;
        prefix_len   = 0;
    }

    if (prefix_len > 0) {
        if (s_prefix == NULL) {
            s_prefix = heap_caps_malloc(APP_CONTAINER_PREFIX_MAX,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (s_prefix == NULL) {
                s_prefix = heap_caps_malloc(APP_CONTAINER_PREFIX_MAX,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            }
            if (s_prefix == NULL) {
                return ESP_ERR_NO_MEM;
            }
        }
        memcpy(s_prefix, prefix, prefix_len);
    }
    s_prefix_len = prefix_len;

    snprintf(s_url, sizeof(s_url), "%s", url);
    s_total_size   = total_size;
    s_start_offset = start_offset;
    s_buf         = mp3_buf;
    s_done_cb     = done_cb;
    s_user        = user;
    s_cancel      = false;
    s_received    = 0;
    s_content_len = (int64_t)total_size;
    s_status      = 0;

    xEventGroupClearBits(s_eg, BIT_HTTP_EXIT);
    s_running = true;

    BaseType_t ok = xTaskCreatePinnedToCore(http_stream_task, "music_http",
                                            APP_STACK_HTTP, NULL, APP_PRIO_HTTP,
                                            &s_task, APP_CORE_0);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "create HTTP task failed");
        s_running = false;
        s_task    = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t music_http_start(const char *url, audio_buffer_t mp3_buf,
                           size_t total_size, music_http_done_cb_t done_cb,
                           void *user)
{
    return music_http_start_ex(url, mp3_buf, total_size, 0, NULL, 0, done_cb, user);
}

esp_err_t music_http_stop(void)
{
    if (s_eg == NULL) {
        return ESP_OK;
    }
    s_cancel = true;
    if (s_task != NULL) {
        EventBits_t bits = xEventGroupWaitBits(s_eg, BIT_HTTP_EXIT, pdTRUE, pdFALSE,
                                               pdMS_TO_TICKS(10000));
        if ((bits & BIT_HTTP_EXIT) == 0) {
            ESP_LOGE(TAG, "HTTP task still running after 10 s; refusing new stream");
            s_stuck = true;
        }
        s_task = NULL;
    }
    s_running = false;
    return ESP_OK;
}

bool music_http_is_running(void)     { return s_running; }
int64_t music_http_content_length(void) { return s_content_len; }
size_t  music_http_bytes_received(void) { return s_received; }
int     music_http_last_status(void)    { return s_status; }