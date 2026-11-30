/*
 * server_health.c - 电脑端服务器健康探测
 *
 * 与 Wi-Fi 链路分开：
 *   - 链路：net_mon 的 TCP/网关探测
 *   - 服务器：每 30 s GET /api/status，连续 3 次失败才判 OFFLINE
 *
 * 服务器离线不会主动断开 Wi-Fi；播放器的流失败会保留偏移，
 * 等服务器恢复后从该偏移续播。
 */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_http_client.h"
#include "esp_log.h"

#include "app_config.h"
#include "music_player.h"
#include "server_health.h"
#include "wifi_manager.h"

static const char *TAG = "srv_health";

#define PROBE_INTERVAL_MS 10000
#define PROBE_TIMEOUT_MS  3000
#define FAIL_THRESHOLD    3

static volatile server_state_t s_state = SERVER_STATE_UNKNOWN;
static volatile uint32_t       s_last_ok_ms;
static volatile int            s_fails;
static char                    s_error[64];
static bool                    s_started;

static int probe_once(void)
{
    char url[160];
    snprintf(url, sizeof(url), "http://%s:%d/api/status",
             APP_MUSIC_SERVER_HOST, APP_MUSIC_SERVER_PORT);

    esp_http_client_config_t cfg = {
        .url         = url,
        .timeout_ms  = PROBE_TIMEOUT_MS,
        .buffer_size = 512,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        return -1;
    }

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    if (err != ESP_OK) {
        return -1;
    }
    return status;
}

static void server_health_task(void *arg)
{
    (void)arg;

    for (;;) {
        if (!wifi_manager_is_connected()) {
            s_state = SERVER_STATE_UNKNOWN;
            snprintf(s_error, sizeof(s_error), "Wi-Fi not connected");
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        int code = probe_once();
        if (code >= 200 && code < 300) {
            s_fails     = 0;
            s_last_ok_ms = (uint32_t)esp_log_timestamp();
            if (s_state != SERVER_STATE_ONLINE) {
                s_state = SERVER_STATE_ONLINE;
                snprintf(s_error, sizeof(s_error), "OK");
                ESP_LOGI(TAG, "server ONLINE (HTTP %d)", code);
                music_player_on_server_online();
            }
        } else {
            s_fails++;
            const char *why = code < 0 ? "connect/timeout" : "HTTP";
            ESP_LOGW(TAG, "server probe failed (%s %d), %d/%d",
                     why, code, s_fails, FAIL_THRESHOLD);
            if (s_fails >= FAIL_THRESHOLD && s_state != SERVER_STATE_OFFLINE) {
                s_state = SERVER_STATE_OFFLINE;
                snprintf(s_error, sizeof(s_error), code < 0 ? "connect/timeout" : "HTTP %d", code);
                ESP_LOGW(TAG, "server OFFLINE");
                music_player_on_server_offline();
            }
        }

        vTaskDelay(pdMS_TO_TICKS(PROBE_INTERVAL_MS));
    }
}

esp_err_t server_health_start(void)
{
    if (s_started) {
        return ESP_OK;
    }
    BaseType_t ok = xTaskCreatePinnedToCore(server_health_task, "srv_health",
                                            4096, NULL, 2, NULL, APP_CORE_0);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "create task failed");
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    return ESP_OK;
}

server_state_t server_health_get(void) { return s_state; }

const char *server_health_state_str(void)
{
    switch (s_state) {
    case SERVER_STATE_ONLINE:  return "online";
    case SERVER_STATE_OFFLINE: return "offline";
    default:                   return "unknown";
    }
}

const char *server_health_error(void) { return s_error; }
uint32_t server_health_last_ok_ms(void) { return s_last_ok_ms; }