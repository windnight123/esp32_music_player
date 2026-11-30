# 关键取舍：一问一答

> 每条的格式固定：**结论 → 理由 → 被否决的方案 → 证据**。
> 「证据」指能自己跑出来或查到的日志/代码位置，不是"我记得"。

---

## Q1. 为什么用 esp_audio_codec 的 `esp_audio_simple_dec`，而不是自己接解码器？

**结论**：用官方组件 `espressif/esp_audio_codec` 2.6.2 的 simple decoder，`use_frame_dec=false`（容器解析也交给库）。

**理由**
- 自带 MP3 parser，标注"任意长度输入"，跨块帧与内部缓存由库处理，省掉自写帧同步；
- 容器 parser（WAV/M4A/OGG/TS）同一套 API，扩格式只改映射；
- 组件管理器分发预编译库 `lib/esp32s3/libesp_audio_codec.a`，实测与本机 Xtensa GCC 15.2 ABI 兼容（探针 752,704 B 链接成功）。

**否决的**：自接 minimp3/libmad（没有容器层，WAV/FLAC/M4A 还得自己写）；只用 frame decoder（等于自己实现容器解析，重复造轮子）。

**代价**：库的 parser 缺陷只能绕（FLAC 大封面 -7、OGG 分块不可靠），见 Q13 / Q14。

---

## Q2. 为什么环形缓冲用 FreeRTOS RingBuffer，而不是自己写无锁环？

**结论**：`xRingbufferCreateStatic()`，数据区 `MALLOC_CAP_SPIRAM`，控制块在内部 RAM；收发都用**带超时的阻塞** `xRingbufferSend` / `xRingbufferReceiveUpTo`。

**理由**
- 线程安全与超时等待是现成的，任务可以睡在等待链上，不需要自己写自旋/信号量；
- 数据区放 PSRAM、控制块放内部 RAM，兼顾容量与 DMA/中断可见性；
- 只有环**完全满**时才让出 1 ms，避免无界空转。

**否决的**：0 超时 + 1 ms 轮询（CPU 空转、延迟抖动）；自写无锁环（调试成本远超收益）。

**证据**：Unity 用例 `blocking read wakes`、`full write returns partial`（后者第一次跑就抓出"满时返回 0 而不是部分写"的真 bug）。

---

## Q3. 为什么正常播放用单条长连接，而不是每 64 KB 一次 Range 短连接？

**结论**：**单条 HTTP 连接**从头读到尾，边读边写 MP3 环；只有暂停/继续/seek 才用 `Range` 换新流。

**理由**
- 每 64 KB 新建连接会留下 `TIME_WAIT` socket，在 `LWIP_MAX_SOCKETS=16` 下连续几块就耗尽，表现是播到 327 KB / 1.5 MB **随机中断**；
- 单连接能形成天然 TCP 背压：环满时 HTTP 任务等待，接收窗口收缩，不会整首下到内存；
- 连接状态有界，切歌/断网时关闭一条即可，不需要清理一堆残留。

**被推翻的中间方案**：调试堆损坏期间曾把流式改成 64 KB Range 短连接（"读完就关，状态干净"），根因修复后仍保留了一段时间；直到 socket 耗尽导致播放随机 ERROR，才改回单连接。这段弯路记在 DEVLOG。

**证据**：改回单连接后播到 1.53 MB（旧版必断的位置）仍 `PLAYING`、`underruns=0`。

---

## Q4. 为什么解码和 I2S 固定在 core 1，播放控制/HTTP 在 core 0？

**结论**：`audio_i2s`(7)、`mp3_dec`(5) 放 core 1；`player`(6)、`music_http`(4)、Wi-Fi/lwIP/httpd 在 core 0。

**理由**：core 0 承担 Wi-Fi/lwIP/HTTP 的抖动与中断；把"必须按时供数"的出声路径隔离到 core 1，网络抖动不会直接打断 DMA 供数。

**代价**：两个核的缓冲交互要线程安全（RingBuffer 已保证）；core 1 上两个任务优先级必须分明（I2S 高于解码），避免解码长时间占用导致欠载。

**证据**：`app_config.h` 注释与 10 处 `xTaskCreatePinnedToCore` 实参一致。

---

## Q5. 为什么 I2S DMA 用 8 × 512 帧（约 93 ms）？

**结论**：`APP_I2S_DMA_DESC_NUM=8`、`FRAME_NUM=512`。

**理由**：IDF 默认 6 × 240（约 32 ms）在 PSRAM 与网络抖动下周期性被抽空，表现为"每隔一会儿顿一下"；加深到 93 ms 后，短时供数抖动被吸收。

**代价**：延迟增加约 60 ms（对音乐播放可接受）；内部 RAM 多占几 KB。

**证据**：`app_config.h` 注释；帧率日志 `i2s ... underruns` 在加深后仅在切歌瞬间出现少量。

---

## Q6. 为什么 MP3 环与 PCM 环都是 64 KB？

**结论**：各 64 KB，都在 PSRAM。

**理由**：128 kbps 下 MP3 环约 4 秒，44.1k/16bit/stereo 下 PCM 环约 0.37 秒 —— 前者吸收网络抖动，后者吸收调度抖动；再大则切歌/暂停的响应变慢、PSRAM 占用上升。

**何时该改**：实测切歌/暂停欠载偏多时，可加到 128 KB（PSRAM 充足）；这条写在 DEVLOG 的待办里，未做。

**证据**：`app_config.h` 的 `APP_MP3_RING_BYTES` / `APP_PCM_RING_BYTES`。

---

## Q7. 为什么引入"固定块内存池"，而不是到处 `heap_caps_malloc`？

**结论**：`components/mem_pool` 启动时建四档 PSRAM 池（4 KB×12 / 8 KB×4 / 16 KB×4 / 32 KB×2 = 208 KB），热点路径优先取池块；池满/未初始化回退 heap。

**理由**
- 长时间播放 + 频繁切歌属于典型"小块反复分配"，易产生碎片；固定块没有外部碎片问题；
- 预算是**固定**的 208 KB，不会因为播放状态悄悄吃掉 PSRAM；
- 占用可观测：`/api/status` 的 `pool_used/pool_free`，播放中典型 32 KB、停止后归零。

**否决的**：全部走 heap（碎片 + 不可观测）；全部静态数组（每种缓冲都常驻，浪费）。

**代价**：扩容时不能对池块 `realloc`，要做"池感知替换"（新分配 → 拷 → 归还旧块）。

**证据**：`mem_pool.c` 块规格；Unity `rejects oversized`；STOP 后 `pool_used=0`。

---

## Q8. 为什么解码/HTTP 缓冲"PSRAM 优先、内部回退"，而 I2S staging 固定内部 RAM？

**结论**：解码输入/输出/上混、HTTP 接收都先 `heap_caps_malloc(MALLOC_CAP_SPIRAM)`，失败回退内部；I2S staging 4 KB 固定内部。

**理由**
- 内部 RAM 是稀缺资源：曾经播放中 `heap_int` 掉到 **31 KB、最大连续块 9 KB**，随后 HTTP 客户端与 MP3 解码器分配失败（`ret 10`），整首被判 ERROR；
- staging 要喂 DMA，必须内部 RAM 且缓存一致性好，不能用 PSRAM 指针直接写 DMA。

**代价**：PSRAM 访问慢于内部 RAM（但音频解码不是瓶颈）；I2S 每次多一次 4 KB 拷贝。

**证据**：11-24 的掉堆事故与修复后 `heap_int` 82–88 KB 全天不下降。

---

## Q9. 为什么任务看门狗只订阅 4 个任务，而且超时设 15 s？

**结论**：`esp_task_wdt_reconfigure(timeout=15000)`，只订阅 `audio_i2s` / `player` / `mp3_dec` / `net_mon`。

**理由**
- 这 4 个任务都是"循环可预期"的，每个循环边界都能 `esp_task_wdt_reset()`；
- HTTP 有 8 s 读超时、SSE 有阻塞 accept、`settings` 会等 NVS —— 订阅它们必然误触发；
- Kconfig 默认 5 s 对暂停/seek 这类多步操作太紧，统一调到 15 s。

**代价**：HTTP/SSE/settings 真死锁只能靠日志与 `/api/status` 发现（这是明确的监控盲区）。

**证据**：暂停 20 s（>15 s 超时）后继续/seek，无 WDT 告警、无 panic。

---

## Q10. 为什么暂停要"彻底停流 + Range 续播"，而不是把长连接挂着？

**结论**：暂停时算偏移 → 停 HTTP/解码/I2S、清空环 → `PAUSED`；继续时用 `Range: bytes=<offset>-` 重开（206）。

**理由**：旧实现只置暂停标志、长连接继续挂着。解码/I2S 停后 MP3 环写满、连接阻塞，`esp_http_client_read` 4 s 超时返回 **-28679**，播放器把整首判失败，连续 3 次后停播（现象：暂停几秒后 `ERROR`）。

**代价**：续播回退 8 KB 避半帧，听感上可能重复约 0.5 秒；不支持 Range 的服务器会明确报 `server ignored Range`。

**证据**：`artifacts/serial-logs/2026-11-23_bringup/serial_pause_*.log`；修复后 `pausing at offset=…` → `HTTP 206`。

---

## Q11. WAV/FLAC 续播为什么必须"前置并修补容器头"？

**结论**：WAV 按 `block_align` 对齐后，**重写 RIFF 与 data 长度**再前置；FLAC 前置 `fLaC`+STREAMINFO 并把它置为**最后** metadata block。

**理由**
- 从中间字节续流时，库拿到的不是完整容器，WAV 的 data 长度会与实际剩余字节不符；
- FLAC 的 STREAMINFO 必须是首个 metadata block，续流时只能把它标成最后一个，parser 才不会继续找下一个块；
- 这两步让"字节偏移"与"解码时钟"重新对齐，seek 才可能正确。

**否决的**：只发裸音频帧让库自己猜（WAV 位置错、FLAC 解析失败）。

**边界**：头 > 8 KB（巨大 LIST/封面）无法续播，退化为从头播放。

**证据**：WAV 暂停态 seek 50% → `position_ratio=0.500`、恢复 206；FLAC 前缀 42 B → 206 → 位置前进。

---

## Q12. 为什么 seek 只放开 MP3/WAV/FLAC，AAC/M4A 明确不支持？

**结论**：`seek_supported` 由格式决定；AAC/M4A 返回 `ESP_ERR_NOT_SUPPORTED`，暂停时 offset 置 0（继续从头播）。

**理由**：实测 FLAC/AAC 从任意字节 seek 50% 都无法重新同步，会直接 auto-next；与其"跳错位置/跳歌"，不如明确告知前端（网页进度条按 `seek_supported` 自动禁用）。

**代价**：非 MP3/WAV/FLAC 的位置持久化只存 0，重启后"继续上次"从头。

**证据**：AAC/FLAC seek 返回 400；MP3 seek 仍 206、位置 51.7%。

---

## Q13. FLAC 带封面就播不了，为什么最后选择"服务器虚拟流"？

**结论**：服务器对 `.flac` 只发 `fLaC`+`STREAMINFO`（42 B）+ 音频帧；对外长度与 Range 偏移都按虚拟流计算，原文件不改。

**定位**：真实曲库 FLAC 播 1–2 s 后 `decode error -7 (consumed=0)`；metadata 是 STREAMINFO + VORBIS_COMMENT + **PICTURE（约 1 MB）**。把 PICTURE 换成等长 PADDING 仍失败，删掉全部 metadata 只留 STREAMINFO 则正常 —— 结论是 2.6.2 parser 对大 metadata 块返回 NOT_SUPPORT。

**否决的**：固件侧忽略该错误（无法恢复，必然跳歌）；让用户自己用 ffmpeg 去封面（把问题推给使用者）。

**代价**：服务器多一层 FLAC 头重建与偏移映射；丢失封面（本工程不显示封面，不影响）。

**证据**：`artifacts/serial-logs/2026-11-25_audio_ext/serial_flac_real.log`、`server_real2.out`；HEAD 虚拟长度 24,251,677、`Range: 0-41` 返回 42 B。

---

## Q14. OGG 为什么要整体转成 MP3 兼容项？

**结论**：服务器把每个 `.ogg` 用 ffmpeg 转 **192 kbps 44.1 kHz 立体声 MP3** 并缓存，列表里显示为 `<name>.ogg.compat.mp3`。

**理由**
- 2.6.2 的 OGG parser 在分块流式输入下会跳跃/截断；
- Opus 解码栈需求远超 MP3/FLAC，10 KB 栈直接 `vApplicationStackOverflowHook` 复位（栈提到 24 KB 才不崩）；
- 固件侧已把解码输入提到 64 KB、保留 parser 未消费字节、eos 只在空输入 flush —— 长 Vorbis 能完整播，但短 OGG/Opus 仍在数秒处结束，无法保证所有文件。

**否决的**：继续调固件缓冲/EOS（只能改善长文件）；要求用户换格式。

**代价**：依赖服务器 ffmpeg；没有 ffmpeg 时退回原文件（会跳跃/截断），可 `--no-transcode` 关闭。

**证据**：`serial_stack.log`（栈溢出回溯）、`server_all5.out`；14.4 秒 Opus 与 60 秒 Vorbis 兼容项均 0 解码错误。

---

## Q15. 为什么 float32 WAV 交给服务器转 PCM16？

**结论**：服务器用 ffmpeg 把 fmt tag 3（IEEE float）WAV 转成 PCM16 WAV 并缓存。

**理由**：库的 WAV parser 直接拒绝：`WAV_Parser: Not supported audio format 3`；固件只处理整数 PCM，加 float 解码会引入一整套转换与裁剪逻辑，收益低。

**代价**：需要 ffmpeg；无 ffmpeg 时该文件 ERROR。

**证据**：`serial_ogg_wav.log` 里的 `Not supported audio format 3`；转码后 PLAYING、0 错误。

---

## Q16. 为什么重采样用 R1 混合策略，而不是全量 SRC？

**结论**：8–96 kHz **直通**（I2S 动态切时钟）；>96 kHz 反复减半、<8 kHz 反复加倍，再做整数倍 FIR（63 抽头、多相归一）。

**理由**
- 绝大多数源在 8–96 kHz，直通零成本、零音质损失；
- 只有极端采样率才需要处理，整数倍变换实现简单、可验证；
- 全量 SRC 会常驻 CPU，挤占解码预算，还引入任意比率插值的数值问题。

**代价（明确不支持）**：奇数且 >96 kHz 的采样率（减半无法落到整数）、<250 Hz。

**证据**：192k/24-bit WAV 正确重采样到 96k、0 解码错误；96k/24 FLAC 约 95k 帧/s、0 欠载。

---

## Q17. 为什么 httpd 要 12 socket、显式 `Connection: close`、1 KB 分块发页面？

**结论**：`max_uri_handlers=20`、`max_open_sockets=12`、`backlog_conn=8`、收发 2 s、`keep_alive_enable=false`，每个响应加 `Connection: close`；根页面按 1 KB `send_chunk`。

**理由**
- Chrome 对同一主机默认开 6 条 keep-alive，默认 7 个 socket 基本被占满，新连接 SYN 后得不到 accept（现象：页面能开，curl/API 超时）；
- 只设 `keep_alive_enable=false` 不够，响应头没有 `Connection: close` 时客户端仍保留连接（PC 侧长期 5–6 条 ESTABLISHED）；
- 12 KB 单次 `httpd_resp_send` 在部分连接上只发出头部，表现为**白屏**；改成 1 KB 分块并逐块检查错误。

**代价**：每请求多几个 syscall；无 keep-alive 意味着每次新连接（可接受，页面是轮询/SSE）。

**证据**：修复后根页面连续 5 次 200、`/api/status` 连续 10 次 0 失败、PC 侧 ESTABLISHED=0。

---

## Q18. 为什么 SSE 要单独开 81 口裸 socket，而不是复用 80 口或上 WebSocket？

**结论**：`sse_server.c` 用裸 lwIP socket + 独立任务监听 **81**，每 500 ms 推一条 `data: <status JSON>`；网页用 `EventSource`，失败回退 1.5 s 轮询。

**理由**
- `esp_http_server` 是单任务，长连接 SSE handler 会一直占着它，80 口的播放/暂停/seek 命令被拖死；
- WebSocket 需要额外的握手/帧协议实现与客户端代码，收益不比 SSE 大；
- SSE 天然支持浏览器 `EventSource` 与断线重连，状态推送足够。

**代价**：一次只服务一个浏览器（第二个自动回退轮询）；81 端口需可达；页面隐藏时会主动断开。

**证据**：`sse_server.c` 的 `SSE_PORT 81` / `SSE_INTERVAL_MS 500`；实测 5 秒内 `/api/status` 请求数停在 7 不增长。

---

## Q19. 为什么上电保持 IDLE 不自动播放，位置要按 URL 匹配？

**结论**：`music_player_start_idle()` 只拉列表、保持 IDLE；位置存 `pidx/poff/purl`，启动后按 **URL** 匹配上次曲目，网页显示“继续上次”，点击才播。

**理由**
- 自动出声在多数场景是惊吓而不是功能；串口/网页显式点播符合预期；
- 按索引匹配会在列表前插入新歌时切到别的曲目；按 URL 匹配则索引自动平移；
- 掉线恢复只在"掉线前确实在播"时续播，空闲恢复只刷新列表，绝不自动开播。

**证据**：`READY (IDLE, NOT auto-playing)`；实测插入临时文件后当前曲索引 2→3、删除后 3→2，仍是同一首。

---

## Q20. 为什么错误只保留"最后一次快照"，不做历史列表？

**结论**：`player_error` 只存一份线程安全快照（code/detail/source/retryable/timestamp），重新播放/恢复在线/停止时清空。

**理由**：定位问题需要的是"现在为什么错"，历史列表需要额外内存、锁与淘汰策略，而串口日志本来就有时间线；快照足够支撑 `/api/status` 与网页红条。

**代价**：连发错误时早期原因被覆盖（明确写入已知限制）。

**证据**：`/api/status` 的 `error_*` 六个字段；停服务器 → `SERVER/retryable=true/PAUSED`；恢复 → `NONE`。

---

## Q21. 默认音量为什么从 80 一路降到 8？

**结论**：`APP_VOLUME_DEFAULT=8`（约 −22 dB）；测试脚本硬上限 **6**。

**理由**：MAX98357A 增益 9/12 dB、喇叭效率高，默认 80 在用户环境里过响；实测 4 左右舒服，取 8 留一点余量；测试压到 6 是为了不扰民，同时保证能听出"有没有声"。

**一致性**：网页滑杆、`VOL n`、`/api/volume` 走同一条 `settings_set_volume`；NVS 只存用户真改过的值，页面加载/轮询回显不回写。

**证据**：过程记录的三次调整（80→30→8）；测试脚本连接后第一条命令设 6。

---

## Q22. 为什么歌曲目录由服务器每次扫描，而板子要"刷新列表"？

**结论**：服务器每次 `/api/music` 都重新扫目录（加/删歌不用重启）；板子侧 `POST /api/refresh` / 串口 `REFRESH` / 重启时拉一次。

**理由**：把"目录变化"的检测放在唯一能看到文件系统的一侧（PC），板子只维护内存列表；刷新按 URL 保持当前曲目，避免插入新歌导致切歌。

**代价**：大目录每次请求都要 stat 一遍（本工程规模可忽略）；板子不自动轮询列表。

**证据**：插入 1 秒测试文件 → 刷新列表 3 首、当前索引平移；删除后回 2 首。

---

## Q23. 插值重采样在板上报 `resampler interpolate 2` 失败，是测试写错还是实现错？

**结论**：实现错。`build_coef()` 用 Q15 表示系数（1.0 → 32768），但 `coef` 是 `int16_t`：归一化后正好等于 1.0 的中心抽头被写成 32768，`(int16_t)32768` 回绕成 **-32768**，该相位增益变成 −1。

**证据**
- 上板输出：`17 Tests 1 Failures 0 Ignored`，`test_audio_proc.c:80 Expected 1000 Was -1000`（幅度完全相同、只差符号）；
- 归一化数学：插值 L=2、fc=0.25、taps=63 时，相位 1 的 `ps = 0.5`、中心 `h = 0.5`，`h/ps*32768 = 32768.0` —— 恰好越界 1 个 LSB；
- 复现对照：把同一段系数计算用 Python 跑（不截断 int16）得到 1000，与板上 -1000 的差值正好只在这次回绕。

**为什么没早发现**：
- 只编译过、没上板跑（11-25 的 17 用例是"编译通过"）；
- 只有插值分支（`out_rate % in_rate == 0` 的整数倍升采样，如 <8 kHz 源加倍）才会命中；当前曲库没有 <8 kHz 源。

**修法候选（未实施，待定）**

| 方案 | 做法 | 权衡 |
|---|---|---|
| A 饱和（推荐） | `lrint` 结果钳到 ±32767 再存 | 最小改动；1.0 变成 32767，误差约 −0.00003 dB，可忽略 |
| B 改 Q14 | 系数缩放 16384，移位从 `>>15` 改 `>>14` | 有 1 位余量，能容纳轻微过冲；要同步改两处移位 |
| C 改 int32 | `coef` 用 `int32_t` | 内存 +126 B/实例、无精度问题；结构体改动略大 |

**回归防线**：现有用例已经能抓到它（修好后应从 1 Failure 变 0）；建议再加一条"插值后 DC 增益在 ±1 LSB 内"的显式断言。

---

## Q24. 服务器离线时到底会不会断 Wi-Fi？"自动续播"在什么条件下才成立？

**结论**：旧文档的两句话都不准确，实测（2026-11-27）修正为：

1. **会断 Wi-Fi**：`net_mon` 的链路看门狗探测的是**服务器路径**（TCP connect），连续 3 次失败就 `esp_wifi_disconnect()`；代码注释认为 `ECONNREFUSED` 算"主机可达"，但真机探测是失败的，于是 Wi-Fi 被断开、播放停止。
2. **"自动续播"只对"已判离线后再播放"成立**：那时 `start_song_at` 走快速路径 → `PAUSED` 保留偏移；服务器恢复 `online` 后 `MSG_SERVER_ONLINE` 从偏移续播。
3. **播放中服务器突然消失不会 hold**：HTTP 失败在约 8 s 内发生，而健康探测要连续 3 次（约 30 s）才判离线；失败当下健康状态仍是 online，于是走 `skip this song → auto next`，连续失败后 `playback failed 3 times, stop`，最终 `IDLE`。

**证据**：`artifacts/serial-logs/2026-11-27_live/offline_cycle_serial.log`（完整顺序见 `docs/TESTING.md` §6.3）。

**产品含义**：用户听歌时电脑睡眠/服务器崩溃，设备会"跳歌跳到停"，而不是"停在原处等恢复"。这与设计意图（保留位置、不 auto-next）相反。

**若要修（未实施）**：
- HTTP 失败分支先看错误类型（`ESP_ERR_HTTP_CONNECT`/超时）→ 立即触发一次健康探测，探测失败则直接进 hold，而不是先 skip；
- 或把 `net_mon` 的探测目标从"服务器路径"改成真正的链路判据（网关 ARP/ICMP），避免服务器进程挂了就断 Wi-Fi。

---

## 附：两条已知"代码注释与实现不符"（本轮核查发现，未改代码）

| 位置 | 注释说 | 实际 |
|---|---|---|
| `main/server_health.c` 文件头 | 每 30 s 探测 | `PROBE_INTERVAL_MS = 10000`（10 s） |
| `main/app_config.h` 的 `APP_DECODE_OUT_BYTES` | 解码输出"内部 RAM" | 实际 `heap_caps_malloc` 先试 PSRAM、失败才回退内部 |

这两条只影响读代码的人，不影响运行行为；已记入 DEVLOG 11-26 的记录，等下次动这两个文件时一并改注释。
