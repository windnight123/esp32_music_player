#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ESP32-S3 播放器网络稳定性测试（只使用标准库）。

安全约束：脚本启动后第一件事就是把音量设为 6，之后任何一次读取到
volume > 6 都会立刻改回 6 并记失败。

用法：
    python tools/net_stability_test.py --ip 192.168.137.76 --minutes 10
    python tools/net_stability_test.py --ip 192.168.137.76 \
        --stop-cmd "taskkill /IM python.exe /F" \
        --start-cmd "start /B python tools\\music_server.py"

说明：
    - 格式矩阵按服务器当前列表里实际存在的扩展名跑；
    - 长播阶段每 5 s 采样一次 /api/status；
    - 断网阶段需要 --stop-cmd/--start-cmd，未提供则跳过；
    - Wi-Fi 热点断开无法由脚本控制，请人工关/开热点后观察。
"""

import argparse
import csv
import json
import subprocess
import sys
import time
import urllib.error
import urllib.request

MAX_VOLUME = 6


class Client:
    def __init__(self, ip, port, timeout=6.0):
        self.base = f"http://{ip}:{port}"
        self.timeout = timeout

    def _do(self, path, method="GET"):
        last = None
        for attempt in range(3):
            try:
                req = urllib.request.Request(self.base + path, method=method)
                with urllib.request.urlopen(req, timeout=self.timeout) as r:
                    return json.loads(r.read().decode("utf-8"))
            except Exception as e:
                last = e
                time.sleep(0.5)
        raise last

    def get(self, path):
        return self._do(path, "GET")

    def post(self, path):
        return self._do(path, "POST")


def set_volume(c, v):
    v = max(0, min(int(v), MAX_VOLUME))
    c.post(f"/api/volume?v={v}")


def volume_guard(c, failures, tag):
    """读取状态；音量越界就立刻压回 6 并记失败。"""
    s = c.get("/api/status")
    v = int(s.get("volume", 999))
    if v > MAX_VOLUME:
        failures.append(f"{tag}: volume {v} > {MAX_VOLUME}")
        try:
            set_volume(c, MAX_VOLUME)
        except Exception:
            pass
    return s


def wait_state(c, pred, timeout_s=25, interval=0.35):
    deadline = time.time() + timeout_s
    last = None
    while time.time() < deadline:
        last = c.get("/api/status")
        if pred(last):
            return last
        time.sleep(interval)
    return last


def sample_row(phase, s, note=""):
    return [time.strftime("%H:%M:%S"), phase, s.get("state"),
            s.get("volume"), s.get("heap_int"), s.get("psram_free"),
            s.get("pool_used"), s.get("http_status"), s.get("underruns"),
            s.get("decoder_errors"), s.get("error_code"), note]


CSV_HEADER = ["time", "phase", "state", "volume", "heap_int", "psram_free",
              "pool_used", "http_status", "underruns", "decoder_errors",
              "error_code", "note"]


def play(c, idx):
    c.post(f"/api/play?i={idx}")
    return wait_state(c, lambda s: s.get("state") == "PLAYING", 25)


def run_format(c, songs, ext, failures, writer, seconds=8):
    candidates = [s for s in songs if str(s.get("name", "")).lower().endswith(ext)]
    if not candidates:
        return
    item = candidates[0]
    idx = int(item["index"])
    print(f"  [format {ext}] {item['name']}")
    st = play(c, idx)
    if st.get("state") != "PLAYING":
        failures.append(f"{ext}: not PLAYING ({st.get('state')})")
        return
    time.sleep(seconds)
    st = volume_guard(c, failures, f"{ext} play")
    writer.writerow(sample_row(f"format{ext}", st))
    if int(st.get("decoder_errors", 1)) != 0:
        failures.append(f"{ext}: decoder_errors={st.get('decoder_errors')}")
    if st.get("state") != "PLAYING":
        failures.append(f"{ext}: state {st.get('state')} after {seconds}s")

    if st.get("seek_supported") is True:
        c.post("/api/pause")
        st = wait_state(c, lambda s: s.get("state") == "PAUSED")
        writer.writerow(sample_row(f"format{ext}/pause", st))
        c.post("/api/resume")
        st = wait_state(c, lambda s: s.get("state") == "PLAYING", 25)
        if st.get("state") != "PLAYING":
            failures.append(f"{ext}: resume failed ({st.get('state')})")
        elif int(st.get("http_status", 0)) != 206:
            failures.append(f"{ext}: resume HTTP {st.get('http_status')} != 206")
        c.post("/api/seek?ratio=0.4")
        st = wait_state(c, lambda s: s.get("state") == "PLAYING" and
                            0.2 <= float(s.get("position_ratio", -1)) <= 0.7, 25)
        ratio = float(st.get("position_ratio", -1))
        if not 0.2 <= ratio <= 0.7:
            failures.append(f"{ext}: seek ratio {ratio:.2f}")
        writer.writerow(sample_row(f"format{ext}/seek", st))

    c.post("/api/stop")
    st = wait_state(c, lambda s: s.get("state") == "IDLE")
    writer.writerow(sample_row(f"format{ext}/stop", st))
    if st.get("state") != "IDLE":
        failures.append(f"{ext}: stop failed ({st.get('state')})")


def run_long(c, songs, minutes, failures, writer, long_index):
    if not songs:
        failures.append("long: empty playlist")
        return
    # 优先名字含 long 的曲目（测试素材里的长文件），减少切歌瞬态误报
    if long_index > 0:
        item = next((s for s in songs if int(s.get("index", -1)) == long_index), songs[0])
    else:
        preferred = [s for s in songs if "long" in str(s.get("name", "")).lower()]
        item = preferred[0] if preferred else songs[0]
    print(f"  [long] {item['name']} for {minutes} min")
    st = play(c, int(item["index"]))
    if st.get("state") != "PLAYING":
        failures.append("long: cannot start")
        return
    base_under = int(st.get("underruns", 0))
    deadline = time.time() + minutes * 60
    while time.time() < deadline:
        time.sleep(5)
        st = volume_guard(c, failures, "long")
        writer.writerow(sample_row("long", st))
        if st.get("state") == "ERROR":
            failures.append(f"long: ERROR {st.get('error_code')}")
            break
        if int(st.get("decoder_errors", 1)) != 0:
            failures.append(f"long: decoder_errors={st.get('decoder_errors')}")
            break
        if int(st.get("underruns", 0)) - base_under > 20:
            failures.append(f"long: underruns +{int(st.get('underruns')) - base_under}")
            break
    c.post("/api/stop")
    print("  [long] done")


def run_outage(c, args, failures, writer):
    if not args.stop_cmd or not args.start_cmd:
        print("  [outage] skipped (need --stop-cmd/--start-cmd)")
        return
    for i in range(args.cycles):
        print(f"  [outage {i+1}/{args.cycles}] stop server")
        subprocess.run(args.stop_cmd, shell=True, check=False)
        st = wait_state(c, lambda s: s.get("server") == "offline",
                        args.offline_sec + 30)
        writer.writerow(sample_row(f"outage{i}/offline", st))
        if st.get("server") != "offline":
            failures.append(f"outage{i}: server not offline")
        c.post("/api/play?i=1")
        st = wait_state(c, lambda s: s.get("state") == "PAUSED", 15)
        if st.get("state") != "PAUSED":
            failures.append(f"outage{i}: play while offline -> {st.get('state')}")
        print(f"  [outage {i+1}/{args.cycles}] restart server")
        subprocess.run(args.start_cmd, shell=True, check=False)
        st = wait_state(c, lambda s: s.get("state") == "PLAYING", 90)
        writer.writerow(sample_row(f"outage{i}/recover", st))
        if st.get("state") != "PLAYING":
            failures.append(f"outage{i}: no auto resume ({st.get('state')})")
        c.post("/api/stop")
        time.sleep(2)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ip", default="192.168.137.76")
    ap.add_argument("--port", type=int, default=80)
    ap.add_argument("--volume", type=int, default=MAX_VOLUME)
    ap.add_argument("--minutes", type=float, default=10)
    ap.add_argument("--cycles", type=int, default=2)
    ap.add_argument("--offline-sec", type=int, default=20)
    ap.add_argument("--long-index", type=int, default=0, help="长播曲目 index（0=自动选 long 曲目）")
    ap.add_argument("--skip-format", action="store_true")
    ap.add_argument("--skip-long", action="store_true")
    ap.add_argument("--stop-cmd", default="")
    ap.add_argument("--start-cmd", default="")
    ap.add_argument("--csv", default="")
    args = ap.parse_args()

    c = Client(args.ip, args.port)
    failures = []
    print(f"=== net stability {args.ip}:{args.port} ===")

    try:
        st = c.get("/api/status")
    except Exception as e:
        print(f"FAIL: /api/status unreachable: {e}")
        return 1

    # 安全第一：连上就压到 6，绝不先播放
    old = int(st.get("volume", 8))
    target = max(0, min(args.volume, MAX_VOLUME))
    print(f"  volume: was {old} -> {target}")
    set_volume(c, target)
    time.sleep(0.8)
    st = c.get("/api/status")
    if int(st.get("volume", 999)) > MAX_VOLUME:
        print("FAIL: cannot cap volume")
        return 1

    writer_file = open(args.csv, "w", newline="", encoding="utf-8") if args.csv else None
    writer = csv.writer(writer_file) if writer_file else _NullWriter()
    writer.writerow(CSV_HEADER)

    songs = (c.get("/api/playlist").get("songs") or [])
    if not songs:
        failures.append("empty playlist")

    try:
        if not args.skip_format:
            exts = sorted({str(s.get("name", "")).lower().rsplit(".", 1)[-1]
                           for s in songs if "." in str(s.get("name", ""))})
            for ext in exts:
                run_format(c, songs, "." + ext, failures, writer)

        run_outage(c, args, failures, writer)

        if not args.skip_long and songs:
            run_long(c, songs, args.minutes, failures, writer, args.long_index)
    except Exception as e:
        failures.append(f"exception: {e}")
    finally:
        try:
            set_volume(c, target)
        except Exception:
            pass
        if writer_file:
            writer_file.close()

    print("=== summary ===")
    if failures:
        print(f"FAILED: {len(failures)}")
        for f in failures:
            print(f"  - {f}")
        return 1
    print("ALL PASS")
    return 0


class _NullWriter:
    def writerow(self, row):
        pass


if __name__ == "__main__":
    sys.exit(main())
