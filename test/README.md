# 测试说明

本工程分三层：目标板 Unity 组件测试、电脑侧 HIL 冒烟测试、网络稳定性/长播测试；
另有测试素材生成脚本。所有测试在播放前都会把音量压到 **6**（硬上限），避免大声。

## 1. Unity 组件测试

独立测试工程在 `test/`，只编译 `components/audio_buffer`、`components/mem_pool`、
`components/audio_proc` 及其测试，不链接主应用（Wi-Fi/HTTP/Web）。

```powershell
cd D:\esp-projects\esp32_music_player
idf.py -C test -DTEST_COMPONENTS="audio_buffer;mem_pool;audio_proc" build
idf.py -C test -p COMx flash monitor    # COMx 按设备管理器实际枚举替换
```

测试固件启动后自动运行，串口最后一行应类似：

```
17 Tests 0 Failures 0 Ignored
OK
```

用例（17）：

- audio_buffer：create/capacity、write/read、read timeout、full write partial、
  blocking read wakes、producer/consumer stress（6）
- mem_pool：create/alloc/free、global alloc/free、rejects oversized（3）
- audio_proc：16-bit 转换、24-bit 单声道转换、8-bit 无符号、3 声道拒绝、
  抽取 2、插值 2、WAV 头解析/续播头重建、FLAC 头解析/最后块标记（8）

注意：

- 测试工程未启用 PSRAM 时组件自动回退内部 RAM；PSRAM 路径由主固件 HIL/长播覆盖。
- 测试固件会覆盖主固件；测完重新烧主工程：`idf.py -p COMx flash`。
- 串口请在复位前打开，或用 DTR/RTS 复位，否则会错过启动打印。

## 2. HIL 冒烟测试（HTTP）

前提：板子在线（`got IP`）、`tools/music_server.py` 正在运行、列表已加载。

```powershell
C:\Python315\python.exe tools\hil_test.py --ip <LOCAL_IP>
```

脚本连接后第一步就把音量设为 6（`--volume` 默认 6，硬上限 6），之后才播放；
结束时只在旧音量 ≤6 时恢复，旧值 >6 保持 6。

覆盖：状态字段、统一错误字段、列表、播放、暂停、继续 206、MP3 seek 50%、音量、停止。
全部通过输出 `ALL PASS`，退出码 0。只使用 Python 标准库。

## 3. 网络稳定性 / 长播测试

同样先设音量 6，并按格式矩阵（曲库中实际存在的扩展名）、长播、断网恢复采样。

```powershell
C:\Python315\python.exe tools\net_stability_test.py --ip <LOCAL_IP> --minutes 10

# 断网/恢复需要能控制服务器进程：
C:\Python315\python.exe tools\net_stability_test.py --ip <LOCAL_IP> \
  --stop-cmd "taskkill /IM python.exe /F" \
  --start-cmd "start /B python tools\\music_server.py" \
  --cycles 2 --offline-sec 20 --csv stability.csv
```

长播阶段自动选**文件最大**的曲目，避免短曲频繁切歌造成的 underrun 误报。
各阶段每 5 s 采样 `/api/status`，任意一次 `volume > 6` 都会立刻压回并记失败；
检查状态、`http_status`、`decoder_errors`、`underruns`、`heap_int`、`pool_used`、错误码。
Wi-Fi 热点断开无法脚本控制，需人工关/开热点后观察。

## 4. 测试素材生成（ffmpeg）

```powershell
C:\Python315\python.exe tools\gen_test_media.py
```

输出到工程 `.artifacts/2026-11-25_audio_ext/test_media`：WAV 8/16/24/32-bit、
8k/44.1k/48k/96k/192k、单声道/立体声，FLAC 16/24-bit，AAC/OGG/M4A，以及长 MP3。
M4A 用 `-movflags +faststart` 生成（moov 在 mdat 前）；普通 M4A 若 moov 在尾部，
simple_dec 会报 `Not support mdat before moov`。
把 `music_server.py --dir` 指向该目录（或复制到曲库）后刷新列表即可。
服务器会把 `.ogg` 暴露成 `xxx.ogg.compat.mp3`（ffmpeg 转 192 kbps MP3），
并把 float WAV 转 PCM16；测试 OGG/float 时以列表里的兼容项为准。

## 5. 产物位置

- 本轮构建/测试日志：`.artifacts/2026-11-25_audio_ext/`（可整目录删除后重跑）。
- 历史 Unity 串口输出：`中间产物\一次性\2026-11-23_esp32s3_music_player\logs\unity_test_output*.log`
- HIL/稳定性输出：直接打印在终端，可 `--csv` 留采样。
- 测试固件构建产物：`test/build/`（可重新生成）。
