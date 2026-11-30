# ESP32-S3 网络流式音乐播放器

> 一条 HTTP 连接边下边播，I2S 双 MAX98357A 出立体声；六种格式、可暂停续播、可 seek、带板载 Web UI 与 SSE 状态流。
> ESP32-S3 N16R8 · ESP-IDF v6.1 · esp_audio_codec 2.6.2 · MP3/FLAC/AAC/M4A/OGG/WAV

**一句话**：电脑开热点跑一个 Python 音乐服务器，板子单连接流式拉流，解码成 16 bit 立体声经 I2S 推给两片功放；网页或串口控制播放、音量、进度，断网会停在原位、恢复后能接着播。

---

## 30 秒看懂

| 你关心的问题 | 这个工程怎么回答 | 可查的证据 |
|---|---|---|
| 能播哪些格式？ | MP3 / FLAC / AAC / M4A / OGG / WAV；位深 8/16/24/32 统一转 16 bit 立体声 | `docs/TESTING.md` 的格式矩阵 |
| 能暂停再接着听吗？ | 能。暂停会彻底停流，继续用 `Range` 从记录偏移重新拉（206）；MP3/WAV/FLAC 支持，AAC/M4A 不支持 | `artifacts/serial-logs/` 里 `pausing at offset` / `HTTP 206` |
| 能拖进度条吗？ | 能，`/api/seek?ratio=`；WAV 会修 RIFF/data 长度、FLAC 会前置 42 B STREAMINFO | 同上，`position_ratio=0.500` |
| 网络断了会怎样？ | 保留偏移、置 `PAUSED`、**不自动跳歌**；服务器恢复后从原位续播 | `artifacts/serial-logs/2026-11-25_audio_ext/` |
| 电脑上没有的格式怎么办？ | 服务器侧兜底：FLAC 大封面走“虚拟流”、OGG 转 192 kbps MP3 兼容项、float WAV 转 PCM16 | `artifacts/serial-logs/` 里 `.compat.mp3`、`fLaC` 头日志 |
| 怎么测的？ | Unity 17 用例**已上板**（16 过 / 1 失败，失败是实现缺陷）+ HIL 冒烟 ALL PASS + 格式矩阵 + 5 分钟长播 | `docs/TESTING.md` |

## 亮点

1. **单连接流式 + 背压**。不是整首下完再播：MP3 环满就让 HTTP 任务等，TCP 自然形成背压。曾用 64 KB Range 短连接“绕行”，结果 `TIME_WAIT` 耗尽 socket 导致随机中断 —— 改回单连接后 3 MB 整首稳定。
2. **事件驱动环形缓冲**。`xRingbufferSend` / `xRingbufferReceiveUpTo` 带超时阻塞，任务睡在等待链上，不再 0 超时 + 1 ms 轮询；只有环完全满才让出 1 ms。
3. **固定块内存池**。4 KB×12 / 8 KB×4 / 16 KB×4 / 32 KB×2 = 208 KB PSRAM，池满回退 heap；`/api/status` 的 `pool_used/pool_free` 可直接观察占用与归零。
4. **WAV/FLAC 真续播**。前置并修补容器头（WAV 的 RIFF/data 长度、FLAC 的 STREAMINFO 置最后块），再从对齐偏移 Range 续流 —— 不依赖“解码器能猜出中间位置”。
5. **服务器虚拟流绕开库限制**。FLAC 带 1 MB 封面会让 2.6.2 parser 返回 -7，服务器只发 `fLaC+STREAMINFO`（42 B）+ 音频帧，对外长度与 Range 都按虚拟流算，seek 依然一致。
6. **拿真根因，不拿表象当结论**。真机必崩（BREAK/LoadProhibited 到处跑）的根因，是 24.8 KB 的 `song_t tmp[64]` 放在 12 KB 的 player 栈上，把 FreeRTOS 堆链表写穿 —— 隔离实验排除过 I2S、PSRAM、AMPDU、lwIP 等十余项。
7. **测试真的上板跑**。17 个 Unity 用例在 11-27 上板跑出 1 个失败（Q15 系数 32768 回绕成 -32768，插值相位增益变 -1），定位到 `build_coef()` 的 `int16_t` 截断 —— 只编译不运行是发现不了的。

## 怎么跑（最短路径）

```powershell
# 0) 环境：ESP-IDF v6.1（D:/esp/v6.1/esp-idf）、Xtensa GCC esp-15.2.0_20251204
$env:TEMP="D:/Espressif/tmp/idf-export"; $env:TMP=$env:TEMP   # 中文用户名会让 export 脚本乱码
$env:IDF_PATH="D:/esp/v6.1/esp-idf"; $env:IDF_TOOLS_PATH="D:/Espressif"  # 注意不是 D:/Espressif/tools
. "D:/esp/v6.1/esp-idf/export.ps1"
cd "D:/esp-projects/esp32_music_player"
idf.py set-target esp32s3
idf.py build

# 1) 电脑端：起热点，跑音乐服务器（另开一个窗口）
C:/Python315/python.exe tools/music_server.py --dir D:/ESP32_MUSIC --port 8000

# 2) 烧录并看串口（COMx 按设备管理器实际枚举替换）
idf.py -p COMx flash monitor

# 3) 浏览器打开板子 IP（串口 got IP），点“播放”
```

要点：

- Wi-Fi 凭据在 `main/app_config_local.h`（由 `app_config_local.h.example` 复制，已被 `.gitignore` 忽略）；服务器地址在 `main/app_config.h` 的 `APP_MUSIC_SERVER_HOST`。
- **上电保持 IDLE，不自动播放**；要点网页“播放”或串口 `PLAY <n>` 才开始。
- 8000 端口若被只绑 `127.0.0.1` 的进程占用，服务器可加 `--host <LOCAL_IP>` 与它共存。

## 目录导航

| 路径 | 读多久 | 内容 |
|---|---|---|
| `docs/ARCHITECTURE.md` | 6 分钟 | 任务拓扑、数据流、缓冲与内存池、状态机、解码/seek、Web 与 SSE、常量表 |
| `docs/DECISIONS.md` | 18 分钟 | 22 条关键取舍一问一答：结论 / 理由 / 被否决的方案 / 证据 |
| `docs/TESTING.md` | 12 分钟 | 三层测试矩阵（Unity / HIL / 稳定性）、格式矩阵结论、已知未覆盖、复跑命令 |
| `docs/DEVLOG.md` | 25 分钟 | 时间线：11-23 首版到 11-26，含两次“无声”和一次堆损坏的完整定位过程 |
| `artifacts/serial-logs/` | 按需 | 原始串口/服务器日志，两轮分目录（bringup 215 份、audio_ext 79 份） |
| `artifacts/test-results/` | 按需 | 稳定性 CSV 采样、调试探针脚本 |
| `artifacts/screenshots/` | 按需 | 2026-11-27 网页截图 3 张：空闲 / 播放中 / 服务器离线 |

## 边界（这不是产品）

- **Web UI 无鉴权**，只限可信局域网；SSE 单客户端。
- 位置/音量存 NVS（`mp`），但**不会自动播放**，“继续上次”必须用户点。
- seek 按**文件字节比例**，VBR/FLAC 时间不精确；WAV/FLAC 续播要求容器头 ≤ 8 KB。
- 测试工程 17 个用例**已在 2026-11-27 上板**：16 过 / 1 失败（`resampler interpolate 2`，Q15 系数回绕，已定位未修，见 `docs/DECISIONS.md` Q23）。
- `sdkconfig.defaults` 没写 `CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM`，删 `sdkconfig` 重建会回到 IDF 默认 32。

## 与工程内文档的关系

工程目录（`D:/esp-projects/esp32_music_player/`，工作区 `工程/esp32_music_player` 是目录联接）里的 `说明.md`、`过程记录.md` 是开发期现行文档；本文件夹是面向展示与复盘的整理版。两边同源：**改动以工程内为准，再同步到这里**。

包装信息：所有路径用正斜杠；代码路径以工程目录为根。
