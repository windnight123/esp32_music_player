/*
 * mem_pool.h - 固定块内存池
 *
 * 目的：把播放链路上反复申请/释放的临时缓冲改为固定块复用，减少 PSRAM 堆碎片。
 * 线程安全：每池一个 FreeRTOS 队列，alloc 阻塞等待，free 归还。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mem_pool *mem_pool_t;

/* 创建一个固定块池。block_size 会按 8 字节向上取整；数据区优先 PSRAM。
 * count 为块数。 */
esp_err_t mem_pool_create(mem_pool_t *out, size_t block_size, size_t count,
                          const char *name);

/* 取一块；timeout_ms == 0 表示不等待，UINT32_MAX 表示永久等待。
 * 返回 NULL 表示池空/超时。 */
void *mem_pool_alloc(mem_pool_t pool, uint32_t timeout_ms);

/* 归还；ptr 为 NULL 时忽略。 */
void mem_pool_free(mem_pool_t pool, void *ptr);

size_t mem_pool_capacity(mem_pool_t pool);
size_t mem_pool_free_count(mem_pool_t pool);

/* 全局池：启动时创建 4K/8K/16K/32K 四档，供各模块按需取用。
 * 未初始化或池满时返回 NULL，调用方应回退 heap_caps。 */
esp_err_t mem_pool_init(void);
void     *mem_pool_alloc_bytes(size_t bytes, uint32_t timeout_ms);
void      mem_pool_free_bytes(void *ptr);

/* 汇总统计（字节）：已用/空闲。 */
void mem_pool_total(size_t *used_bytes, size_t *free_bytes);

/* 诊断：逐池打印容量/空闲块数。 */
void mem_pool_dump(void);

#ifdef __cplusplus
}
#endif