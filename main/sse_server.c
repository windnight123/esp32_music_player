/*
 * sse_server.c - 独立 SSE 事件推送服务（端口 81）
 *
 * 为什么单独一个端口/任务：
 *   esp_http_server 是单任务；在它的 handler 里长期占着 SSE 连接会阻塞
 *   80 口的 /api 接口命令。这里用裸 lwIP socket + 独立任务，80 口保持原样。
 *
 * 协议：
 *   GET /events  -> text/event-stream，每 500 ms 一条
 *   data: <与 /api/status 相同的 JSON>\n\n
 *
 * 一次只服务一个浏览器；断开后自动 accept 下一个。
 */
#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "app_config.h"
#include "sse_server.h"
#include "web_server.h"
#include "mem_pool.h"

static const char *TAG = "sse";

#define SSE_PORT       81
#define SSE_INTERVAL_MS 500
#define SSE_JSON_MAX   2048
#define SSE_EVENT_MAX  (SSE_JSON_MAX + 32)

static bool s_started;

static int send_all(int fd, const char *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        int n = send(fd, buf + off, len - off, 0);
        if (n <= 0) {
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static void sse_serve_client(int fd)
{
    static const char headers[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: keep-alive\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "\r\n";
    if (send_all(fd, headers, sizeof(headers) - 1) != 0) {
        return;
    }

    bool json_pool = false, event_pool = false;
    char *json  = mem_pool_alloc_bytes(SSE_JSON_MAX, 0);
    char *event = mem_pool_alloc_bytes(SSE_EVENT_MAX, 0);
    if (json != NULL) json_pool = true; else json = malloc(SSE_JSON_MAX);
    if (event != NULL) event_pool = true; else event = malloc(SSE_EVENT_MAX);
    if (json == NULL || event == NULL) {
        if (json_pool) mem_pool_free_bytes(json); else free(json);
        if (event_pool) mem_pool_free_bytes(event); else free(event);
        return;
    }

    ESP_LOGI(TAG, "client connected");
    for (;;) {
        esp_err_t err = web_build_status_json(json, SSE_JSON_MAX);
        if (err != ESP_OK) {
            snprintf(json, SSE_JSON_MAX, "{\"state\":\"ERROR\",\"error\":\"json\"}");
        }
        int n = snprintf(event, SSE_EVENT_MAX, "data: %s\n\n", json);
        if (n <= 0 || send_all(fd, event, (size_t)n) != 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(SSE_INTERVAL_MS));
    }

    if (json_pool) mem_pool_free_bytes(json); else free(json);
    if (event_pool) mem_pool_free_bytes(event); else free(event);
    ESP_LOGI(TAG, "client disconnected");
}

static void sse_task(void *arg)
{
    (void)arg;

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        ESP_LOGE(TAG, "socket failed: %d", errno);
        vTaskDelete(NULL);
        return;
    }

    int one = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons(SSE_PORT);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(listen_fd, 2) != 0) {
        ESP_LOGE(TAG, "bind/listen %d failed: %d", SSE_PORT, errno);
        close(listen_fd);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "SSE listening on %d", SSE_PORT);

    for (;;) {
        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        int fd = accept(listen_fd, (struct sockaddr *)&peer, &len);
        if (fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        sse_serve_client(fd);
        close(fd);
    }
}

esp_err_t sse_server_start(void)
{
    if (s_started) {
        return ESP_OK;
    }
    /* 4 KB 栈 + 运行期堆缓冲；不占 httpd 的 8 KB。 */
    BaseType_t ok = xTaskCreatePinnedToCore(sse_task, "sse", 4096, NULL, 2,
                                            NULL, APP_CORE_0);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "create sse task failed");
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    return ESP_OK;
}