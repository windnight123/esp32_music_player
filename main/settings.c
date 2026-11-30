/*
 * settings.c - NVS 设置持久化
 *
 * 音量写入采用 2 秒静默防抖：滑杆连续拖动只落一次 NVS，
 * 既避免磨损又保证重启恢复。
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "app_config.h"
#include "audio_i2s.h"
#include "settings.h"

static const char *TAG = "settings";

#define SETTINGS_NS       "mp"
#define KEY_VOLUME        "vol"
#define SAVE_QUIET_MS     2000

static nvs_handle_t s_nvs;
static bool         s_ready;
static uint8_t      s_volume = APP_VOLUME_DEFAULT;
static QueueHandle_t s_q;

static void settings_task(void *arg)
{
    (void)arg;
    for (;;) {
        uint8_t vol;
        if (xQueueReceive(s_q, &vol, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        /* 静默 2 秒再写；期间的新值覆盖旧值 */
        uint8_t newer;
        while (xQueueReceive(s_q, &newer, pdMS_TO_TICKS(SAVE_QUIET_MS)) == pdTRUE) {
            vol = newer;
        }

        if (!s_ready) {
            continue;
        }
        esp_err_t err = nvs_set_u8(s_nvs, KEY_VOLUME, vol);
        if (err == ESP_OK) {
            err = nvs_commit(s_nvs);
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "save volume failed: %s", esp_err_to_name(err));
        } else {
            ESP_LOGD(TAG, "volume %u saved", (unsigned)vol);
        }
    }
}

esp_err_t settings_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    esp_err_t err = nvs_open(SETTINGS_NS, NVS_READWRITE, &s_nvs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open failed: %s, using default volume",
                 esp_err_to_name(err));
        s_volume = APP_VOLUME_DEFAULT;
        audio_i2s_set_volume(s_volume);
        return err;   /* 不阻塞启动；本次运行用默认值 */
    }

    uint8_t stored = 0;
    err = nvs_get_u8(s_nvs, KEY_VOLUME, &stored);
    if (err == ESP_OK && stored <= 100) {
        s_volume = stored;
    } else {
        s_volume = APP_VOLUME_DEFAULT;
    }
    s_ready = true;
    audio_i2s_set_volume(s_volume);

    s_q = xQueueCreate(1, sizeof(uint8_t));
    if (s_q == NULL) {
        ESP_LOGW(TAG, "queue alloc failed; volume changes won't persist");
        return ESP_ERR_NO_MEM;
    }
    BaseType_t ok = xTaskCreatePinnedToCore(settings_task, "settings", 3072, NULL,
                                            2, NULL, APP_CORE_0);
    if (ok != pdPASS) {
        ESP_LOGW(TAG, "settings task create failed");
        vQueueDelete(s_q);
        s_q = NULL;
    }

    ESP_LOGI(TAG, "volume restored: %u", (unsigned)s_volume);
    return ESP_OK;
}

uint8_t settings_get_volume(void)
{
    return s_volume;
}

esp_err_t settings_set_volume(uint8_t volume)
{
    if (volume > 100) {
        volume = 100;
    }
    s_volume = volume;
    audio_i2s_set_volume(volume);

    if (s_q != NULL) {
        /* 只保留最新值；多次拖动合并成一次写 */
        xQueueOverwrite(s_q, &volume);
        return ESP_OK;
    }

    if (s_ready) {
        esp_err_t err = nvs_set_u8(s_nvs, KEY_VOLUME, volume);
        if (err == ESP_OK) {
            err = nvs_commit(s_nvs);
        }
        return err;
    }
    return ESP_OK;
}

esp_err_t settings_load_position(settings_position_t *pos)
{
    if (pos == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(pos, 0, sizeof(*pos));
    pos->index = -1;
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }

    int32_t  idx = -1;
    uint32_t off = 0;
    size_t   url_len = sizeof(pos->url);

    esp_err_t err = nvs_get_i32(s_nvs, "pidx", &idx);
    if (err != ESP_OK || idx < 0) {
        return ESP_ERR_NOT_FOUND;
    }
    err = nvs_get_u32(s_nvs, "poff", &off);
    if (err != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    err = nvs_get_str(s_nvs, "purl", pos->url, &url_len);
    if (err != ESP_OK || pos->url[0] == 0) {
        return ESP_ERR_NOT_FOUND;
    }

    pos->index  = idx;
    pos->offset = off;
    return ESP_OK;
}

esp_err_t settings_save_position(int index, size_t offset, const char *url)
{
    if (!s_ready || index < 0) {
        return ESP_ERR_INVALID_STATE;
    }
    const char *u = (url != NULL) ? url : "";
    if (strlen(u) >= APP_SONG_URL_MAX) {
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t err = nvs_set_i32(s_nvs, "pidx", index);
    if (err == ESP_OK) {
        err = nvs_set_u32(s_nvs, "poff", (uint32_t)offset);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(s_nvs, "purl", u);
    }
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "save position failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t settings_clear_position(void)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    nvs_erase_key(s_nvs, "pidx");
    nvs_erase_key(s_nvs, "poff");
    nvs_erase_key(s_nvs, "purl");
    return nvs_commit(s_nvs);
}