# 开发时间线

> 工程目录里的 `过程记录.md`（约 1280 行）是逐条追加的原始记录；本文件按时间线重整。
> 保留每次变动的「起因 → 查证 → 改法 → 踩坑 → 证据」；结论性内容在 `ARCHITECTURE.md` / `DECISIONS.md`。

---

## 2026-11-23 · 首版实现

**目标**：ESP32-S3 N16R8 + MAX98357A 上跑通 MP3 流式播放（ESP-IDF v6.1 + Windows Python 服务器），验收标准是"本机 `idf.py build` 通过 + 服务器接口实测"。

### 先核对环境，再写代码

开工前逐项核对本机 IDF 6.1 的真实 API，避免把 5.x 经验套过来：

| 项目 | 核实结果 |
|---|---|
| IDF | `git describe` = **v6.1**（`D:/esp/v6.1/esp-idf`） |
| I2S 新通道 API | `i2s_new_channel` / `init_std_mode` / `enable` / `write` / `reconfig_std_clock` 均存在 |
| HTTP | `esp_http_client_open/fetch_headers/read/close/cleanup`，`fetch_headers` 返回 `int64_t` |
| RingBuffer | `xRingbufferCreateWithCaps` + `MALLOC_CAP_SPIRAM` 可用 |
| 解码组件 | 注册表 `espressif/esp_audio_codec` **2.6.2**，含 esp32s3 预编译库 |
| cJSON | IDF 6.x **已移除内置 `json` 组件**，改用 `espressif/cjson` 1.7.19 |
| 工具链 | Xtensa GCC `esp-15.2.0_20251204` |

### 四个环境坑

1. **`IDF_TOOLS_PATH` 多套一层**：工具实际在 `D:/Espressif/tools/…`，而 `idf_tools.py` 按 `IDF_TOOLS_PATH/tools/<name>/<version>` 查找；环境变量被设成 `D:/Espressif/tools` 后报“tool xtensa-esp-elf has no installed versions”。正确值是 `D:/Espressif`。
2. **中文用户名让 export 脚本乱码**：`export.ps1` 把环境脚本写进 `%TEMP%`（含中文用户名），dot-source 失败。把 `TEMP/TMP` 指到 `D:/Espressif/tmp/idf-export` 后正常。
3. **中文工程路径让 CMake 崩**（既有工程实测 `0xC0000409`）：所以真实目录放 `D:/esp-projects/esp32_music_player`，工作区 `工程/esp32_music_player` 用目录联接。
4. **`set-target` 失败后 target 退回 esp32**：首次 `set-target esp32s3` 因缺 `json` 组件失败、没写成 sdkconfig，随后 `build` 按默认 esp32 生成配置（日志出现 `esp_system/ld/esp32/...`）。删 `build/` 重新 `set-target` 修正；被 kill 的 ninja 会占住 `build/.ninja_deps`，删前先确认无构建进程。

### 首版设计选择（当时写下的，后来大多保留）

| 决策 | 选择 | 理由 |
|---|---|---|
| 解码器 | `esp_audio_simple_dec` | 自带 MP3 parser、任意长度输入、组件管理器分发 |
| 环形缓冲 | FreeRTOS RingBuffer + `MALLOC_CAP_SPIRAM` | 线程安全、自带超时、PSRAM |
| 单声道 | 解码侧上混 L=R | I2S 恒为 16 bit 立体声，WS 周期固定 32 bit |
| I2S 格式 | 左对齐默认、可宏切 Philips | 同批模块实测 Philips 出噪音、LJ 正常 |
| DMA | 8 × 512 帧（约 93 ms） | 默认 32 ms 在抖动下周期性抽空 |
| 回调并发 | 回调只投队列 + generation 过滤 | 切歌瞬间旧事件不会停掉新歌 |
| 停止顺序 | HTTP → 解码 → I2S | 没有任务再写即将 flush 的缓冲 |

### 构建与服务器实测

- 探针在错误 target 下编到 446/1052 被终止；修正后链接成功（752,704 B），证明预编译 codec 与 GCC 15.2 ABI 兼容；
- 全量工程 0 error / 0 warning，bin 约 1.45 MB；
- 服务器实测：`/api/music` 2 首、空格文件名编码正确；`Range: bytes=0-9` → 206 + `Content-Range: bytes 0-9/356`。

---

## 2026-11-23 · 真机必崩：24.8 KB 栈数组写穿堆

**症状**：播放/拉列表后 0.2–1.6 秒必现 `Guru Meditation Error`，`BREAK instr` 或 `LoadProhibited`（`EXCVADDR: 0x4`），崩溃任务常被记成 `net_mon`，回溯落到 `xTaskIncrementTick`，日志常在某条 `ESP_LOGI` 中途截断。

**走过的弯路（全部排除，保留记录）**：关闭 I2S / 关闭解码 / 只读 HTTP / 换三种 HTTP 实现（esp_http_client 手动 read、perform、裸 lwIP socket）/ 电脑热点与手机热点 / PSRAM 开关与两种分配方式 / AMPDU、11n、TCP 窗口、OOSEQ、SACK / Wi-Fi RX 缓冲与 tcpip 栈 / 关闭 net_mon、cmd / player 栈 12 KB → 24 KB。**都崩，只是崩溃点变了。**

**根因**：`fetch_playlist()` 里 `song_t tmp[APP_PLAYLIST_MAX]`（64 × 388 B ≈ **24.8 KB**）放在 player 任务栈上，而栈只有 12 KB（后来加到 24 KB 也放不下）—— 直接把相邻的 FreeRTOS 堆、TCB、延时任务链表写坏。

**关键证据**：早期 coredump 显示该任务 `STACK USED/FREE = 26848 / 14568`，远超配置的 12288 B；崩溃点随内存布局漂移（日志/网络/I2S/tick 中断），因为坏的是堆链表。

**修复**：`tmp` 改为 `heap_caps_malloc(sizeof(song_t) * APP_PLAYLIST_MAX, MALLOC_CAP_SPIRAM)`（失败回退内部、所有退出路径释放）；字符串拷贝改显式有界 `copy_string()`，避免 `-Werror=format-truncation`；清理所有调试开关。

**教训**：十几项"网络/I2S/PSRAM 问题"的表象，是同一个堆损坏源在不同内存布局下的不同表现。**先怀疑自己写坏了内存，再怀疑驱动。**

**最终实测**：60 秒连播 + `PAUSE/RESUME/NEXT/PREV` 无 panic；5 秒测试曲自动下一首；`frames` 207 万+、`decode errors=0`、`i2s 8.2 MB written`。

---

## 2026-11-23 · 两次"一点声音没有"

**第一次（SD 使能）**：板子能播、`decoder frames` 增长、`i2s written` 到 2.99 MB，但听不到声。先做绕过 Wi-Fi/解码的 I2S 正弦自检（`APP_AUDIO_SELFTEST=1`，LJ 440 Hz / Philips 880 Hz 每 4.6 s 切换）—— **两种格式都没声**，于是排除解码与格式。

根因：`APP_PIN_AMP_SD` 还是 `-1`（首版按"SD 接 3.3 V"设计），实际接线却把 SD 接到了 **GPIO8**；GPIO8 未配成输出、处于低电平，MAX98357A 的 SD_MODE 低 = **关断**。改成 8 并拉高后自检出声。

**第二次（引脚映射）**：SD 修好后自检仍无声（用户指出"其他工程已经证明过"，指向 `esp32s3-net-music-player`）。对照发现该工程实际是 **BCLK=5 / LRC=6 / DIN=7 / SD=8**，而本工程一直用 4/5/6 —— 板子按旧工程接线，数据发到了空引脚。改成 5/6/7 后自检立即出声，并复刻功放时序（先拉低 SD，`i2s_channel_enable()` 后拉高）。

> 后来用户自行把两片 SD 改为电阻分压固定声道（左≈4.55 V、右≈0.99 V），要求**只写文档不改固件**；固件仍初始化 GPIO8 为输出高（无负载、无副作用），日志里的 `SD_MODE on GPIO8 = high` 属于历史信息。详见 `说明.md` 2.1.1。

---

## 2026-11-23 · 音量、Web UI、socket 耗尽

- **音量**：先做 Q8 软件音量（0 静音、100 = 0 dB、int16 饱和）；默认从 80 降到 30，当天又因"30 仍然太响、4 左右舒服"降到 **8**。网页滑杆只接受真实用户拖动（`isTrusted` + pointerdown），滚轮/轮询回显不回写。
- **Web UI**：新增 `web_server.c` + `index.html`（`EMBED_FILES`），80 口 `/`、`/api/status`、`/api/playlist`、`/api/volume|play|pause|resume|stop|next|prev`。
- **随机中断**：加入 Web UI 后播放会随机 ERROR（328 KB / 1.5 MB）。根因是当时"每 64 KB Range 新建连接"留下 `TIME_WAIT`，`LWIP_MAX_SOCKETS=10` 很快耗尽；改回**单条长连接**后播到 1.53 MB 仍 `PLAYING`、`underruns=0`。
- **浏览器占满连接**：Chrome 对同一主机默认 6 条 keep-alive，httpd 默认 7 sockets 被占满，curl/API 超时。改为 `LWIP_MAX_SOCKETS=24`、httpd 12 sockets/backlog 8/`lru_purge`，并给所有响应加 `Connection: close`。

---

## 2026-11-23 · 列表刷新与长文件名

- 服务器每次 `/api/music` 重新扫描目录，加/删歌**不用重启服务器**；板子侧新增 `POST /api/refresh` + 网页“↻ 刷新”。
- 刷新按 **URL** 找回当前曲目：插入新歌后索引自动平移（实测 2→3），删除后回到 2，不会切到别的歌。
- 日文/中文文件名经 `urllib.parse.quote` 后 URL 膨胀：一首日文歌 URL 215 B，加主机前缀 242 B，距旧上限 256 只剩 14 B → `APP_SONG_URL_MAX` 256→**512**、`APP_PLAYLIST_JSON_MAX` 16 KB→**32 KB**。

---

## 2026-11-23 · 上电空闲、白屏、暂停掉线

**上电空闲**：原 `app_main` 在 Wi-Fi 连上前阻塞等待，且 `music_player_start()` 自动播第一首。改为 Wi-Fi 后台连接、新增 `music_player_start_idle()` 只拉列表；网页/串口显式播放。实测 `READY (IDLE, NOT auto-playing)`、列表 11 首、`http_received=0`。

**白屏**：`GET /` 返回 200 + `Content-Length: 12698`，但 body 只到 10240 或 0 B —— 单次 12 KB `httpd_resp_send` 在部分连接上失败。改为 **1 KB 分块** `send_chunk` 并逐块检查。

**连接堆积**：只设 `keep_alive_enable=false` 不够，响应没有 `Connection: close` 时 PC 侧仍有 5–6 条 ESTABLISHED；补上响应头后 PC 侧 ESTABLISHED=0。

**音量请求风暴**：滑杆拖动每 120 ms POST 一次还附带状态刷新 → 改为松手/change 只发一次。

**暂停掉线（当天最重要）**：旧版暂停只置标志、HTTP 长连接继续挂着；解码/I2S 停后环写满、连接阻塞，`esp_http_client_read` 4 s 超时返回 **-28679**，播放器判整首失败，连续 3 次停播。修复：暂停时算偏移（已收 − 环内未读，回退 8 KB）→ 彻底停 HTTP/解码/I2S、清环；继续用 `Range` 从偏移重开（206）。实测暂停 8 s 后继续 `offset=65536`、206、0 错误。

---

## 2026-11-24 · 播一段时间 ERROR/离线：内部堆被打空

**现象**：连播 3 分钟采样里出现 `OFFLINE`（API 超时）、`BUFFERING 0 B` 约 40 s，随后 `ERROR`；串口有 `httpd_sock_err: error in send : 11`、`read failed: -28679`、`Failed to allocate memory`、`Fail to init MP3 decoder ret 10`。

**根因**
1. 内部 RAM 几乎耗尽：开播后 `heap_int` 从 141 KB 掉到 **31 KB、最大连续块 9 KB**，HTTP/解码一需要几十 KB 就失败；
2. 页面隐藏时仍每 1 s 轮询 `/api/status`，连接不读导致 httpd `send` EAGAIN，单任务被拖住，API 短时离线；
3. 读流 4 s 超时直接判整首失败，没有重试。

**修复**：Wi-Fi/lwIP 参数压缩（静态 RX 16→8、动态 RX 64→32、动态 TX 32→16、`MAX_SOCKETS` 32→16、TCP 窗口 32→16 KB、任务栈下调）；解码输入/输出/上混与 HTTP 接收**全部 PSRAM 化**（失败回退）；I2S staging 留内部；httpd sockets 20→12；页面隐藏时完全停止轮询；读流失败先 Range 重试 2 次。

**实测（连续 3 分钟）**：全程 `PLAYING`、无 OFFLINE/ERROR；整首 `stream finished: ESP_OK, 3072834 B`；`heap_int` **82–88 KB free / 38–43 KB 最大块**且不下降。

> 经验值：播放中 `heap_int` 正常应 >70 KB；低于 40 KB 先查新增缓冲/栈或泄漏。

---

## 2026-11-24 · 阶段 A / B / C

**A（体验与可靠性）**：音量 NVS 持久化（2 s 防抖）、服务器健康探测（10 s/3 次失败判离线）、80 ms 淡入淡出、HTTP 超时拆分（连接 5 s / 单次读 8 s / 整首 600 s）、串口与 API 日志级别。

**B（seek 与位置）**：`seek_ratio/seek_bytes` 复用 Range；新增 `/api/seek`、`/api/resume_last` 后 `max_uri_handlers=12` 不够导致 **404**，改为 20；位置存 `pidx/poff/purl`，播放中每 60 s/暂停/停止保存；启动按 URL 匹配出 `resume_available`，但不自动播放。

**C（SSE spike）**：`esp_http_server` 单任务会被长期 SSE 阻塞，所以新增 `sse_server.c`：裸 lwIP socket + 独立任务监听 **81**，每 500 ms 推 `data: <status JSON>`；80 口保持不动。网页 `EventSource` 失败回退 1.5 s 轮询。实测 5 秒内 `/api/status` 请求数停在 7；SSE 下内部堆约 60 KB（比轮询少约 14 KB）。

**当天的事故**：更新文档时一次 PowerShell `-replace` 的 pattern 以未转义 `|` 开头，被当成空分支，把替换串插进每个字符之间，`说明.md` 被污染成 687 KB；用固定插入串反向 `.Replace(...,"")` 恢复（得到 15,280 字符/471 行），损坏版与恢复版备份在中间产物目录。

---

## 2026-11-24 · 第 7 项：格式扩展到 FLAC/AAC/M4A/OGG

- 服务器扩展名白名单与 MIME 扩到 `.flac/.aac/.m4a/.ogg`；固件按扩展名映射解码类型。
- **FLAC 首次必崩**：`simple_dec_open`/解码后内部堆从 116 KB 掉到 4 KB，错误 11、0 帧 —— FLAC 解码器大表用内部 `malloc`。把 `CONFIG_SPIRAM_USE_CAPS_ALLOC` 改成 **`CONFIG_SPIRAM_USE_MALLOC=y`**，让解码器 malloc 落 PSRAM；之后 FLAC `PLAYING`、0 错误、0 欠载（PSRAM 用约 138 KB）。
- **seek 能力限制**：实测 FLAC/AAC 从任意字节 seek 50% 都无法重新同步、会 auto-next；策略改为"只有 MP3 可 seek"，其余返回 `ESP_ERR_NOT_SUPPORTED`，前端按 `seek_supported` 禁用进度条。

---

## 2026-11-25 · 第 11/12/13/14 项：组件化与测试

| 项 | 改动 | 结果 |
|---|---|---|
| 11 事件驱动环 | `audio_buffer` 移入独立组件；读用 `xRingbufferReceiveUpTo(timeout)`、写用 `xRingbufferSend(timeout)`；满时只让出 1 ms | Unity 首跑抓出"满时写返回 0 而不是部分写"的真 bug，修后 PASS |
| 12 固定块内存池 | `components/mem_pool`，四档 PSRAM 池 208 KB；HTTP/解码/SSE 接入，扩容走"池感知替换" | 播放中 `pool_used=32768`、STOP 后归零；Unity 9/9 |
| 13 统一错误 | `player_error` 快照（9 类、5 字段），`/api/status` 与 `STATUS` 输出 | 停服务器 35 s → `SERVER/retryable=true/PAUSED`；恢复 → `NONE` |
| 14 Unity + HIL | 独立 `test/` 工程；`tools/hil_test.py`（仅标准库） | Unity 6/6；HIL 首次因"把 BUFFERING 当成功"误报，修正后 ALL PASS |

**文档核对（同日）**：逐项比对代码与 `说明.md`，修正 10 处（httpd socket 数、Wi-Fi 动态 TX、根页面尺寸、IP 不写死、位置保存时机、服务器恢复在线条件、位深口径、串口端口、历史叙事清理、目录树/API 表补齐），并列出"代码注释与实现不符"的候选。

---

## 2026-11-25 · 音频扩展：WAV/FLAC seek、R1 重采样、TWDT

- 新增 `components/audio_proc`：位深 8/16/24/32 → 16 bit 立体声（>2 声道拒绝）、整数倍 FIR 重采样、WAV RIFF/data 解析与修补、FLAC STREAMINFO 捕获与"最后块"标记（8 个 Unity 用例）。
- `music_http_fetch_prefix()`：续播前 Range 0-8191 取 ≤8 KB 容器头，前置写进 MP3 环（不计入 received）；`music_player` 在 WAV/FLAC offset>0 时先取头、修补、再从对齐偏移 Range。
- TWDT 15 s，只订阅 `player`/`mp3_dec`/`audio_i2s`/`net_mon`。
- `tools/hil_test.py` 默认音量 6（硬上限）；新增 `net_stability_test.py`（格式矩阵/长播/断网恢复/CSV）与 `gen_test_media.py`（ffmpeg 素材）。

**实机联调（热点开启后）发现并修**：

1. **M4A/OGG/WAV 全部 `simple_dec_open` 返回 -2**：只注册了帧解码器，缺 `esp_audio_simple_dec_register_default()`（容器 parser）。补上后三种格式可开 —— 此前文档声称"已接入"，实际从未跑通。
2. **FLAC 续播退化成 200**：FLAC metadata 长度是 24-bit **大端**，原代码按小端解析成 `0x220000`，前缀解析失败 → 回退从头。改 `rd24be()`，单测同步改真实大端编码。
3. **M4A 仍失败**：ffmpeg 默认生成 `mdat` 在 `moov` 前，simple_dec 不支持（`Not support mdat before moov`）。生成器加 `-movflags +faststart` 后 48 kHz 正常。
4. **长播欠载误报**：脚本默认取 `songs[0]`（12 s AAC），每 12 s 切歌累计 29 次欠载；改为选**文件最大**的曲目。

**服务器文档补齐**：模块 docstring/参数表/接口说明；顺手修掉根页面既有 bug —— `_serve_index` 里局部变量 `html` 遮蔽模块 `html`，非空列表渲染时 `html.escape()` 抛 `NameError`，`GET /` 一直失败。

---

## 2026-11-26 · FLAC 大封面 -7 与 OGG 兼容项

**FLAC**：真实曲库播放 1–2 s 后连续 `decode error -7 (consumed=0)`。定位：metadata 里 PICTURE 约 1 MB；把 PICTURE 换成等长 PADDING 仍失败，只留 STREAMINFO 正常 → 2.6.2 parser 对大 metadata 块返回 NOT_SUPPORT。修法**只改服务器**：`flac_rebuild_info()` 构造 42 B `fLaC+STREAMINFO`，`stream_size()` 把对外长度改为"42 + 原大小 − audio_offset"，Range/HEAD 按虚拟流映射。三个真实 16/44.1 曲目全部 `PLAYING`、0 错误、seek 0.500 + 206。

**OGG**：真实曲库是 Opus-in-OGG，播放即卡死/复位 —— 回溯落在 `mp3_dec` 的 `vApplicationStackOverflowHook`，栈 10 KB → **24 KB** 后不再复位。短 OGG 只播几秒就自动下一首：输入 4 KB 每次覆盖、跨页凑不齐；数据块带 eos 被当流尾。修复为 64 KB 输入 + 保留未消费字节 + 只在空输入 flush 传 eos + 持续排空。60 秒 Vorbis 能完整播，但短 OGG/Opus 仍在数秒处结束。

**最终方案**：服务器把每个 `.ogg` 用 ffmpeg 转 **192 kbps 44.1 kHz MP3** 缓存，列表显示 `<name>.ogg.compat.mp3`，板子按 MP3 解码，完全绕开 OGG parser。浮点 WAV 同样由服务器转 PCM16（库 WAV parser 不支持 fmt 3）。

**清理**：删除无用的 `ogg_is_opus()`；`ALIASES` 改为构建完成后原子替换（避免刷新列表时并发 404）；转码失败/成功都清理 `.tmp`。固件重新 build 0 warning/0 error，`esp32_music_player.bin = 1,676,384 B`（仅注释变化，未重烧）。

---

## 2026-11-27 · 整理成这个文档包

把 `说明.md`（683 行）与 `过程记录.md`（1280 行）重整为：`README.md` + `docs/`（架构 / 取舍 / 实测 / 时间线）+ `artifacts/`（两轮原始日志、CSV 采样、探针脚本）。工程内两份文档原地保留，作为开发期现行文档。

整理时顺手核对了两处**代码注释与实现不符**（未改代码）：

- `server_health.c` 头注释"每 30 s"，实际 `PROBE_INTERVAL_MS = 10000`；
- `app_config.h` 把 `APP_DECODE_OUT_BYTES` 注释成"内部 RAM"，实际先试 PSRAM、失败才回退。

---

## 2026-11-27 · 板子接入后的实机复核（补证据 + 抓到一个 bug）

下午板子接入（COM4 / CH343，IP `<LOCAL_IP>`），把上一轮文档包缺的证据补齐。

### 环境与启动

- 8000 端口被一个只绑 `127.0.0.1` 的无关进程占用；按文档用 `--host <LOCAL_IP>` 让服务器与它共存，22 首曲库正常；
- 串口探测（`STATUS`/`VOL`）确认主固件 IDLE、PSRAM OK、`got IP <LOCAL_IP>`；
- 顺手发现服务器启动横幅打印 `Serving on 0.0.0.0:8000`，而实际绑定的是 `<LOCAL_IP>`（打印 bug，未修）。

### 截了 3 张网页图

`web-ui-idle.png` / `web-ui-playing.png` / `web-ui-offline.png`，见 `artifacts/screenshots/`。
播放那张还顺带证明了真实曲库里的 `.ogg` 已显示为 `.ogg.compat.mp3`。

### HIL 复跑：ALL PASS

`hil_test.py --ip <LOCAL_IP>`：音量压 6、列表 22、播放/暂停/继续 206、seek 0.51、音量 6→5→6、停止回 IDLE。

### Unity 17 用例上板：16 过 / 1 失败

测试固件编译（0 warning，177 KB）→ 刷入 → 串口 `17 Tests 1 Failures 0 Ignored`。失败是 `resampler interpolate 2`：`Expected 1000 Was -1000`。

根因：`build_coef()` 用 Q15（1.0 → 32768），`coef` 却是 `int16_t`；插值相位 1 的中心抽头归一化正好 32768，截断回绕成 **−32768**，相位增益变 −1。用 Python 等价复现时不做 int16 截断就得到 1000，差值只在这一处回绕。

**这条是"只编译不上板"发现不了的**：11-25 写的 8 个 audio_proc 用例从未在板上跑过；而该分支只在整数倍插值（如 <8 kHz 源加倍）时命中，曲库没有这种源。

测完已恢复主固件，启动日志 `boot_main_restore.log`（I2S ready、READY IDLE、IP 77）。

### 服务器离线行为：修正旧文档

播放中直接杀服务器，串口显示：`retry 2 次 → skip → auto next #7/#8 → playback failed 3 times, stop`，期间 `link watchdog: 3 probes failed` 两次**断开 Wi-Fi**，恢复时第一次 `resuming playback`、第二次 `staying idle`，最终 `IDLE`。

也就是说：

1. "服务器离线不断 Wi-Fi" 不成立 —— 看门狗探测的是服务器路径，失败会断 Wi-Fi；
2. "自动续播" 只对"已判离线后再点播放"成立（那时走 `deferred play` → `PAUSED` 保留偏移）；
3. 播放中突失联不会 hold，会跳歌跳到停。

已在 `docs/TESTING.md` §6.3、`docs/DECISIONS.md` Q23 与 `ARCHITECTURE.md` §6 写明，并纠正了 `说明.md` 的旧说法（见 `过程记录.md` 同日条目）。

---

## 2026-12-01 · 插值系数 Q15 溢出修复，Unity 17/0

11-27 上板发现的 `resampler interpolate 2` 失败已修复：

- **根因**：插值多相归一化后某相位系数正好为 1.0（32768），`(int16_t)lrint(...)` 回绕成 -32768，该相位系数和从 +1.0 变成 -1.0；抽取路径系数最大 16384，不受影响。
- **修复**：`components/audio_proc/resampler.c` 新增 `coef_q15()`，Q15 量化饱和到 `[-32768, 32767]`，插值与抽取两条系数生成路径都改用它。
- **验证**：测试固件复跑 **`17 Tests 0 Failures 0 Ignored`**（`resampler interpolate 2: PASS`）；主固件已烧回，`esp32_music_player.bin = 1,676,464 B`。
- **证据**：`artifacts/serial-logs/2026-12-01_unity/unity17_serial.log`。

---

## 附：时间线速查

| 日期 | 关键变化 | 证据 |
|---|---|---|
| 11-23 | 首版 + 环境四坑 + 服务器实测 | `2026-11-23_bringup/build_*.log`、`server_test/` |
| 11-23 | 真机必崩 → 24.8 KB 栈数组写穿堆 | `flash_coredump.log`、`coredump_info*.log` |
| 11-23 | 两次无声：SD 未使能 → 引脚 4/5/6 vs 5/6/7 | `serial_sd_gpio8_*.log`、`serial_pins567_*.log` |
| 11-23 | 音量 80→30→8；Web UI；socket 耗尽 → 单连接 | `serial_singleconn_start.log`、`flash_sockets.log` |
| 11-23 | 刷新按 URL；URL 上限 256→512 | `serial_refresh_*.log` |
| 11-23 | 上电空闲；白屏 1 KB 分块；暂停掉线 → Range | `serial_pause_*.log`、`flash_root_chunk.log` |
| 11-24 | 内部堆 31 KB → PSRAM 化 + 轮询/重试 | `serial_lowmem.log`（历史）、`flash_psram_bufs.log` |
| 11-24 | 阶段 A/B/C：NVS、seek、SSE | `serial_stage_*.log`、`flash_stage_*.log` |
| 11-24 | 格式扩展；FLAC 需 `SPIRAM_USE_MALLOC` | `serial_flac_m4a.log`、`flash_psram_malloc.log` |
| 11-25 | 组件化（audio_buffer/mem_pool/audio_proc）+ 测试 | `unity_test_*.log`、`hil_run.log` |
| 11-25 | WAV/FLAC seek、R1 重采样、TWDT | `serial_boot.log`、`serial_flac_real.log` |
| 11-26 | FLAC 虚拟流；OGG→MP3 兼容项；float WAV | `server_real*.out`、`serial_stack.log` |
| 11-26 | 清理与校对（固件 1,676,384 B） | `build_main14.log`、`flash_64k.log` |
| 11-27 | 整理为展示版文档包 | 本目录 |
| 11-27 | 板子接入：3 张截图、HIL 复跑、17 用例上板 16/1、离线行为修正 | `2026-11-27_live/`、`screenshots/`、`test-results/2026-11-27_hil.txt` |
| 12-01 | 插值 Q15 溢出修复；Unity 17/0；主固件 1,676,464 B | `2026-12-01_unity/unity17_serial.log` |
