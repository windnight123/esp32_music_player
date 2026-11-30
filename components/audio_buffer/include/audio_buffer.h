/*
 * audio_buffer.h - 线程安全的字节环形缓冲区（PSRAM 优先）
 *
 * 底层使用 ESP-IDF FreeRTOS RingBuffer 的 BYTEBUF 模式：
 *   - xRingbufferCreateWithCaps() 允许指定内存能力，优先落到 PSRAM；
 *   - send/receive 自带阻塞与超时，任务间无需额外加锁；
 *   - receive 返回的是环内指针，拷贝后必须归还 item。
 *
 * 本模块把「单次写入长度可能超过环容量」「读侧希望一次拿到尽可能多连续字节」
 * 这两个细节封装掉，对上只暴露字节流语义。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct audio_buffer *audio_buffer_t;

/* 创建缓冲区。size 为字节容量。优先 PSRAM，失败回退内部 RAM。
 * name 仅用于日志。 */
esp_err_t audio_buffer_create(audio_buffer_t *out, size_t size, const char *name);

/* 销毁缓冲区。允许 *buf == NULL。 */
esp_err_t audio_buffer_destroy(audio_buffer_t *buf);

/* 写入数据，最多等待 timeout_ms。返回实际写入字节数（可能小于 len，
 * 表示超时/被取消）。timeout_ms == UINT32_MAX 表示永久等待。
 * 内部按 4 KB 分块，避免超过 BYTEBUF 单条目的上限。 */
size_t audio_buffer_write(audio_buffer_t buf, const void *data, size_t len,
                          uint32_t timeout_ms);

/* 读取最多 max_len 字节，最多等待 timeout_ms。
 * 返回实际读出字节数；0 表示超时或缓冲为空。 */
size_t audio_buffer_read(audio_buffer_t buf, void *dst, size_t max_len,
                         uint32_t timeout_ms);

/* 当前可读字节数。 */
size_t audio_buffer_available(audio_buffer_t buf);

/* 当前可写字节数（近似值，ByteBuf 有少量头部开销）。 */
size_t audio_buffer_free(audio_buffer_t buf);

/* 丢弃全部未读数据。 */
void audio_buffer_flush(audio_buffer_t buf);

/* 容量（创建时指定）。 */
size_t audio_buffer_capacity(audio_buffer_t buf);

/* 是否落在 PSRAM（用于日志/诊断）。 */
bool audio_buffer_in_psram(audio_buffer_t buf);

#ifdef __cplusplus
}
#endif