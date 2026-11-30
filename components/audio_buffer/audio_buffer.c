/*
 * audio_buffer.c - 基于 FreeRTOS RingBuffer(BYTEBUF) 的 PSRAM 字节环
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "audio_buffer.h"

static const char *TAG = "audio_buffer";

/* BYTEBUF 单个 item 有 4~8 字节头部开销；分块写入保证不会碰到
 * “item 大于环容量”这种必然失败的调用。 */
#define AB_WRITE_CHUNK 4096

struct audio_buffer {
    RingbufHandle_t     rb;
    StaticRingbuffer_t *ctrl;      /* 控制块必须在内部 RAM（含自旋锁/等待链表） */
    uint8_t            *storage;   /* 数据区可放 PSRAM */
    size_t              capacity;
    bool                psram;
    const char         *name;
};



esp_err_t audio_buffer_create(audio_buffer_t *out, size_t size, const char *name)
{
    if (out == NULL || size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;

    struct audio_buffer *buf = calloc(1, sizeof(*buf));
    if (buf == NULL) {
        ESP_LOGE(TAG, "no memory for audio_buffer struct");
        return ESP_ERR_NO_MEM;
    }
    buf->capacity = size;
    buf->name     = name ? name : "buf";

    /* 控制块（自旋锁、等待任务链表）必须留在内部 RAM：
     * 它会在临界区/调度器路径中被访问，放 PSRAM 会在缓冲区满、
     * 任务开始阻塞/唤醒时引发难以定位的调度器异常。 */
    buf->ctrl = heap_caps_calloc(1, sizeof(StaticRingbuffer_t),
                                 MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (buf->ctrl == NULL) {
        ESP_LOGE(TAG, "%s: control block alloc failed", buf->name);
        free(buf);
        return ESP_ERR_NO_MEM;
    }

    /* 数据区优先 PSRAM，失败回退内部 RAM。 */
    buf->storage = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf->storage != NULL) {
        buf->psram = true;
    } else {
        ESP_LOGW(TAG, "%s: PSRAM data alloc failed (%u B), fallback to internal RAM",
                 buf->name, (unsigned)size);
        buf->storage = heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        buf->psram = false;
    }
    if (buf->storage == NULL) {
        ESP_LOGE(TAG, "%s: data alloc failed (%u B)", buf->name, (unsigned)size);
        heap_caps_free(buf->ctrl);
        free(buf);
        return ESP_ERR_NO_MEM;
    }

    buf->rb = xRingbufferCreateStatic(size, RINGBUF_TYPE_BYTEBUF, buf->storage,
                                      buf->ctrl);
    if (buf->rb == NULL) {
        ESP_LOGE(TAG, "%s: xRingbufferCreateStatic failed", buf->name);
        heap_caps_free(buf->storage);
        heap_caps_free(buf->ctrl);
        free(buf);
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "%s: %u B ring, data in %s, control block in internal RAM",
             buf->name, (unsigned)size, buf->psram ? "PSRAM" : "internal RAM");
    *out = buf;
    return ESP_OK;
}

esp_err_t audio_buffer_destroy(audio_buffer_t *buf)
{
    if (buf == NULL || *buf == NULL) {
        return ESP_OK;
    }
    struct audio_buffer *b = *buf;
    if (b->rb != NULL) {
        vRingbufferDelete(b->rb);   /* 静态创建：不释放用户内存 */
        b->rb = NULL;
    }
    if (b->storage != NULL) {
        heap_caps_free(b->storage);
        b->storage = NULL;
    }
    if (b->ctrl != NULL) {
        heap_caps_free(b->ctrl);
        b->ctrl = NULL;
    }
    free(b);
    *buf = NULL;
    return ESP_OK;
}

size_t audio_buffer_write(audio_buffer_t buf, const void *data, size_t len,
                          uint32_t timeout_ms)
{
    if (buf == NULL || buf->rb == NULL || data == NULL || len == 0) {
        return 0;
    }

    const uint8_t *p     = (const uint8_t *)data;
    size_t         total = 0;
    TickType_t     start = xTaskGetTickCount();
    TickType_t     limit = (timeout_ms == UINT32_MAX) ? portMAX_DELAY
                                                      : pdMS_TO_TICKS(timeout_ms);

    while (total < len) {
        size_t chunk = len - total;
        if (chunk > AB_WRITE_CHUNK) {
            chunk = AB_WRITE_CHUNK;
        }

        size_t free_sz = xRingbufferGetCurFreeSize(buf->rb);
        if (free_sz == 0) {
            if (timeout_ms != UINT32_MAX &&
                (xTaskGetTickCount() - start) >= limit) {
                break;
            }
            /* 完全满：只让出 1 ms 等读侧腾空间，不做无界忙等 */
            vTaskDelay(1);
            continue;
        }
        /* 不能提交大于当前空闲的 item；留出 ByteBuf 头部余量。 */
        size_t max_item = free_sz > 8 ? free_sz - 8 : free_sz;
        if (chunk > max_item) {
            chunk = max_item;
        }
        if (chunk == 0) {
            vTaskDelay(1);
            continue;
        }

        TickType_t wait = portMAX_DELAY;
        if (timeout_ms != UINT32_MAX) {
            TickType_t elapsed = xTaskGetTickCount() - start;
            if (elapsed >= limit) {
                break;
            }
            wait = limit - elapsed;
        }

        /* 阻塞式写入：缓冲满时任务进入 RingBuffer 等待队列。 */
        if (xRingbufferSend(buf->rb, (void *)(p + total), chunk, wait) != pdTRUE) {
            break;
        }
        total += chunk;
    }
    return total;
}

size_t audio_buffer_read(audio_buffer_t buf, void *dst, size_t max_len,
                         uint32_t timeout_ms)
{
    if (buf == NULL || buf->rb == NULL || dst == NULL || max_len == 0) {
        return 0;
    }

    TickType_t wait = (timeout_ms == UINT32_MAX) ? portMAX_DELAY
                                                  : pdMS_TO_TICKS(timeout_ms);
    void      *item = NULL;
    size_t     got  = 0;

    /* 阻塞式读取：无数据时任务睡眠，由 RingBuffer 在数据到达时唤醒。 */
    item = xRingbufferReceiveUpTo(buf->rb, &got, wait, max_len);
    if (item == NULL) {
        return 0;
    }

    if (got > max_len) {
        got = max_len;  /* 防御 */
    }
    memcpy(dst, item, got);
    vRingbufferReturnItem(buf->rb, item);
    return got;
}

size_t audio_buffer_available(audio_buffer_t buf)
{
    if (buf == NULL || buf->rb == NULL) {
        return 0;
    }
    /* xRingbufferGetCurFreeSize 返回剩余可写空间；容量减去它即已用。
     * ByteBuf 的头部开销不计入 free，因此该值是上界。 */
    size_t free_sz = xRingbufferGetCurFreeSize(buf->rb);
    if (free_sz >= buf->capacity) {
        return 0;
    }
    return buf->capacity - free_sz;
}

size_t audio_buffer_free(audio_buffer_t buf)
{
    if (buf == NULL || buf->rb == NULL) {
        return 0;
    }
    return xRingbufferGetCurFreeSize(buf->rb);
}

void audio_buffer_flush(audio_buffer_t buf)
{
    if (buf == NULL || buf->rb == NULL) {
        return;
    }
    size_t  got  = 0;
    void   *item = NULL;
    /* 循环取出并立即归还，直到环空。
     * 单次请求不超过分块上限，避免依赖驱动对“请求大于环容量”的容忍度。 */
    while ((item = xRingbufferReceiveUpTo(buf->rb, &got, 0, AB_WRITE_CHUNK)) != NULL) {
        vRingbufferReturnItem(buf->rb, item);
    }
    ESP_LOGD(TAG, "%s: flushed", buf->name);
}

size_t audio_buffer_capacity(audio_buffer_t buf)
{
    return buf ? buf->capacity : 0;
}

bool audio_buffer_in_psram(audio_buffer_t buf)
{
    return buf ? buf->psram : false;
}