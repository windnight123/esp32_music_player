#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ESP32-S3 音乐播放器 HIL（硬件在环）冒烟测试。

前提：板子在线、电脑端 music_server.py 正在运行、列表已加载。
只使用 Python 标准库。

用法：
    python tools/hil_test.py --ip 192.168.137.76
    python tools/hil_test.py --ip 192.168.137.76 --keep-volume

测试内容：
    1. /api/status 基本字段 + Wi-Fi
    2. /api/playlist 至少一首，且能选到 MP3
    3. 播放 -> PLAYING，HTTP 有进度，0 解码错误
    4. 暂停 -> PAUSED、HTTP idle
    5. 继续 -> PLAYING，HTTP 206（MP3）
    6. MP3 seek 50% -> 位置约 50%、HTTP 206
    7. 音量设置/恢复（--volume 默认 6，硬上限 6；不会设到 50）
    8. STOP -> IDLE

退出码 0 = 全部通过。
"""

import argparse
import json
import sys
import time
import urllib.error
import urllib.parse
import urllib.request


class Client:
    def __init__(self, ip, port, timeout):
        self.base = f"http://{ip}:{port}"
        self.timeout = timeout

    def get(self, path):
        with urllib.request.urlopen(self.base + path, timeout=self.timeout) as r:
            return json.loads(r.read().decode("utf-8"))

    def post(self, path):
        req = urllib.request.Request(self.base + path, method="POST")
        with urllib.request.urlopen(req, timeout=self.timeout) as r:
            return json.loads(r.read().decode("utf-8"))


def wait_for(client, predicate, timeout_s=12, interval=0.35):
    deadline = time.time() + timeout_s
    last = None
    while time.time() < deadline:
        last = client.get("/api/status")
        if predicate(last):
            return last
        time.sleep(interval)
    return last


def check(cond, msg, failures):
    if cond:
        print(f"  PASS  {msg}")
    else:
        print(f"  FAIL  {msg}")
        failures.append(msg)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ip", default="192.168.137.76")
    ap.add_argument("--port", type=int, default=80)
    ap.add_argument("--timeout", type=float, default=5.0)
    ap.add_argument("--volume", type=int, default=6,
                    help="测试音量，硬上限 6（默认 6）")
    ap.add_argument("--keep-volume", action="store_true",
                    help="结束后不恢复旧音量（旧值 >6 时也不会恢复）")
    args = ap.parse_args()

    MAX_VOLUME = 6
    test_volume = max(0, min(args.volume, MAX_VOLUME))
    if args.volume > MAX_VOLUME:
        print(f"WARN: --volume {args.volume} 超过硬上限，按 {MAX_VOLUME} 执行")

    c = Client(args.ip, args.port, args.timeout)
    failures = []

    print(f"=== HIL {args.ip}:{args.port} ===")
    try:
        st = c.get("/api/status")
    except Exception as e:
        print(f"FAIL: cannot reach /api/status: {e}")
        return 1

    print("[1] status")
    check(st.get("wifi") is True, "Wi-Fi connected", failures)
    check(isinstance(st.get("volume"), int), "volume present", failures)
    check("heap_int" in st and "server" in st, "diagnostic fields present", failures)
    check(all(k in st for k in ("error_code", "error_text", "error_source",
                                "error_detail", "error_retryable")),
          "unified error fields present", failures)
    if st.get("state") not in ("IDLE", "PLAYING", "BUFFERING", "PAUSED", "ERROR"):
        failures.append(f"unexpected state {st.get('state')}")
    old_volume = int(st.get("volume", 8))

    print(f"[0] safety volume: set {test_volume} (was {old_volume})")
    c.post(f"/api/volume?v={test_volume}")
    time.sleep(0.8)
    st = c.get("/api/status")
    check(int(st.get("volume", -1)) == test_volume,
          f"volume set to {test_volume}", failures)
    check(int(st.get("volume", 999)) <= MAX_VOLUME,
          f"volume <= {MAX_VOLUME}", failures)

    print("[2] playlist")
    pl = c.get("/api/playlist")
    songs = pl.get("songs") or []
    check(len(songs) > 0, f"playlist has {len(songs)} item(s)", failures)
    mp3_indices = [int(s["index"]) for s in songs
                   if str(s.get("name", "")).lower().endswith(".mp3")]
    check(bool(mp3_indices), "at least one MP3 (seek test)", failures)

    print("[3] play")
    if mp3_indices:
        idx = mp3_indices[0]
        c.post(f"/api/play?i={idx}")
        st = wait_for(c, lambda s: s.get("state") == "PLAYING", timeout_s=20)
        check(st.get("state") == "PLAYING", f"state PLAYING (got {st.get('state')})", failures)
        check(int(st.get("decoder_errors", 0)) == 0, "decoder_errors == 0", failures)
        check(int(st.get("http_total", 0)) > 0, "HTTP total > 0", failures)
        time.sleep(2.0)  # 让暂停偏移超过 8 KB，确保 resume 走 Range/206

        print("[4] pause")
        c.post("/api/pause")
        st = wait_for(c, lambda s: s.get("state") == "PAUSED")
        check(st.get("state") == "PAUSED", "state PAUSED", failures)
        check(st.get("http_running") is False, "HTTP idle while paused", failures)

        print("[5] resume")
        c.post("/api/resume")
        st = wait_for(c, lambda s: s.get("state") == "PLAYING", timeout_s=20)
        check(st.get("state") == "PLAYING", "state PLAYING after resume", failures)
        check(int(st.get("http_status", 0)) == 206, "resume HTTP 206 (Range)", failures)

        print("[6] seek 50%")
        if st.get("seek_supported") is True:
            c.post("/api/seek?ratio=0.5")
            st = wait_for(c, lambda s: s.get("state") == "PLAYING" and
                            0.35 <= float(s.get("position_ratio", 0)) <= 0.65,
                            timeout_s=20)
            ratio = float(st.get("position_ratio", 0))
            check(0.35 <= ratio <= 0.65, f"position ratio ~0.5 (got {ratio:.2f})", failures)
            check(int(st.get("http_status", 0)) == 206, "seek HTTP 206", failures)
        else:
            print("  SKIP  current codec does not support seek")

        print("[7] volume (<=6)")
        c.post("/api/volume?v=5")
        time.sleep(0.8)
        st = c.get("/api/status")
        check(int(st.get("volume", 0)) == 5, "volume set to 5", failures)
        c.post(f"/api/volume?v={test_volume}")
        time.sleep(0.5)
        st = c.get("/api/status")
        check(int(st.get("volume", 0)) == test_volume,
              f"volume restored to {test_volume}", failures)
        check(int(st.get("volume", 999)) <= MAX_VOLUME,
              f"volume <= {MAX_VOLUME}", failures)

        print("[8] stop")
        c.post("/api/stop")
        st = wait_for(c, lambda s: s.get("state") == "IDLE")
        check(st.get("state") == "IDLE", "state IDLE", failures)

    # 只允许恢复到安全音量；旧值 >6 时保持 6
    restore = old_volume if 0 <= old_volume <= MAX_VOLUME else test_volume
    if not args.keep_volume:
        try:
            c.post(f"/api/volume?v={restore}")
        except Exception:
            pass
    else:
        print(f"volume left at {test_volume} (--keep-volume)")

    print("=== summary ===")
    if failures:
        print(f"FAILED: {len(failures)}")
        for f in failures:
            print(f"  - {f}")
        return 1
    print("ALL PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())