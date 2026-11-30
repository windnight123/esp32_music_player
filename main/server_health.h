/*
 * server_health.h - 电脑端音乐服务器健康状态
 */
#pragma once

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SERVER_STATE_UNKNOWN = 0,
    SERVER_STATE_ONLINE,
    SERVER_STATE_OFFLINE,
} server_state_t;

esp_err_t server_health_start(void);
server_state_t server_health_get(void);
const char *server_health_state_str(void);
const char *server_health_error(void);
uint32_t server_health_last_ok_ms(void);

#ifdef __cplusplus
}
#endif