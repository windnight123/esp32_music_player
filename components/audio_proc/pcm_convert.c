/* pcm_convert.c - 各种位深/声道 PCM 统一成 16 bit 立体声 */
#include <string.h>

#include "audio_proc.h"

static int32_t le16(const uint8_t *p) { return (int32_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)); }
static int32_t le24(const uint8_t *p)
{
    int32_t v = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
    if (v & 0x00800000) {
        v |= (int32_t)0xFF000000;
    }
    return v;
}
static int32_t le32(const uint8_t *p)
{
    return (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                     ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
}

static inline int16_t sat16(int32_t v)
{
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

esp_err_t pcm_to_s16_stereo(const uint8_t *src, size_t bytes, uint8_t bits_per_sample,
                            uint8_t channels, int16_t *dst, size_t dst_cap_frames,
                            size_t *out_frames)
{
    if (src == NULL || dst == NULL || out_frames == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (channels != 1 && channels != 2) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    size_t bps;
    switch (bits_per_sample) {
    case 8:  bps = 1; break;
    case 16: bps = 2; break;
    case 24: bps = 3; break;
    case 32: bps = 4; break;
    default: return ESP_ERR_NOT_SUPPORTED;
    }

    size_t frame_bytes = bps * channels;
    size_t frames = bytes / frame_bytes;
    if (frames > dst_cap_frames) {
        return ESP_ERR_INVALID_SIZE;
    }

    for (size_t i = 0; i < frames; i++) {
        const uint8_t *p = src + i * frame_bytes;
        int16_t s[2];
        for (size_t c = 0; c < channels; c++) {
            const uint8_t *q = p + c * bps;
            int32_t v;
            switch (bits_per_sample) {
            case 8:
                v = ((int32_t)q[0] - 128) << 8;
                break;
            case 16:
                v = (int16_t)le16(q);
                break;
            case 24:
                v = le24(q) >> 8;
                break;
            default:
                v = le32(q) >> 16;
                break;
            }
            s[c] = sat16(v);
        }
        dst[i * 2] = s[0];
        dst[i * 2 + 1] = (channels == 1) ? s[0] : s[1];
    }

    *out_frames = frames;
    return ESP_OK;
}
