# TTS 文本 → AMR 语音文件（C 库，纯软件）

把一个 txt 文本文档变成**能直接播放的 .amr 语音文件**，封装成可复用的 C 库。
当前不涉及任何硬件，跑在普通 Linux 上；将来上板子只需换一个合成后端（见第 7 节）。

- 输入 txt **UTF-8 / GB2312 / GBK 都支持**（自动识别；也可 `--enc` 强制），输出标准 AMR-NB（`#!AMR\n` + 13 字节/20ms 帧）
- **中英文自动区分**：纯中文 / 纯英文 / 中英混排；混排时按语种分段，各用各的音色
- **语音引擎自动选择**：`edge-tts`（中文清晰，要联网）→ `espeak-ng`（纯离线，机械音）→ 假引擎
- **语速可调** `-100% ~ +100%`（两条引擎路线都生效）；音量/音高只对 espeak 生效
- 长文档流式处理：边读边断句边合成，内存只与"一句"有关
- 附带 `amr → wav` 导出和"调系统播放器播放"，生成完就能听

核心代码 3 个文件：`cx_tts_file.c`（流程/断句/编码/播放）、`cx_tts_engine.c`（合成后端）、
`cx_amr_enc.c`（PCM→AMR-NB 编码）。

> **当前版本 2.2.0**。`make info` 里的 `VERSION` 必须是 `2.2.0`——不是的话你手上这份是旧代码，
> 见文末"版本与更新记录"。这个数字是最快的"到底同没同步"的判据。

---

## 1. 依赖

语音合成本身只能用外部引擎——文字转波形靠的是声学模型加发音词典，纯 C 写不出来。
**中文能不能听懂，几乎完全取决于选哪条引擎路线**，所以这里说清楚：

| 路线 | 音质 | 需要什么 | 中文能听懂？ |
| --- | --- | --- | --- |
| **edge-tts**（默认优先） | 接近真人，微软神经网络音色 | 联网 + `python3` + `edge-tts` 包 + 一个 mp3 解码器（一般 `ffmpeg`） | **能** |
| espeak-ng | 机械音，共振峰合成 | 纯离线，`apt install` 一行 | **不能**，只能听出"像中文"，字听不清 |
| 内置假引擎 | "嘀——"正弦音 | 无 | 只用来验证链路是否通 |

espeak-ng 不是没配好，而是它的中文本来就这个水平（共振峰合成 + 单字拼接），
再怎么调语速、音色、停顿都到不了"听懂"；`samples/audio/` 里那批能听懂的示例，
是用 **edge-tts** 发声、再用本项目的 AMR 编码落盘的。

其余依赖：

| 用途 | 依赖 | 说明 |
| --- | --- | --- |
| AMR 编码 | 随包 `third_party/libtwamr` | 3GPP 参考实现，纯软件 |
| 文本转码 | 系统 `iconv`（glibc 自带） | 只有 GB2312 / GBK 输入时才用到 |
| 编译 | gcc/clang，C99 | 无第三方库 |

装引擎（一次性，A、B 两条路线任选，装不上 A 也能用 B）：

```bash
# A. 想听清中文（推荐，要联网）
bash tools/setup_edge.sh        # = make edge-setup：建 .venv -> 装 edge-tts -> 装解码器 -> 真合成一句自检
sudo apt install ffmpeg         # 可选的 mp3 解码器（没有会自动退 mpg123 / miniaudio）

# B. 只能离线（中文听不清，英文还可以）
sudo apt install espeak-ng       # Debian/Ubuntu
sudo dnf install espeak-ng       # Fedora
```

### 报 `externally-managed-environment` 时怎么装

Debian 12 / Ubuntu 23.04 以后系统 Python 打了 PEP 668 补丁，`pip install` 会直接报
`externally-managed-environment`。首选给项目单开 `.venv`（**不用 root、不碰系统包**），
库的引擎探测会自动优先用 `./.venv/bin/python`，装完不用配任何环境变量。手工等价操作：

```bash
python3 -m venv .venv
.venv/bin/pip install -i https://pypi.tuna.tsinghua.edu.cn/simple edge-tts
.venv/bin/python tools/edge_tts_bridge.py --probe     # 0 = OK
```

若 `python3 -m venv` 本身失败（`ensurepip is not available`，Ubuntu 桌面版默认不装
`python3-venv`），又没 root 装系统包，就走**用户目录**兜底——只写 `~/.local`，不动系统包，
风险仅限于当前用户（本项目实测环境 Ubuntu 24.04 + Python 3.12 就走的这条）：

```bash
python3 -m pip install --user --break-system-packages \
    -i https://pypi.tuna.tsinghua.edu.cn/simple edge-tts
python3 tools/edge_tts_bridge.py --probe              # 0 = OK
```

装完自检（两句都要跑，判断"到底哪条路通了"）：

```bash
make edge-check                                   # edge 这条路通不通，会打印用的哪个 python
espeak-ng -v zh "你好" -w /tmp/a.wav              # espeak 音色在不在
```

**没有 root / 不在 sudoers 里**，用自带脚本把 espeak-ng 装到自己的 home 目录（`apt-get download` + `dpkg-deb -x`，全程不写系统目录）：

```bash
sh tools/install_espeak_local.sh
# 装到 ~/opt/espeak-ng/bin/espeak，之后用 --engine 指过去:
./build/cx_tts_txt_test samples/zh.txt -v --engine ~/opt/espeak-ng/bin/espeak
```

pip 完全不能装包时，edge 这条路放弃即可（会自动退回 espeak-ng 或假引擎，程序不会崩）。

> **espeak 的中文参数已经调到它的上限了**，不用再自己试：音色按 `cmn → zh → zh-cn` 依次探测，
> 中文默认 130 wpm（混排 150）、`-g 4`（词间停 40 ms）。再往上调只会更含糊，
> 这就是共振峰合成的天花板，想要"听清字"只能用 edge-tts。

> 什么引擎都没有也能编译和跑自测：库会用**内置假引擎**（正弦音）把 `txt → PCM → AMR` 走通，
> 声音是"嘀——"而不是人声。

---

## 2. 文件说明

| 文件 | 作用 |
| --- | --- |
| `cx_tts_file.h` | **对外接口**：配置、返回码、统计 |
| `cx_tts_file.c` | 主流程：编码探测 → 断句 → 调引擎 → 8k PCM → AMR 落盘 → 播放 |
| `cx_tts_engine.h/.c` | 合成后端：edge-tts 桥 / espeak-ng 调用 / wav 解析 / 重采样 / 假引擎 / 自定义后端钩子 |
| `cx_amr_enc.h/.c` | PCM(8k/16k) → AMR-NB MR475（16k 时内置 15 阶 FIR 抗混叠降采样） |
| `cx_tts_txt_test.c` | 命令行工具：`txt → amr`，可 `--wav` / `--play` / `--detect` |
| `tools/amr_probe.c` | AMR 体检：解帧 → 解码 → 时长/帧型/峰值，可导出 wav |
| `tools/wav2amr.c` | 独立小工具：任意 wav(8k/16k, 8/16bit) → amr，复用 `cx_amr_enc` |
| `tools/edge_tts_bridge.py` | **edge-tts 桥**：C 用 `system()` 调它，一句文本换一个 wav（mp3 解码靠 ffmpeg/mpg123/miniaudio） |
| `tools/setup_edge.sh` | 一键装 edge 这条路：建 `.venv`（或退 `~/.local`）→ 装 edge-tts → 补解码器 → 真合成一句自检 |
| `tools/gen_samples.sh` | 用本库自己重新生成 `samples/audio/` 那批音频 |
| `tools/install_espeak_local.sh` | **无 root 权限**时把 espeak-ng 装到 `~/opt/espeak-ng`（下载 deb + 解包 + wrapper） |
| `samples/audio/` | **已生成好的示例音频**（每个 txt 一份 .amr + 一份 .wav），可直接播放对照 |
| `third_party/libtwamr/` | 3GPP AMR-NB 编解码源码 |
| `Makefile` / `run_test.sh` / `samples/` | 构建、端到端自测、中英 / GB2312 / GBK / 长文档样本 |

产物目录：`build/`（工具与测试产物）、`lib/`（库），`make clean` 可删。

---

## 3. 快速开始

### 三分钟判断链路通不通

按顺序跑，每步都有明确的判据，哪一步不对就停在哪一步排查：

```bash
cd tts
make -s                                   # 1. 编译，应无 warning/error
make edge-check                           # 2. 应打印 "edge 可用 (python3)" 或 "(.venv/bin/python)"
./build/cx_tts_txt_test samples/zh.txt -v # 3. 生成 ./zh.amr
bash run_test.sh                          # 4. 最后一行应为 "全部通过: N 项"，退出码 0
```

第 3 步的日志必须同时满足三条：

| 看什么 | 正确 | 不对说明什么 |
| --- | --- | --- |
| `引擎: edge-tts (真人声)` | 出现 | 显示 `espeak-ng` / `stub` → edge 没通，见第 9 节 |
| `帧数: N` | N > 0 | 0 或很小 → 引擎没吐出音频 |
| 播放 `zh.amr` | **能听懂字** | 只有"嘀"声 = 假引擎；机械音听不清 = espeak |

语速验证（`samples/zh.txt` 实测参考值，允许小幅波动）：

```bash
for s in 60 0 -40; do
  ./build/cx_tts_txt_test samples/zh.txt /tmp/s$s.amr --speed $s -v | grep 帧数
done
# 期望 605 / 960 / 1587 帧；三个数一样就说明语速没生效
```

批量重生成 `samples/audio/` 那批示例（6 个 txt，各出一份 .amr + .wav）：

```bash
bash tools/gen_samples.sh                 # 默认 edge 引擎
ENGINE=espeak bash tools/gen_samples.sh   # 纯离线版本，用来对比音质差距
```

### 输入 txt 放哪，生成的录音在哪

- **输入 txt 放哪都行**，给相对路径或绝对路径都可以。仓库自带了几个样本：
  `samples/zh.txt`（中文 UTF-8）、`samples/en.txt`（英文）、`samples/mixed.txt`（中英混排）、
  `samples/zh_gb2312.txt`（**GB2312**）、`samples/zh_gbk.txt`（**GBK**，含 GB2312 里没有的生僻字）、
  `samples/long.txt`（长文档）。
  自己写一个：

  ```bash
  printf '今天天气不错，我们出去走走吧。\n' > my.txt
  ```

- **输出 .amr 的位置由第二个参数决定**；不写第二个参数时，按输入文件名生成到**当前目录**：
  `samples/zh.txt` → `./zh.amr`。生成成功后程序会直接打印绝对路径和文件大小：

  ```
    文件: ~/smart-recorder/tts/zh.amr
    大小: 8268 字节
  ```

- 指定输出目录时，**目录必须已存在**（否则返回 -4）：`mkdir -p out` 之后再写 `out/zh.amr`。

```bash
cd tts
make                 # 编出 build/cx_tts_txt_test 和 build/amr_probe
make test            # 端到端自测，全绿说明链路通
```

手动跑：

```bash
mkdir -p out

# 中文（不给输出名 -> 当前目录 zh.amr）
./build/cx_tts_txt_test samples/zh.txt -v
# 中文，指定 edge 引擎（联网，声音最清楚；不加 --engine 时也会自动优先用它）
./build/cx_tts_txt_test samples/zh.txt out/zh.amr --engine edge
# 英文，语速快一点
./build/cx_tts_txt_test samples/en.txt out/en.amr --speed 60
# 中英混排 + 导出 wav + 直接播放
./build/cx_tts_txt_test samples/mixed.txt out/mix.amr --wav out/mix.wav --play
# GB2312 文本（自动识别，不用加参数）
./build/cx_tts_txt_test samples/zh_gb2312.txt out/gb2312.amr
# GBK 文本（含 GB2312 以外的生僻字）
./build/cx_tts_txt_test samples/zh_gbk.txt out/gbk.amr
# 编码判错了就强制指定
./build/cx_tts_txt_test samples/zh_gb2312.txt out/fix.amr --enc gb2312
# 只看编码和语言，不合成
./build/cx_tts_txt_test samples/zh_gb2312.txt --detect
```

生成的 `.amr` 用 `ffplay out/zh.amr`、VLC 或手机都能直接放；
`./build/amr_probe out/zh.amr --wav out/zh.wav` 可以把 AMR 解码成 wav 便于试听和核对时长。

命令行参数：

```
--speed <n>     语速 -100~+100 (%)，edge 与 espeak 都生效
--volume <n>    音量 0~200（0=引擎默认；仅 espeak）
--pitch <n>     音高 0~99（0=引擎默认；仅 espeak）
--lang <v>      auto|zh|en|mix
--enc <v>       auto|utf8|gb2312|gbk（gb2312 与 gbk 解码路径相同）
--gap <ms>      句间静音
--chunk <bytes> 单句字节上限（默认 300）
--engine <cmd>  合成引擎：edge | espeak-ng | ...（默认自动，先试 edge）
--no-stub       没装引擎时直接报错，不用假引擎
--wav <path>    生成后导出 wav
--play          生成后播放
--detect        只探测编码/语言
```

---

## 4. 作为库使用

```c
#include "cx_tts_file.h"

cx_ttsf_cfg_t cfg;
cx_ttsf_stat_t st;

cx_ttsf_cfg_default(&cfg);
cfg.speed  = 20;        /* 稍快 */
cfg.volume = 120;       /* 稍响 */
cfg.gap_ms = 120;       /* 句间停 120ms */

int rc = cx_ttsf_txt_to_amr("in.txt", "out.amr", &cfg, &st);
if (rc != CX_TTSF_OK) {
    printf("失败: %s\n", cx_ttsf_strerror(rc));
    return -1;
}
printf("%u 句, %.1f 秒, 引擎=%s\n", st.utt_cnt, st.dur_ms / 1000.0, st.engine);

/* 想听 */
cx_ttsf_amr_to_wav("out.amr", "out.wav");
cx_ttsf_play_amr("out.amr", 0);
```

编译：

```bash
gcc app.c cx_tts_file.c cx_tts_engine.c cx_amr_enc.c third_party/libtwamr/*.c \
    -I. -Ithird_party/libtwamr -lm -o app
# 或者 make lib，然后 -I. -Ithird_party/libtwamr -Llib -lcx_ttsfile
```

主要返回码：

| 码 | 含义 |
| --- | --- |
| 0 | 成功 |
| -1 | 参数非法 |
| -2 | txt 打不开/读失败 |
| -3 | 文本里没有可读文字 |
| -4 | .amr 创建/写入失败（目录不存在、只读、空间满） |
| -5 | 合成引擎执行失败 |
| -6 | 路径过长 |
| -7 | wav 读写失败 |
| -8 | 上一次转换还没结束（库非线程安全） |
| -9 | 文本编码无法识别/转换失败 |
| -10 | 播放失败（没找到播放器） |
| -11 | 没装引擎且不允许用假引擎 |

---

## 5. 配置项

| 字段 | 默认 | 说明 |
| --- | --- | --- |
| `lang` | AUTO | AUTO/zh/en/mix。AUTO 时按全文统计判定；mix 按字符脚本逐段切换音色 |
| `enc` | AUTO | AUTO 时按 BOM → UTF-8 合法性 → GB2312/GBK 双字节合法性判定。可强制 `UTF8` / `GB2312` / `GBK`：后两者解码路径完全相同（GB2312 是 GBK 的子集） |
| `speed` | 0 | `-100~+100`。edge 后端直接当百分比传给 `--rate=+60%` / `--rate=-40%`；espeak 后端映射 `wpm = 175*(100+speed)/100`，夹到 60~450 |
| `volume` | 0 | 0=引擎默认，对应 espeak `-a`。**edge 后端忽略此项**（桥只透传速率） |
| `pitch` | 0 | 0=引擎默认，对应 espeak `-p`。**edge 后端忽略此项** |
| `chunk_bytes` | 300 | 单句 UTF-8 字节上限；中文 3B/字，300B ≈ 100 字 |
| `gap_ms` | 0 | 句间插静音；引擎自己会停顿，一般不用加 |
| `engine_cmd` | NULL | NULL=自动（先 edge，不通退 espeak-ng）；`"edge"` 强制 edge；其它当 espeak 系命令名 |
| `tmp_dir` | NULL | 临时 wav 目录，默认 `$TMPDIR` 或 `/tmp` |
| `allow_stub` | 1 | 没引擎时用正弦音顶替；0 = 直接返回 -11 |
| `keep_partial` | 1 | 出错时保留半成品 .amr |
| `verbose` | 0 | 打印引擎命令与过程日志 |

环境变量（不想改代码时用，优先级高于自动探测）：

| 变量 | 作用 |
| --- | --- |
| `CX_TTS_ENGINE` | `edge` / `espeak` / `stub`，强制选后端 |
| `CX_TTS_EDGE_BRIDGE` | `edge_tts_bridge.py` 的路径（默认找 `./tools/`、`/usr/local/share/cx_tts/`） |
| `CX_TTS_EDGE_VOICE_ZH` | 中文音色，默认 `zh-CN-XiaoxiaoNeural` |
| `CX_TTS_EDGE_VOICE_EN` | 英文音色，默认 `en-US-AriaNeural` |
| `CX_TTS_PYTHON` | python 解释器；不设时按 `<项目根>/.venv/bin/python` → `./.venv/bin/python` → PATH 里的 `python3` 顺序找 |
| `CX_TTS_VERBOSE` | `1` = 打印实际执行的命令 |

---

## 6. 实现要点

**为什么必须用外部引擎**：文字 → 波形是语音合成，需要声学模型和发音词典，纯 C 写不出来。
本库把"发声"抽成一层，现在接了三条路，按顺序自动挑：

1. **edge-tts**（默认优先）：`system()` 调 `python3 tools/edge_tts_bridge.py`，
   桥里用 `edge_tts` 包拿神经网络音色，mp3 用 ffmpeg/mpg123/miniaudio 解码成 16k wav，
   再交给下面的公共流程降到 8k。中文清晰可懂，`samples/audio/` 就是这么来的。
   代价：必须联网，**每句一次请求**（100 字约 1 秒），所以长文档比 espeak 慢得多；
   中途断网会以 -5 结束，已合成的部分保留在 .amr 里（`keep_partial=1`）。
   速率用 `--rate=+60%` 形式传入——负号开头的值如果写成 `--rate '-40%'`，会被 argparse
   当成新选项，整条命令直接失败（这个坑踩过，已修）。
2. **espeak-ng**：`popen` 喂 stdin，`-w` 吐 wav。纯离线、零依赖，但声音是共振峰合成，
   中文像"外国人念拼音"，**这是引擎天花板，不是参数问题**。
3. **假引擎**：440Hz 正弦音，只为在没有引擎的机器上验证链路。

打开引擎时会**真合成一句"测试"**来判定 edge 到底通不通（只查 `pip list` 不够，断网照样失败），
通了才用；不通就退 espeak，并打印提示——不会让你在毫不知情的情况下拿到机械音。

**为什么不自己实现中文合成**：参考工程（QSR02A01 那套）的中文是展锐 EC718 上的 Unirtos 内置
TTS，音库是闭源 ARM 目标文件（`unirtos_tts_resource_chinese_16k_bin.o`，绑定 EC718 的
PSRAM/Flash 宏），PC 上不可复用。所以 PC 端要听懂中文只能借外部引擎；上板时用
`cx_tts_engine_set_backend()` 把板子上的 TTS 包进来即可，主流程一行不改（见第 7 节）。

**断句**：按 `。！？；\n` 硬切、按 `，、：` 和空格软切（攒到一半长度才切），
硬上限 `chunk_bytes`，且绝不切断多字节字符。标点保留给引擎，语调才自然。

**中英混排**：一句话里逐字符判脚本（汉字/全角标点 → 中文，字母数字 → 英文），
切成若干连续段，每段单独调引擎再把 PCM 拼起来。这样"今天天气不错，let's go"两边都念对。

**编码**：先扫全文判 UTF-8 / GB2312 / GBK，三关依次是 BOM、UTF-8 续字节合法性、
双字节合法性（首字节 0x81\~0xFE，次字节 0x40\~0xFE）。UTF-8 优先，判不出来才进双字节分支。

双字节分支里再细分一次：所有双字节都落在 GB2312 区（首 A1\~F7、次 A1\~FE）就报 **GB2312**，
一旦出现 GBK 扩展字（如"喆""堃"）就报 **GBK**。这个区分只影响日志和 `--detect` 的显示，
**解码路径是同一套**——GB2312 是 GBK 的子集，用 GBK 解 GB2312 文本完全正确。

逐字符经 iconv 转 UTF-8 再喂引擎，转换器按 `GB2312 → EUC-CN → GB18030 → GBK`（或 GBK 优先）
的顺序挑系统里真实存在的那个，装了哪个都能跑；输出的 utt 缓冲里永远是 UTF-8。

**AMR**：8kHz/16bit/单声道，每 160 样本编一帧 MR475（13 字节），写 `#!AMR\n` 头。
espeak 输出通常是 22050Hz，先混单声道、再盒式滤波抽取到 8k（顺便压掉 4k 以上，减混叠）。

**播放**：先用自带 libtwamr 解码成临时 wav，再按 `paplay → aplay → ffplay → play` 找第一个可用的播放器。

---

## 7. 以后上板子怎么接

库本身不含任何硬件假设，只有"合成"这一层是平台相关的。
两种接法，都不用改主流程和 AMR 编码：

1. **自定义后端（推荐）**：把板子上的 TTS 引擎包成一个回调

```c
#include "cx_tts_engine.h"

static int my_tts(void *user, int voice, const char *utf8, int len,
                  short **out, size_t *n)
{
    /* 调板子的 TTS: 输入 utf8, 拿回 8k/16bit/mono PCM, 追加到 *out 并把 *n 加上 */
    return 0;
}

cx_tts_engine_set_backend(my_tts, NULL);   /* 之后不再调用外部命令 */
cx_ttsf_txt_to_amr("in.txt", "out.amr", NULL, NULL);
```

2. **替换 `cx_tts_engine.c` 里的 `run_engine()`**：如果板子引擎是同步回调式，
   直接在 `run_engine()` 里换成调用它，其余代码不动。

要保证的只有一条：**回调吐出的 PCM 必须是 8kHz、16bit、单声道**（不是的话自己先重采样）。

---

## 8. 自测覆盖

`make test` 会跑（装了 edge 就用 edge，只有 espeak 就用 espeak，都没有则用假引擎，三种都全绿）：

1. UTF-8 / GB2312 / GBK 编码探测（三种都要判对）、中文/英文/混排语言判定
2. 中文、英文、混排、GB2312、GBK 五种输入的 `txt → amr`，并逐个用 `amr_probe` 解码验证
3. 长文档（20 段）断句与流式处理
4. `amr → wav` 导出（校验 RIFF/WAVE 头）
5. 反向用例：输入不存在(-2)、空文件(-3)、输出目录不存在(-4)、超长路径(-6)、
   没引擎且 `--no-stub`(-11)
6. 装了真引擎时：`--speed 80` 与 `--speed -80` 的帧数差异（快的那份帧数必须明显更少）
7. 句间静音 `--gap` 生效（帧数变多）

产物都在 `build/test/`。

---

## 9. 常见问题

**`pip install edge-tts` 报 `externally-managed-environment`**
不是网络问题，是 Debian/Ubuntu 的 PEP 668：系统 Python 不允许 pip 直接装包。优先用项目虚拟环境：

```bash
bash tools/setup_edge.sh          # 自动做下面这套
# 等价手工：
python3 -m venv .venv && .venv/bin/pip install edge-tts
```

若连 `python3 -m venv` 都失败（提示 `ensurepip is not available`），说明缺系统包：
`sudo apt install python3-venv`。**没有 root** 时用用户目录兜底（只写 `~/.local`，不动系统包）：

```bash
python3 -m pip install --user --break-system-packages -i https://pypi.tuna.tsinghua.edu.cn/simple edge-tts
```

`--break-system-packages` 只影响这个用户的 site-packages，删掉 `~/.local/lib/python3*/site-packages/edge_tts*`
即可回退；仅在没有 root、且 venv 建不起来时用它。库会自动认出 `.venv/bin/python` 和
`~/.local` 下的包，装完直接 `make && ./build/cx_tts_txt_test ...` 即可。

**生成成功但没声音 / 只有"嘀"声**

一个引擎都没装上，用的是内置假引擎。`-v` 日志里会显示 `引擎: stub (假引擎-提示音)`。
先 `make info` 看 edge / espeak 各自的状态，再按第 1 节装一个。

**中文听不懂，但 `samples/audio/` 里那批能听懂**

那批不是 espeak 发的声。`samples/audio/README.txt` 里写了：发声用的是 **edge-tts**
（`zh-CN-XiaoxiaoNeural`），编码走的是本项目。想复现同样的效果：

```bash
bash tools/setup_edge.sh                      # 装 edge-tts + 解码器 + 自检
./build/cx_tts_txt_test samples/zh.txt -v     # 直接跑，自动优先 edge
bash tools/gen_samples.sh                     # 整批重生成 samples/audio
```

`-v` 日志里 `引擎: edge-tts (真人声)` 才是对了；如果是 `espeak-ng`，说明 edge 没通
（断网 / 没装包 / 没有 mp3 解码器），先跑 `make edge-check` 看它卡在哪一步。

**`--speed` 调了但没有任何变化**

看帧数：`--speed 60` 与 `--speed -40` 必须差出明显帧数。如果完全一样，先确认后端
（假引擎是固定时长，不支持调速；edge 与 espeak 都支持）。另外 CLI 只认空格分隔的写法，
负数要写成 `--speed -40`，**不要写 `--speed=-40`**。

**中文读成拼音或英文腔**

引擎没有中文音色（老版 espeak）。装 `espeak-ng`；日志里会出现
`警告: 引擎没有中文音色(zh/cmn)`，库会自动退回英文音色以免整句失败。

**时长明显不对**
先看统计里的 `frames`/`dur_ms`。AMR 是 20ms/帧，`dur_ms = frames*20`。
再用 `amr_probe out.amr` 独立解码核对；两者一致说明文件本身没问题，是听感问题。

**GB2312 / GBK 文本乱码**

先 `--detect` 看判定结果（会如实显示 `UTF-8` / `GB2312` / `GBK`）。判错就 `--enc gb2312`
或 `--enc gbk` 强制——两者解码路径完全一样，选哪个都能读对。

真乱码只有两种可能：文件本身已经被转坏（用 Windows 记事本另存为"ANSI"是 GB2312，
用 UTF-8 存才是 UTF-8），或系统 iconv 连 GB18030 都没有（极精简系统），后者返回 -9，
可以自己先转：`iconv -f GB18030 -t UTF-8 in.txt > out.txt`。

**播放没反应**
`--play` 需要 paplay/aplay/ffplay/play 之一。没有就自己放：
`ffplay out.amr` 或 `./build/amr_probe out.amr --wav out.wav` 后放 wav。

---

## 10. 版本与更新记录

| 版本 | 变更 |
| --- | --- |
| **2.2.0** | 新增 **GB2312 支持**：探测能区分 GB2312 与 GBK 并如实回报（新增 `CX_TTSF_ENC_GB2312`，解码路径与 GBK 相同），iconv 转换器按 `GB2312 → EUC-CN → GB18030 → GBK` 逐级回退，系统装了哪个都能跑；`--enc` 新增 `gb2312` / `euc-cn` / `ansi` 别名；新增 `samples/zh_gb2312.txt` 与配套自测（用同一套探测算法验证：纯 GB2312 文本判 GB2312、含生僻字的判 GBK） |
| 2.1.0 | 新增 **edge-tts 后端**（`tools/edge_tts_bridge.py`），中文首次做到可懂；引擎探测改为 custom → edge → espeak-ng → espeak → stub；新增 `speed_pct`、`tools/setup_edge.sh`、`tools/gen_samples.sh`；修 `cfg_copy` 漏拷语速导致 `--speed` 对 edge 无效；修负语速 `--rate -40%` 被 argparse 当选项；`find_python` 支持 `.venv` 与 `~/.local` |
| 2.0.0 | 纯软件重构：去掉全部 `qosa_*` 硬件依赖，引擎层可插拔（`cx_tts_engine_set_backend`），接口与返回码定型 |
| 1.x | 早期版本，依赖设备 SDK 的 `qosa_tts_play` 抓 PCM，已废弃 |

**确认手上的代码是不是最新**（排查"改了但没生效"第一步）：

```bash
make info        # VERSION 应为 2.2.0
grep -n 'CX_TTSF_VERSION' cx_tts_file.h
ls tools/        # 应有 setup_edge.sh 和 edge_tts_bridge.py
ls samples/      # 应有 zh_gb2312.txt
```

四处都对，才说明这份代码包含 edge 后端、语速修复和 GB2312 支持。
