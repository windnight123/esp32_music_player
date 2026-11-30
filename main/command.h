/*
 * command.h - 串口命令
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 启动命令任务，从 stdin 读行。
 * 支持：PLAY <n> / PAUSE / RESUME / STOP / NEXT / PREV / LIST / STATUS / REFRESH / HELP */
esp_err_t command_start(void);

#ifdef __cplusplus
}
#endif