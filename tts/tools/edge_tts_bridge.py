#!/usr/bin/env python3
"""edge-tts 桥: 让 C 库用微软神经网络音色发声.

C 那边只认一种接口: 给一段文本, 拿一个 16bit/mono 的 wav. 这个脚本就干这件事,
一次调用合成一句, 用完即走, 不常驻, 不留状态.

    python3 edge_tts_bridge.py --voice zh-CN-XiaoxiaoNeural --rate +0% \\
        --text-file /tmp/in.txt --out /tmp/out.wav

退出码:
    0  成功, --out 是合法的 wav
    3  文本里没有可读内容 (比如只有一个句号), 不是错误, 调用方跳过即可
    其它 失败 (网络不通 / 没装 edge-tts / 没有 mp3 解码器)

依赖:
    python3 -m pip install edge-tts
    ffmpeg  (或 mpg123, 或 python 的 miniaudio 包, 任意一个即可解码 mp3)
"""

import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import wave

# 音色: 和 samples/audio 里那批音频用的是同一组
DEFAULT_ZH = os.environ.get("CX_TTS_EDGE_VOICE_ZH", "zh-CN-XiaoxiaoNeural")
DEFAULT_EN = os.environ.get("CX_TTS_EDGE_VOICE_EN", "en-US-AriaNeural")

# mp3 -> pcm 统一 16kHz: 和 samples/ 里的 wav 一致, C 那边再降到 8k 给 AMR
PCM_RATE = 16000


def die(msg, code=1):
    sys.stderr.write("[edge] %s\n" % msg)
    sys.exit(code)


def speakable(text):
    """有没有值得念的内容: 至少一个字母/数字/汉字."""
    for ch in text:
        if ch.isalnum():
            return True
    return False


def synth_mp3(text, voice, rate, tries=3):
    try:
        import asyncio
        import edge_tts
    except ImportError:
        die("没装 edge-tts: python3 -m pip install edge-tts")

    async def run():
        comm = edge_tts.Communicate(text, voice, rate=rate, receive_timeout=60)
        buf = bytearray()
        async for chunk in comm.stream():
            if chunk["type"] == "audio":
                buf += chunk["data"]
        return bytes(buf)

    last = None
    for i in range(tries):
        try:
            data = asyncio.run(run())
            if len(data) > 512:
                return data
            last = "服务端返回空音频"
        except Exception as exc:                       # noqa: BLE001
            last = "%s: %s" % (type(exc).__name__, exc)
        time.sleep(1.0 + i)
    raise RuntimeError(last or "合成失败")


def mp3_to_pcm(mp3):
    """返回 (pcm_bytes, rate); 依次尝试 ffmpeg / mpg123 / miniaudio."""
    if shutil.which("ffmpeg"):
        p = subprocess.run(
            ["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "mp3",
             "-i", "pipe:0", "-ac", "1", "-ar", str(PCM_RATE),
             "-f", "s16le", "pipe:1"],
            input=mp3, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if p.returncode == 0 and len(p.stdout) > 0:
            return p.stdout, PCM_RATE
        raise RuntimeError("ffmpeg 解码失败: %s" %
                           p.stderr.decode("utf-8", "replace").strip()[:200])

    if shutil.which("mpg123"):
        p = subprocess.run(
            ["mpg123", "-q", "-s", "-m", "-r", str(PCM_RATE), "-"],
            input=mp3, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if p.returncode == 0 and len(p.stdout) > 0:
            return p.stdout, PCM_RATE
        raise RuntimeError("mpg123 解码失败")

    try:
        import miniaudio                                   # noqa: F401
        d = miniaudio.decode(mp3, output_format=miniaudio.SampleFormat.SIGNED16,
                             nchannels=1, sample_rate=PCM_RATE)
        return bytes(d.samples), d.sample_rate
    except ImportError:
        pass
    except Exception as exc:                               # noqa: BLE001
        raise RuntimeError("miniaudio 解码失败: %s" % exc)

    die("没有 mp3 解码器. 装一个即可:\n"
        "    sudo apt install ffmpeg        (推荐, 顺带能转各种格式)\n"
        "    sudo apt install mpg123\n"
        "    python3 -m pip install miniaudio")


def write_wav(path, pcm, rate):
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(pcm)


def main():
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("--voice", default=DEFAULT_ZH)
    ap.add_argument("--rate", default="+0%")
    ap.add_argument("--text-file", dest="text_file")
    ap.add_argument("--text")
    ap.add_argument("--out")
    ap.add_argument("--probe", action="store_true",
                    help="只检查依赖 (edge-tts + mp3 解码器), 不合成")
    a = ap.parse_args()

    if a.probe:
        try:
            import edge_tts                                  # noqa: F401
        except ImportError:
            die("没装 edge-tts: python3 -m pip install edge-tts")
        if shutil.which("ffmpeg") or shutil.which("mpg123"):
            return 0
        try:
            import miniaudio                                 # noqa: F401
            return 0
        except ImportError:
            die("没有 mp3 解码器: sudo apt install ffmpeg")
        return 0

    if (not a.out) or (not a.text_file and not a.text):
        die("参数不全: 需要 --out 和 --text-file/--text", 2)

    if a.text_file:
        with open(a.text_file, "rb") as f:
            text = f.read().decode("utf-8", "replace")
    else:
        text = a.text

    text = " ".join(text.split())
    if not speakable(text):
        # 只有标点: 别去请求服务 (会报 NoAudioReceived), 直接告诉调用方跳过
        open(a.out, "wb").close()
        return 3

    try:
        mp3 = synth_mp3(text, a.voice, a.rate)
        pcm, rate = mp3_to_pcm(mp3)
    except Exception as exc:                               # noqa: BLE001
        die(str(exc))

    write_wav(a.out, pcm, rate)
    return 0


if __name__ == "__main__":
    sys.exit(main())
