/* test_audio_proc.c - audio_proc 组件单元测试 */
#include <string.h>

#include "unity.h"
#include "audio_proc.h"

TEST_CASE("pcm 16-bit stereo to s16", "[audio_proc]")
{
    uint8_t src[8] = { 0x34, 0x12, 0x78, 0x56, 0xFF, 0xFF, 0x00, 0x80 };
    int16_t dst[2 * 2];
    size_t  frames = 0;
    TEST_ASSERT_EQUAL(ESP_OK, pcm_to_s16_stereo(src, sizeof(src), 16, 2, dst, 2, &frames));
    TEST_ASSERT_EQUAL_UINT(2, frames);
    TEST_ASSERT_EQUAL_INT16(0x1234, dst[0]);
    TEST_ASSERT_EQUAL_INT16(0x5678, dst[1]);
    TEST_ASSERT_EQUAL_INT16(-1, dst[2]);
    TEST_ASSERT_EQUAL_INT16(-32768, dst[3]);
}

TEST_CASE("pcm 24-bit mono to s16 stereo", "[audio_proc]")
{
    uint8_t src[6] = { 0x00, 0x00, 0x40,   /* +0x400000 -> +0x4000 */
                       0x00, 0x00, 0xC0 };  /* -0x400000 -> -0x4000 */
    int16_t dst[4];
    size_t  frames = 0;
    TEST_ASSERT_EQUAL(ESP_OK, pcm_to_s16_stereo(src, sizeof(src), 24, 1, dst, 2, &frames));
    TEST_ASSERT_EQUAL_UINT(2, frames);
    TEST_ASSERT_EQUAL_INT16(0x4000, dst[0]);
    TEST_ASSERT_EQUAL_INT16(0x4000, dst[1]);
    TEST_ASSERT_EQUAL_INT16(-0x4000, dst[2]);
    TEST_ASSERT_EQUAL_INT16(-0x4000, dst[3]);
}

TEST_CASE("pcm 8-bit unsigned", "[audio_proc]")
{
    uint8_t src[2] = { 0x80, 0xFF };
    int16_t dst[4];
    size_t  frames = 0;
    TEST_ASSERT_EQUAL(ESP_OK, pcm_to_s16_stereo(src, sizeof(src), 8, 1, dst, 2, &frames));
    TEST_ASSERT_EQUAL_INT16(0, dst[0]);
    TEST_ASSERT_EQUAL_INT16(0x7F00, dst[2]);
}

TEST_CASE("pcm rejects 3 channels", "[audio_proc]")
{
    uint8_t src[6] = { 0 };
    int16_t dst[4];
    size_t  frames = 0;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED,
                      pcm_to_s16_stereo(src, sizeof(src), 16, 3, dst, 4, &frames));
}

TEST_CASE("resampler decimate 2", "[audio_proc]")
{
    static int16_t in[200 * 2];
    static int16_t out[512 * 2];
    for (int i = 0; i < 200; i++) {
        in[i * 2] = in[i * 2 + 1] = 1000;
    }
    resampler_t rs;
    TEST_ASSERT_EQUAL(ESP_OK, resampler_init(&rs, 192000, 96000));
    size_t n = resampler_process(&rs, in, 200, out, 512);
    TEST_ASSERT_GREATER_THAN(60, (int)n);
    TEST_ASSERT_LESS_THAN(80, (int)n);
    TEST_ASSERT_INT16_WITHIN(8, 1000, out[(n - 1) * 2]);
}

TEST_CASE("resampler interpolate 2", "[audio_proc]")
{
    static int16_t in[200 * 2];
    static int16_t out[512 * 2];
    for (int i = 0; i < 200; i++) {
        in[i * 2] = in[i * 2 + 1] = 1000;
    }
    resampler_t rs;
    TEST_ASSERT_EQUAL(ESP_OK, resampler_init(&rs, 4000, 8000));
    size_t n = resampler_process(&rs, in, 200, out, 512);
    TEST_ASSERT_GREATER_THAN(300, (int)n);
    TEST_ASSERT_LESS_THAN(400, (int)n);
    TEST_ASSERT_INT16_WITHIN(8, 1000, out[(n - 1) * 2]);
}

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static size_t make_wav(uint8_t *p, size_t pcm_bytes)
{
    memcpy(p, "RIFF", 4);
    put32(p + 4, (uint32_t)(36 + pcm_bytes));
    memcpy(p + 8, "WAVEfmt ", 8);
    put32(p + 16, 16);
    put16(p + 20, 1);      /* PCM */
    put16(p + 22, 2);
    put32(p + 24, 44100);
    put32(p + 28, 44100 * 4);
    put16(p + 32, 4);
    put16(p + 34, 16);
    memcpy(p + 36, "data", 4);
    put32(p + 40, (uint32_t)pcm_bytes);
    return 44;
}

TEST_CASE("container wav parse and resume header", "[audio_proc]")
{
    uint8_t file[44] = { 0 };
    size_t  hdr = make_wav(file, 956);
    TEST_ASSERT_EQUAL_UINT(44, hdr);

    container_info_t ci;
    TEST_ASSERT_EQUAL(ESP_OK, container_prefix_parse(file, sizeof(file), &ci));
    TEST_ASSERT_EQUAL(CONTAINER_WAV, ci.type);
    TEST_ASSERT_EQUAL_UINT(44, ci.data_offset);
    TEST_ASSERT_EQUAL_UINT(4, ci.block_align);
    TEST_ASSERT_EQUAL_UINT(44100, ci.sample_rate);

    uint8_t out[128];
    size_t  out_len = 0, start = 0;
    TEST_ASSERT_EQUAL(ESP_OK, container_prefix_build_resume(&ci, file, sizeof(file),
                                                            1000, 500, out, sizeof(out),
                                                            &out_len, &start));
    TEST_ASSERT_EQUAL_UINT(44, out_len);
    TEST_ASSERT_EQUAL_UINT(500, start);
    TEST_ASSERT_EQUAL_UINT32(500, (uint32_t)out[40] | ((uint32_t)out[41] << 8) |
                                  ((uint32_t)out[42] << 16) | ((uint32_t)out[43] << 24));
    TEST_ASSERT_EQUAL_UINT32(536, (uint32_t)out[4] | ((uint32_t)out[5] << 8) |
                                  ((uint32_t)out[6] << 16) | ((uint32_t)out[7] << 24));
}

TEST_CASE("container flac parse and resume flag", "[audio_proc]")
{
    uint8_t file[42] = { 0 };
    memcpy(file, "fLaC", 4);
    file[4] = 0x00;          /* 非最后一块, type 0 */
    file[5] = 0; file[6] = 0; file[7] = 34;   /* 24-bit 大端 */

    container_info_t ci;
    TEST_ASSERT_EQUAL(ESP_OK, container_prefix_parse(file, sizeof(file), &ci));
    TEST_ASSERT_EQUAL(CONTAINER_FLAC, ci.type);
    TEST_ASSERT_EQUAL_UINT(42, ci.prefix_len);

    uint8_t out[64];
    size_t  out_len = 0, start = 0;
    TEST_ASSERT_EQUAL(ESP_OK, container_prefix_build_resume(&ci, file, sizeof(file),
                                                            100000, 5000, out, sizeof(out),
                                                            &out_len, &start));
    TEST_ASSERT_EQUAL_UINT(42, out_len);
    TEST_ASSERT_EQUAL_UINT(5000, start);
    TEST_ASSERT_EQUAL_HEX8(0x80, out[4]);
}
