/*
 * mp3_decoder.h - MP3 流式解码任务（esp_audio_codec / simple_dec）
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_audio_simple_dec.h"

#include "audio_buffer.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 首次解出 PCM 或格式变化时回调（在解码任务上下文）。 */
typedef void (*mp3_decoder_format_cb_t)(uint32_t sample_rate, uint8_t channels,
                                        uint8_t bits_per_sample, void *user);

/* 解码结束/失败回调（在解码任务上下文）。 */
typedef void (*mp3_decoder_done_cb_t)(esp_err_t result, uint32_t frames,
                                      void *user);

/* 启动解码任务：从 mp3 环读到 pcm 环（单声道会上混为立体声）。
 * dec_type 由播放器按文件扩展名选择（MP3/FLAC/AAC/M4A/OGG）。 */
esp_err_t mp3_decoder_start(audio_buffer_t mp3, audio_buffer_t pcm,
                            esp_audio_simple_dec_type_t dec_type,
                            mp3_decoder_format_cb_t format_cb,
                            mp3_decoder_done_cb_t done_cb, void *user);

/* 停止解码任务（会等待任务退出并关闭解码器）。 */
esp_err_t mp3_decoder_stop(void);

/* 告诉解码器“HTTP 已写完，MP3 环不会再进新数据”；
 * 解码器排空后会做一次 eos flush，然后回调 done。 */
void mp3_decoder_set_eos(bool eos);

void mp3_decoder_set_paused(bool paused);

bool     mp3_decoder_is_running(void);
uint32_t mp3_decoder_frames(void);
uint32_t mp3_decoder_errors(void);

#ifdef __cplusplus
}
#endif