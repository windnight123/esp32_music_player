/*
 * app_config.h - 全部可调参数集中在这里
 *
 * 改硬件只动本文件：引脚、采样率、缓冲区大小、任务优先级/核、服务器地址。
 * Wi-Fi 热点凭据不在此：见 main/app_config_local.h（被 .gitignore 忽略）。
 */
#pragma once

#include "driver/gpio.h"
#include "driver/i2s_std.h"

/* ======================= Wi-Fi（电脑热点） ======================= */
/* 本机热点凭据放在 main/app_config_local.h（已被 .gitignore 忽略，不入库）。
 * 首次编译前：复制 app_config_local.h.example 为 app_config_local.h，
 * 填入自己的热点 SSID / 密码。 */
#if __has_include("app_config_local.h")
#include "app_config_local.h"
#else
#warning "app_config_local.h not found; using placeholder Wi-Fi credentials"
#define APP_WIFI_SSID              "YOUR_WIFI_SSID"
#define APP_WIFI_PASSWORD          "YOUR_WIFI_PASSWORD"
#endif

/* 断线重连退避：1 s 起，指数增长，封顶 30 s，永不放弃 */
#define APP_WIFI_RECONNECT_MIN_MS  1000
#define APP_WIFI_RECONNECT_MAX_MS  30000

/* ======================= 电脑端音乐服务器 ======================= */
/* Windows 热点的网关地址通常是 192.168.137.1；若不同，以 Python 服务器
 * 启动时打印的 IP 为准。 */
#define APP_MUSIC_SERVER_HOST      "192.168.137.1"
#define APP_MUSIC_SERVER_PORT      8000
#define APP_MUSIC_API_PATH         "/api/music"
#define APP_MUSIC_STREAM_PREFIX    "/music/"

#define APP_HTTP_CONNECT_TIMEOUT_MS 5000
#define APP_HTTP_READ_TIMEOUT_MS   8000
#define APP_HTTP_TOTAL_TIMEOUT_MS  600000
#define APP_HTTP_RX_BYTES          4096
#define APP_HTTP_CONNECT_RETRY     3

/* ======================= I2S / MAX98357A ======================= */
/* I2S / MAX98357A 接线：
 *   BCLK=GPIO5, LRC/WS=GPIO6, DIN=GPIO7（两块功放并联）
 *   SD 已改为电阻分压固定声道：
 *     左片 1MΩ ∥ 10kΩ 到 VIN → SD≈4.55V → 左声道、常开
 *     右片 1MΩ ∥ 680kΩ 到 VIN → SD≈0.99V → 右声道、常开
 *   不再由 GPIO8 控制；详见 说明.md 2.1.1。 */
#define APP_PIN_I2S_BCLK           GPIO_NUM_5
#define APP_PIN_I2S_WS             GPIO_NUM_6
#define APP_PIN_I2S_DOUT           GPIO_NUM_7

/* 历史配置：GPIO8 已不再连接 SD（SD 由电阻分压固定声道）。
 * 固件仍会把 GPIO8 初始化为输出高，但未接负载，无副作用。
 * 若要把 GPIO8 挪作他用，改成 -1 并重新编译。
 * 本次硬件改动未修改固件行为。 */
#define APP_PIN_AMP_SD             8

#define APP_I2S_PORT               I2S_NUM_0
#define APP_I2S_USE_LEFT_JUSTIFIED 1   /* 1 = 左对齐(MSB/LJ)，0 = Philips */

/* I2S 默认格式；解码器拿到真实采样率后会动态重配时钟 */
#define APP_DEFAULT_SAMPLE_RATE    44100
#define APP_BITS_PER_SAMPLE        16

/* DMA：8 × 512 帧 ≈ 93 ms。默认 6 × 240 帧（32 ms）在 PSRAM/网络
 * 抖动下容易被抽空，表现为周期性“顿一下”。 */
#define APP_I2S_DMA_DESC_NUM       8
#define APP_I2S_DMA_FRAME_NUM      512

/* ======================= 缓冲区 ======================= */
#define APP_MP3_RING_BYTES         (64 * 1024)   /* 压缩数据环，PSRAM */
#define APP_PCM_RING_BYTES         (64 * 1024)   /* PCM 数据环，PSRAM */
#define APP_DECODE_IN_BYTES        65536          /* 解码输入暂存；容纳整页 OGG + 尾部残留 */
#define APP_DECODE_OUT_BYTES       8192           /* 解码输出缓冲（内部 RAM） */
#define APP_I2S_CHUNK_BYTES        4096           /* 每次喂 DMA 的块（内部 RAM） */

/* ======================= FreeRTOS 任务 ======================= */
/* 优先级：I2S(7) > 播放控制(6) > 解码(5) > HTTP(4) > Wi-Fi(3) > 命令(2)
 * 核：解码与 I2S 都放 core 1，让 WiFi/lwIP 的 core 0 负载不打断出声。 */
#define APP_PRIO_I2S               7
#define APP_PRIO_PLAYER            6
#define APP_PRIO_DECODE            5
#define APP_PRIO_HTTP              4
#define APP_PRIO_WIFI              3
#define APP_PRIO_CMD               2

#define APP_CORE_0                 0
#define APP_CORE_1                 1

#define APP_STACK_I2S              4096
#define APP_STACK_PLAYER           12288
#define APP_STACK_DECODE           24576   /* Opus/OGG 解码需要更大栈（10 KB 会栈溢出） */
#define APP_STACK_HTTP             10240
#define APP_STACK_WIFI             4096
#define APP_STACK_CMD              4096

/* ======================= 播放器 ======================= */
#define APP_PLAYLIST_MAX           64
#define APP_SONG_NAME_MAX          128
#define APP_SONG_URL_MAX           512
#define APP_PLAYLIST_JSON_MAX      (32 * 1024)
#define APP_VOLUME_DEFAULT         8
/* WAV/FLAC seek/暂停续播时需要前置的容器头最大字节数 */
#define APP_CONTAINER_PREFIX_MAX   8192

/* 暂停/切歌/停止的淡入淡出时长（ms） */
#define APP_FADE_MS                80
#define APP_PAUSE_POLL_MS          20
#define APP_STATUS_POLL_MS         500

/* 解码错误容忍度：连续这么多帧解码失败就放弃当前歌曲 */
#define APP_DECODE_MAX_CONSECUTIVE_ERR 50
/* 往 MP3 环写数据时，每次最多等待，便于快速响应 STOP */
#define APP_MP3_WRITE_TIMEOUT_MS   500

/* 调试自检：1=开机直接向 I2S 写正弦音，不联网/不解码。
 * LJ 输出 440 Hz，Philips 输出 880 Hz，每约 4.6 秒切换。 */
#define APP_AUDIO_SELFTEST         0