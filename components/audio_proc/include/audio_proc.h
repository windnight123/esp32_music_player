#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 位深/声道 -> 16 bit 立体声 */
esp_err_t pcm_to_s16_stereo(const uint8_t *src, size_t bytes, uint8_t bits_per_sample,
                            uint8_t channels, int16_t *dst, size_t dst_cap_frames,
                            size_t *out_frames);

/* 整数倍流式重采样（R1：仅用于 8 kHz–96 kHz 之外的极端采样率） */
#define RESAMPLER_MAX_TAPS 63
#define RESAMPLER_HIST_FRAMES 64

typedef struct {
    uint32_t in_rate;
    uint32_t out_rate;
    uint8_t  mode;      /* 0=直通 1=抽取 2=插值 */
    uint8_t  factor;    /* 抽取 D 或插值 L */
    uint8_t  taps;
    int16_t  coef[RESAMPLER_MAX_TAPS];
    int16_t  hist[RESAMPLER_HIST_FRAMES][2];
    uint8_t  head;
    uint32_t hist_n;
} resampler_t;

esp_err_t resampler_init(resampler_t *rs, uint32_t in_rate, uint32_t out_rate);
void      resampler_reset(resampler_t *rs);
size_t    resampler_process(resampler_t *rs, const int16_t *in, size_t in_frames,
                            int16_t *out, size_t out_cap_frames);
size_t    resampler_max_out(size_t in_frames, const resampler_t *rs);

/* WAV / FLAC 容器头：用于 seek/暂停续播时重建可解码的起始流 */
#define CONTAINER_PREFIX_MAX 8192

typedef enum {
    CONTAINER_NONE = 0,
    CONTAINER_WAV,
    CONTAINER_FLAC,
} container_type_t;

typedef struct {
    container_type_t type;
    size_t   prefix_len;    /* 需要前置的字节数 */
    size_t   data_offset;   /* WAV: data 负载起点（绝对偏移） */
    uint16_t block_align;   /* WAV: 每帧字节数 */
    uint16_t format_tag;    /* WAV: 1=PCM, 3=IEEE float */
    uint8_t  channels;
    uint8_t  bits_per_sample;
    uint32_t sample_rate;
} container_info_t;

esp_err_t container_prefix_parse(const uint8_t *buf, size_t len, container_info_t *out);

/* 复制并修补前缀；start_offset 为实际应请求的 Range 起点。
 * 返回 out_len=0 表示无需前置（从 0 或格式不支持）。 */
esp_err_t container_prefix_build_resume(const container_info_t *ci, const uint8_t *src,
                                        size_t src_len, size_t file_size,
                                        size_t want_offset, uint8_t *out, size_t cap,
                                        size_t *out_len, size_t *start_offset);

#ifdef __cplusplus
}
#endif
