/*
 * Unity 测试入口。
 *
 * 组件测试由 TEST_COMPONENTS 自动注册（audio_buffer/mem_pool/audio_proc）；
 * 启动后跑全部用例，串口输出 PASS/FAIL 汇总。
 */
#include <stdio.h>

#include "unity.h"

void app_main(void)
{
    printf("\n===== component unit tests =====\n");
    UNITY_BEGIN();
    unity_run_all_tests();
    UNITY_END();
    printf("===== unit tests done =====\n");
}