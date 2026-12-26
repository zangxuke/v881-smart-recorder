"""为 samples/ 下的示例 txt 批量生成音频 (wav + amr)。

链路: txt -> edge-tts(按语种选音色) -> mp3 -> 解码 -> FFT 重采样到 16k
      -> wav2amr.exe (本项目 cx_amr_enc + libtwamr) -> .amr

音色策略: 按句判语种, 一整句用同一音色 (避免逐词切换把句子切碎);
          中英混排的句子按多数派决定, 这样 "SN 862123..." 交给中文音色,
          整句英文 "Please check ..." 交给英文音色.
"""
import asyncio
import os
import subprocess
import sys
import time
import wave

import edge_tts
import miniaudio
import numpy as np

ROOT = r"D:\workspace\linux\demo\tts"
TMP = os.path.join(ROOT, ".tmp_audio")
OUT = os.path.join(ROOT, "samples", "audio")
WAV2AMR = os.path.join(ROOT, "build", "wav2amr.exe")

VOICE_ZH = "zh-CN-XiaoxiaoNeural"
VOICE_EN = "en-US-AriaNeural"

os.makedirs(TMP, exist_ok=True)
os.makedirs(OUT, exist_ok=True)


def read_text(path):
    raw = open(path, "rb").read()
    for enc in ("utf-8-sig", "gbk"):
        try:
            return raw.decode(enc), enc
        except UnicodeDecodeError:
            continue
    return raw.decode("utf-8", "replace"), "utf-8?"


def is_cjk(ch):
    o = ord(ch)
    return (0x4E00 <= o <= 0x9FFF) or (0x3400 <= o <= 0x4DBF) or \
           (0x3000 <= o <= 0x303F) or (0xFF00 <= o <= 0xFF65)


def split_sentences(text):
    out, buf = [], ""
    for ch in text:
        if ch in "\r\n":
            ch = " "
        buf += ch
        if ch in "。！？；.!?;":
            out.append(buf)
            buf = ""
    if buf.strip():
        out.append(buf)
    return [s for s in out if s.strip()]


def voice_of(sentence):
    cjk = sum(1 for c in sentence if is_cjk(c))
    lat = sum(1 for c in sentence if c.isascii() and c.isalpha())
    return VOICE_ZH if cjk >= lat else VOICE_EN


def chunk_text(s, limit=300):
    """单次请求别太长, 同时尽量在标点处切."""
    out, buf = [], ""
    for ch in s:
        buf += ch
        if ch in "。！？；，、.!?;," and len(buf) >= limit // 2:
            out.append(buf)
            buf = ""
        elif len(buf) >= limit:
            out.append(buf)
            buf = ""
    if buf:
        out.append(buf)
    return [c for c in out if any(is_cjk(x) or x.isalnum() for x in c)]


async def synth(text, voice, rate, dst_mp3):
    c = edge_tts.Communicate(text, voice, rate=rate)
    await c.save(dst_mp3)


def synth_retry(text, voice, rate, dst_mp3, tries=4):
    last = None
    for i in range(tries):
        try:
            asyncio.run(synth(text, voice, rate, dst_mp3))
            if os.path.getsize(dst_mp3) > 1000:
                return True
            last = "audio too small"
        except Exception as e:
            last = f"{type(e).__name__}: {e}"
        time.sleep(1.0 + i)
    print(f"    [skip] {voice} {rate} 失败({last}): {text[:40]!r}")
    return False


def decode_mp3(path):
    d = miniaudio.decode_file(path, output_format=miniaudio.SampleFormat.SIGNED16,
                              nchannels=1, sample_rate=24000)
    return np.frombuffer(d.samples, dtype=np.int16).astype(np.float64) / 32768.0, d.sample_rate


def resample(x, src, dst):
    if src == dst or len(x) == 0:
        return x
    n_new = int(round(len(x) * dst / src))
    X = np.fft.rfft(x)
    k = min(len(X), n_new // 2 + 1)
    Y = np.zeros(n_new // 2 + 1, dtype=complex)
    Y[:k] = X[:k]
    return np.fft.irfft(Y, n_new) * (n_new / len(x))


def fade(y, ms=8, rate=16000):
    n = min(int(rate * ms / 1000), len(y) // 2)
    if n > 0:
        r = np.linspace(0.0, 1.0, n)
        y[:n] *= r
        y[-n:] *= r[::-1]
    return y


def write_wav16k(path, y):
    y = np.clip(y, -1.0, 1.0)
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(16000)
        w.writeframes((y * 32767.0).astype(np.int16).tobytes())


def make_audio(name, txt_path, mode="auto", rate="+0%"):
    text, enc = read_text(txt_path)
    pcm_all = np.zeros(0, dtype=np.float64)
    idx = 0

    if mode == "auto":
        jobs = [(voice_of(s), s) for s in split_sentences(text)]
    else:
        jobs = [(VOICE_ZH if mode == "zh" else VOICE_EN, text)]

    for voice, seg in jobs:
        for part in chunk_text(seg):
            idx += 1
            mp3 = os.path.join(TMP, f"{name}_{idx}.mp3")
            if not synth_retry(part, voice, rate, mp3):
                continue
            y, sr = decode_mp3(mp3)
            y = resample(y, sr, 16000)
            pcm_all = np.concatenate([pcm_all, y, np.zeros(800)])   # 句间 50ms
            os.remove(mp3)

    pcm_all = fade(pcm_all)
    wav_path = os.path.join(OUT, name + ".wav")
    amr_path = os.path.join(OUT, name + ".amr")
    write_wav16k(wav_path, pcm_all)

    r = subprocess.run([WAV2AMR, wav_path, amr_path], capture_output=True, text=True)
    line = (r.stdout or r.stderr).strip().replace("\n", " ")
    print(f"{name:10s} enc={enc:8s} {len(pcm_all)/16000:7.2f}s  {line}")
    return r.returncode


def main():
    jobs = [
        ("zh",      "zh.txt",     "zh",   "+0%"),
        ("en",      "en.txt",     "en",   "+0%"),
        ("mixed",   "mixed.txt",  "auto", "+0%"),
        ("zh_gbk",  "zh_gbk.txt", "zh",   "+0%"),
        ("long",    "long.txt",   "zh",   "+0%"),
        ("zh_fast", "zh.txt",     "zh",   "+60%"),
        ("zh_slow", "zh.txt",     "zh",   "-40%"),
    ]
    bad = 0
    for name, fn, mode, rate in jobs:
        bad += make_audio(name, os.path.join(ROOT, "samples", fn), mode, rate)
    print("失败数:", bad)
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
