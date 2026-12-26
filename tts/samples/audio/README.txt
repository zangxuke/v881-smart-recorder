samples 示例音频（已生成好，可直接播放）
=========================================

每个 txt 对应两个文件，内容一样，只是格式不同：

  *.amr —— 本项目要输出的 AMR-NB（8kHz，13 字节/20ms），体积小，手机/嵌入式/VLC 可直接放
  *.wav —— 同一段音频的 PCM 版本（16kHz/16bit/单声道），任何播放器都能放，方便对照试听

| 文件            | 对应 txt      | 时长      | 说明 |
| --------------- | ------------- | --------- | ---- |
| zh.amr / .wav   | zh.txt        | 17.2 s    | 纯中文，女声 |
| en.amr / .wav   | en.txt        | 18.8 s    | 纯英文，女声 |
| mixed.amr/.wav  | mixed.txt     | 28.6 s    | 中英混排：中文句子用中文音色，整句英文用英文音色；SN/版本号等数字由中文音色念 |
| zh_gbk.amr/.wav | zh_gbk.txt    | 约 18 s   | GBK 编码（含"喆""堃"这类 GB2312 没有的生僻字），验证 GBK 识别 |
| zh_gb2312.amr/.wav | zh_gb2312.txt | 约 10 s | GB2312 编码，验证 GB2312 识别（与 GBK 解码路径相同） |
| long.amr / .wav | long.txt      | 7 分 08 秒 | 20 条长文档，验证长文本流式处理 |
| zh_fast.amr/.wav| zh.txt        | 10.8 s    | 同一段中文，语速 +60% |
| zh_slow.amr/.wav| zh.txt        | 28.5 s    | 同一段中文，语速 -40% |

> 表里的时长是上一批生成的数据；样本文本改过或重新生成后，以 `amr_probe` 显示的为准。

怎么来的
--------

  txt -> 语音合成（edge-tts，中文 zh-CN-XiaoxiaoNeural / 英文 en-US-AriaNeural）
      -> 重采样到 16kHz 单声道 -> tools/wav2amr.c（复用本项目 cx_amr_enc + libtwamr）
      -> AMR-NB

也就是说 .amr 完全是走本项目的编码链路产出的，只是“发声”这一步换成了离线可用的
高质量音色。你自己在 Linux 上用 espeak-ng 跑出来的音色会不一样（更机械），但流程一致。

想复现这一批（同一引擎、同一音色、同一段文本）：

  ./tools/gen_samples.sh          # 或者 make samples，等价
  # 单条: ../build/cx_tts_txt_test ../samples/zh.txt zh.amr --engine edge

前提是机器上装了 edge-tts 和一个 mp3 解码器：
  python3 -m pip install edge-tts
  sudo apt install ffmpeg
检查: python3 ../tools/edge_tts_bridge.py --probe  (0 = 可用)

注意：不加 --engine edge 时库也会自动优先用 edge，所以正常情况下直接
`make test` 出来的就是这种音质；日志里 `引擎: edge-tts` 才算走对了。

自检
----

  ../build/amr_probe zh.amr              # 解帧 + 解码, 看帧数/帧型/峰值
  ../build/amr_probe zh.amr --wav t.wav  # 顺手导出 wav 再听

正常应显示 bad=0、peak 在 20000 左右、rms 在 2000~3000；
如果 peak=0 且提示“全静音”，说明拿到的 amr 里确实没有音频。
