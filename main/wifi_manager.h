/*
 * wifi_manager.h - Wi-Fi Station（连接电脑热点）+ 断线重连
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化 NVS / netif / event loop / Wi-Fi，并以 STA 模式连接 APP_WIFI_SSID。
 * 内部启动断线重连任务，断线后按 1s→30s 指数退避无限重试。 */
esp_err_t wifi_manager_init(void);

/* 阻塞等待首次拿到 IP。 */
esp_err_t wifi_manager_wait_connected(uint32_t timeout_ms);

bool wifi_manager_is_connected(void);

/* 返回点分十进制 IP；未连接时返回 "0.0.0.0"。 */
const char *wifi_manager_get_ip(void);

/* 当前 AP 的 RSSI（dBm），失败返回 0。 */
int8_t wifi_manager_get_rssi(void);

#ifdef __cplusplus
}
#endif