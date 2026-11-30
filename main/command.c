/*
 * command.c - 串口命令行
 *
 * 用 fgets(stdin) 逐行读取（IDF 6.1 官方示例同样用法），不依赖 esp_console，
 * 避免引入 linenoise 的额外 RAM 与依赖。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"

#include "app_config.h"
#include "audio_i2s.h"
#include "command.h"
#include "music_player.h"
#include "settings.h"
#include "esp_log.h"

static const char *TAG = "cmd";

static void print_help(void)
{
    printf("\r\nCommands:\r\n"
           "  PLAY <n>   play song n (1-based)\r\n"
           "  PAUSE      pause playback\r\n"
           "  RESUME     resume playback\r\n"
           "  STOP       stop playback\r\n"
           "  NEXT       next song\r\n"
           "  PREV       previous song\r\n"
           "  VOL <0-100> set software volume\r\n"
           "  LIST       list songs\r\n"
           "  STATUS     show playback status\r\n"
           "  REFRESH    re-fetch song list from server\r\n"
           "  LOG <lvl>  debug/info/warn/error\\r\\n"
           "  HELP       this help\\r\\n");
}

static void handle_line(char *line)
{
    /* 去掉行尾 \r\n */
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n' ||
                       line[len - 1] == ' ' || line[len - 1] == '\t')) {
        line[--len] = '\0';
    }
    if (len == 0) {
        return;
    }

    char *cmd = strtok(line, " \t");
    if (cmd == NULL) {
        return;
    }
    char *arg = strtok(NULL, " \t");

    if (strcasecmp(cmd, "PLAY") == 0) {
        if (arg == NULL) {
            printf("usage: PLAY <n>\r\n");
            return;
        }
        int n = atoi(arg);
        if (n < 1 || n > music_player_playlist_count()) {
            printf("invalid index %d (playlist has %d song(s), use LIST)\r\n",
                   n, music_player_playlist_count());
            return;
        }
        music_player_play_index(n);
    } else if (strcasecmp(cmd, "PAUSE") == 0) {
        music_player_pause();
    } else if (strcasecmp(cmd, "RESUME") == 0) {
        music_player_resume();
    } else if (strcasecmp(cmd, "STOP") == 0) {
        music_player_stop();
    } else if (strcasecmp(cmd, "NEXT") == 0) {
        music_player_next();
    } else if (strcasecmp(cmd, "PREV") == 0) {
        music_player_prev();
    } else if (strcasecmp(cmd, "VOL") == 0 || strcasecmp(cmd, "VOLUME") == 0) {
        if (arg == NULL) {
            printf("volume = %u (usage: VOL <0-100>)\r\n",
                   (unsigned)settings_get_volume());
            return;
        }
        int v = atoi(arg);
        if (v < 0 || v > 100) {
            printf("invalid volume %d (0-100)\r\n", v);
            return;
        }
        settings_set_volume((uint8_t)v);
        printf("volume = %d\r\n", v);
    } else if (strcasecmp(cmd, "SEEK") == 0) {
        if (arg == NULL) {
            printf("usage: SEEK <0-100>\\r\\n");
            return;
        }
        double pct = atof(arg);
        if (pct < 0.0 || pct > 100.0) {
            printf("invalid percent %.1f (0-100)\\r\\n", pct);
            return;
        }
        esp_err_t e = music_player_seek_ratio(pct / 100.0);
        printf("seek: %s\\r\\n", esp_err_to_name(e));
    } else if (strcasecmp(cmd, "RESUME_LAST") == 0) {
        esp_err_t e = music_player_resume_last();
        printf("resume last: %s\\r\\n", esp_err_to_name(e));
    } else if (strcasecmp(cmd, "LIST") == 0) {
        music_player_print_playlist();
    } else if (strcasecmp(cmd, "STATUS") == 0) {
        music_player_print_status();
    } else if (strcasecmp(cmd, "REFRESH") == 0) {
        printf("refreshing playlist...\r\n");
        music_player_refresh_playlist();
    } else if (strcasecmp(cmd, "LOG") == 0) {
        if (arg == NULL) {
            printf("log level = %d (usage: LOG debug|info|warn|error)\\r\\n",
                   esp_log_level_get("*"));
            return;
        }
        esp_log_level_t lvl;
        if (strcasecmp(arg, "debug") == 0)      lvl = ESP_LOG_DEBUG;
        else if (strcasecmp(arg, "info") == 0)  lvl = ESP_LOG_INFO;
        else if (strcasecmp(arg, "warn") == 0)  lvl = ESP_LOG_WARN;
        else if (strcasecmp(arg, "error") == 0) lvl = ESP_LOG_ERROR;
        else { printf("invalid level %s\\r\\n", arg); return; }
        esp_log_level_set("*", lvl);
        printf("log level = %s\\r\\n", arg);
    } else if (strcasecmp(cmd, "HELP") == 0 || strcasecmp(cmd, "?") == 0) {
        print_help();
    } else {
        printf("unknown command: %s (type HELP)\r\n", cmd);
    }
}

static void command_task(void *arg)
{
    (void)arg;

    char line[128];
    print_help();

    for (;;) {
        if (fgets(line, sizeof(line), stdin) == NULL) {
            /* stdin 还没数据（或 UART 未接）：让出 CPU，不忙等 */
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        ESP_LOGD(TAG, "rx: %s", line);
        handle_line(line);
    }
}

esp_err_t command_start(void)
{
    BaseType_t ok = xTaskCreatePinnedToCore(command_task, "cmd",
                                            APP_STACK_CMD, NULL, APP_PRIO_CMD,
                                            NULL, APP_CORE_0);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "create command task failed");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}