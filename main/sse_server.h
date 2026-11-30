/*
 * sse_server.h - 独立 SSE 推送（81 端口）
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t sse_server_start(void);

#ifdef __cplusplus
}
#endif