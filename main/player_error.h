/*
 * player_error.h - 播放器统一错误状态
 *
 * 目的：把散落在 HTTP/解码/I2S/内存/服务器路径的错误收敛成一套可查询字段，
 * 供 /api/status、串口 STATUS 和后续重试策略使用。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PLAYER_ERROR_NONE = 0,
    PLAYER_ERROR_WIFI,
    PLAYER_ERROR_SERVER,
    PLAYER_ERROR_HTTP,
    PLAYER_ERROR_DECODE,
    PLAYER_ERROR_AUDIO,
    PLAYER_ERROR_MEMORY,
    PLAYER_ERROR_NVS,
    PLAYER_ERROR_UNKNOWN,
} player_error_code_t;

typedef struct {
    player_error_code_t code;
    int                 detail;       /* esp_err_t / HTTP 状态码 / 自定义 */
    char                source[16];   /* "http"/"decoder"/"i2s"/... */
    bool                retryable;
    uint32_t            timestamp_ms; /* esp_timer 毫秒 */
} player_error_info_t;

void player_error_set(player_error_code_t code, int detail, const char *source);
void player_error_clear(void);
player_error_info_t player_error_get(void);

const char *player_error_code_str(player_error_code_t code);
const char *player_error_text(player_error_code_t code);

#ifdef __cplusplus
}
#endif