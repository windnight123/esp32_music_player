/*
 * mem_pool 组件测试（目标板 Unity）
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "unity.h"
#include "mem_pool.h"

TEST_CASE("mem_pool create/alloc/free", "[mem_pool]")
{
    mem_pool_t p = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, mem_pool_create(&p, 128, 2, "unit"));
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL_UINT32(2, mem_pool_capacity(p));
    TEST_ASSERT_EQUAL_UINT32(2, mem_pool_free_count(p));

    void *a = mem_pool_alloc(p, 10);
    void *b = mem_pool_alloc(p, 10);
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_NOT_NULL(b);
    TEST_ASSERT_NOT_EQUAL(a, b);
    TEST_ASSERT_EQUAL_UINT32(0, mem_pool_free_count(p));

    /* 池空：0 超时应立即返回 NULL */
    TEST_ASSERT_NULL(mem_pool_alloc(p, 0));

    memset(a, 0xA5, 128);
    mem_pool_free(p, a);
    mem_pool_free(p, b);
    TEST_ASSERT_EQUAL_UINT32(2, mem_pool_free_count(p));
}

TEST_CASE("mem_pool global alloc/free", "[mem_pool]")
{
    TEST_ASSERT_EQUAL(ESP_OK, mem_pool_init());

    void *p = mem_pool_alloc_bytes(4096, 100);
    TEST_ASSERT_NOT_NULL(p);
    memset(p, 0x5A, 4096);

    size_t used = 0, free_b = 0;
    mem_pool_total(&used, &free_b);
    TEST_ASSERT_TRUE(used >= 4096);

    mem_pool_free_bytes(p);

    size_t used2 = 0, free2 = 0;
    mem_pool_total(&used2, &free2);
    TEST_ASSERT_TRUE(used2 < used);
    TEST_ASSERT_TRUE(free2 > free_b);
}

TEST_CASE("mem_pool rejects oversized request", "[mem_pool]")
{
    TEST_ASSERT_EQUAL(ESP_OK, mem_pool_init());
    TEST_ASSERT_NULL(mem_pool_alloc_bytes(1024 * 1024, 0));
}