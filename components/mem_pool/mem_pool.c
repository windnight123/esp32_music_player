/*
 * mem_pool.c - 固定块内存池实现（FreeRTOS 队列保存空闲块指针）
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "mem_pool.h"

static const char *TAG = "mem_pool";

#define MEM_POOL_MAX 8

struct mem_pool {
    QueueHandle_t free_q;
    uint8_t      *storage;
    size_t        block_size;
    size_t        count;
    const char   *name;
    bool          psram;
};

static struct mem_pool s_global[MEM_POOL_MAX];
static size_t          s_global_count;

esp_err_t mem_pool_create(mem_pool_t *out, size_t block_size, size_t count,
                          const char *name)
{
    if (out == NULL || block_size == 0 || count == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;

    /* 8 字节对齐，保证 double/指针/结构体都能放。 */
    size_t bs = (block_size + 7u) & ~7u;
    size_t total = bs * count;

    struct mem_pool *p = calloc(1, sizeof(*p));
    if (p == NULL) {
        return ESP_ERR_NO_MEM;
    }
    p->block_size = bs;
    p->count      = count;
    p->name       = name ? name : "pool";

    p->storage = heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p->storage != NULL) {
        p->psram = true;
    } else {
        p->storage = heap_caps_malloc(total, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        p->psram = false;
    }
    if (p->storage == NULL) {
        ESP_LOGE(TAG, "%s: alloc %u B failed", p->name, (unsigned)total);
        free(p);
        return ESP_ERR_NO_MEM;
    }

    p->free_q = xQueueCreate((UBaseType_t)count, sizeof(void *));
    if (p->free_q == NULL) {
        heap_caps_free(p->storage);
        free(p);
        return ESP_ERR_NO_MEM;
    }

    for (size_t i = 0; i < count; i++) {
        void *blk = p->storage + i * bs;
        xQueueSend(p->free_q, &blk, 0);
    }

    ESP_LOGI(TAG, "%s: %u x %u B, %s", p->name, (unsigned)count,
             (unsigned)bs, p->psram ? "PSRAM" : "internal");
    *out = p;
    return ESP_OK;
}

void *mem_pool_alloc(mem_pool_t pool, uint32_t timeout_ms)
{
    if (pool == NULL) {
        return NULL;
    }
    void *blk = NULL;
    TickType_t wait = (timeout_ms == UINT32_MAX) ? portMAX_DELAY
                                                 : pdMS_TO_TICKS(timeout_ms);
    if (xQueueReceive(pool->free_q, &blk, wait) != pdTRUE) {
        return NULL;
    }
    return blk;
}

void mem_pool_free(mem_pool_t pool, void *ptr)
{
    if (pool == NULL || ptr == NULL) {
        return;
    }
    if (xQueueSend(pool->free_q, &ptr, 0) != pdTRUE) {
        ESP_LOGE(TAG, "%s: free queue full (double free?)", pool->name);
    }
}

size_t mem_pool_capacity(mem_pool_t pool)
{
    return pool ? pool->count : 0;
}

size_t mem_pool_free_count(mem_pool_t pool)
{
    return pool ? (size_t)uxQueueMessagesWaiting(pool->free_q) : 0;
}

esp_err_t mem_pool_init(void)
{
    if (s_global_count != 0) {
        return ESP_OK;
    }
    struct {
        size_t size;
        size_t count;
        const char *name;
    } defs[] = {
        { 4096, 12, "mp4k" },
        { 8192, 4,  "mp8k" },
        { 16384, 4, "mp16k" },
        { 32768, 2, "mp32k" },
    };

    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); i++) {
        mem_pool_t p = NULL;
        if (mem_pool_create(&p, defs[i].size, defs[i].count, defs[i].name) == ESP_OK) {
            s_global[s_global_count++] = *p;
            free(p);   /* 池结构体本身很小，数据区仍由 storage 持有 */
        } else {
            ESP_LOGW(TAG, "global pool %s unavailable", defs[i].name);
        }
    }
    return s_global_count ? ESP_OK : ESP_ERR_NO_MEM;
}

void *mem_pool_alloc_bytes(size_t bytes, uint32_t timeout_ms)
{
    if (bytes == 0) {
        return NULL;
    }
    /* 选能容纳的最小块，减少浪费 */
    struct mem_pool *best = NULL;
    for (size_t i = 0; i < s_global_count; i++) {
        if (s_global[i].block_size >= bytes &&
            (best == NULL || s_global[i].block_size < best->block_size)) {
            best = &s_global[i];
        }
    }
    if (best == NULL) {
        return NULL;
    }
    return mem_pool_alloc((mem_pool_t)best, timeout_ms);
}

void mem_pool_free_bytes(void *ptr)
{
    if (ptr == NULL) {
        return;
    }
    for (size_t i = 0; i < s_global_count; i++) {
        struct mem_pool *p = &s_global[i];
        uintptr_t start = (uintptr_t)p->storage;
        uintptr_t end   = start + p->block_size * p->count;
        uintptr_t v     = (uintptr_t)ptr;
        if (v >= start && v < end &&
            ((v - start) % p->block_size) == 0) {
            mem_pool_free((mem_pool_t)p, ptr);
            return;
        }
    }
    ESP_LOGE(TAG, "free: pointer %p not in any pool", ptr);
}

void mem_pool_dump(void)
{
    for (size_t i = 0; i < s_global_count; i++) {
        struct mem_pool *p = &s_global[i];
        size_t free_n = mem_pool_free_count((mem_pool_t)p);
        ESP_LOGI(TAG, "%s: %u/%u free (%u B each)", p->name,
                 (unsigned)free_n, (unsigned)p->count, (unsigned)p->block_size);
    }
}

void mem_pool_total(size_t *used_bytes, size_t *free_bytes)
{
    size_t used = 0, fr = 0;
    for (size_t i = 0; i < s_global_count; i++) {
        size_t cap = s_global[i].block_size * s_global[i].count;
        size_t f   = mem_pool_free_count(&s_global[i]) * s_global[i].block_size;
        fr   += f;
        used += cap - f;
    }
    if (used_bytes) *used_bytes = used;
    if (free_bytes) *free_bytes = fr;
}