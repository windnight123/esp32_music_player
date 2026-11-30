/* container_prefix.c - WAV / FLAC 容器头解析与续播头重建 */
#include <string.h>

#include "audio_proc.h"

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
/* FLAC 的 metadata block length 是 24-bit 大端 */
static uint32_t rd24be(const uint8_t *p)
{
    return (uint32_t)(((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[2]);
}
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                     ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
}
static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static esp_err_t parse_wav(const uint8_t *buf, size_t len, container_info_t *out)
{
    if (len < 12) {
        return ESP_ERR_NOT_FOUND;
    }
    if (memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    bool     have_fmt = false;
    uint16_t tag = 0, block_align = 0;
    uint8_t  channels = 0, bits = 0;
    uint32_t rate = 0;

    size_t pos = 12;
    while (pos + 8 <= len) {
        uint32_t sz = rd32(buf + pos + 4);
        if (memcmp(buf + pos, "fmt ", 4) == 0) {
            if (pos + 8 + 16 > len) {
                return ESP_ERR_NOT_FOUND;
            }
            tag         = rd16(buf + pos + 8);
            channels    = (uint8_t)rd16(buf + pos + 10);
            rate        = rd32(buf + pos + 12);
            block_align = rd16(buf + pos + 20);
            bits        = (uint8_t)rd16(buf + pos + 22);
            have_fmt    = true;
        } else if (memcmp(buf + pos, "data", 4) == 0) {
            if (!have_fmt) {
                return ESP_ERR_INVALID_STATE;
            }
            if (block_align == 0) {
                block_align = (uint16_t)(channels * ((bits + 7) / 8));
            }
            memset(out, 0, sizeof(*out));
            out->type            = CONTAINER_WAV;
            out->prefix_len      = pos + 8;
            out->data_offset     = pos + 8;
            out->block_align     = block_align;
            out->format_tag      = tag;
            out->channels        = channels;
            out->bits_per_sample = bits;
            out->sample_rate     = rate;
            return ESP_OK;
        }

        size_t next = pos + 8 + sz + (sz & 1u);
        if (next <= pos || next > len) {
            return ESP_ERR_NOT_FOUND;
        }
        pos = next;
    }
    return ESP_ERR_NOT_FOUND;
}

static esp_err_t parse_flac(const uint8_t *buf, size_t len, container_info_t *out)
{
    if (len < 8) {
        return ESP_ERR_NOT_FOUND;
    }
    if (memcmp(buf, "fLaC", 4) != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t  hdr  = buf[4];
    uint32_t blen = rd24be(buf + 5);
    uint8_t  type = hdr & 0x7F;
    if (type != 0 || blen != 34) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (len < 4 + 4 + 34) {
        return ESP_ERR_NOT_FOUND;
    }

    const uint8_t *si = buf + 8;
    uint32_t rate = ((uint32_t)si[10] << 12) | ((uint32_t)si[11] << 4) | (si[12] >> 4);
    uint8_t  ch   = (uint8_t)(((si[12] >> 1) & 0x07) + 1);
    uint8_t  bits = (uint8_t)((((si[12] & 0x01) << 4) | (si[13] >> 4)) + 1);

    memset(out, 0, sizeof(*out));
    out->type            = CONTAINER_FLAC;
    out->prefix_len      = 4 + 4 + 34;
    out->data_offset     = out->prefix_len;
    out->channels        = ch;
    out->bits_per_sample = bits;
    out->sample_rate     = rate;
    return ESP_OK;
}

esp_err_t container_prefix_parse(const uint8_t *buf, size_t len, container_info_t *out)
{
    if (buf == NULL || out == NULL || len < 4) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    if (memcmp(buf, "RIFF", 4) == 0) {
        return parse_wav(buf, len, out);
    }
    if (memcmp(buf, "fLaC", 4) == 0) {
        return parse_flac(buf, len, out);
    }
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t container_prefix_build_resume(const container_info_t *ci, const uint8_t *src,
                                        size_t src_len, size_t file_size,
                                        size_t want_offset, uint8_t *out, size_t cap,
                                        size_t *out_len, size_t *start_offset)
{
    if (ci == NULL || out == NULL || out_len == NULL || start_offset == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_len      = 0;
    *start_offset = want_offset;

    if (ci->type == CONTAINER_NONE || ci->prefix_len == 0 ||
        ci->prefix_len > src_len || ci->prefix_len > cap ||
        ci->prefix_len < 8) {
        return ESP_OK;
    }

    if (ci->type == CONTAINER_WAV) {
        if (ci->data_offset < 8 || ci->data_offset > ci->prefix_len) {
            return ESP_ERR_INVALID_STATE;
        }
        size_t ba = ci->block_align ? ci->block_align : 1;
        size_t start = want_offset;
        if (start <= ci->data_offset) {
            *start_offset = 0;
            *out_len      = 0;
            return ESP_OK;
        }
        size_t rel = start - ci->data_offset;
        rel -= rel % ba;
        start = ci->data_offset + rel;
        if (start >= file_size) {
            *start_offset = 0;
            *out_len      = 0;
            return ESP_OK;
        }

        if (out != src) {
            memcpy(out, src, ci->prefix_len);
        }
        size_t remaining = file_size - start;
        wr32(out + 4, (uint32_t)(ci->prefix_len + remaining - 8));
        wr32(out + ci->data_offset - 4, (uint32_t)remaining);

        *out_len      = ci->prefix_len;
        *start_offset = start;
        return ESP_OK;
    }

    if (ci->type == CONTAINER_FLAC) {
        if (want_offset < ci->prefix_len) {
            *start_offset = 0;
            *out_len      = 0;
            return ESP_OK;
        }
        if (out != src) {
            memcpy(out, src, ci->prefix_len);
        }
        out[4] |= 0x80;   /* 只保留 STREAMINFO，标记为最后一个 metadata block */
        *out_len      = ci->prefix_len;
        *start_offset = want_offset;
        return ESP_OK;
    }

    return ESP_OK;
}
