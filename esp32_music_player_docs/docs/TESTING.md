# 测试矩阵与结论

> 分三层：目标板 Unity 组件测试、电脑侧 HIL 冒烟、稳定性/长播；另有 ffmpeg 素材生成。
> 原始日志：`artifacts/serial-logs/2026-11-23_bringup/`（215 份）、`artifacts/serial-logs/2026-11-25_audio_ext/`（79 份）；采样 CSV 在 `artifacts/test-results/`。

## 0. 总览

| 层 | 规模 | 状态 | 证据 |
|---|---|---|---|
| Unity 组件测试 | 17 用例（audio_buffer 6 + mem_pool 3 + audio_proc 8） | **2026-11-27 已上板：16 通过 / 1 失败**（`resampler interpolate 2`，Q15 系数回绕，已定位未修）；11-25 曾上板 6、9 两组全过 | `artifacts/serial-logs/2026-11-27_live/unity17_serial.log`、`unity_test_output*.log` |
| HIL 冒烟 | 状态/列表/播放/暂停/继续 206/seek/音量/停止 | **ALL PASS**（音量 6）；**2026-11-27 复跑 ALL PASS** | `artifacts/test-results/2026-11-27_hil.txt`、`2026-11-25_audio_ext/hil_run.log` |
| 格式矩阵 | 16 个文件，六种容器、8/16/24/32-bit、float、8k–192k | 全部 `PLAYING`、0 解码错误；192k 类受热点吞吐限制欠载 | `server_all*.out`、`serial_allfmt.log`、`serial_flac_real.log` |
| 长播 | 10 分钟单曲播 5 分钟 | **ALL PASS**，0 欠载、0 解码错误 | `artifacts/test-results/2026-11-25_stability_long*.csv`、`artifacts/serial-logs/2026-11-25_audio_ext/stability_long*.log` |
| 断网恢复 | 2 轮（停服务器 20 s → 恢复） | **ALL PASS**：离线 `PAUSED`、恢复自动 `PLAYING` | `artifacts/test-results/2026-11-25_stability_outage.csv`、`artifacts/serial-logs/2026-11-25_audio_ext/stability_outage.log` |
| 看门狗 | 暂停 20 s（>15 s 超时）后继续/seek | 无 WDT 告警、无 panic | `serial_wdt*.log` |

单位说明：本工程所有 HIL/稳定性测试**强制音量 6**（硬上限），避免大声；这是安全约束，不是产品默认值（默认 8）。

---

## 1. Unity 组件测试

独立工程 `test/`，只编译三个组件与测试，不链接主应用：

```powershell
idf.py -C test -DTEST_COMPONENTS="audio_buffer;mem_pool;audio_proc" build
idf.py -C test -p COMx flash monitor
```

| 组件 | 用例 | 覆盖 |
|---|---|---|
| audio_buffer | 6 | 创建/容量、写读往返、读超时、满缓冲部分写、阻塞读被唤醒、生产者/消费者压力 |
| mem_pool | 3 | 独立池创建/分配/归还、全局统计、超大请求拒绝 |
| audio_proc | 8 | 16-bit 转换、24-bit 单声道、8-bit 无符号、3 声道拒绝、抽取 2、插值 2、WAV 头解析/续播头重建、FLAC 头解析/最后块标记 |

**执行状态必须说清**：

| 时间 | 编译的用例 | 板上实际运行 | 结果 |
|---|---|---|---|
| 11-25 第 14 项 | audio_buffer 6 | ✅ | `6 Tests 0 Failures 0 Ignored` |
| 11-25 第 12 项 | audio_buffer + mem_pool = 9 | ✅ | `9 Tests 0 Failures` |
| 11-25 音频扩展 | + audio_proc = 17 | ❌ 未上板（当时） | 只验证 `build` 0 warning |
| **11-27 板子接入** | **17** | ✅ | **`17 Tests 1 Failures 0 Ignored`** —— 16 过 1 败（`resampler interpolate 2`） |

> 所以"17 个用例"是**编译规模**，不是"17 个都在板上跑过"。README 与 `说明.md` 都按这个口径写。

注意：测试工程未启用 PSRAM 时组件自动回退内部 RAM；PSRAM 路径由主固件 HIL/长播覆盖。测试固件会覆盖主固件，测完要重烧主工程。

## 2. HIL 冒烟（HTTP）

`tools/hil_test.py`（仅标准库），连接后第一条命令把音量设 6，然后：

| 步骤 | 断言 |
|---|---|
| 状态 | `/api/status` 返回完整字段（含 `error_*`、`heap_int`、`pool_used`） |
| 列表 | `/api/playlist` 数量与曲库一致 |
| 播放 | `POST /api/play` 后进入 `PLAYING`/`BUFFERING`，20 s 内到 `PLAYING` |
| 暂停 | `PAUSED`，HTTP 停止 |
| 继续 | `HTTP 206`、位置前进、0 解码错误 |
| Seek | MP3 50%，等待位置落在 35–65% |
| 音量 | `POST /api/volume?v=` 生效 |
| 停止 | `IDLE`、`pool_used=0` |

首版脚本曾把 `BUFFERING` 当成功、seek 只等 `PLAYING` 而误报；修正为"等 `PLAYING` 20 s、seek 等位置区间"后 **ALL PASS**。

## 3. 格式矩阵（音量 6，16 文件）

| 格式 | 结果 | 备注 |
|---|---|---|
| AAC | `PLAYING`、0 解码错误 | 不支持 seek（`seek_supported=false`） |
| FLAC 16/44.1（真实，带 1 MB 封面） | `PLAYING`、0 解码错误 | 走服务器虚拟流（42 B STREAMINFO） |
| FLAC 24/96（生成 + 真实） | `PLAYING`、96k；真实高码率偶发欠载 | 约 372 KB/s，接近热点上限 |
| M4A（真实 / faststart） | `PLAYING`、0 解码错误 | `moov` 必须在 `mdat` 前 |
| MP3 | `PLAYING`、0 解码错误 | seek/暂停续播 206 |
| OGG Vorbis 60 s | 完整播放 | 经服务器转 192 kbps MP3 兼容项 |
| OGG 短文件 / Opus 14.4 s | 完整播放（兼容项后） | 原生 OGG parser 会数秒截断；Opus 需 24 KB 栈 |
| WAV 8/16/24/32-bit | `PLAYING`、0 解码错误 | 位深统一转 16 bit |
| WAV float32 | 服务器转 PCM16 后 `PLAYING` | 库 WAV parser 不支持 fmt tag 3 |
| WAV 192k/24、96k/32 | 正确重采样到 96k、0 解码错误 | 热点实测约 400 KB/s < 1.15 MB/s，持续欠载 |

关键修复对应的实测：

- **`esp_audio_simple_dec_register_default()` 缺失** → M4A/OGG/WAV 全部 `-2`；补上后三种格式可开；
- **FLAC metadata 24-bit 长度误按小端** → 前缀解析失败、续播退化 200；改大端后 42 B、parse/build OK、206；
- **OGG 输入 4 KB 覆盖 + 数据块带 eos** → 跨页凑不齐、被当流尾；改 64 KB 输入 + 保留未消费字节 + 只在空输入 flush 传 eos；
- **Opus 栈溢出** → `mp3_dec` 栈 10 KB → 24 KB；
- **FLAC 大 PICTURE -7** → 服务器虚拟流；
- **float WAV fmt 3** → 服务器 ffmpeg 转 PCM16；
- **OGG 仍不可靠** → 服务器整体转 MP3 兼容项。

## 4. 长播、断网、看门狗

| 场景 | 做法 | 结果 | 证据 |
|---|---|---|---|
| 5 分钟长播 | 选**文件最大**的曲目（早先默认 `songs[0]` 是 12 s AAC，每 12 s 切歌累计 29 次欠载误报） | ALL PASS、0 欠载、0 解码错误 | `artifacts/test-results/2026-11-25_stability_long*.csv` |
| 断网/恢复 2 轮 | `--stop-cmd/--start-cmd` 控服务器，离线 20 s | 离线 `PAUSED`、恢复自动 `PLAYING` | `artifacts/test-results/2026-11-25_stability_outage.csv` + `.../serial-logs/2026-11-25_audio_ext/stability_outage.log` |
| 看门狗 | 暂停 20 s（超 15 s 超时）后继续 + seek | 无 WDT、无 panic | `artifacts/serial-logs/2026-11-23_bringup/serial_watchdog.log`、`2026-11-25_audio_ext/serial_wdt*.log` |
| 服务器离线 hold | 停服务器 35 s → 点播放 | `PAUSED`、`error_code=SERVER`、`retryable=true`、HTTP idle | `artifacts/serial-logs/2026-11-25_audio_ext/test_reconfigure.log` |

## 5. 冒烟（清理后）

11-26 清理代码后复测：OGG 兼容项、float WAV、FLAC16 均 `PLAYING`、0 解码错误；服务器 `py_compile` 通过；`/` 页面 200 且能列出曲目。

## 6. 2026-11-27 实机复核（板子接入后补跑）

环境：COM4（CH343）、板子 `<LOCAL_IP>`、热点网关 `<LOCAL_IP>`；音乐服务器 `--host <LOCAL_IP> --port 8000`（该端口 8000 另有只绑 `127.0.0.1` 的无关进程，按文档共存），曲库 22 首。

### 6.1 HIL —— ALL PASS

`tools/hil_test.py --ip <LOCAL_IP>`：音量先压到 6；列表 22 首；播放 `PLAYING`、`decoder_errors=0`；暂停 `PAUSED`、HTTP idle；继续 `HTTP 206`；seek 50% 得 **0.51**；音量 6→5→6；停止回 `IDLE`。输出：`artifacts/test-results/2026-11-27_hil.txt`。

### 6.2 Unity 17 用例上板 —— 16 过 / 1 失败

测试固件编译：`idf.py -C test -DTEST_COMPONENTS="audio_buffer;mem_pool;audio_proc" build`（0 warning，bin 177 KB）；刷入后串口输出 **`17 Tests 1 Failures 0 Ignored`**。

唯一失败：

```
test_audio_proc.c:80:resampler interpolate 2:FAIL: Values Not Within Delta 8
    Expected 1000  Was -1000
```

**根因（已定位）**：`components/audio_proc/resampler.c` 的 `build_coef()` 用 Q15 存系数（1.0 → 32768），但 `coef` 数组是 `int16_t`。插值相位 1 的中心抽头归一化后正好是 **32768**，`(int16_t)32768` 回绕成 **-32768**，该相位增益变成 −1 —— 所以 DC=1000 的最后一个样本读回 −1000（幅度完全一致）。

**影响**：只有走插值分支（`out_rate / in_rate` 为整数倍，例如 <8 kHz 的源加倍）时才会命中；对非直流信号表现为某相位极性反转，属于失真。当前曲库没有 <8 kHz 源，所以日常播放未暴露。

**状态**：已定位，**未修**（改法见 `docs/DECISIONS.md` Q23，需确认取饱和还是改 Q14）。测完已恢复主固件，启动日志 `artifacts/serial-logs/2026-11-27_live/boot_main_restore.log`。

### 6.3 服务器离线行为 —— 与旧文档描述不一致

复现：播放中直接杀掉 `music_server.py`，串口日志 `offline_cycle_serial.log`。实际顺序：

```
stream finished: ESP_FAIL, 282304 B
HTTP failed at 282304 B, retry 1/2 from offset=253952
HTTP failed at 0 B, retry 2/2 from offset=0
HTTP failed (ESP_ERR_HTTP_CONNECT), skip this song
auto next -> #7 / #8 ...
link watchdog: 3 probes failed, forcing reconnect
Wi-Fi lost (state=BUFFERING), stopping playback
playback failed 3 times, stop
Wi-Fi recovered, resuming playback      <- 断线前在播，恢复时先尝试续播，但服务器仍离线
srv_health: server OFFLINE
server offline, deferred play #1 at offset=0   <- 只有“已判离线后再播放”才进入 deferred/hold
link watchdog: 3 probes failed, forcing reconnect
Wi-Fi lost (state=PAUSED), stopping playback
Wi-Fi recovered, staying idle
```

结论（**修正旧文档**）：

1. **“服务器离线不断 Wi-Fi”不成立**：`net_mon` 的链路看门狗探测的是**服务器路径**，连续 3 次失败会 `esp_wifi_disconnect()`；代码注释把 `ECONNREFUSED` 当“主机可达”，但本机实测探测是失败的，于是 Wi-Fi 被断开两次。
2. **播放中服务器突然消失不会进入“保留偏移的 PAUSED”**：HTTP 失败发生（约 8 s 内）时健康探测还没判离线，于是走 `skip this song → auto next`，连续失败后 `playback failed 3 times, stop`，最终 `IDLE`。
3. **自动续播只在“已判离线后再点播放”的场景成立**：此时 `start_song_at` 走快速路径 → `PAUSED` 保留偏移；服务器恢复 `online` 后 `MSG_SERVER_ONLINE` 从偏移续播（11-24/25 的测试正是这个场景）。

### 6.4 网页截图

`artifacts/screenshots/` 下补了 3 张：`web-ui-idle.png`、`web-ui-playing.png`（含 `.ogg.compat.mp3` 条目）、`web-ui-offline.png`（红条 + Wi-Fi 仍在线）。页面在后台会停止刷新，离线横幅需刷新页面才出现。

## 7. 证据索引

| 内容 | 路径 |
|---|---|
| 启动/无 panic | `artifacts/serial-logs/2026-11-25_audio_ext/serial_boot.log` |
| 全格式矩阵串口 | `artifacts/serial-logs/2026-11-25_audio_ext/serial_allfmt.log`、`serial_all2.log` |
| FLAC 真实曲线 | `artifacts/serial-logs/2026-11-25_audio_ext/serial_flac_real.log`、`server_real2.out` |
| OGG 栈溢出/短文件 | `artifacts/serial-logs/2026-11-25_audio_ext/serial_stack.log`、`serial_eos.log`、`serial_ogg_wav*.log` |
| 稳定性采样 | `artifacts/test-results/2026-11-25_stability_*.csv` |
| 早期崩溃/看门狗/coredump | `artifacts/serial-logs/2026-11-23_bringup/` 中 `flash_coredump.log`、`coredump_info*.log`、`serial_watchdog.log` |
| Unity | `artifacts/serial-logs/2026-11-23_bringup/unity_test_output*.log`、`unity_test_mempool.log` |

## 8. 已知未覆盖 / 边界

| 未覆盖 | 说明 |
|---|---|
| Wi-Fi 热点断开/恢复 | 需人工关/开热点；脚本只能模拟"服务器进程离线" |
| >2 声道拒绝、IEEE float WAV 的报错路径 | 代码有拒绝逻辑，未做专门用例 |
| `resampler interpolate 2` | **2026-11-27 上板失败**：Q15 系数 32768 回绕成 -32768，该相位增益 −1；已定位未修（DECISIONS Q23） |
| 192k PCM 实时播放 | 热点吞吐不足，只能带欠载播放 |
| 10 分钟以上长播 | 只做 5 分钟 |
| 多设备并发 | 单板单服务器 |
| 服务器突然失联的 hold | 只有“已判离线后再播放”保留偏移；播放中突失联会 skip/auto-next 到 IDLE（见 §6.3） |

## 9. 怎么复跑

```powershell
cd "D:/esp-projects/esp32_music_player"

# 素材（可选：WAV 8/16/24/32、8k–192k、FLAC、AAC、OGG、M4A、长 MP3）
C:/Python315/python.exe tools/gen_test_media.py

# 三层测试
idf.py -C test -DTEST_COMPONENTS="audio_buffer;mem_pool;audio_proc" build
C:/Python315/python.exe tools/hil_test.py --ip <板子IP>
C:/Python315/python.exe tools/net_stability_test.py --ip <板子IP> --minutes 5
```

推荐顺序（约 30 分钟，板子需在线）：

1. `hil_test.py` 冒烟（先确认音量被压到 6）；
2. `net_stability_test.py --minutes 5` 长播；
3. 断网：`--stop-cmd "taskkill /IM python.exe /F" --start-cmd "..." --cycles 2 --offline-sec 20`；
4. 需要时再烧 Unity 测试固件跑 17 用例，测完重烧主固件。
