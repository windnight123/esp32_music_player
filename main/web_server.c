/*
 * web_server.c - ESP32 板载 Web UI 与控制 API
 *
 * 路由：
 *   GET  /                 内嵌 index.html
 *   GET  /api/status       播放状态 JSON
 *   GET  /api/playlist     歌曲列表 JSON
 *   POST /api/volume?v=N   设置音量 0-100
 *   POST /api/play[?i=N]   播放（可选第 N 首）
 *   POST /api/pause        暂停
 *   POST /api/resume       恢复
 *   POST /api/stop         停止
 *   POST /api/next         下一首
 *   POST /api/prev         上一首
 */
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "lwip/sockets.h"

#include "audio_i2s.h"
#include "mp3_decoder.h"
#include "music_http.h"
#include "music_player.h"
#include "server_health.h"
#include "settings.h"
#include "web_server.h"
#include "mem_pool.h"
#include "player_error.h"
#include "esp_timer.h"
#include "wifi_manager.h"

static const char *TAG = "web";

/* EMBED_FILES "index.html" 生成的符号 */
extern const unsigned char index_html_start[] asm("_binary_index_html_start");
extern const unsigned char index_html_end[]   asm("_binary_index_html_end");

static httpd_handle_t s_server;

/* 小响应关掉 Nagle，避免 headers/body 分段发送时被延迟 ACK 拖慢 */
static void http_nodelay(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req);
    if (fd >= 0) {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    }
}

static esp_err_t send_json(httpd_req_t *req, cJSON *root)
{
    if (root == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json");
    }
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (out == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json");
    }

    http_nodelay(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    esp_err_t err = httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
    free(out);
    return err;
}

static esp_err_t send_error(httpd_req_t *req, int code, const char *msg)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", msg);
    httpd_resp_set_status(req, code == 400 ? "400 Bad Request" : "404 Not Found");
    return send_json(req, root);
}

static esp_err_t send_ok(httpd_req_t *req, cJSON *extra)
{
    cJSON *root = extra ? extra : cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, root);
}

static int query_int(httpd_req_t *req, const char *key, int def)
{
    char query[128];
    char value[16];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, key, value, sizeof(value)) == ESP_OK) {
        return atoi(value);
    }
    return def;
}

/* ---------------- 页面 ---------------- */

static esp_err_t root_get(httpd_req_t *req)
{
    http_nodelay(req);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");

    /* 分块发送：单次 12 KB 在部分网络/客户端组合下会只发出头部、body 丢失 */
    const char *p    = (const char *)index_html_start;
    size_t      left = (size_t)(index_html_end - index_html_start);
    while (left > 0) {
        size_t n = left > 1024 ? 1024 : left;
        esp_err_t err = httpd_resp_send_chunk(req, p, n);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "root chunk failed: %s (left=%u)", esp_err_to_name(err),
                     (unsigned)left);
            return err;
        }
        p    += n;
        left -= n;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* ---------------- 状态 ---------------- */

static cJSON *build_status_json(void)
{
    cJSON *r = cJSON_CreateObject();
    if (r == NULL) {
        return NULL;
    }

    int idx = music_player_current_index();
    int cnt = music_player_playlist_count();

    cJSON_AddStringToObject(r, "state", music_player_state_str());
    cJSON_AddNumberToObject(r, "volume", audio_i2s_get_volume());
    cJSON_AddNumberToObject(r, "index", idx);
    cJSON_AddNumberToObject(r, "count", cnt);
    cJSON_AddStringToObject(r, "track", idx > 0 ? music_player_song_name(idx) : "");

    cJSON_AddBoolToObject(r, "wifi", wifi_manager_is_connected());
    cJSON_AddStringToObject(r, "ip", wifi_manager_get_ip());
    cJSON_AddNumberToObject(r, "rssi", wifi_manager_get_rssi());
    cJSON_AddStringToObject(r, "server", server_health_state_str());
    cJSON_AddStringToObject(r, "server_error", server_health_error());
    cJSON_AddNumberToObject(r, "server_last_ok_ms", (double)server_health_last_ok_ms());

    cJSON_AddBoolToObject(r, "http_running", music_http_is_running());
    cJSON_AddNumberToObject(r, "http_received", (double)music_http_bytes_received());
    cJSON_AddNumberToObject(r, "http_total", (double)music_http_content_length());
    cJSON_AddNumberToObject(r, "http_status", music_http_last_status());

    cJSON_AddNumberToObject(r, "decoder_frames", (double)mp3_decoder_frames());
    cJSON_AddNumberToObject(r, "decoder_errors", (double)mp3_decoder_errors());

    cJSON_AddNumberToObject(r, "i2s_rate", (double)audio_i2s_current_rate());
    cJSON_AddNumberToObject(r, "underruns", (double)audio_i2s_underrun_count());
    cJSON_AddNumberToObject(r, "i2s_bytes", (double)audio_i2s_bytes_written());

    cJSON_AddNumberToObject(r, "mp3_avail", (double)music_player_mp3_available());
    cJSON_AddNumberToObject(r, "mp3_cap", (double)music_player_mp3_capacity());
    cJSON_AddNumberToObject(r, "pcm_avail", (double)music_player_pcm_available());
    cJSON_AddNumberToObject(r, "pcm_cap", (double)music_player_pcm_capacity());

    size_t pos   = music_player_position_bytes();
    int64_t total = music_http_content_length();
    cJSON_AddNumberToObject(r, "position_bytes", (double)pos);
    cJSON_AddNumberToObject(r, "position_ratio",
                            total > 0 ? (double)pos / (double)total : 0);
    cJSON_AddBoolToObject(r, "seek_supported", music_player_seek_supported());
    cJSON_AddBoolToObject(r, "resume_available", music_player_has_resume());
    cJSON_AddStringToObject(r, "resume_track", music_player_resume_name());
    cJSON_AddNumberToObject(r, "resume_index", music_player_resume_index());
    cJSON_AddNumberToObject(r, "resume_offset", (double)music_player_resume_offset());

    player_error_info_t ei = player_error_get();
    cJSON_AddStringToObject(r, "error_code", player_error_code_str(ei.code));
    cJSON_AddStringToObject(r, "error_text", player_error_text(ei.code));
    cJSON_AddStringToObject(r, "error_source", ei.source);
    cJSON_AddNumberToObject(r, "error_detail", ei.detail);
    cJSON_AddBoolToObject(r, "error_retryable", ei.retryable);
    uint32_t age_ms = 0;
    if (ei.code != PLAYER_ERROR_NONE) {
        uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
        age_ms = now >= ei.timestamp_ms ? now - ei.timestamp_ms : 0;
    }
    cJSON_AddNumberToObject(r, "error_age_ms", age_ms);
    cJSON_AddNumberToObject(r, "heap_int", (double)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(r, "heap_int_largest", (double)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(r, "psram_free", (double)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    size_t pool_used = 0, pool_free = 0;
    mem_pool_total(&pool_used, &pool_free);
    cJSON_AddNumberToObject(r, "pool_used", (double)pool_used);
    cJSON_AddNumberToObject(r, "pool_free", (double)pool_free);

    return r;
}

esp_err_t web_build_status_json(char *out, size_t cap)
{
    if (out == NULL || cap < 64) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *r = build_status_json();
    if (r == NULL) {
        return ESP_ERR_NO_MEM;
    }
    char *text = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    if (text == NULL) {
        return ESP_ERR_NO_MEM;
    }
    size_t len = strlen(text);
    if (len >= cap) {
        free(text);
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(out, text, len + 1);
    free(text);
    return ESP_OK;
}

static esp_err_t status_get(httpd_req_t *req)
{
    char buf[2048];
    if (web_build_status_json(buf, sizeof(buf)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
    }
    http_nodelay(req);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t playlist_get(httpd_req_t *req)
{
    cJSON *r = cJSON_CreateObject();
    if (r == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
    }
    int cnt = music_player_playlist_count();
    cJSON_AddNumberToObject(r, "count", cnt);
    cJSON_AddNumberToObject(r, "current", music_player_current_index());

    cJSON *songs = cJSON_CreateArray();
    if (songs == NULL) {
        cJSON_Delete(r);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
    }
    for (int i = 1; i <= cnt; i++) {
        cJSON *item = cJSON_CreateObject();
        if (item == NULL) {
            break;
        }
        cJSON_AddNumberToObject(item, "index", i);
        cJSON_AddStringToObject(item, "name", music_player_song_name(i));
        cJSON_AddItemToArray(songs, item);
    }
    cJSON_AddItemToObject(r, "songs", songs);
    return send_json(req, r);
}

/* ---------------- 控制 ---------------- */

static esp_err_t volume_post(httpd_req_t *req)
{
    int v = query_int(req, "v", -1);
    if (v < 0 || v > 100) {
        return send_error(req, 400, "volume must be 0-100");
    }
    settings_set_volume((uint8_t)v);

    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "volume", v);
    return send_ok(req, r);
}

static esp_err_t play_post(httpd_req_t *req)
{
    int i = query_int(req, "i", -1);
    if (i > 0) {
        if (i > music_player_playlist_count()) {
            return send_error(req, 400, "index out of range");
        }
        music_player_play_index(i);
    } else {
        music_player_start();
    }
    return send_ok(req, NULL);
}

static esp_err_t pause_post(httpd_req_t *req)
{
    music_player_pause();
    return send_ok(req, NULL);
}

static esp_err_t resume_post(httpd_req_t *req)
{
    music_player_resume();
    return send_ok(req, NULL);
}

static esp_err_t stop_post(httpd_req_t *req)
{
    music_player_stop();
    return send_ok(req, NULL);
}

static esp_err_t next_post(httpd_req_t *req)
{
    music_player_next();
    return send_ok(req, NULL);
}

static esp_err_t prev_post(httpd_req_t *req)
{
    music_player_prev();
    return send_ok(req, NULL);
}

static esp_err_t refresh_post(httpd_req_t *req)
{
    music_player_refresh_playlist();
    return send_ok(req, NULL);
}

static double query_double(httpd_req_t *req, const char *key, double def)
{
    char query[128];
    char value[32];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, key, value, sizeof(value)) == ESP_OK) {
        return strtod(value, NULL);
    }
    return def;
}

static esp_err_t seek_post(httpd_req_t *req)
{
    double ratio = query_double(req, "ratio", -1.0);
    esp_err_t err;
    if (ratio >= 0.0 && ratio <= 1.0) {
        err = music_player_seek_ratio(ratio);
    } else {
        int bytes = query_int(req, "bytes", -1);
        if (bytes < 0) {
            return send_error(req, 400, "seek needs ratio=0..1 or bytes>=0");
        }
        err = music_player_seek_bytes((size_t)bytes);
    }
    if (err != ESP_OK) {
        return send_error(req, 400, esp_err_to_name(err));
    }
    return send_ok(req, NULL);
}

static esp_err_t resume_last_post(httpd_req_t *req)
{
    esp_err_t err = music_player_resume_last();
    if (err != ESP_OK) {
        return send_error(req, 400, "no resume position");
    }
    return send_ok(req, NULL);
}

static esp_err_t log_post(httpd_req_t *req)
{
    int level = query_int(req, "level", -1);
    char query[64];
    char value[16];
    esp_log_level_t lvl;
    const char *name = NULL;

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "level", value, sizeof(value)) == ESP_OK) {
        if (strcasecmp(value, "debug") == 0)      { lvl = ESP_LOG_DEBUG; name = "debug"; }
        else if (strcasecmp(value, "info") == 0)  { lvl = ESP_LOG_INFO;  name = "info"; }
        else if (strcasecmp(value, "warn") == 0)  { lvl = ESP_LOG_WARN;  name = "warn"; }
        else if (strcasecmp(value, "error") == 0) { lvl = ESP_LOG_ERROR; name = "error"; }
    }
    (void)level;
    if (name == NULL) {
        return send_error(req, 400, "level must be debug/info/warn/error");
    }
    esp_log_level_set("*", lvl);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "level", name);
    return send_ok(req, r);
}

static esp_err_t favicon_get(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_send(req, NULL, 0);
}

esp_err_t web_server_start(void)
{
    if (s_server != NULL) {
        return ESP_OK;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port      = 80;
    config.max_uri_handlers = 20;
    config.stack_size       = 8192;
    /* Chrome 对同一主机会开若干 keep-alive 连接；默认 7 个 socket 很容易被占满。
     * 这里给浏览器 + API + 重连留足余量，并缩短收发超时：
     * 单个慢/半死连接最多阻塞 httpd 2 秒，不会把整个 Web UI 拖死。 */
    config.max_open_sockets = 12;
    config.backlog_conn     = 8;
    config.send_wait_timeout = 2;
    config.recv_wait_timeout = 2;
    config.keep_alive_enable = false;
    config.keep_alive_idle   = 5;
    config.lru_purge_enable  = true;

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        s_server = NULL;
        return err;
    }

    const httpd_uri_t uris[] = {
        { .uri = "/",              .method = HTTP_GET,  .handler = root_get },
        { .uri = "/api/status",    .method = HTTP_GET,  .handler = status_get },
        { .uri = "/api/playlist",  .method = HTTP_GET,  .handler = playlist_get },
        { .uri = "/api/volume",    .method = HTTP_POST, .handler = volume_post },
        { .uri = "/api/play",      .method = HTTP_POST, .handler = play_post },
        { .uri = "/api/pause",     .method = HTTP_POST, .handler = pause_post },
        { .uri = "/api/resume",    .method = HTTP_POST, .handler = resume_post },
        { .uri = "/api/stop",      .method = HTTP_POST, .handler = stop_post },
        { .uri = "/api/next",      .method = HTTP_POST, .handler = next_post },
        { .uri = "/api/prev",      .method = HTTP_POST, .handler = prev_post },
        { .uri = "/api/refresh",   .method = HTTP_POST, .handler = refresh_post },
        { .uri = "/api/log",       .method = HTTP_POST, .handler = log_post },
        { .uri = "/api/seek",      .method = HTTP_POST, .handler = seek_post },
        { .uri = "/api/resume_last", .method = HTTP_POST, .handler = resume_last_post },
        { .uri = "/favicon.ico",   .method = HTTP_GET,  .handler = favicon_get },
    };

    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        err = httpd_register_uri_handler(s_server, &uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", uris[i].uri,
                     esp_err_to_name(err));
        }
    }

    ESP_LOGI(TAG, "Web UI: http://%s/", wifi_manager_get_ip());
    return ESP_OK;
}