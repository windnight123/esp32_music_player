/*
 * music_http.h - 电脑端音乐服务器的 HTTP 客户端
 *   - music_http_get_text(): 同步拉取小段文本（歌曲列表 JSON）
 *   - music_http_start():   启动独立任务，边下边写 MP3 环（真正的流式）
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#include "audio_buffer.h"

#ifdef __cplusplus
extern "C" {
#endif

/* done 回调在 HTTP 任务上下文执行，不要在里面做阻塞操作。
 * result: ESP_OK 表示整首下载完成；其他值为失败/取消。
 * bytes:  实际写入 MP3 环的字节数。 */
typedef void (*music_http_done_cb_t)(esp_err_t result, int http_status,
                                     size_t bytes, void *user);

/* 同步 GET 文本。out 会补 '\0'。 */
esp_err_t music_http_get_text(const char *url, char *out, size_t out_size,
                              size_t *out_len);

/* 启动流式下载任务：保持一条 HTTP 连接，边读边写 MP3 环。
 * total_size 来自 /api/music 的 size 字段，用于校验/状态显示（可为 0）。
 * start_offset > 0 时用 Range 从该偏移续流（服务器必须返回 206）。
 * 同一时刻只允许一个。 */
esp_err_t music_http_start(const char *url, audio_buffer_t mp3_buf,
                           size_t total_size, music_http_done_cb_t done_cb,
                           void *user);

/* prefix/prefix_len：续播时先写入 MP3 环的容器头（WAV/FLAC 用），可为 NULL。 */
esp_err_t music_http_start_ex(const char *url, audio_buffer_t mp3_buf,
                              size_t total_size, size_t start_offset,
                              const uint8_t *prefix, size_t prefix_len,
                              music_http_done_cb_t done_cb, void *user);

/* 同步取文件头部（Range: bytes=0-(cap-1)），用于解析 WAV/FLAC 容器头。 */
esp_err_t music_http_fetch_prefix(const char *url, uint8_t *buf, size_t cap,
                                  size_t *out_len);

/* 取消并等待任务退出。 */
esp_err_t music_http_stop(void);

bool music_http_is_running(void);
int64_t music_http_content_length(void);
size_t  music_http_bytes_received(void);
int     music_http_last_status(void);

#ifdef __cplusplus
}
#endif