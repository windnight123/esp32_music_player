/*
 * main.c - ESP32-S3 网络流式 MP3 播放器
 *
 * 启动顺序：
 *   NVS/Wi-Fi -> 等 IP -> 缓冲区 + I2S -> 命令任务 -> 播放器任务
 *   -> 拉歌曲列表 -> 播放第一首
 *
 * 运行中掉线：网络监视任务会 STOP 播放；恢复后重新拉列表并从第一首开始。
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <errno.h>
#include <fcntl.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_wifi.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "app_config.h"
#include "audio_i2s.h"
#include "command.h"
#include "music_player.h"
#include "settings.h"
#include "server_health.h"
#include "sse_server.h"
#include "mem_pool.h"
#include "web_server.h"
#include "wifi_manager.h"

static const char *TAG = "main";

#if APP_AUDIO_SELFTEST
/* 硬件自检：直接向 I2S 写正弦音，绕过 Wi-Fi/HTTP/解码。
 * LJ 440 Hz / Philips 880 Hz，每约 4.6 秒切换一次。 */
static void audio_selftest(void)
{
    ESP_LOGI(TAG, "SELFTEST: I2S direct tone, LJ=440Hz / Philips=880Hz");
    ESP_ERROR_CHECK(audio_i2s_init());

    const int frames = 1024;
    int16_t *buf = heap_caps_malloc((size_t)frames * 2 * sizeof(int16_t),
                                    MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        ESP_LOGE(TAG, "SELFTEST: no buffer");
        return;
    }

    bool     lj = true;
    uint32_t writes = 0;
    ESP_LOGI(TAG, "SELFTEST: tone LJ 440 Hz");

    for (;;) {
        float freq = lj ? 440.0f : 880.0f;
        for (int i = 0; i < frames; i++) {
            int16_t s = (int16_t)(12000.0f *
                sinf(2.0f * 3.14159265f * freq * (float)i / 44100.0f));
            buf[2 * i]     = s;
            buf[2 * i + 1] = s;
        }
        size_t written = 0;
        audio_i2s_write_raw(buf, (size_t)frames * 4, &written, 1000);

        if (++writes % 200 == 0) {
            lj = !lj;
            ESP_LOGI(TAG, "SELFTEST: switch to %s %s",
                     lj ? "LJ" : "Philips", lj ? "440Hz" : "880Hz");
            audio_i2s_set_slot_format(lj);
        }
    }
}
#endif

/* 网络状态监视：掉线停播，恢复重播；并用 TCP 探测发现“驱动说在线但链路已死” */
static bool server_path_alive(uint32_t timeout_ms)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        return false;
    }

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(APP_MUSIC_SERVER_PORT);
    if (inet_pton(AF_INET, APP_MUSIC_SERVER_HOST, &addr.sin_addr) != 1) {
        close(s);
        return false;
    }

    int flags = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, flags | O_NONBLOCK);

    int  r     = connect(s, (struct sockaddr *)&addr, sizeof(addr));
    bool alive = false;
    if (r == 0) {
        alive = true;
    } else if (errno == EINPROGRESS) {
        fd_set wf;
        FD_ZERO(&wf);
        FD_SET(s, &wf);
        struct timeval tv = {
            .tv_sec  = timeout_ms / 1000,
            .tv_usec = (timeout_ms % 1000) * 1000,
        };
        r = select(s + 1, NULL, &wf, NULL, &tv);
        if (r > 0) {
            int       err = 0;
            socklen_t len = sizeof(err);
            if (getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len) == 0) {
                /* ECONNREFUSED 说明主机可达、只是服务器没开，不算链路故障 */
                alive = (err == 0 || err == ECONNREFUSED);
            }
        }
    }
    close(s);
    return alive;
}

static void net_monitor_task(void *arg)
{
    (void)arg;
    if (esp_task_wdt_add(NULL) != ESP_OK) {
        ESP_LOGW(TAG, "net_mon WDT subscribe failed");
    }
    bool     was_connected = wifi_manager_is_connected();
    int      health_fails  = 0;
    uint32_t tick          = 0;
    /* 只有掉线前确实在播才续播；上电空闲/手动停止后掉线不会自己开播 */
    bool     resume_after_link = false;

    /* 快速启动时 Wi-Fi 可能先于 net_mon 就绪，补一次列表刷新（仍不播放） */
    if (wifi_manager_is_connected() && music_player_playlist_count() == 0) {
        music_player_refresh_playlist();
    }

    for (;;) {
        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(2000));
        bool now = wifi_manager_is_connected();

        if (was_connected && !now) {
            const char *st = music_player_state_str();
            bool playing = (strcmp(st, "PLAYING") == 0 ||
                            strcmp(st, "BUFFERING") == 0);
            ESP_LOGW(TAG, "Wi-Fi lost (state=%s), stopping playback", st);
            resume_after_link = playing;
            music_player_stop();
            health_fails = 0;
        } else if (!was_connected && now) {
            ESP_LOGI(TAG, "Wi-Fi recovered (%s), %s", wifi_manager_get_ip(),
                     resume_after_link ? "resuming playback" : "staying idle");
            if (resume_after_link) {
                music_player_start();
            } else {
                /* 空闲恢复：只刷新列表，绝不自动开播 */
                music_player_refresh_playlist();
            }
            resume_after_link = false;
            health_fails = 0;
        }
        was_connected = now;

        /* 每约 8 秒探测一次数据路径；连续 3 次失败就强制重连 */
        if (now && (++tick % 4 == 0)) {
            if (server_path_alive(1500)) {
                health_fails = 0;
            } else if (++health_fails >= 3) {
                ESP_LOGW(TAG, "link watchdog: 3 probes failed, forcing reconnect");
                esp_wifi_disconnect();
                health_fails = 0;
            }
        }
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "==============================================");
    ESP_LOGI(TAG, " ESP32-S3 network MP3 player (MAX98357A)");
    ESP_LOGI(TAG, " ESP-IDF %s", esp_get_idf_version());
    ESP_LOGI(TAG, " PSRAM: %u B total, %u B free",
             (unsigned)heap_caps_get_total_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    ESP_LOGI(TAG, " server: http://%s:%d", APP_MUSIC_SERVER_HOST, APP_MUSIC_SERVER_PORT);
    ESP_LOGI(TAG, " I2S: BCLK=%d WS=%d DIN=%d", (int)APP_PIN_I2S_BCLK,
             (int)APP_PIN_I2S_WS, (int)APP_PIN_I2S_DOUT);
    ESP_LOGI(TAG, "==============================================");

#if APP_AUDIO_SELFTEST
    audio_selftest();   /* 不返回 */
#endif

    /* 任务看门狗：只订阅循环可预期的任务；HTTP/SSE 有长阻塞，不订阅。 */
    esp_task_wdt_config_t wdt_cfg = {
        .timeout_ms      = 15000,
        .idle_core_mask  = (1u << APP_CORE_0) | (1u << APP_CORE_1),
        .trigger_panic   = false,
    };
    esp_err_t wdt_err = esp_task_wdt_reconfigure(&wdt_cfg);
    if (wdt_err != ESP_OK) {
        ESP_LOGW(TAG, "task WDT reconfigure failed: %s", esp_err_to_name(wdt_err));
    }

    ESP_ERROR_CHECK(wifi_manager_init());
    if (settings_init() != ESP_OK) {
        ESP_LOGW(TAG, "settings unavailable, using defaults");
    }
    if (mem_pool_init() != ESP_OK) {
        ESP_LOGW(TAG, "memory pools unavailable, using heap fallback");
    }
    mem_pool_dump();
    ESP_LOGI(TAG, "connecting to hotspot \"%s\" in background; serial/Web are available now",
             APP_WIFI_SSID);

    ESP_ERROR_CHECK(music_player_init());
    ESP_ERROR_CHECK(web_server_start());
    if (sse_server_start() != ESP_OK) {
        ESP_LOGW(TAG, "SSE server unavailable, polling fallback stays");
    }
    ESP_ERROR_CHECK(command_start());
    ESP_ERROR_CHECK(music_player_start_idle());
    if (server_health_start() != ESP_OK) {
        ESP_LOGW(TAG, "server health task unavailable");
    }

    BaseType_t ok = xTaskCreatePinnedToCore(net_monitor_task, "net_mon", 3072, NULL,
                                            2, NULL, APP_CORE_0);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "create net monitor task failed");
    }

    if (wifi_manager_is_connected()) {
        ESP_LOGI(TAG, "Wi-Fi ready, IP=%s", wifi_manager_get_ip());
    } else {
        ESP_LOGW(TAG, "Wi-Fi not connected yet; will refresh playlist when it connects");
    }

    ESP_LOGI(TAG, "READY (IDLE, NOT auto-playing): press PLAY in Web UI or send PLAY <n>");
}