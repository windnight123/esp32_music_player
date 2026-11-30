# 架构：它怎么工作

> 读这份大约 6 分钟。代码路径以工程目录 `D:/esp-projects/esp32_music_player/` 为根。

## 1. 一页图

```
  浏览器（板载网页）                 PC（Windows 热点 <LOCAL_IP>）
    │ GET :80/  /api/status …          ┌──────────────────────────────┐
    │ POST /api/play|pause|seek|vol    │ tools/music_server.py        │
    │ EventSource :81/events（SSE）    │  • /api/music  列表 JSON     │
    ▼                                  │  • /music/<name> Range/HEAD  │
  httpd（80 口，单任务，12 socket）    │  • FLAC 虚拟流（42 B 头）    │
  sse（81 口，裸 socket，独立任务）    │  • OGG→MP3、float WAV→PCM16  │
    │                                  └──────────────┬───────────────┘
    │                                                 │  HTTP（一条连接流式）
    └──────────────── 控制/状态 ─────────────────────▶│
                                                      ▼
  ESP32-S3 任务拓扑（FreeRTOS，双核）
    music_http(p4,c0) ──4 KB/次──▶ MP3 环 64 KB(PSRAM)
                                      │ 环满则 HTTP 等待（TCP 背压）
                                      ▼
                              mp3_dec(p5,c1,24 KB 栈)
                                simple_dec 解码 + 位深归一 + 上混 + R1 重采样
                                      ▼
                              PCM 环 64 KB(PSRAM)
                                      ▼
                              audio_i2s(p7,c1)  软件音量 Q8 + 80 ms 淡入淡出 + 4 KB staging
                                      ▼
                              I2S0（LJ，16 bit 立体声，BCLK=5 / WS=6 / DIN=7）
                                      ▼
                  左 MAX98357A（SD≈4.55 V）   右 MAX98357A（SD≈0.99 V）
```

## 2. 任务拓扑

| 任务 | 优先级 | 核 | 栈 | 职责 | 看门狗 |
|---|---|---|---|---|---|
| `audio_i2s` | 7 | 1 | 4096 | 从 PCM 环取数、应用音量与淡入淡出、写 I2S DMA | ✅ |
| `player` | 6 | 0 | 12288 | 状态机、拉列表、切歌、自动下一首、seek | ✅ |
| `mp3_dec` | 5 | 1 | 24576 | 取压缩数据解码、位深归一、上混、极端采样率重采样 | ✅ |
| `music_http` | 4 | 0 | 10240 | 单条 HTTP 连接，边读边写 MP3 环 | ❌ |
| `httpd`（Web UI） | 5 | 任意 | 8192 | 80 口路由、1 KB 分块回页面、12 socket / 2 s 超时 | ❌ |
| `wifi_reconn` | 3 | 0 | 4096 | 断线指数退避重连（1 s 起，封顶 30 s） | ❌ |
| `cmd` | 2 | 0 | 4096 | `fgets(stdin)` 串口命令 | ❌ |
| `settings` | 2 | 0 | 3072 | NVS 音量/位置防抖写（2 s 静默） | ❌ |
| `srv_health` | 2 | 0 | 4096 | 每 10 s 探 `/api/status`，连续 3 次失败判离线 | ❌ |
| `sse` | 2 | 0 | 4096 | 81 口裸 socket，每 500 ms 推状态；一次一个浏览器 | ❌ |
| `net_mon` | 2 | 0 | 3072 | 链路看门狗：掉线停播、恢复只续播在播曲、空闲只刷列表；**探测服务器路径，3 次失败断 Wi-Fi 重连** | ✅ |

**为什么解码与 I2S 都放 core 1**：core 0 承担 Wi-Fi/lwIP/HTTP/httpd 的抖动，把出声路径隔离到 core 1，网络抖动不容易打断 DMA 供数。

**看门狗（TWDT）**：启动时 `esp_task_wdt_reconfigure()` 把超时从 Kconfig 的 5 s 调到 **15 s**，只订阅 `audio_i2s` / `player` / `mp3_dec` / `net_mon` 四个“循环可预期”的任务。HTTP（8 s 读超时）、SSE（阻塞 accept）、`settings`（NVS 长等待）不订阅，否则会误触发。

## 3. 数据流与背压

```
PC 服务器 --HTTP 200/206--> music_http --4 KB/次--> MP3 环(64 KB)
                                                        ▼
                                                 mp3_dec（simple_dec）
                                                        ▼
                                                 PCM 环(64 KB)
                                                        ▼
                                                 audio_i2s --> I2S0 --> 功放
```

- MP3 环满 → `music_http` 在 `xRingbufferSend(timeout=500 ms)` 上等待，TCP 接收窗口随之收缩，形成**背压**；不会把整首下到内存。
- **单条长连接**：一旦每 64 KB 用 Range 新建连接，`TIME_WAIT` socket 会在 `LWIP_MAX_SOCKETS=16` 下迅速耗尽——历史现象就是播到 327 KB / 1.5 MB 随机中断。
- 暂停/继续/seek 才用 `Range: bytes=<offset>-`（206），因为它需要换一条新流；正常播放期间不换连接。

## 4. 缓冲区与内存池

| 缓冲 | 大小 | 位置 | 说明 |
|---|---|---|---|
| MP3 环 | 64 KB | PSRAM | 128 kbps 约 4 秒 |
| PCM 环 | 64 KB | PSRAM | 44.1k/16bit/stereo 约 0.37 秒 |
| HTTP 接收 | 4 KB | PSRAM → 内部回退 | 单次 read |
| 解码输入 | 64 KB | PSRAM → 内部回退 | 保留 parser 未消费字节，容纳整页 OGG/大帧 |
| 解码输出 | 8 KB | PSRAM → 内部回退 | `needed_size` 不足时扩容 |
| 位深/上混 | 帧数 × 4 B | PSRAM → 内部回退 | 8/24/32 bit、单声道 → 16 bit 立体声 |
| 重采样输出 | 16 KB（4096 帧） | PSRAM（按需） | 仅极端采样率分配 |
| 容器头 | ≤ 8 KB | PSRAM（player 持有） | WAV/FLAC seek/续播前置 |
| I2S staging | 4 KB | **内部 RAM** | 从 PSRAM 拷到内部再写 DMA |

**固定块内存池**（`components/mem_pool`，启动时一次建好，PSRAM）：

| 池 | 块大小 × 数量 | 用途 |
|---|---|---|
| `mp4k` | 4 KB × 12 | HTTP RX、解码输入、SSE JSON/event |
| `mp8k` | 8 KB × 4 | 解码输出 |
| `mp16k` | 16 KB × 4 | 位深/上混、重采样输出 |
| `mp32k` | 32 KB × 2 | 预留大块（播放列表仍用 heap） |

合计 **208 KB**。池满/未初始化时调用方回退 `heap_caps_malloc`，不阻塞播放；`/api/status` 的 `pool_used/pool_free` 可直接看占用，播放中典型 32 KB 起，停止后归零。

内部 RAM 预算（实测播放中）：**free ≈ 63–88 KB，最大连续块 ≈ 30–43 KB**。整首 3 分钟不下降是“HTTP/解码分配不失败”的前提。

## 5. 状态机与并发

```
IDLE ──play──▶ BUFFERING ──首帧──▶ PLAYING ──pause──▶ PAUSED
  ▲                │                  │                │
  └──stop──────────┴──────stop────────┴────resume──────┘
                   │                  │
                   └────失败──────────┴──▶ ERROR（带统一错误快照）
```

| 机制 | 做法 | 为什么 |
|---|---|---|
| 旧事件过滤 | 每首歌 `generation++`，回调携带 generation，旧代事件丢弃 | 切歌瞬间旧任务的迟到事件不会停掉新歌 |
| 回调只投队列 | 回调不直接操作播放器状态；停/建任务都在 `player` 任务里 | 避免跨任务重入与锁顺序问题 |
| 停止顺序 | HTTP → 解码 → I2S | 保证没有任务继续写即将清空的缓冲 |
| 淡入淡出 | 暂停/切歌/停止前 80 ms 线性 fade out，新流 fade in | 消除爆音 |
| 暂停 | 算偏移（已收 − 环内未读，回退 8 KB 避半帧）→ 停 HTTP/解码/I2S、清环 → `PAUSED` | 不把长连接挂着等读超时（那会被判整首失败） |
| 继续 | 用 Range 从偏移重开流（206） | 与暂停对称，状态干净 |

## 6. 网络层

| 项 | 值 | 说明 |
|---|---|---|
| HTTP 连接超时 | 5 s | `music_http` |
| 单次读超时 | 8 s | 读失败先 Range 重试 2 次 |
| 整首超时 | 600 s | 防单曲卡死 |
| 服务器健康探测 | 10 s 间隔 / 3 s 超时 / 3 次失败 | 只判“服务器离线”，**不断 Wi-Fi** |
| 链路看门狗 | `net_mon` 每 ~8 s 探服务器路径，连续 3 次失败 `esp_wifi_disconnect()` | 覆盖“驱动说在线、链路已死” |
| Wi-Fi 重连 | 1 s 起指数退避，封顶 30 s，永不放弃 | `wifi_manager` |
| lwIP | `MAX_SOCKETS=16`、`TCP_MSL=2000`、收发窗口 16 KB | 压 TIME_WAIT 与 RAM |

服务器离线时的行为**有前置条件**（2026-11-27 实测修正）：

- 健康探测**已判 `offline`** 后再点播放 → `PAUSED` 保留偏移、不 auto-next；恢复 `online` 后从该偏移续播；
- **播放中服务器突然消失不走这条**：HTTP 失败（约 8 s）早于探测判离线（约 30 s），会 `skip → auto-next`，连续失败后 `stop` 到 `IDLE`；
- `net_mon` 的链路看门狗探测的是**服务器路径**，连续 3 次失败会 `esp_wifi_disconnect()` —— 旧文档"服务器离线不断 Wi-Fi"不成立。

证据见 `docs/TESTING.md` §6.3 与 `artifacts/serial-logs/2026-11-27_live/offline_cycle_serial.log`。

## 7. 解码层

`esp_audio_codec 2.6.2` 的 `esp_audio_simple_dec`，`use_frame_dec=false`：

| 格式 | 解析路径 | 本工程的处理 |
|---|---|---|
| MP3 | 库自带 MP3 parser | 任意长度输入，seek/续播原生支持 |
| FLAC | 库 FLAC parser | 大 metadata（封面）返回 -7 → 服务器只发 `fLaC+STREAMINFO`（42 B）虚拟流 |
| AAC / M4A | 库容器 parser | M4A 要求 `moov` 在 `mdat` 前（faststart）；不支持 seek |
| OGG | 库 OGG parser | 分块流式输入不可靠 → 服务器转 192 kbps MP3 兼容项 `<name>.ogg.compat.mp3` |
| WAV | 库 WAV parser | 支持 PCM/G711/ADPCM；float32 由服务器转 PCM16 |

处理链：**位深归一 → 声道→16 bit 立体声（>2 声道拒绝）→ 极端采样率 R1 重采样**。

- **位深**：8-bit 无符号、24-bit 打包（3 B）、32-bit 分别处理；只检查 `bits_per_sample > 16` 并报不支持。
- **上混**：单声道在写 PCM 环前 `L=R`。I2S 恒为 16 bit 立体声，WS 周期固定 32 bit。
- **R1 混合重采样**：8–96 kHz 直通（I2S 动态切时钟）；>96 kHz 反复减半、<8 kHz 反复加倍，再做整数倍 FIR（63 抽头、多相归一）。奇数且 >96 kHz、<250 Hz 不支持。
  ⚠ **已知缺陷**：Q15 系数在 1.0 处 `int16_t` 回绕（32768 → −32768），插值相位增益变成 −1；2026-11-27 上板用例 `resampler interpolate 2` 抓到，已定位未修（见 DECISIONS Q23）。
- **注册顺序**：先 `esp_audio_dec_register_default()`，再 `esp_audio_simple_dec_register_default()`，最后 `esp_audio_simple_dec_open()`。缺第二步时 WAV/M4A/OGG 全部 -2（曾经的 bug）。
- **结束**：`raw.eos=true` + 空输入 flush；eos flush 持续排空而不是固定 4 次。

## 8. Seek 与暂停续播

| 格式 | seek | 机制 | 边界 |
|---|---|---|---|
| MP3 | ✅ | 按字节比例重开流；parser 可从任意字节重新同步 | VBR 时间不精确 |
| WAV | ✅ | 按 `block_align` 对齐帧边界；先取 ≤8 KB 头，修补 RIFF/data 长度后前置 | 头 >8 KB（巨大 LIST）退化为从头播 |
| FLAC | ✅ | 前置 `fLaC`+STREAMINFO（置为最后 metadata block），依赖 parser 自行帧同步 | 16/44.1 真实文件已验证 |
| OGG 兼容项 | ✅ | 本质是 MP3 | — |
| AAC / M4A | ❌ | `seek_supported=false`，seek 返回不支持；暂停 offset=0，继续从头 | 避免跳到错误位置 |

暂停/继续回退 8 KB 以避开半帧，听感上可能重复约 0.5 秒（预期行为）。

## 9. Web UI 与 SSE

| 项 | 80 口 httpd | 81 口 SSE |
|---|---|---|
| 实现 | `esp_http_server` 单任务 | 裸 lwIP socket + 独立任务 |
| 作用 | 页面、`/api/*` 命令 | `GET /events` 推状态 |
| 参数 | 12 sockets / backlog 8 / 2 s 收/发 / keep-alive 关 / `Connection: close` | 每 500 ms 一条 `data: <JSON>`，一次一个浏览器 |
| 为什么分开 | 长期 SSE handler 会占住 httpd 单任务，80 口命令被拖死 | 独立任务/端口，互不阻塞 |

页面：优先 `EventSource(:81/events)`；失败或页面隐藏时回退 **1.5 s 轮询** `/api/status`；`document.hidden` 时 SSE 与轮询都停。根页面按 **1 KB 分块**发送（12 KB 单次发送在部分连接上只发出头部，表现为白屏）。

主要接口：`GET /`、`/api/status`、`/api/playlist`、`POST /api/play?i=`、`/api/pause`、`/api/resume`、`/api/stop`、`/api/next`、`/api/prev`、`/api/seek?ratio=|bytes=`、`/api/volume?v=`、`/api/refresh`、`/api/resume_last`、`/api/log?level=`、`GET /favicon.ico`（204）。

## 10. 持久化（NVS `mp`）

| 键 | 含义 | 写入时机 |
|---|---|---|
| `vol` | 音量 0–100 | 改动后 2 s 静默防抖写 |
| `pidx` / `poff` / `purl` | 上次曲目索引 / 字节偏移 / URL | 播放中每 60 s、暂停、停止、seek（暂停态立即；播放态随后续周期） |

启动拉完列表后按 **URL**（不是索引）匹配上次曲目 → `resume_available`；文件改名/删除则清除记录。

## 11. 统一错误模型

| 类别 | 触发 |
|---|---|
| `NONE` | 无错误 |
| `WIFI` | 链路/连接失败 |
| `SERVER` | 列表不可用、服务器离线 hold（`retryable=true`） |
| `HTTP` | HTTP 启动/重试/流失败 |
| `DECODE` | 解码器启动/解码回调失败 |
| `AUDIO` | I2S/播放启动失败、自动切歌连续失败 |
| `MEMORY` | 分配失败 |
| `NVS` | 持久化失败 |
| `UNKNOWN` | 其它 |

`player_error` 只保留**最后一次**快照（code/detail/source/retryable/timestamp），`/api/status` 与串口 `STATUS` 都输出 `error_code/error_text/error_source/error_detail/error_retryable/error_age_ms`。

## 12. 关键常量（`main/app_config.h`）

| 常量 | 值 | 作用 |
|---|---|---|
| `APP_HTTP_CONNECT_TIMEOUT_MS` | 5000 | 连接超时 |
| `APP_HTTP_READ_TIMEOUT_MS` | 8000 | 单次读超时 |
| `APP_HTTP_TOTAL_TIMEOUT_MS` | 600000 | 整首上限 |
| `APP_MP3_WRITE_TIMEOUT_MS` | 500 | 环满等待，便于快速响应 STOP |
| `APP_MP3_RING_BYTES` / `APP_PCM_RING_BYTES` | 64 KB / 64 KB | 两级缓冲 |
| `APP_DECODE_IN_BYTES` | 65536 | 容纳整页 OGG + 尾部残留 |
| `APP_DECODE_OUT_BYTES` | 8192 | 解码输出 |
| `APP_I2S_DMA_DESC_NUM` × `FRAME_NUM` | 8 × 512（≈93 ms） | DMA 深度 |
| `APP_FADE_MS` | 80 | 淡入淡出 |
| `APP_PLAYLIST_MAX` | 64 | 列表上限 |
| `APP_PLAYLIST_JSON_MAX` | 32 KB | JSON 上限（日文 URL 会膨胀） |
| `APP_SONG_URL_MAX` | 512 | 单条 URL 上限 |
| `APP_VOLUME_DEFAULT` | 8 | 首次/无 NVS 时音量 |
| `APP_CONTAINER_PREFIX_MAX` | 8192 | WAV/FLAC 续播头上限 |
| `APP_DECODE_MAX_CONSECUTIVE_ERR` | 50 | 连续解码失败即放弃当前曲 |

## 13. 代码地图

| 文件 | 职责 |
|---|---|
| `main/main.c` | 启动顺序、TWDT 重配、网络监视 |
| `main/app_config.h` | 全部可调参数（引脚/缓冲/栈/音量/服务器） |
| `main/music_http.c` | 单连接流式下载、Range 续流、容器头前缀取回 |
| `main/mp3_decoder.c` | 解码任务、位深归一、上混、R1 重采样 |
| `main/audio_i2s.c` | I2S0 TX、软件音量 Q8、淡入淡出、staging |
| `main/music_player.c` | 状态机、切歌、自动下一首、seek、位置持久化 |
| `main/settings.c` | NVS 音量/位置（2 s 防抖） |
| `main/server_health.c` | 10 s 健康探测 / 离线判据 |
| `main/web_server.c` + `index.html` | 80 口 Web UI 与 API |
| `main/sse_server.c` | 81 口 SSE |
| `main/player_error.c` | 统一错误快照 |
| `components/audio_buffer` | PSRAM 环形缓冲（事件驱动）+ Unity 测试 |
| `components/mem_pool` | 固定块 PSRAM 池 + Unity 测试 |
| `components/audio_proc` | 位深转换 / 重采样 / WAV+FLAC 头解析与修补 + Unity 测试 |
| `tools/music_server.py` | 电脑端服务器：列表、Range/HEAD、FLAC 虚拟流、OGG/float 兼容转码 |
| `tools/hil_test.py` / `net_stability_test.py` / `gen_test_media.py` | HIL / 稳定性 / 素材生成 |
| `test/` | 独立 Unity 工程（17 用例） |
