/*
 * audio_i2s.h - I2S0 TX（MAX98357A）输出与播放任务
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "audio_buffer.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*audio_i2s_finished_cb_t)(void *user);

/* 初始化 I2S 通道（不启动播放任务）。 */
esp_err_t audio_i2s_init(void);

/* 启动播放任务：从 pcm 环取数据写 I2S。
 * sample_rate 为初始采样率，解码器可随后调用 audio_i2s_request_format()
 * 动态改。ring 为空且 audio_i2s_set_eos(true) 后回调 finished_cb。 */
esp_err_t audio_i2s_start(audio_buffer_t pcm, uint32_t sample_rate,
                          audio_i2s_finished_cb_t finished_cb, void *user);

/* 停止播放任务并等待其退出（不关闭 I2S 通道，避免反复 enable/disable 爆音）。 */
esp_err_t audio_i2s_stop(void);

/* 请求动态改采样率/声道数。真正重配在 I2S 任务上下文里、下一次取数据前完成。
 * channels 仅用于校验（1/2）；输出始终为立体声，单声道由解码侧上混。 */
esp_err_t audio_i2s_request_format(uint32_t sample_rate, uint8_t channels);

/* 暂停/恢复：暂停时不消费 PCM 环，DMA 由 auto_clear 输出静音。 */
void audio_i2s_set_paused(bool paused);
bool audio_i2s_is_paused(void);

/* 标记“解码已结束”，供 I2S 任务判断 PCM 环排空后回调 finished。 */
void audio_i2s_set_eos(bool eos);

/* 直接写一段 PCM（调试/自检用，要求当前没有播放任务在跑）。 */
esp_err_t audio_i2s_write_raw(const void *data, size_t len, size_t *written,
                              uint32_t timeout_ms);

/* 软件音量 0-100（默认 APP_VOLUME_DEFAULT）。0=静音，100=0 dB。
 * 在 I2S 任务写 DMA 前逐样本应用，带 int16 饱和。 */
void    audio_i2s_set_volume(uint8_t volume);
void    audio_i2s_fade_in(uint32_t ms);
void    audio_i2s_fade_out(uint32_t ms);
uint8_t audio_i2s_get_volume(void);

/* 统计 */
uint32_t audio_i2s_underrun_count(void);
uint32_t audio_i2s_bytes_written(void);
uint32_t audio_i2s_current_rate(void);
uint8_t  audio_i2s_current_channels(void);
bool     audio_i2s_task_running(void);

/* 运行时切换 slot 格式：true=左对齐(MSB/LJ)，false=Philips。
 * 用于自检确认模块批次支持的格式；需在没有播放任务时调用。 */
esp_err_t audio_i2s_set_slot_format(bool left_justified);

#ifdef __cplusplus
}
#endif