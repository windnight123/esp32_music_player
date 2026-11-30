/*
 * music_player.h - 播放器状态机与对外控制接口
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PLAYER_STATE_IDLE = 0,
    PLAYER_STATE_BUFFERING,   /* 正在拉流/等首帧 */
    PLAYER_STATE_PLAYING,
    PLAYER_STATE_PAUSED,
    PLAYER_STATE_STOPPING,
    PLAYER_STATE_ERROR,
} player_state_t;

/* 初始化缓冲区、I2S、队列与互斥量（不启动播放）。 */
esp_err_t music_player_init(void);

/* 启动播放器任务并开始：拉歌曲列表 -> 播放第一首。可重复调用（例如网络恢复后）。 */
esp_err_t music_player_start(void);

/* 上电初始化用：只启动播放器任务并拉取歌曲列表，保持 IDLE，不自动播放。
 * 之后网页“播放”或串口 PLAY 才会真正出声。 */
esp_err_t music_player_start_idle(void);

/* 播放第 index 首，index 从 1 开始。 */
esp_err_t music_player_play_index(int index);

esp_err_t music_player_pause(void);
esp_err_t music_player_resume(void);
esp_err_t music_player_stop(void);
esp_err_t music_player_next(void);
esp_err_t music_player_prev(void);

/* 重新拉取歌曲列表（不改变当前播放）。 */
esp_err_t music_player_refresh_playlist(void);

/* seek：ratio 0..1（按文件字节比例）或绝对字节偏移。 */
esp_err_t music_player_seek_ratio(double ratio);
esp_err_t music_player_seek_bytes(size_t offset);
bool      music_player_seek_supported(void);

/* 启动时从 NVS 恢复的“上次播放位置”；不自动播放。 */
bool        music_player_has_resume(void);
esp_err_t   music_player_resume_last(void);
const char *music_player_resume_name(void);
int         music_player_resume_index(void);   /* 1-based，0 表示无 */
size_t      music_player_resume_offset(void);

/* 当前已消费到的字节位置（暂停时为暂停偏移）。 */
size_t      music_player_position_bytes(void);

/* 服务器健康状态变化（由 server_health 任务调用）。 */
void music_player_on_server_online(void);
void music_player_on_server_offline(void);

void music_player_print_status(void);
void music_player_print_playlist(void);

int         music_player_playlist_count(void);
int         music_player_current_index(void);   /* 0 表示无 */
const char *music_player_song_name(int index);  /* index 从 1 开始 */
const char *music_player_state_str(void);

/* 缓冲水位（Web UI / 诊断用） */
size_t music_player_mp3_available(void);
size_t music_player_mp3_capacity(void);
size_t music_player_pcm_available(void);
size_t music_player_pcm_capacity(void);

#ifdef __cplusplus
}
#endif