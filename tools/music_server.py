#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ESP32-S3 网络流式音乐播放器 —— 电脑端 HTTP 音乐服务器

用法（Windows PowerShell；除兼容转码调用 ffmpeg 外只用标准库）：
    python music_server.py
    python music_server.py --dir D:\\ESP32_MUSIC --port 8000
    python music_server.py --dir "E:\\我的音乐" --recursive
    # 8000 被只监听 127.0.0.1 的进程占用时，绑到热点地址与它共存：
    python music_server.py --dir D:\\ESP32_MUSIC --port 8000 --host 192.168.137.1

参数：
    --dir       音频目录（默认 D:\\ESP32_MUSIC；不存在会自动创建）
    --port      HTTP 端口（默认 8000）
    --host      监听地址（默认 0.0.0.0；可指定 192.168.137.1 避开 127.0.0.1 占用）
    --recursive 递归扫描子目录（默认只扫顶层）
    --ffmpeg    ffmpeg 可执行文件（float WAV/OGG 兼容转码用）
    --cache-dir 兼容转码缓存目录（默认系统临时目录）
    --no-transcode 关闭 float WAV/OGG 兼容转码

接口：
    GET /api/music            列表 JSON：count / dir / songs[index,name,size,url]
    GET /music/<filename>     音频文件：支持 Range / HEAD，返回 206/200
    GET /                     浏览页面（每次请求重新扫描目录）
    GET /api/status           健康 JSON：ok / dir / port / count / time
    GET /favicon.ico          204（避免浏览器 404 噪声）

支持扩展名：.mp3 / .flac / .aac / .m4a / .ogg / .wav。列表与发送内容并非总是原文件：
- .flac 只暴露 fLaC+STREAMINFO 虚拟流（绕过 2.6.2 parser 对大 PICTURE 的 -7）；
- .ogg 暴露为 <name>.ogg.compat.mp3（2.6.2 OGG parser 分块流式输入会跳跃/截断）；
- float32 .wav 用 PCM16 兼容缓存（WAV parser 不支持 format 3）。
- 兼容转码需要 ffmpeg；没有 ffmpeg 时退回原文件（上述格式可能无法播放）。
新增/删除文件无需重启服务器：每次 /api/music 或 / 都会重新扫描。

实现：ThreadingHTTPServer，可并发服务多个请求；建议同一时间只给板子一条流式连接。
按字节发送（Range/HEAD 由 HTTP 层处理）；FLAC 虚拟头/兼容缓存由本文件生成。
"""

import argparse
import hashlib
import html
import json
import os
import re
import socket
import subprocess
import sys
import tempfile
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

DEFAULT_MUSIC_DIR = r"D:\ESP32_MUSIC"
DEFAULT_PORT = 8000

# 可选兼容转码：float WAV 与 OGG 在板子上不可靠，
# 用 ffmpeg 缓存成 PCM16 WAV / 192 kbps MP3 后再流式发送。
TRANSCODE = True
FFMPEG_BIN = "ffmpeg"
CACHE_DIR = Path(tempfile.gettempdir()) / "esp32_music_cache"

# 对外暴露的 OGG 兼容条目：name(.ogg.compat.mp3) -> 实际 MP3 缓存
ALIASES = {}

MUSIC_EXTS = {".mp3", ".flac", ".aac", ".m4a", ".ogg", ".wav"}
MIME_BY_EXT = {
    ".mp3": "audio/mpeg",
    ".flac": "audio/flac",
    ".aac": "audio/aac",
    ".m4a": "audio/mp4",
    ".ogg": "audio/ogg",
    ".wav": "audio/wav",
}


def mime_for(path: Path) -> str:
    return MIME_BY_EXT.get(path.suffix.lower(), "application/octet-stream")


# --------------------------------------------------------------------------
# 歌曲扫描
# --------------------------------------------------------------------------

def scan_music(base: Path, recursive: bool):
    """返回 [Path]，按文件名排序；大小写不敏感地匹配支持扩展名。"""
    it = base.rglob("*") if recursive else base.glob("*")
    files = [p for p in it if p.is_file() and p.suffix.lower() in MUSIC_EXTS]
    files.sort(key=lambda p: str(p).lower())
    return files


def flac_rebuild_info(path: Path):
    """解析 FLAC metadata，返回 (audio_offset, 42B 的 fLaC+STREAMINFO 头)。

    板子的 esp_audio_codec 2.6.2 FLAC parser 处理不了大 metadata
    （真实音乐常带 1MB 的 PICTURE，会直接返回 -7）。服务器对外只暴露
    STREAMINFO，并跳过其余 metadata；虚拟流的长度/偏移因此与音频帧一致。
    """
    try:
        with open(path, "rb") as f:
            if f.read(4) != b"fLaC":
                return None
            streaminfo = None
            audio_offset = 4
            while True:
                hdr = f.read(4)
                if len(hdr) != 4:
                    return None
                last = hdr[0] & 0x80
                typ = hdr[0] & 0x7F
                length = (hdr[1] << 16) | (hdr[2] << 8) | hdr[3]
                if typ == 0 and length == 34:
                    streaminfo = f.read(34)
                    if len(streaminfo) != 34:
                        return None
                else:
                    f.seek(length, 1)
                audio_offset += 4 + length
                if last:
                    break
            if streaminfo is None:
                return None
            header = b"fLaC" + bytes([0x80]) + (34).to_bytes(3, "big") + streaminfo
            return audio_offset, header
    except OSError:
        return None


def wav_is_float(path: Path):
    """WAV 的 fmt 块是否为 IEEE float（format tag 3 或 extensible 的 float 子格式）。"""
    try:
        with open(path, "rb") as f:
            hdr = f.read(256)
    except OSError:
        return False
    if len(hdr) < 36 or hdr[:4] != b"RIFF" or hdr[8:12] != b"WAVE":
        return False
    pos = 12
    while pos + 8 <= len(hdr):
        cid = hdr[pos:pos + 4]
        size = int.from_bytes(hdr[pos + 4:pos + 8], "little")
        if cid == b"fmt ":
            if pos + 10 > len(hdr):
                return False
            tag = int.from_bytes(hdr[pos + 8:pos + 10], "little")
            if tag == 3:
                return True
            if tag == 0xFFFE and pos + 26 <= len(hdr):
                return int.from_bytes(hdr[pos + 24:pos + 26], "little") == 3
            return False
        pos += 8 + size + (size & 1)
    return False


def ensure_transcode(path: Path, tag: str, suffix: str, codec_args):
    """把板子解码器不支持的格式缓存成可播格式；失败返回 None。"""
    if not TRANSCODE:
        return None
    tmp = None
    try:
        st = path.stat()
        raw = f"{path.resolve()}|{st.st_size}|{st.st_mtime_ns}|{tag}".encode("utf-8")
        key = hashlib.sha1(raw).hexdigest()
        out = CACHE_DIR / (key + suffix)
        if out.exists() and out.stat().st_size > 0:
            return out
        CACHE_DIR.mkdir(parents=True, exist_ok=True)
        tmp = out.with_name(out.stem + ".tmp" + out.suffix)
        cmd = [FFMPEG_BIN, "-y", "-v", "error", "-i", str(path)] + codec_args + [str(tmp)]
        subprocess.run(cmd, check=True, timeout=600,
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        tmp.replace(out)
        tmp = None
        print(f"  [transcode] {path.name} -> {out.name}")
        return out
    except FileNotFoundError:
        print("  [!] 找不到 ffmpeg；float WAV / OGG 可能无法播放")
        return None
    except (subprocess.SubprocessError, OSError) as exc:
        print(f"  [!] 转码失败 {path.name}: {exc}")
        return None
    finally:
        if tmp is not None and tmp.exists():
            try:
                tmp.unlink()
            except OSError:
                pass


def ogg_mp3_compat(path: Path):
    """OGG 统一转 MP3 兼容流：2.6.2 的 OGG parser 在分块流式输入下会跳跃/截断。"""
    if not TRANSCODE:
        return None
    return ensure_transcode(path, "mp3compat", ".mp3",
                            ["-ac", "2", "-ar", "44100",
                             "-c:a", "libmp3lame", "-b:a", "192k"])


def served_path(path: Path):
    """返回实际用于发送的文件；必要时先转码。"""
    ext = path.suffix.lower()
    if ext == ".wav" and wav_is_float(path):
        return ensure_transcode(path, "float", ".wav", ["-c:a", "pcm_s16le"]) or path
    return path


def stream_size(path: Path):
    """对外暴露的字节数；FLAC 去 metadata，float WAV/OGG 用兼容缓存长度。"""
    body = served_path(path)
    info = flac_rebuild_info(body) if body.suffix.lower() == ".flac" else None
    if info is not None:
        try:
            orig = body.stat().st_size
        except OSError:
            return 0
        return len(info[1]) + max(0, orig - info[0])
    try:
        return body.stat().st_size
    except OSError:
        return 0


def make_song_list(base: Path, files):
    songs = []
    aliases = {}
    for idx, p in enumerate(files, start=1):
        rel = p.relative_to(base).as_posix()
        if p.suffix.lower() == ".ogg":
            cache = ogg_mp3_compat(p)
            if cache is not None:
                alias = rel + ".compat.mp3"
                aliases[alias] = cache
                songs.append({
                    "index": idx,
                    "name": alias,
                    "size": cache.stat().st_size,
                    "url": "/music/" + urllib.parse.quote(alias),
                })
                continue
        # 文件名里可能有空格/中文/括号，URL 必须 percent-encode
        url = "/music/" + urllib.parse.quote(rel)
        size = stream_size(p)
        songs.append({
            "index": idx,
            "name": rel,
            "size": size,
            "url": url,
        })
    ALIASES.clear()
    ALIASES.update(aliases)
    return songs


# --------------------------------------------------------------------------
# 工具
# --------------------------------------------------------------------------

def local_ipv4_addresses():
    ips = set()
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("8.8.8.8", 80))
        ips.add(s.getsockname()[0])
        s.close()
    except OSError:
        pass
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            ips.add(info[4][0])
    except OSError:
        pass
    return sorted(ip for ip in ips if not ip.startswith("127."))


def human_size(n):
    for unit in ("B", "KB", "MB", "GB"):
        if n < 1024 or unit == "GB":
            return f"{n:.0f} {unit}" if unit == "B" else f"{n:.1f} {unit}"
        n /= 1024
    return f"{n:.1f} GB"


PAGE_TEMPLATE = """<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<title>ESP32 音乐服务器</title>
<style>
 body {{ font-family: system-ui, sans-serif; margin: 2rem auto; max-width: 900px; padding: 0 1rem; }}
 h1 {{ font-size: 1.4rem; }}
 table {{ border-collapse: collapse; width: 100%; }}
 th, td {{ text-align: left; padding: .45rem .6rem; border-bottom: 1px solid #ddd; }}
 td.size {{ color: #666; white-space: nowrap; }}
 code {{ background: #f3f3f3; padding: .1rem .3rem; border-radius: 3px; }}
 .hint {{ color: #666; font-size: .9rem; }}
</style>
</head>
<body>
<h1>ESP32-S3 音乐服务器</h1>
<p>音乐目录：<code>{base}</code>，共 {count} 首。</p>
<p class="hint">支持 mp3/flac/aac/m4a/ogg/wav；板子请求 <code>/api/music</code> 获取列表，按 <code>/music/文件名</code> 流式播放（支持 Range/HEAD）。</p>
<table>
<thead><tr><th>#</th><th>文件</th><th>大小</th><th>试听</th></tr></thead>
<tbody>
{rows}
</tbody>
</table>
</body>
</html>
"""


# --------------------------------------------------------------------------
# HTTP Handler
# --------------------------------------------------------------------------

class MusicHandler(BaseHTTPRequestHandler):
    server_version = "ESP32MusicServer/1.0"
    protocol_version = "HTTP/1.1"

    # 由 main() 注入
    base_dir: Path = None
    recursive: bool = False

    # ---------------- 基础响应 ----------------

    def log_message(self, fmt, *args):
        sys.stdout.write("[%s] %s - %s\n" % (time.strftime("%H:%M:%S"),
                                             self.address_string(), fmt % args))
        sys.stdout.flush()

    def _send_headers(self, code, content_type, content_length,
                      extra=None, head_only=False):
        self.close_connection = True
        self.send_response(code)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(content_length))
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        if head_only:
            return True
        return False

    def _send_json(self, obj, code=200):
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self._send_headers(code, "application/json; charset=utf-8", len(body))
        self.wfile.write(body)

    def _send_text(self, text, code=200):
        body = text.encode("utf-8")
        self._send_headers(code, "text/plain; charset=utf-8", len(body))
        self.wfile.write(body)

    def _send_error_json(self, code, message):
        self._send_json({"ok": False, "error": message}, code=code)

    # ---------------- 路由 ----------------

    def do_GET(self):
        self._handle(head_only=False)

    def do_HEAD(self):
        self._handle(head_only=True)

    def _handle(self, head_only):
        parsed = urllib.parse.urlsplit(self.path)
        path = parsed.path

        if path in ("/", "/index.html"):
            self._serve_index(head_only)
        elif path == "/api/music":
            self._serve_api_music(head_only)
        elif path == "/api/status":
            self._serve_api_status(head_only)
        elif path.startswith("/music/"):
            self._serve_music(path[len("/music/"):], head_only)
        elif path == "/favicon.ico":
            self.send_response(204)
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
        else:
            self._send_error_json(404, "not found")

    def _serve_index(self, head_only):
        files = scan_music(self.base_dir, self.recursive)
        songs = make_song_list(self.base_dir, files)
        rows = "\n".join(
            "<tr><td>{}</td><td>{}</td><td class=\"size\">{}</td>"
            "<td><a href=\"{}\">下载</a></td></tr>".format(
                s["index"],
                html.escape(s["name"]),
                human_size(s["size"]),
                s["url"],
            )
            for s in songs
        ) or "<tr><td colspan=\"4\">目录里没有支持的音频文件（mp3/flac/aac/m4a/ogg/wav）</td></tr>"

        page_html = PAGE_TEMPLATE.format(base=html.escape(str(self.base_dir)),
                                         count=len(songs), rows=rows)
        body = page_html.encode("utf-8")
        self._send_headers(200, "text/html; charset=utf-8", len(body),
                           head_only=head_only)
        if not head_only:
            self.wfile.write(body)

    def _serve_api_music(self, head_only):
        files = scan_music(self.base_dir, self.recursive)
        songs = make_song_list(self.base_dir, files)
        obj = {
            "count": len(songs),
            "dir": str(self.base_dir),
            "songs": songs,
        }
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self._send_headers(200, "application/json; charset=utf-8", len(body),
                           head_only=head_only)
        if not head_only:
            self.wfile.write(body)

    def _serve_api_status(self, head_only):
        obj = {
            "ok": True,
            "dir": str(self.base_dir),
            "port": self.server.server_address[1],
            "count": len(scan_music(self.base_dir, self.recursive)),
            "time": time.strftime("%Y-%m-%d %H:%M:%S"),
        }
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self._send_headers(200, "application/json; charset=utf-8", len(body),
                           head_only=head_only)
        if not head_only:
            self.wfile.write(body)

    def _serve_music(self, encoded_name, head_only):
        name = urllib.parse.unquote(encoded_name)
        alias = ALIASES.get(name)
        if alias is not None:
            target = alias
            if not target.is_file() or target.suffix.lower() not in MUSIC_EXTS:
                self._send_error_json(404, "file not found")
                return
        else:
            # 防目录穿越：解析后必须仍在音乐目录内
            try:
                target = (self.base_dir / name).resolve()
                base = self.base_dir.resolve()
            except (OSError, ValueError):
                self._send_error_json(400, "bad path")
                return

            if target != base and base not in target.parents:
                self._send_error_json(403, "forbidden")
                return
            if not target.is_file() or target.suffix.lower() not in MUSIC_EXTS:
                self._send_error_json(404, "file not found")
                return

        body = served_path(target)
        flac_info = (flac_rebuild_info(body)
                     if body.suffix.lower() == ".flac" else None)
        size = stream_size(target)
        if size <= 0:
            self._send_error_json(500, "stat failed")
            return

        ctype = mime_for(target)

        range_header = self.headers.get("Range")
        start, end = 0, size - 1
        partial = False

        if range_header:
            m = re.match(r"^bytes=(\d*)-(\d*)$", range_header.strip())
            if not m or (m.group(1) == "" and m.group(2) == ""):
                self._send_headers(416, ctype, 0,
                                   extra={"Content-Range": f"bytes */{size}"},
                                   head_only=head_only)
                return
            if m.group(1) == "":
                # bytes=-N：最后 N 字节
                suffix = int(m.group(2))
                if suffix <= 0:
                    self._send_headers(416, ctype, 0,
                                       extra={"Content-Range": f"bytes */{size}"},
                                       head_only=head_only)
                    return
                start = max(0, size - suffix)
                end = size - 1
            else:
                start = int(m.group(1))
                end = int(m.group(2)) if m.group(2) else size - 1

            if start >= size or end < start:
                self._send_headers(416, ctype, 0,
                                   extra={"Content-Range": f"bytes */{size}"},
                                   head_only=head_only)
                return
            end = min(end, size - 1)
            partial = True

        length = end - start + 1
        extra = {"Content-Range": f"bytes {start}-{end}/{size}"} if partial else {}
        code = 206 if partial else 200

        self._send_headers(code, ctype, length, extra=extra,
                           head_only=head_only)
        if head_only:
            return

        try:
            header = flac_info[1] if flac_info else b""
            audio_offset = flac_info[0] if flac_info else 0
            with open(body, "rb") as f:
                remaining = length
                pos = start
                while remaining > 0:
                    if header and pos < len(header):
                        n = min(len(header) - pos, remaining)
                        self.wfile.write(header[pos:pos + n])
                        pos += n
                        remaining -= n
                        continue
                    f.seek(audio_offset + (pos - len(header)))
                    n = min(65536, remaining)
                    chunk = f.read(n)
                    if not chunk:
                        break
                    self.wfile.write(chunk)
                    pos += len(chunk)
                    remaining -= len(chunk)
        except (BrokenPipeError, ConnectionResetError):
            # 播放器 STOP/切歌会主动断开，属于正常现象
            self.log_message("client disconnected during %s", name)
        except OSError as exc:
            self.log_message("read error for %s: %s", name, exc)


# --------------------------------------------------------------------------
# 启动
# --------------------------------------------------------------------------

def print_banner(base: Path, port: int, count: int):
    print("=" * 62)
    print(" ESP32-S3 网络流式音乐服务器")
    print("=" * 62)
    print(f" 音乐目录 : {base}")
    print(f" 歌曲数量 : {count}")
    print(f" 监听端口 : {port}")
    print(" 本机地址 :")
    for ip in local_ipv4_addresses():
        print(f"     http://{ip}:{port}")
    print()
    print(" 如果板子连的是 Windows 移动热点，服务器 IP 通常是：")
    print(f"     http://192.168.137.1:{port}")
    print(" 把该 IP 填进工程 main/app_config.h 的 APP_MUSIC_SERVER_HOST。")
    print()
    print(" 接口：")
    print(f"     GET http://<IP>:{port}/api/music")
    print(f"     GET http://<IP>:{port}/music/<文件名>")
    print()
    print(" Windows 防火墙（管理员 PowerShell 执行一次）：")
    print(f'   netsh advfirewall firewall add rule name="ESP32 Music Server" '
          f'dir=in action=allow protocol=TCP localport={port}')
    print(" 若仍连不上，检查热点网络配置文件是否被设为“公用”，")
    print(" 或临时关闭防火墙验证。")
    print("=" * 62)


def main():
    global TRANSCODE, FFMPEG_BIN, CACHE_DIR
    parser = argparse.ArgumentParser(description="ESP32-S3 网络音乐服务器")
    parser.add_argument("--dir", default=DEFAULT_MUSIC_DIR,
                        help="音频目录（mp3/flac/aac/m4a/ogg/wav；默认 D:\\ESP32_MUSIC）")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT, help="HTTP 端口（默认 8000）")
    parser.add_argument("--host", default="0.0.0.0",
                        help="监听地址；8000 被 127.0.0.1 占用时可绑 192.168.137.1")
    parser.add_argument("--recursive", action="store_true",
                        help="递归扫描子目录（默认只扫描顶层）")
    parser.add_argument("--ffmpeg", default=os.environ.get("FFMPEG", "ffmpeg"),
                        help="ffmpeg 可执行文件（float WAV/OGG 兼容转码用）")
    parser.add_argument("--cache-dir", default=str(CACHE_DIR),
                        help="兼容转码缓存目录（默认系统临时目录）")
    parser.add_argument("--no-transcode", action="store_true",
                        help="关闭 float WAV/OGG 兼容转码")
    args = parser.parse_args()

    TRANSCODE = not args.no_transcode
    FFMPEG_BIN = args.ffmpeg
    CACHE_DIR = Path(args.cache_dir)

    base = Path(args.dir).expanduser()
    if not base.exists():
        print(f"[!] 目录不存在：{base}")
        print("    正在创建，请把音频文件复制进去。")
        base.mkdir(parents=True, exist_ok=True)
    if not base.is_dir():
        print(f"[!] 不是目录：{base}")
        return 1

    files = scan_music(base, args.recursive)
    count = len(files)
    if TRANSCODE:
        for p in files:
            if p.suffix.lower() == ".wav" and wav_is_float(p):
                served_path(p)
            elif p.suffix.lower() == ".ogg":
                ogg_mp3_compat(p)
    print_banner(base, args.port, count)
    if count == 0:
        print("[!] 当前没有支持的音频文件；服务器仍会启动，放入文件后刷新列表即可。\n")

    MusicHandler.base_dir = base
    MusicHandler.recursive = args.recursive

    httpd = ThreadingHTTPServer((args.host, args.port), MusicHandler)
    httpd.daemon_threads = True
    try:
        print(f" Serving on 0.0.0.0:{args.port} ... Ctrl+C 停止\n")
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\n[+] 收到 Ctrl+C，正在停止 ...")
    finally:
        httpd.server_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())