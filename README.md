# ESP32 Music Player

基于 ESP-IDF 的 ESP32-S3 网络音乐播放器：连接电脑热点，从电脑端 HTTP 音乐服务器流式拉取并解码 MP3 / FLAC / WAV / OGG，经 I2S + MAX98357A 输出；提供板载 Web UI 与串口命令控制。

## 主要特性
- Wi-Fi STA 连接 + 断线指数退避重连
- HTTP 流式播放（Range/seek）、暂停/续播、音量、播放列表
- MP3 / FLAC / WAV / OGG 解码，I2S 双声道输出
- 板载网页控制界面、SSE 状态推送、串口命令
- 内存池、音频环、容器头处理等组件与单元测试

## 硬件
- ESP32-S3 开发板（PSRAM）
- MAX98357A I2S 功放（两片并联，分别固定左右声道）
- 接线、引脚与硬件说明见 `说明.md`

## 首次构建：配置 Wi-Fi 凭据
Wi-Fi 热点凭据**不入库**。先复制模板，再填入自己的 SSID / 密码：

```bat
copy main\app_config_local.h.example main\app_config_local.h
```

编辑 `main/app_config_local.h`（该文件已被 `.gitignore` 忽略）。服务器地址等其它参数在 `main/app_config.h`。

```bash
idf.py set-target esp32s3
idf.py build
idf.py -p COM4 flash monitor
```

## 目录
- `main/`：固件主程序（网络、播放器、解码、Web/SSE、Wi-Fi 管理）
- `components/`：内存池、音频缓冲、音频处理等组件
- `test/`：Unity 单元测试工程
- `tools/`：上位机 Python（音乐服务器、HIL/网络稳定性测试）
- `esp32_music_player_docs/`：架构、决策、测试、开发日志等文档
- `说明.md`：当前状态与使用说明；`过程记录.md`：开发过程记录
