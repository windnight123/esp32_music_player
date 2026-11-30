/*
 * settings.h - 小型持久化设置（NVS）
 *
 * 目前只存音量；后续播放位置也扩展到这里。
 */
#pragma once

#include <stdint.h>
#include <stddef.h>

#include "app_config.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 在 nvs_flash_init() 之后调用；读取音量并应用，创建防抖写任务。 */
esp_err_t settings_init(void);

/* 当前音量（0-100）。 */
uint8_t settings_get_volume(void);

/* 设置音量并安排 2 秒防抖写入 NVS。 */
esp_err_t settings_set_volume(uint8_t volume);

/* 播放位置（index 从 0 开始，offset 为 MP3 字节偏移）。 */
typedef struct {
    int    index;
    size_t offset;
    char   url[APP_SONG_URL_MAX];
} settings_position_t;

esp_err_t settings_load_position(settings_position_t *pos);
esp_err_t settings_save_position(int index, size_t offset, const char *url);
esp_err_t settings_clear_position(void);

#ifdef __cplusplus
}
#endif