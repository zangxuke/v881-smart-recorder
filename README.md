# V881 智能记录仪 · 嵌入式 Linux 多媒体终端

> 在全志 V881（2× RISC-V 核 + NPU）开发板上落地的**智能记录仪**产品：接上摄像头、麦克风和喇叭就能独立工作。
> 已实现的功能：实时视频通话（单向视频 + 双向语音）、AEC3 回声消除、远程控制与参数下发、录像 / 照片上传、语音播报（文本转语音）、开机自动校时。
> 产品软件用 C99 编写，交叉编译到 `riscv32` musl 工具链，全部功能在真实板卡（FoxPi 1 Pro）上完成实测。

<p>
  <img src="https://img.shields.io/badge/Language-C99-555?logo=c">
  <img src="https://img.shields.io/badge/SoC-Allwinner%20V881-EF4B23">
  <img src="https://img.shields.io/badge/CPU-2%C3%97%20C907%20%2B%20E907%20(RISC--V)-1F6FEB">
  <img src="https://img.shields.io/badge/OS-Tina%20Linux%20(musl%2C%20riscv32)-2EA043">
  <img src="https://img.shields.io/badge/SIP-baresip%204.13-8A63D2">
  <img src="https://img.shields.io/badge/MQTT-Paho%20MQTT%20C%20%2B%20OpenSSL-8957E5">
  <img src="https://img.shields.io/badge/Audio-WebRTC%20AEC3-0AA2C0">
  <img src="https://img.shields.io/badge/Status-Board%20Verified-success">
</p>

![手机与 V881 板端单向视频通话实测](https://cdn.jsdelivr.net/gh/zangxuke/v881-smart-recorder@master/docs/images/real-video-call.png)

<sub>上图：iPhone 上的 PortSIP 客户端正在与记录仪 `board` 通话（左 00:00:29，右 00:00:51）。大画面是板端摄像头经 H.264 硬编、RTP 推流后手机收到的实时视频，右上角仅为手机本地预览小窗，**人物已做像素化打码**。</sub>

---

## 目录

- [1. 产品简介](#1-产品简介)
- [2. 硬件与运行环境](#2-硬件与运行环境)
- [3. 系统架构](#3-系统架构)
- [4. 实时视频通话](#4-实时视频通话)
- [5. 远程控制与参数下发](#5-远程控制与参数下发)
- [6. 录像与照片上传](#6-录像与照片上传)
- [7. 语音播报](#7-语音播报)
- [8. 开机自动校时](#8-开机自动校时)
- [9. 关键工程问题复盘](#9-关键工程问题复盘)
- [10. 性能实测汇总](#10-性能实测汇总)
- [11. 仓库结构](#11-仓库结构)
- [12. 构建与运行](#12-构建与运行)
- [13. 已知限制与后续计划](#13-已知限制与后续计划)
- [14. 第三方组件与许可](#14-第三方组件与许可)
- [15. 关于图片与脱敏](#15-关于图片与脱敏)

---

## 1. 产品简介

这是一台**从零搭建并在真机上跑通**的智能记录仪产品原型：板子接一路 CSI 摄像头、一个驻极体麦克风和一个喇叭，上电后自动联网、校时，随后可以像一台“对讲记录仪”一样工作：

| 能力 | 实现方式 | 实测状态 |
|---|---|---|
| 与手机 **SIP 音视频通话**（板→手机单向视频） | baresip 4.13 + 自研 `cx_sip` 封装 + VENC 硬编 | ✅ 720p / 1080p 公网通话 |
| **SDP 视频参数协商** | `cx_sip_vneg`：解析对端能力，收敛帧率 / 分辨率 / 码率 | ✅ |
| **回声消除 AEC3** | 交叉编译 `webrtc-audio-processing-1.3`，改造为采集时钟驱动的 FIFO | ✅ 稳定抑制 14–22 dB |
| **MQTT 心跳 / 事件 / 远程改参** | 静态链接 Paho MQTT C（含 OpenSSL） | ✅ 明文 1883 / TLS 8883 |
| **HTTP 视频 / 照片上传** | libcurl 流式 multipart / raw PUT + 预检 | ✅ 500 MB 文件、20 张照片 |
| **TXT → AMR-NB 语音合成** | 断句 → 中英分段 → 多引擎 → libtwamr | ✅ 5 个样例音频 |
| **开机 NTP 校时** | `ntpsync.sh`：IP 直连阿里云 NTP、看门狗、单实例 | ✅ 1970 → 2026 |

**几个能体现工程量的点：**

- 整套产品运行在一块**资源受限且系统被裁剪过**的板子：512 MB 内存、无 sudo、根文件系统只读（只有 `/mnt/UDISK` 可写）、无电池 RTC、无 DNS、busybox 没有 `timeout`。
- 遇到问题靠**抓包（baresip trace）、串口日志、自写分析脚本（SPS 解析 / AEC dump 分析 / H.264 码流统计）**定位，而不是改参数试错；第 9 节记录了较有代表性的 8 个问题。
- 编译链路完整：`webrtc-audio-processing`（meson + abseil + 三个 patch）、baresip 及其裁剪后的组件、Paho + OpenSSL、libcurl，全部有可复现的脚本。

---

## 2. 硬件与运行环境

| 项目 | 规格 |
|---|---|
| 开发板 | FoxPi 1 Pro（V881 方案），V1.0 |
| CPU | 2× 玄铁 C907 @1.4 GHz + E907 @800 MHz（RISC-V） |
| NPU / 内存 | 1 TOPS NPU；512 MB DDR3 |
| 系统 | Tina Linux（Linux 5.15，musl，`riscv32`） |
| 工具链前缀 | `riscv32-unknown-linux-musl-` |
| 摄像头 | RH13-25H22P-V0，MIPI CSI，2-lane，接板载 15-pin FPC |
| 多媒体 | VENC（H.264 / H.265 硬编）；**没有 HEVC 硬解**；VI / ISP / MPP |
| 音频 | 板载模拟麦克风 MIC1、喇叭（AW869A 功放类 codec），ALSA |
| 网络 | 百兆以太网（`eth0`，MTU 为 950，自建链路） |
| 按键 | `kill -USR1` 触发拨号（板端脚本监听信号） |
| 文件系统 | 根分区只读，`/mnt/UDISK` 可写；无 `/etc/resolv.conf`；无电池 RTC（开机为 1970 年） |

板卡实拍（上：插着 CSI 排线的 FoxPi 1 Pro 正面；下：板卡 + 摄像头模组）：

<p>
  <img src="https://cdn.jsdelivr.net/gh/zangxuke/v881-smart-recorder@master/docs/images/real-board-top.jpg" width="46%" alt="FoxPi 1 Pro 板卡实拍">
  &nbsp;&nbsp;
  <img src="https://cdn.jsdelivr.net/gh/zangxuke/v881-smart-recorder@master/docs/images/real-board-camera.jpg" width="46%" alt="FoxPi 板卡与摄像头模组实拍">
</p>

---

## 3. 系统架构

![系统总体架构](https://cdn.jsdelivr.net/gh/zangxuke/v881-smart-recorder@master/docs/images/arch-overview.png)

从上到下分四层：

1. **对端**：SIP 软电话（iPhone PortSIP / PC Linphone）、MQTT Broker（现场服务器或本地 EMQX）、HTTP 上传平台、NTP 服务器。
2. **C 组件层**（本仓库）：`cx_sip*`、`cx_mqtt` + `cx_rec_ctl`、`cx_http_upload`、`cx_tts_*`、`ntpsync.sh`。
3. **协议 / 媒体栈**：baresip 4.13、WebRTC AEC3、Paho MQTT C、libtwamr、libcurl、ALSA。
4. **硬件与系统**：CPU / 内存 / 摄像头 / VENC / codec / 网卡，以及 Tina Linux 的驱动与只读根文件系统。

一个实际运行时的进程视图：

- **SIP 进程**（`cx_sip_test`）：单例，内部一个 `re` 事件循环线程；同进程内有 ALSA 采集播放、AEC 处理、VENC 取流与 RTP 发送。
- **MQTT 进程**（`cx_mqtt_test`）：完全独立于 SIP，维护心跳、订阅 `property/set`、本地把参数写入 `/mnt/UDISK/rec.conf` 供其它功能读取（`cx_rec_ctl`）。
- **上传**（`cx_upload`）：按需执行，与 SIP 通过 `CX_CAM_USER_SIP` / `CX_CAM_USER_REC` 互斥令牌避免同时占用摄像头。
- **TTS**：库形态，可被其它进程调用，也可用命令行把 txt 编成 `.amr` 文件。
- **NTP**：由 `netup.sh` / `run.sh` 拉起 `ntpsync.sh` 后台守护，单实例、写日志到 `/mnt/UDISK/ntpsync.log`。

---

## 4. 实时视频通话

> 目录：[`sip/`](sip/) ｜ 设计与选型文档：[`sip/docs/`](sip/docs/) ｜ API 说明：[`sip/readme.md`](sip/readme.md)

### 4.1 功能与指标

- 标准 SIP UA：REGISTER（支持 401/407 摘要认证）、INVITE / 180 / 200 / ACK / BYE、OPTIONS、re-INVITE、SIP MESSAGE（RFC 3428）。
- 双向语音（G.711 PCMA 8 kHz），**板 → 手机单向视频**（`a=sendonly`），手机端画面出现在对方全屏。
- 另一端（PC / 板端被叫）可以作为只收不发的监听方。
- 视频尺寸 / 帧率 / 码率根据对端 SDP 自动协商，遵循阶梯：
  - 分辨率：`320x180 / 640x360 / 1280x720 / 1920x1080`
  - 帧率：`1 ~ 30 fps`（1080p 时上限 25）
  - 码率：`64 ~ 4000 kbps`，默认按 `0.05 bpp` 估算
- 板端视频源以 baresip `vidsrc` 模块方式接入（`cx_sip_mpp.c`），走 VI → VENC → RTP，H.264 打包使用 RFC 6184 FU-A。

**换来的稳定性收益（实测）：**

| 指标 | 结果 |
|---|---|
| 720p 本机推流 | 14.9 fps，约 1203 kbps（对端可正常解码） |
| 1080p 本机推流 | 25.0 fps，约 2630 kbps |
| 公网（经服务器转发） | 30 s 收到 750 帧，约 24.9 fps |
| 视频首屏 | 正常情况下首个 IDR 后即可出图（板端每秒一个 IDR） |

客户端侧设置（真实截图，iPhone PortSIP 高级设置）：对端声明 720P / 15 fps / 2048 Kbps，板端协商后按此出流。

<p><img src="https://cdn.jsdelivr.net/gh/zangxuke/v881-smart-recorder@master/docs/images/real-client-video-settings.png" width="300" alt="客户端视频设置"></p>

### 4.2 信令与媒体链路

![SIP 媒体链路](https://cdn.jsdelivr.net/gh/zangxuke/v881-smart-recorder@master/docs/images/sip-pipeline.png)

**设计要点：**

1. **`cx_sip` 封装**（[`sip/cx_sip.c`](sip/cx_sip.c)）
   - 单例 + 内部事件循环线程：调用方只需 `cx_sip_start()` / `cx_sip_call()`，不需要了解 baresip 的 `re` 主循环。
   - baresip 的初始化必须放在事件循环线程里执行（`re` 的 fd 是线程私有的），所有库调用通过消息队列投递到该线程。
   - 监听套接字绑定具体网卡地址（`sip_transp_add`），避免多网卡时注册源地址漂移。
   - 内置最小 REGISTER / OPTIONS / 200 OK 应答（`uag_sip()` 注册 `serve_register`），不依赖 baresip 的 `reg` 模块也能被呼叫。
   - `call.accept=true` 才会回 100/180，否则直接拒绝；单向视频通过 `call_set_video_ldir()` + `call_set_media_estdir()` 设置。
   - `sip_set_trace_handler` 把 SIP 收发原文回调出来，用于串口和文件抓包（`sip/scripts/udp_sniff.sh` 也能旁路抓 UDP 5060）。
2. **板端视频源 `mpp`**（[`sip/cx_sip_mpp.c`](sip/cx_sip_mpp.c)）
   - 通过 `vidsrc_alloc_h` 注册，`vidsrc_packet_h` 把 `struct vidpacket` 交给 baresip，`vidcodec` 选 H.264 透传，由 `h264_packetize()` 做 FU-A 分片。
   - VENC 按协商后的尺寸/帧率/码率 **原分辨率直编**（非原生分辨率会丢 SPS/PPS，见第 9 节）。
   - 码流循环扫 SPS(7)/PPS(8)，用 `cache_param_sets()` 写入每一帧的 `hdr`，保证对端随时能解码。
   - 每秒调用 `AW_MPI_VENC_RequestIDR` 强制一个关键帧，作为黑屏 / 丢包后的自愈手段。
   - RTP 包尺寸限制 ≤ 800 B，适配 `eth0` MTU 950 的自建链路。
   - H.264 level 与分辨率匹配：720p → level 3.1（`42e01f`），1080p → level 4.0（`42e028`）。
3. **SDP 协商**（[`sip/cx_sip_vneg.c`](sip/cx_sip_vneg.c)）
   - 在 `BEVENT_CALL_REMOTE_SDP` / `LOCAL_SDP` 时解析对端 `a=imageattr`(recv)、`max-fs`、`a=framerate`、`max-mbps`、`b=AS`、`b=TIAS` 以及板端自定义的 `a=x-cx-video:WxH@fps/kbps`。
   - 按优先级合并成一个落在阶梯内的三元组交给 VENC；`CX_VID_FIXED=1` 可关闭协商固定参数用于排查。
   - 已知限制：通话中 re-INVITE 改参数不会重新定参（下次呼叫生效）。
4. **音频与回声消除**
   - 上行：MIC1 → ALSA capture → WebRTC AEC3 → G.711 PCMA → RTP；下行：RTP → 解码 → Render FIFO → ALSA playback。
   - 板载麦克风增益与播放音量用 ALSA mixer 控制：`ADC1`（numid 11）控制 MIC 增益，默认 123 ≈ 48%；`DACL`（numid 10，0–255，0.5 dB/step，128 = 0 dB）控制播放；`cx_sip_vol.c` 带锁，任意线程可调。
   - MIC2 关闭、只开 MIC1，减少底噪与串音。

### 4.3 AEC3 移植与调优

`webrtc-audio-processing-1.3` 用 meson + abseil（wrapdb）交叉编译，`-DEXTRA_MODULES=webrtc_aec`，并打了三个 patch 才在 riscv32 musl 上通过：

| 补丁 | 解决的问题 |
|---|---|
| `patch_webrtc_stdint.py` | 老代码在 musl 头文件组合下 `stdint` 类型缺失 |
| `patch_abseil_ice.py` | abseil 的 `absl/debugging` 在无 `/proc` 能力的板上初始化失败，三级 ICE 兜底 |
| `patch_riscv_mmap.py` | riscv32 下 webRTC 大块内存映射 / 对齐行为差异 |

调通的根因有三条（复现记录见第 9 节）：

1. **麦克风削顶**：初始 `ADC1=180` 导致采样满幅削顶，AEC 参考非线性，先把增益降到 123。
2. **render / capture 调用计数器漂移**：原来按“每个 10 ms 周期各调一次 render 和 capture”，但两者实际时钟源不同（播放时钟 vs 采集时钟），几千帧后错位。改为**采集时钟驱动 FIFO**：每采集一块固定喂一块 `ProcessReverseStream`，FIFO 只缓存参考信号。
3. **参考信号断流错位**：网络抖动导致下行参考短时断供，原实现会继续推进 AEC 内部计数。改为 cap = 500 ms，溢出时 flush 到 tgt 重对齐。

优化前后对比（真实板端日志统计）：

| 指标 | 优化前 | 优化后 |
|---|---|---|
| 回声抑制 att | −6.9 dB | **14 ~ 22.6 dB** |
| ERLE | 0.2 ~ 4 | **4.5 ~ 6.2** |
| 延迟估计 dly | 乱跳（0 ~ 200 ms） | **稳定在 52 ms 附近** |
| 持续时间 | 约 26 s 后失效 | **60 s 全程有效** |

![AEC 调优前后对比](https://cdn.jsdelivr.net/gh/zangxuke/v881-smart-recorder@master/docs/images/aec-result.png)

<sub>说明：此图是把板端实测日志（att/ERLE/dly 序列）整理成的数据图，不是截图。分析脚本见 `sip/scripts/analyze_aec_dump.py`。</sub>

### 4.4 实测

| 用例 | 结果 |
|---|---|
| REGISTER 401 挑战 → 认证 → 200 OK | ✅（抓包见 `sip/docs/03-手机联调.md`） |
| 手机（4G / 公网）呼叫板端，板端单向出流 | ✅ 720p 14.9 fps / 1203 kbps |
| PC Linphone 呼叫 1003 | ✅ 双向音频、板端收流 |
| SDP 协商：手机声明 720P/15fps → 板端按 720p/15 出流 | ✅ |
| SIP MESSAGE 文本（`text/plain` 中文） | ✅ 手机端正常显示 |
| 多次连续呼叫、挂断、重呼 | 无崩溃、无断流；AEC 在 60 s 连续统计窗口内无重启 |

---

## 5. 远程控制与参数下发

> 目录：[`mqtt/`](mqtt/) ｜ 说明：[`mqtt/README.md`](mqtt/README.md)

与视频通话**完全独立**的后台进程。静态编译 Paho MQTT C（`libpaho-mqtt3c.a`，编入 `SSLSocket.c` 并链接 OpenSSL），板上无需部署 `.so`；同一份二进制通过 `-s` 切换明文 / TLS。

![MQTT 协议与属性设计](https://cdn.jsdelivr.net/gh/zangxuke/v881-smart-recorder@master/docs/images/mqtt-protocol.png)

### 5.1 主题与消息

主题命名沿用 `thing/product/{device_sn}/...` 结构：

| 主题 | 方向 | 说明 |
|---|---|---|
| `thing/product/{device_sn}/state` | 设备 → 平台 | 心跳，默认 5 s，可配 5–30 s；5 个字段全为字符串，`timestamp` 为 13 位毫秒 |
| `thing/product/{device_sn}/property/set` | 平台 → 设备 | 属性下发，一条消息可含多个属性；`tid` 为 UUID v4 |
| `thing/product/{device_sn}/property/set_reply` | 设备 → 平台 | 逐属性回执：`result` 0 成功 / 1 失败 / 2 超时；`timestamp` 为数字 |
| `thing/product/{device_sn}/events` | 设备 → 平台 | 事件：`start_recording` / `end_recording`，`tid` 自动生成 UUID v4 |

`state` 示例：

```json
{"qt":"1","1x":"28.174566","1y":"112.916410","timestamp":"1795767603424","battery":"56"}
```

`property/set` → `set_reply`：

```json
{"tid":"6a7bfe89-...","timestamp":1598411295123,"data":{"fps":20,"resolution":"1280x720"}}
{"tid":"6a7bfe89-...","timestamp":1598411295123,"data":{"fps":{"result":0},"resolution":{"result":0}}}
```

`events`：

```json
{"tid":"42a19f36-...","timestamp":1598411295123,"need_reply":0,"method":"start_recording","data":{}}
```

### 5.2 录像参数控制面（`cx_rec_ctl`）

| 属性 | 范围 | 说明 | 生效时机 |
|---|---|---|---|
| `fps` | 1 ~ 30 | 1080p 时上限 25 | 下次启动录像 |
| `resolution` | `320x180` / `640x360` / `1280x720` / `1920x1080` | 4 档标准分辨率 | 下次启动录像 |
| `bitrate` | 64 ~ 4000 kbps | 整数，编码目标码率 | 下次启动录像 |
| `volume` | 0 ~ 100 | 麦克风采集增益（ALSA `ADC1` / numid 11） | **立即生效** |

参数校验后持久化到 `/mnt/UDISK/rec.conf`，由业务进程读取。实测：4 个合法值各回 `result=0`，4 个非法值各回 `result=1`，`amixer` 确认 `volume` 写入 `ADC1`。

### 5.3 可靠性设计

- **发布队列防死锁**：Paho 同步客户端的消息回调与 `publish()` 在同一个网络线程，回调里直接再 publish 会卡死。实现上回调只入队（PUBQ 深度 64），独立发布线程负责发送；队列满时丢弃心跳而不是阻塞网络线程。
- **单时钟定时**：`CLOCK_MONOTONIC` + `pthread_condattr_setclock`，不足半周期的心跳直接丢弃，避免心跳周期与系统时间调整耦合。
- **断线自恢复**：5 s 重连；重连成功后重新订阅 `property/set`；连接与心跳互不阻塞。
- **可观测**：`-v` 打印收发报文；单次模式（`-1` / `-E`）不自动补发 state，避免重复上报。

### 5.4 实测

| 用例 | 结果 |
|---|---|
| 现场 broker（1883，用户名密码） | ✅ 连接、state、set/set_reply、events 全部通过 |
| 本地 EMQX（11883 明文 / 18883 TLS 自签） | ✅ 双向收发通过 |
| MQTTS（8883，`-k` 跳过校验 / `-c ca.pem` 校验） | ✅ |
| 环回测试（`mqtt/tests/protocol_loopback_test.py`） | ✅ 自动校验字段类型与 tid 回带 |

---

## 6. 录像与照片上传

> 目录：[`http_upload/`](http_upload/) ｜ 说明：[`http_upload/README.md`](http_upload/README.md)

基于 libcurl 的 C 库 `cx_http_upload`（v1.2.0）+ Python 标准库编写的对照服务端 `upload_server.py`，并用 `send_media.sh` 对接真实业务平台。

- **流式 multipart / raw PUT**：边读文件边发，不把文件读入内存；500 MB 视频内存占用恒定。
- **连通性预检** `cx_upload_probe`：用 `CURLOPT_CONNECT_ONLY` 先探测 TCP / TLS 可达，不通直接返回 `-9`，避免传一半失败。
- **多文件** `cx_upload_photos` / `cx_upload_files`：一条表单带多张照片，按扩展名查表填 MIME，支持 `cursor_mime`；支持自定义业务字段 `extra_fields[8]`。
- **返回码**：`0` 成功，`-1` ~ `-10` 分别对应参数、网络、HTTP 状态、TLS、超时等错误。
- **对接平台** `send_media.sh`：按平台约定计算 `token = Base64(Base64(AES-128-ECB(PKCS#5, password)))`，以 `Authorization: <token>`（不加 `Bearer`）和 query string 形式请求 `uploadOrionFlow`；支持表单与原始 PUT 两种模式、失败重试、模拟 / 实测开关。

### 实测性能

| 场景 | 数据 |
|---|---|
| 500 MB 视频 · multipart | 535 MB/s，RSS 31~32 MB 恒定 |
| 500 MB 视频 · raw PUT | 583 MB/s，RSS 31~32 MB 恒定 |
| 20 张 × 3 MB 照片（57 MB） | 0.55 s，104 MB/s，落盘 49 个文件 MD5 全部一致 |
| `send_media.sh` 平台 7 项用例 | 7 / 7 通过（表单与 raw 模式均通过） |

---

## 7. 语音播报

> 目录：[`tts/`](tts/) ｜ 说明：[`tts/readme.md`](tts/readme.md) ｜ 样例：[`tts/samples/`](tts/samples/)

纯 C 的 TTS 流水线（v2.2.0），输出 **AMR-NB MR475**（`#!AMR\n` 头，每 20 ms 帧 13 字节），可直接在板端播放或通过 SIP 传出去：

```
TXT (自动识别 UTF-8 / GB2312 / GBK)
  → 断句（标点 / 换行 / 长度上限）
  → 中英混排分段（中文段落走中文引擎，英文段落走英文引擎）
  → 引擎：edge-tts（在线，音质最好） → espeak-ng（离线） → stub（占位）
  → PCM 8 kHz 重采样 → libtwamr AMR-NB 编码 → .amr
```

- **编码自动探测**：按字节分布判断 UTF-8 / GB2312 / GBK，误判时可用 `--enc` 强制指定，`--detect` 只探测不合成。
- **引擎可插拔**：`cx_tts_engine_set_backend()` 可在板端接入自己的引擎；PC 上通过 `edge_tts_bridge.py` / `espeak-ng` 生成。
- **语速控制**：`--rate` 影响断句时长与重采样后帧数；样例验证 605 / 960 / 1587 帧与预期一致。
- **自测**：`run_test.sh` 覆盖编码探测、断句、混排、语速、AMR 封装。

样例音频（`tts/samples/audio/`，`zh.wav` 及 `.amr` 已入仓）：

| 样例 | 文本 | 时长 |
|---|---|---|
| `zh` | 中文短句 | 17.2 s |
| `en` | 英文短句 | 18.8 s |
| `mixed` | 中英混排 | 28.6 s |
| `zh_fast` | 中文 1.3× | 10.8 s |
| `zh_slow` | 中文 0.8× | 28.5 s |

---

## 8. 开机自动校时

> 文件：[`ntp/ntpsync.sh`](ntp/ntpsync.sh)

板子没有电池 RTC，上电时系统时间是 1970-01-01；TLS 证书校验、日志时间戳、录音文件命名全部依赖准确时间。`ntpsync.sh` 解决这个问题：

- **IP 固化**：直接向 `ntp.aliyun.com` 的固定 IP `203.107.6.88` 发请求，绕开板上没有 `/etc/resolv.conf`（根分区只读）的问题。
- **等默认路由**：没有默认路由时最多等 30 s，避免网络还没起来就失败。
- **双阶段调度**：成功后每 3600 s 复查一次；失败按 5 s 退避重试。
- **看门狗**：`busybox` 没有 `timeout`，用 `sleep N; kill` 子 shell 实现超时，防止 `ntpd` 卡死。
- **单实例**：PID 文件保证 `netup.sh` 与 `run.sh` 重复拉起时只有一个实例。
- **时区**：`export TZ=CST-8`，日志写入 `/mnt/UDISK/ntpsync.log`。

实测：串口上观察系统时间从 `1970-01-01` 跳到 `2026-12-10 16:26 CST`，之后每小时复查正常。

---

## 9. 关键工程问题复盘

| # | 现象 | 定位手段 | 根因 | 修复 |
|---|---|---|---|---|
| 1 | 非主线程调用 baresip 偶发崩溃 / 收不到事件 | gdb + 日志 | `re` 的 epoll fd 是线程私有的，初始化在调用线程而事件循环在另一线程 | 所有 baresip 初始化与调用统一投递到事件循环线程执行 |
| 2 | VENC 编码非原生分辨率时对端黑屏 | 解析码流 NAL 类型（`parse_sps_hex.py` / `analyze_h264.py`） | 缩放路径丢掉了 SPS/PPS | 按协商分辨率**原分辨率直编** + 每帧写入缓存的 SPS/PPS |
| 3 | 前几秒正常，之后黑屏 | 抓 RTP + 统计 NAL | 对端解码器需要周期性参数集 / 丢包后无法恢复 | 每秒 `RequestIDR` 强刷关键帧；每帧带 SPS/PPS |
| 4 | 大画面花屏 / 收不到包 | `udp_sniff.sh` + 网卡统计 | `eth0` MTU 950，RTP 分片超过链路 MTU | 限制 RTP payload ≤ 800 B，调小 FU-A 分片 |
| 5 | AEC 几乎无效果 | `analyze_aec_dump.py` 看 att / dly | 麦克风增益 180 导致削顶 | 降低 `ADC1` 到 123（≈48%） |
| 6 | AEC 约 26 s 后失效 | 调用计数日志 | render / capture 调用次数随时间漂移 | 采集时钟驱动，每采集块固定喂一块参考 |
| 7 | 网络抖动后 AEC 延迟乱跳 | dump 分析 | 参考信号断流后内部计数继续推进 | cap=500 ms FIFO，溢出 flush 重对齐 |
| 8 | MQTT 回调里调 publish 死锁 | 线程栈 | Paho 同步客户端回调与 publish 共用网络线程 | 回调只入队，独立发布线程发送 |
| 9 | 板端无 DNS，MQTT / NTP 解析失败 | `cat /etc/resolv.conf` 不存在 | 根文件系统只读 | NTP 用固定 IP；MQTT broker 用 IP 或在启动脚本里写 hosts 到可写目录 |
| 10 | adb 连接不稳定，部署效率低 | — | adb over USB 在板端偶发掉线 | 改用串口 COM + `nc tar` 推文件（`scripts/push_nc.sh`） |

---

## 10. 性能实测汇总

| 功能 | 指标 | 实测值 | 条件 |
|---|---|---|---|
| SIP 视频 | 帧率 / 码率（本机） | 14.9 fps / 1203 kbps | 720p，H.264 硬编 |
| SIP 视频 | 帧率 / 码率（本机） | 25.0 fps / 2630 kbps | 1080p，H.264 硬编 |
| SIP 视频 | 帧率（公网） | 24.9 fps（30 s 共 750 帧） | 经服务器转发 |
| AEC3 | 回声抑制 att | 14 ~ 22.6 dB | 60 s 连续通话 |
| AEC3 | ERLE | 4.5 ~ 6.2 | 同上 |
| AEC3 | 延迟估计 | 52 ms（稳定） | 同上 |
| MQTT | 心跳周期 | 5 s（5 ~ 30 s 可配） | 明文 / TLS |
| MQTT | 重连 | 5 s 自动重连并重订阅 | — |
| HTTP 上传 | 500 MB multipart | 535 MB/s，RSS 31~32 MB | 本机服务端 |
| HTTP 上传 | 500 MB raw PUT | 583 MB/s，RSS 31~32 MB | 本机服务端 |
| HTTP 上传 | 20 × 3 MB 照片 | 0.55 s，104 MB/s，MD5 全对 | 一次请求 |
| NTP | 校时 | 1970 → 2026-12-10 16:26 CST | 开机自动 |

---

## 11. 仓库结构

```
.
├── README.md                  ← 本文档
├── docs/images/               ← README 配图（真实截图 + 实测数据图）
├── sip/                       ← SIP 通话
│   ├── cx_sip.c / .h          ← baresip 封装：事件循环、注册、呼叫、MESSAGE
│   ├── cx_sip_vneg.c / .h     ← SDP 视频参数协商
│   ├── cx_sip_mpp.c / .h      ← 板端视频源 "mpp"：VI → VENC → RTP
│   ├── cx_sip_vidisp.c        ← PC 端虚拟显示视频源
│   ├── cx_sip_vol.c           ← ALSA mixer 音量控制（线程安全）
│   ├── cx_sip_test.c          ← 命令行测试 / 演示程序
│   ├── Makefile
│   ├── readme.md              ← 该功能的说明与 API
│   ├── docs/                  ← 01 选型对比 / 02 方案设计 / 03 手机联调 / 04 板端出流
│   ├── scripts/               ← 编译、部署、AEC patch、码流分析等脚本
│   ├── tools/board_probe.sh   ← 板端环境探测
│   └── third_party/tarballs/  ← baresip / re 源码包（供离线编译）
├── mqtt/                      ← MQTT 与录像控制
│   ├── cx_mqtt.c / .h         ← MQTT 客户端封装（心跳 / 属性 / 事件 / 重连）
│   ├── cx_rec_ctl.c / .h      ← 录像参数控制面
│   ├── cx_mqtt_test.c         ← 命令行测试程序
│   ├── tests/                 ← Python 环回与协议一致性测试
│   ├── build_paho.sh / build_board.sh
│   ├── README.md
│   └── third_party/paho-mqtt-c/src
├── http_upload/               ← HTTP 上传
│   ├── cx_http_upload.c / .h  ← libcurl 流式上传库
│   ├── upload_server.py       ← 对照服务端（Python 标准库）
│   ├── send_media.sh          ← 对接业务平台脚本
│   ├── upload_mp4.sh / run_test.sh / bootstrap.sh
│   ├── test_media/            ← 示例视频 / 照片
│   └── README.md
├── tts/                       ← 文本转语音
│   ├── cx_tts_file.c / .h     ← 编码探测、断句、混排、调度引擎
│   ├── cx_tts_engine.c / .h   ← 引擎抽象（edge-tts / espeak-ng / stub / 可插拔）
│   ├── cx_amr_enc.c / .h      ← AMR-NB 编码封装
│   ├── cx_tts_txt_test.c
│   ├── samples/               ← 测试文本与样例音频
│   ├── tools/                 ← amr_probe / wav2amr / edge_tts_bridge / 样例生成
│   ├── third_party/libtwamr
│   └── readme.md
└── ntp/ntpsync.sh             ← 开机校时脚本
```

---

## 12. 构建与运行

### 12.1 通用说明

- PC 端构建面向 Linux（Ubuntu 20.04+）；板端构建需要 Tina SDK 提供的 `riscv32-unknown-linux-musl-` 工具链与 V881 的 MPP 头文件 / 库（`AW_MPI_*`）。源码中不包含 SDK 私有头文件，板端编译时由 `--sysroot` 和 `-I` 指向 SDK 路径。
- 各子目录的 `Makefile` 都支持 `make deps` / `make` / `make lib` / `make clean` 等目标，详见对应 README。
- 板端部署脚本位于 `sip/scripts/`：`make_board.sh`、`build_board.sh`、`deploy_board.sh`、`push_nc.sh`（串口 + nc 推文件）、`netup.sh`（联网后自动拉起 NTP）。

### 12.2 SIP

```bash
cd sip
bash scripts/build_baresip.sh              # 首次：编译 baresip 及其模块（装到 third_party/prefix）
make BARESIP_PREFIX=$PWD/third_party/prefix
make BARESIP_PREFIX=$PWD/third_party/prefix deps   # 自检：库与运行时模块
# PC 被叫端（只收不发，不需要摄像头）：
./build/cx_sip_test -s <server>:5060 -u 1004 -p <pass> -v -r -l
# 板端：vipp0 / 720p / 15fps / 800kbps / 只发不收，按键拨号，注册成功后发一条 MESSAGE
./build/cx_sip_test -s <server>:5060 -u 1003 -p <pass> -v \
    -X mpp -Y 0,1280x720,15,800 -S -P sip:1004@<server>:6050 -T "在线"
```

AEC 库编译：`bash sip/scripts/build_webrtc_aec.sh`（含自动拉取 abseil 与打补丁）；板端重新编译：`bash sip/scripts/make_board.sh`。

### 12.3 MQTT

```bash
cd mqtt
bash build_paho.sh        # 可选：编译静态 Paho（主机）
make                      # 生成 cx_mqtt_test
./build/cx_mqtt_test -b tcp://<broker>:1883 -u <user> -P <pass> -d <device_sn> -v
# MQTTS：
./build/cx_mqtt_test -b ssl://<broker>:8883 -u <user> -P <pass> -d <device_sn> -c ca.pem
# 板端：
bash build_board.sh
```

### 12.4 HTTP 上传

```bash
cd http_upload
make
# 一条命令跑完整流程：检查文件 → 必要时 make → 起服务端 → 算 MD5 → 上传 → 比对 MD5
./upload_mp4.sh -f ./test_media/CX-DEV-0001_20261130121000.mp4 -n demo.mp4
bash run_test.sh --size 100    # 一键自测（默认 500 MB，--size 100 更快）
```

### 12.5 TTS

```bash
cd tts
make                                           # 生成 build/cx_tts_txt_test / amr_probe / wav2amr
./build/cx_tts_txt_test samples/zh.txt -v      # 生成 ./zh.amr
./build/cx_tts_txt_test samples/mixed.txt out/mix.amr --wav out/mix.wav
bash run_test.sh                               # 全部通过时退出码为 0
```

### 12.6 NTP

```bash
# 板端
sh /mnt/UDISK/ntpsync.sh &     # 通常由 netup.sh / run.sh 自动拉起
cat /mnt/UDISK/ntpsync.log
```

> 注意：文档中的示例账号、域名、IP、设备 SN 均已替换为占位值（`example.com`、`203.0.113.10`、`DemoPass123!` 等），实际使用时请换成你自己的环境。

---

## 13. 已知限制与后续计划

- **单向视频**：板端不支持 H.265 硬解，当前只做板 → 手机单向视频与双向音频；手机 → 板端视频未启用。
- **re-INVITE 改参数**：通话中再次协商不会更新 VENC 参数，下次呼叫生效。
- **TLS 证书**：MQTT / HTTP 均支持跳过校验或自定义 CA，但板端没有证书过期自动更新机制。
- **AEC 延迟上限**：默认 500 ms 参考 FIFO，超过会出现重对齐瞬态；对端网络极差时可能有短暂残留回声。
- **无电池 RTC**：断电后时间需依赖 NTP，离线状态下文件时间为 1970。
- 计划：把 VENC 参数做成运行时热切换；为 SIP 增加来电自动接听策略配置；TTS 接入板端 NPU 离线引擎。

---

## 14. 第三方组件与许可

| 组件 | 版本 / 位置 | 许可 |
|---|---|---|
| baresip / libre / librem | 4.13，`sip/third_party/tarballs/` | BSD-3-Clause |
| webrtc-audio-processing（AEC3） | 1.3，脚本自动拉取并打补丁 | BSD-3-Clause |
| Eclipse Paho MQTT C | `mqtt/third_party/paho-mqtt-c/` | EPL-2.0 / Apache-2.0 双许可 |
| libcurl（流式上传） | 系统库或自行交叉编译 | curl 许可（MIT/X 类） |
| libtwamr（AMR-NB 编解码） | `tts/third_party/libtwamr/` | 3GPP TS 26.073 参考实现许可 |
| edge-tts / espeak-ng | 仅 PC 端生成样例，运行时不在板端 | GPL-3.0（espeak-ng）/ LGPL；仅作工具调用，不链接 |

本仓库作者编写的代码（`cx_*` 及脚本）采用 MIT 许可，可自由用于学习与评估。

---

## 15. 关于图片与脱敏

**图片分两类，均已明确标注：**

1. **真实照片 / 截图**（`docs/images/real-*.{png,jpg}`）
   - `real-video-call.png`：iPhone PortSIP 客户端的真实通话截图拼图，右上角人物小窗已**像素化打码**。
   - `real-board-top.jpg`、`real-board-camera.jpg`：FoxPi 1 Pro 板卡与摄像头模组实拍。
   - `real-client-video-settings.png`：iPhone PortSIP 高级设置真实截图（720P / 15 fps / 2048 Kbps）。
   - 所有真实图片在入仓前均重新编码，已去除 EXIF / GPS 等元数据。
2. **依据代码与实测日志绘制的工程图 / 数据图**（`arch-overview.png`、`sip-pipeline.png`、`aec-result.png`、`mqtt-protocol.png`）
   - 它们不是界面截图：架构图与链路图用于说明结构，`aec-result.png` 是对板端实测日志的整理。文内均已注明，不会冒充真实截图。

**脱敏范围：**

- 源码与文档中不包含任何真实的公网 / 内网 IP、域名、账号、密码、密钥、设备 SN、公司内部路径；
- 示例值统一为：`example.com`、`203.0.113.10`、`device-user`、`device-pass`、`DemoPass123!`、`REC-2026-0001`、`~/smart-recorder`；
- 第三方源码包保留其原始文件，未做修改；
- 历史调试日志、抓包文件、构建产物、`.xlsx` 内部表格未纳入版本库。

> 如果这个项目对你有帮助，欢迎 Star ⭐；有任何问题可以开 Issue 交流。
