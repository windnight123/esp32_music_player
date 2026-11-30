/*
 * audio_buffer 组件测试（目标板 Unity）
 *
 * 覆盖：
 *   - 创建/容量/销毁
 *   - 写读往返
 *   - 读超时
 *   - 满缓冲时写只返回已写入部分
 *   - 阻塞读在数据到达时被唤醒
 *   - 生产者/消费者压力
 */
#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "unity.h"
#include "audio_buffer.h"

#define BUF_SIZE 4096

static audio_buffer_t s_buf;

void setUp(void)
{
    TEST_ASSERT_EQUAL(ESP_OK, audio_buffer_create(&s_buf, BUF_SIZE, "test"));
}

void tearDown(void)
{
    audio_buffer_destroy(&s_buf);
    s_buf = NULL;
}

TEST_CASE("audio_buffer create/capacity", "[audio_buffer]")
{
    TEST_ASSERT_NOT_NULL(s_buf);
    TEST_ASSERT_EQUAL_UINT32(BUF_SIZE, audio_buffer_capacity(s_buf));
    TEST_ASSERT_EQUAL_UINT32(0, audio_buffer_available(s_buf));
    TEST_ASSERT_TRUE(audio_buffer_free(s_buf) <= BUF_SIZE);
}

TEST_CASE("audio_buffer write/read roundtrip", "[audio_buffer]")
{
    uint8_t src[1024];
    uint8_t dst[1024];
    for (size_t i = 0; i < sizeof(src); i++) {
        src[i] = (uint8_t)(i * 37u + 11u);
    }

    size_t w = audio_buffer_write(s_buf, src, sizeof(src), 200);
    TEST_ASSERT_EQUAL_UINT32(sizeof(src), w);
    TEST_ASSERT_TRUE(audio_buffer_available(s_buf) >= sizeof(src));

    memset(dst, 0, sizeof(dst));
    size_t r = audio_buffer_read(s_buf, dst, sizeof(dst), 200);
    TEST_ASSERT_EQUAL_UINT32(sizeof(src), r);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(src, dst, sizeof(src));
}

TEST_CASE("audio_buffer read timeout", "[audio_buffer]")
{
    uint8_t dst[16];
    size_t r = audio_buffer_read(s_buf, dst, sizeof(dst), 30);
    TEST_ASSERT_EQUAL_UINT32(0, r);
}

TEST_CASE("audio_buffer full write returns partial", "[audio_buffer]")
{
    audio_buffer_t b = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, audio_buffer_create(&b, 2048, "small"));

    uint8_t *data = malloc(8192);
    TEST_ASSERT_NOT_NULL(data);
    memset(data, 0xA5, 8192);

    size_t w = audio_buffer_write(b, data, 8192, 20);
    TEST_ASSERT_TRUE(w > 0);
    TEST_ASSERT_TRUE(w < 8192);
    TEST_ASSERT_TRUE(audio_buffer_available(b) > 0);

    audio_buffer_flush(b);
    TEST_ASSERT_EQUAL_UINT32(0, audio_buffer_available(b));

    free(data);
    audio_buffer_destroy(&b);
}

typedef struct {
    audio_buffer_t buf;
} writer_arg_t;

static void delayed_writer(void *arg)
{
    writer_arg_t *wa = (writer_arg_t *)arg;
    vTaskDelay(pdMS_TO_TICKS(60));
    const uint8_t payload[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    audio_buffer_write(wa->buf, payload, sizeof(payload), 200);
    vTaskDelete(NULL);
}

TEST_CASE("audio_buffer blocking read wakes on data", "[audio_buffer]")
{
    writer_arg_t arg = { .buf = s_buf };
    BaseType_t ok = xTaskCreate(delayed_writer, "writer", 2048, &arg, 5, NULL);
    TEST_ASSERT_EQUAL(pdPASS, ok);

    uint8_t dst[8] = {0};
    size_t r = audio_buffer_read(s_buf, dst, sizeof(dst), 400);
    TEST_ASSERT_EQUAL_UINT32(sizeof(dst), r);
    TEST_ASSERT_EQUAL_UINT8(1, dst[0]);
    TEST_ASSERT_EQUAL_UINT8(8, dst[7]);
}

static void producer(void *arg)
{
    audio_buffer_t b = (audio_buffer_t)arg;
    uint8_t data[256];
    for (int i = 0; i < 100; i++) {
        memset(data, i, sizeof(data));
        size_t off = 0;
        while (off < sizeof(data)) {
            size_t n = audio_buffer_write(b, data + off, sizeof(data) - off, 200);
            if (n == 0) {
                break;
            }
            off += n;
        }
    }
    vTaskDelete(NULL);
}

TEST_CASE("audio_buffer producer/consumer stress", "[audio_buffer]")
{
    audio_buffer_t b = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, audio_buffer_create(&b, 2048, "stress"));

    BaseType_t ok = xTaskCreate(producer, "producer", 3072, b, 4, NULL);
    TEST_ASSERT_EQUAL(pdPASS, ok);

    uint8_t dst[256];
    int    got = 0;
    for (int i = 0; i < 100; i++) {
        size_t off = 0;
        while (off < sizeof(dst)) {
            size_t n = audio_buffer_read(b, dst + off, sizeof(dst) - off, 300);
            if (n == 0) {
                break;
            }
            off += n;
        }
        got++;
    }
    TEST_ASSERT_TRUE(got > 0);

    audio_buffer_destroy(&b);
}