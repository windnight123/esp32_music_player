/*
 * player_error.c - 统一错误状态实现（临界区保护，Web/串口可并发读）
 */
#include <string.h>

#include "freertos/FreeRTOS.h"

#include "esp_timer.h"

#include "player_error.h"

static player_error_info_t s_info;
static portMUX_TYPE        s_lock = portMUX_INITIALIZER_UNLOCKED;

static bool is_retryable(player_error_code_t code)
{
    return code == PLAYER_ERROR_WIFI || code == PLAYER_ERROR_SERVER ||
           code == PLAYER_ERROR_HTTP;
}

void player_error_set(player_error_code_t code, int detail, const char *source)
{
    portENTER_CRITICAL(&s_lock);
    s_info.code         = code;
    s_info.detail       = detail;
    s_info.retryable    = is_retryable(code);
    s_info.timestamp_ms = (uint32_t)(esp_timer_get_time() / 1000);
    memset(s_info.source, 0, sizeof(s_info.source));
    if (source != NULL) {
        strncpy(s_info.source, source, sizeof(s_info.source) - 1);
    }
    portEXIT_CRITICAL(&s_lock);
}

void player_error_clear(void)
{
    portENTER_CRITICAL(&s_lock);
    memset(&s_info, 0, sizeof(s_info));
    s_info.code = PLAYER_ERROR_NONE;
    portEXIT_CRITICAL(&s_lock);
}

player_error_info_t player_error_get(void)
{
    player_error_info_t copy;
    portENTER_CRITICAL(&s_lock);
    copy = s_info;
    portEXIT_CRITICAL(&s_lock);
    return copy;
}

const char *player_error_code_str(player_error_code_t code)
{
    switch (code) {
    case PLAYER_ERROR_NONE:    return "NONE";
    case PLAYER_ERROR_WIFI:    return "WIFI";
    case PLAYER_ERROR_SERVER:  return "SERVER";
    case PLAYER_ERROR_HTTP:    return "HTTP";
    case PLAYER_ERROR_DECODE:  return "DECODE";
    case PLAYER_ERROR_AUDIO:   return "AUDIO";
    case PLAYER_ERROR_MEMORY:  return "MEMORY";
    case PLAYER_ERROR_NVS:     return "NVS";
    case PLAYER_ERROR_UNKNOWN: return "UNKNOWN";
    default:                   return "UNKNOWN";
    }
}

const char *player_error_text(player_error_code_t code)
{
    switch (code) {
    case PLAYER_ERROR_NONE:    return "无错误";
    case PLAYER_ERROR_WIFI:    return "Wi-Fi 断开";
    case PLAYER_ERROR_SERVER:  return "电脑服务器不可用";
    case PLAYER_ERROR_HTTP:    return "HTTP 流失败";
    case PLAYER_ERROR_DECODE:  return "解码失败";
    case PLAYER_ERROR_AUDIO:   return "I2S/音频失败";
    case PLAYER_ERROR_MEMORY:  return "内存不足";
    case PLAYER_ERROR_NVS:     return "NVS 失败";
    case PLAYER_ERROR_UNKNOWN: return "未知错误";
    default:                   return "未知错误";
    }
}