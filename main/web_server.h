/*
 * web_server.h - 板载 Web UI / 控制 API
 */
#pragma once

#include "esp_err.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 在 80 端口启动 HTTP 服务。需在 Wi-Fi / 播放器初始化之后调用。 */
esp_err_t web_server_start(void);

/* 构造与 /api/status 相同的 JSON 文本（SSE 复用）。 */
esp_err_t web_build_status_json(char *out, size_t cap);

#ifdef __cplusplus
}
#endif