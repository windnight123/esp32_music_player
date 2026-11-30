#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
生成格式/采样率/位深测试素材（调用 ffmpeg，仅标准库）。

输出默认落工程 .artifacts/2026-11-25_audio_ext/test_media；
把 music_server.py 的 --dir 指向该目录（或把文件复制到曲库）后即可跑 HIL。
"""

import argparse
import subprocess
import sys
from pathlib import Path


def ffmpeg_cmd(ffmpeg, src_rate, seconds, channels, codec_args, out):
    filt = f"sine=frequency=440:sample_rate={src_rate}"
    return [ffmpeg, "-y", "-f", "lavfi", "-i", filt,
            "-t", str(seconds), "-af", "volume=0.15",
            "-ac", str(channels)] + codec_args + [str(out)]


def main():
    here = Path(__file__).resolve().parent.parent
    ap = argparse.ArgumentParser()
    ap.add_argument("--ffmpeg", default="ffmpeg")
    ap.add_argument("--out", default=str(here / ".artifacts" / "2026-11-25_audio_ext" / "test_media"))
    ap.add_argument("--seconds", type=int, default=20)
    ap.add_argument("--long-seconds", type=int, default=180)
    args = ap.parse_args()

    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)

    specs = [
        ("wav16_44k_stereo.wav", 44100, 2, ["-c:a", "pcm_s16le"]),
        ("wav24_48k_stereo.wav", 48000, 2, ["-c:a", "pcm_s24le"]),
        ("wav32_96k_stereo.wav", 96000, 2, ["-c:a", "pcm_s32le"]),
        ("wav24_192k_stereo.wav", 192000, 2, ["-c:a", "pcm_s24le"]),
        ("wav8_8k_mono.wav", 8000, 1, ["-c:a", "pcm_u8"]),
        ("flac16_44k_stereo.flac", 44100, 2, ["-c:a", "flac", "-sample_fmt", "s16"]),
        ("flac24_96k_stereo.flac", 96000, 2, ["-c:a", "flac", "-sample_fmt", "s32"]),
        ("aac_48k_stereo.aac", 48000, 2, ["-c:a", "aac", "-b:a", "96k", "-f", "adts"]),
        ("ogg_44k_stereo.ogg", 44100, 2, ["-c:a", "libvorbis", "-q:a", "4"]),
        ("m4a_48k_stereo.m4a", 48000, 2, ["-c:a", "aac", "-b:a", "96k", "-movflags", "+faststart"]),
    ]

    ok = True
    for name, rate, ch, cargs in specs:
        dst = out / name
        cmd = ffmpeg_cmd(args.ffmpeg, rate, args.seconds, ch, cargs, dst)
        print("[gen]", name)
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            ok = False
            print("  FAILED:", (r.stderr or "").strip().splitlines()[-1:] or "")

    long_mp3 = out / "long_mp3_44k_stereo.mp3"
    print("[gen]", long_mp3.name)
    cmd = ffmpeg_cmd(args.ffmpeg, 44100, args.long_seconds, 2,
                     ["-c:a", "libmp3lame", "-b:a", "128k"], long_mp3)
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        ok = False
        print("  FAILED:", (r.stderr or "").strip().splitlines()[-1:] or "")

    print(f"\n输出目录: {out}")
    print("把 music_server.py 的 --dir 指向它，或用网页刷新前先复制到曲库。")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
