# cx_sip —— SIP 语音/视频通话封装（基于 baresip）

把「注册、呼出、接听、挂断、音视频收发」封装成一组纯 C 接口（`cx_sip.h`），
业务侧不接触 baresip 的模块、事件循环和配置体系。

当前阶段：**Linux PC 上跑通，用手机 Linphone 做对端联调**。
本阶段的主目标是**手机摄像头 → PC 屏幕（单向视频）+ 双向语音**：
PC 用 `-r`（只收不发）起，不需要摄像头，SDP 里 `m=video` 直接报 `recvonly`，
协商失败的概率最低。
板子阶段（V881 + MPP 硬编 H.264）只把视频源换成 `mpp`，接口不变，见 `docs/04-板端出流.md`。
板上还有一条**本地录像**链路，与实时通话**互斥**（共用同一路摄像头，同一时刻只跑一条）。
本期只做实时通话，互斥接口（`cx_cam_acquire/release`）已预留，见 `docs/04-板端出流.md` 2.2 节。

```
cx_sip.h / cx_sip.c     对外接口 + baresip 封装（单例、内部线程、事件回调）
cx_sip_vidisp.c         内建视频后端 cxdump：无桌面时把收到的帧存成 BMP（也是板端接屏的位置）
cx_sip_mpp.c            板端视频源 "mpp"：全志 VI+VENC 硬编 → baresip RTP（PC 构建里是空实现）
cx_sip_mpp.h            上面的接口：cx_mpp_register() / cx_mpp_request_idr()
cx_sip_test.c           命令行联调工具（注册/呼出/接听/挂断）
scripts/build_baresip.sh  一键装 baresip 栈到 third_party/prefix（不需要 root）
scripts/build_board.sh    交叉编译 baresip 到 riscv32/musl（板端用）
scripts/udp_sniff.sh      裸监听 UDP 端口，判断手机的包到底有没有到这台机器
scripts/deploy_board.sh   把编好的程序和库推到板子，并生成板上的 run.sh
scripts/netup.sh          板子上跑：拉起 eth0 + DHCP（根分区只读，只能手动跑）
docs/01-选型对比.md      为什么是 baresip（含 5 种方案对比、H.265 分析）
docs/02-方案设计.md      板端架构：H.265 单向推流、VENC 对接、里程碑
docs/03-手机联调.md      手机 App 选择、网络、配置步骤、验收清单、排错表
docs/04-板端出流.md      板端：选哪个 MPP sample、怎么和本库结合、交叉编译与上板步骤
```

## 快速开始

```bash
# ① 依赖 + 编 baresip（装到 third_party/prefix，不动系统目录）
#    有 sudo 就 apt；没有 sudo 见下面「没有 root 权限」一节
sudo apt install -y build-essential cmake git pkg-config \
    libasound2-dev libavcodec-dev libavutil-dev libswscale-dev libswresample-dev \
    libavformat-dev libavfilter-dev libavdevice-dev libpostproc-dev \
    libv4l-dev libx11-dev libxext-dev libssl-dev
bash scripts/build_baresip.sh

# ② 编本库
make BARESIP_PREFIX=$PWD/third_party/prefix
make BARESIP_PREFIX=$PWD/third_party/prefix deps    # 自检：库和模块都在不在

# ③ 环境自检（声卡 / DISPLAY / 5060 端口 / H.264 解码器）
bash scripts/pc_check.sh <手机IP>

# ④ 被叫端：收手机推过来的视频，PC 只看不发（不需要摄像头）
./build/cx_sip_test -s 192.168.1.100:5060 -u cx -p secret -v -r -l
```

手机端装 **Linphone**，加一个"假账号"（Domain 填手机自己的 IP，Register 关闭），
拨 `sip:cx@192.168.1.100:5060`。详细步骤见 `docs/03-手机联调.md`。

> 运行时模块（`cx_sip.c` 里加载，缺一个都影响通话）：
> `g711` 音频编解码 · `auconv`+`auresamp` 采样格式/重采样 · `alsa` 声卡 ·
> `avcodec` H.264 编解码（开视频时）· `v4l2` 摄像头（要发视频时）· `x11` 显示（要收视频时）。
> `g711` 最容易漏：不加载它，SDP 的 `m=audio` 一个 payload 都带不出来，手机会直接被 488 拒掉。

## 没有 root 权限（`xxx 不是 sudoers 文件`）

不用找管理员也能编。依赖用 `apt-get download` + `dpkg -x` 解到本地 sysroot，不碰系统目录：

```bash
bash scripts/deps_noroot.sh --check   # 先看缺什么
MIRROR="https://mirrors.aliyun.com https://mirrors.tuna.tsinghua.edu.cn" \
    bash scripts/deps_noroot.sh       # 补到 third_party/sysroot，生成 env.sh
source third_party/env.sh             # 每个新终端都要 source
bash scripts/build_baresip.sh
```

`env.sh` 只设置 `PATH / PKG_CONFIG_PATH / CFLAGS / LDFLAGS`。
sysroot 里每个 `.pc` 的 `prefix=` 都被改写成 `third_party/sysroot/usr` 的绝对路径，
所以**不需要**设 `PKG_CONFIG_SYSROOT_DIR` —— 设了反而会把系统自带的 x11/openssl 也
重定向进 sysroot，报找不到 `Xlib.h`。

> 三个前提：
> - `cmake` 是二进制，不能解包到 sysroot 用。脚本会优先找系统里和 SDK 里的现成的，
>   找不到就下 CMake 官方 `linux-x86_64.tar.gz` 解到 `~/opt`（也不需要 root）；
> - `apt-get download` 不需要 root，但需要 apt 包索引存在
>   （`/var/lib/apt/lists/` 里有 `*_Packages`）；索引空的话得让管理员跑一次 `sudo apt update`（只是更新索引，不装东西）；
> - `arecord / aplay / ss / ffmpeg` 这类命令是二进制，解包到 sysroot 不好用，
>   缺的话还是要管理员装（`alsa-utils iproute2 ffmpeg`）。

## 接口

```c
int  cx_sip_init(const cx_sip_cfg_t *cfg, cx_sip_event_cb cb, void *user);
int  cx_sip_register(void);      /* 异步，结果走事件 */
int  cx_sip_call(const char *uri);
int  cx_sip_answer(void);
int  cx_sip_hangup(void);
int  cx_sip_close(void);

int  cx_sip_is_registered(void);
int  cx_sip_in_call(void);
const char *cx_sip_last_error(void);

/* 板端预留 */
int  cx_sip_video_push(const void *nal_annexb, size_t len, int is_key, uint32_t pts_ms);
void cx_sip_request_idr(void);

/* 板端按键主动呼叫（cfg.dial_uri 配默认被叫） */
int  cx_sip_dial_default(void);   /* 拨 cfg.dial_uri */
int  cx_sip_toggle_call(void);    /* 一键三态：空闲=拨号 / 来电=接听 / 通话中=挂断 */

/* 即时消息 SIP MESSAGE (RFC 3428)，不建立通话 */
int  cx_sip_set_msg_cb(cx_sip_msg_cb cb, void *user);   /* 收：from/ctype/body */
int  cx_sip_message_send(const char *uri, const char *text);  /* 发，uri=NULL 用 dial_uri */

/* 音量（板载 codec，走 ALSA mixer；0~100 百分比，100% = 硬件最大） */
int  cx_sip_spk_vol_percent(void);
int  cx_sip_spk_vol_set_percent(int pct);
int  cx_sip_spk_vol_bump(int delta_pct);   /* 实体按键"音量+/-"用这个 */
int  cx_sip_mic_vol_percent(void);
int  cx_sip_mic_vol_set_percent(int pct);
int  cx_sip_mic_vol_bump(int delta_pct);
```

按键呼叫的两个入口（效果完全一致）：

```c
/* 1) 同进程：按键线程 / 回调里直接调，非阻塞，内部转投到事件循环 */
cx_sip_toggle_call();

/* 2) 异进程：GPIO 脚本、按键守护进程 shell 里一行就够 */
kill -USR1 $(pidof cx_sip_test)
```

`cfg.dial_uri` 配 `sip:1004@203.0.113.10:6050` 这种完整 URI；不配则按键只做接听/挂断。
`cfg.dial_need_reg = 1` 时未注册成功不发 INVITE（走 Asterisk 建议开，否则会收到 403/404，
现场表现为"按了没反应"）。

## 即时消息

SIP MESSAGE（RFC 3428），走同一条注册通道，不建立通话，也不影响正在通话的媒体：

```c
cx_sip_set_msg_cb(on_msg, NULL);          /* 收 */
cx_sip_message_send(NULL, "你好");         /* 发；NULL = 发给 cfg.dial_uri */
cx_sip_message_send("sip:1004@203.0.113.10:6050", "任意文本");
cx_sip_message_send_ctype(NULL, "{\"k\":1}", "application/json");  /* 指定类型 */

static void on_msg(const char *from, const char *ctype,
                   const char *body, void *user)
{
    /* 在事件循环线程上，别阻塞；body 最长 CX_SIP_MSG_MAX(2048) */
}
```

正文按 UTF-8 发送，默认 `Content-Type: text/plain`。收到消息时事件回调里也会来一条
`CX_SIP_EV_MESSAGE`（detail = 正文），只用事件、不关心发送者的应用可以不设 msg_cb。
baresip 4.x 的 message 已内置进 libbaresip，不需要加载 `message.so` 模块。

**Content-Type 只能是 `text/plain`**（现场实测过，别当理论看）：

| 发的类型 | Asterisk 23 (res_pjsip) 的响应 | 结果 |
|---|---|---|
| `text/plain` | `202 Accepted` | 正常投递到手机 |
| `application/json` | **`415 Unsupported Media Type`** | 消息直接死在服务器，手机啥也收不到 |

所以「心跳用 JSON」指的是**正文是 JSON**，不是 Content-Type 改成 application/json。
正文里已经有 `"type":"heartbeat"`，对端按这个字段分流即可，不需要靠 MIME 类型区分。
中英文混排没问题（UTF-8 原样透传，实测手机显示正常）。

留了口子：`cx_sip_message_send_ctype(uri, text, "application/json")` 和
`CX_MSG_CTYPE` 环境变量都还在，只在绕开 Asterisk 直连、或换支持 application/json
的服务器时用。`Accept` 跟着类型走（`text/*` → `text/plain`，其它 → `*/*`）。
收方向不挑类型：任何 Content-Type 都会进 `on_msg`，`ctype` 原样给出来（日志里
`收到消息 from=... type=...` 就是它），应用自己按需解析。

命令行联调：`msg <文本>`；结果看日志里的 `收到消息 from=... type=...`。

音量接口自带锁，任何线程随时可调（待机、通话中都行），不经过 baresip 事件循环。
控件名不是硬编码：默认找 `DACL` / `ADC1`，可用 `CX_MIXER_DEV`、`CX_SPK_CTRL`、
`CX_SPK_NUMID`、`CX_MIC_CTRL`、`CX_MIC_NUMID` 覆盖（全志 V861 上是 numid 10 / 11）。
没链 libasound 的构建里这些接口返回 `CX_SIP_ERR_UNSUP`。

## 视频参数协商（对端要多大的画面，板子就给多大）

以前分辨率/帧率/码率是启动参数写死的（`-g 1920x1080 -f 25 -b 2500` 和 `-Y` 的第四段），
对端 SDP 里说什么都没用。现在默认**按对端的 SDP 来**，但一定收敛到本机范围：

| 要什么 | 从对端 SDP 哪儿读 | 备注 |
|---|---|---|
| 分辨率 | `a=imageattr:<pt>` 的 `recv` 集合（RFC 6236） | 支持 `[x=1280,y=720]` 和 `[x=[320:1920],y=[240:1080]]`；只认 `recv`（那是"对端能收什么"），`send` 是它自己要发的尺寸，与我们无关 |
| 分辨率（兜底） | H.264 fmtp 的 `max-fs`（RFC 6184） | 很多客户端不写 imageattr，但会写 `max-fs=3600`（=720p）；按宏块换算成阶梯上放得下的最大一档 |
| 帧率 | `a=framerate`（RFC 4566） | `a=framerate:15` 这种 |
| 帧率（上限） | fmtp 的 `max-mbps` | 按本帧宏块数折算成帧率上限 |
| 码率 | `b=AS`（kbit/s）或 `b=TIAS`（bit/s） | `AS` 含 RTP/IP 开销，编码目标取九成 |
| 全部三项（自有端） | `a=x-cx-video:1280x720@15/1200` | 自研 PC/手机端加这一行就能精确点名，优先级最高；标准客户端不会发，发了也不影响别人 |

**范围**（SDP 只是"意向"，最终由本机决定，绝不会被 `x=10000` 带跑）：

| 项 | 默认范围 | 说明 |
|---|---|---|
| 分辨率 | 320x180 ~ 1920x1080 | 吸附到标准阶梯：1080p / 720p / 576p / 540p / 450p / 480p / 360p / 270p / 240p / 180p |
| 帧率 | 1 ~ 30 | 1080p 另外压到 25（板子现行能力） |
| 码率 | 64 ~ 4000 kbps | |

范围可以用环境变量改，不用重编：`CX_VID_MIN_SIZE=320x180`、`CX_VID_MAX_SIZE=1280x720`、
`CX_VID_MIN_FPS`、`CX_VID_MAX_FPS`、`CX_VID_MIN_KBPS`、`CX_VID_MAX_KBPS`。
应用层也可以直接填 `cx_sip_cfg_t` 里的 `video_min_w/h`、`video_max_w/h`、`video_min_fps`、
`video_max_fps`、`video_min_kbps`、`video_max_kbps`（非 0 生效，优先于环境变量）。

对端什么都没说 = 用 `video_w/h/fps/kbps` 的默认值，也就是**老行为，零回归**。
想彻底退回"只认写死参数"：`cfg.video_fixed = 1` 或环境变量 `CX_VID_FIXED=1`。

日志里能看到完整决策过程，两行一对：

```
cx_sip: 视频协商[offer] 对端: 1280x720@15.0/1200kbps (imageattr=有 framerate=15 b=AS=1333 b=TIAS=0 max-mbps=0)
cx_sip: 视频协商[offer] 结果: 1280x720@15/1200 来源=对端 imageattr (默认 1920x1080@25/2500, 范围 320x180..1920x1080 @1..30 / 64..4000)
cxmpp: 采用协商参数 1280x720@15fps 1200kbps (来源: 对端 imageattr)
```

事件回调里也会来一条 `CX_SIP_EV_VIDEO_NEGO`，detail 是最终值 `1280x720@15/1200`，
现场不用翻日志也能知道这次通话用了什么参数。心跳 JSON 里额外有 `"vset":"1280x720@15/1200"`
（协商值）和 `frames/fps/kbps`（实测值），两者对不上就说明编码器没吃进去。

联调技巧：对端不会发 `imageattr` 时，用 `CX_VID_REQ="1280x720@15/1200"` 假装它提了这个要求，
把"解析 → 收敛 → VENC → RTP"整条链路先验证一遍，再去看对端到底发了什么。
想看对端到底发了什么：`CX_VID_SDP_DUMP=1`，会把视频 m-line 的所有 `a=` 原样打进日志。
如果加了 `imageattr` 反而让某个老客户端闹脾气，`CX_VID_NO_IMAGEATTR=1` 只关"上报"，
解析和对端请求的采纳照旧。

注意两件事：

1. **参数在通话建立时定死**，通话中 re-INVITE 改分辨率/帧率要挂断重拨才生效
   （VENC 通道是 `CreateChn` 时定参的，运行中改不了）。日志会明确打 `需挂断重拨才生效`。
2. 板子的编码尺寸不能超过采集尺寸（VENC 只能缩不能放）。采集按 `-Y` 的第二段来，
   默认 1920x1080；对端要 1080p 时正好相等，要更大就会被降到采集值并打 warning。

事件：`REGISTERING / REGISTERED / REGISTER_FAIL / UNREGISTERED / INCOMING /
RINGING / ESTABLISHED / CLOSED / ERROR / SHUTDOWN / MESSAGE / VIDEO_NEGO`。

三条设计约定：

1. **单例**：baresip 的配置本身是全局的，一个进程只能 init 一次；
2. **回调里别阻塞**：事件跑在 baresip 的事件循环线程上，sleep/大 IO 会卡住媒体；
3. **回调里可以调 API**：内部会判断当前线程，已经在循环线程就直接执行，不会死锁。

## 已知限制（都是有意为之，不是 bug）

| 限制 | 原因 | 什么时候解决 |
|---|---|---|
| PC 阶段视频只能是 H.264 | 手机软电话都不支持 SIP 里的 H.265 | 板端换自定义 vidcodec 后支持 H.265 |
| `cx_sip_video_push()` 返回 `ERR_UNSUP` | PC 阶段视频由 baresip 的 v4l2+avcodec 自己采编 | 板端接 VENC 时实现 |
| `local_port` 不生效 | baresip 4.x 的监听端口没走 API 暴露 | 需要时改 baresip 配置文件 |
| 密码不能含 `;` 或 `@` | baresip 的 AOR 是 `;` 分隔的字符串语法 | 换简单密码，或改用配置模板 |
| 没有 STUN/TURN | 先跑通局域网，减少变量 | 跨网络时加 `medianat=stun` |

## 首次编译提示

这套代码按 **baresip 4.13** 的头文件逐行对齐（`baresip_init`、`bevent_register`、
`ua_connect`、`module_load(path, name)` 等），但本机是 Windows、没有 Linux 工具链，
**没有做过实机编译**。首次 `make` 若有签名不符，报错基本集中在 `cx_sip.c` 的
`apply_config()` 和 `bevent_handler()` 两处，改起来是几行的事。

## 板端路线

见 `docs/02-方案设计.md`。一句话：`v4l2 + avcodec` → `dummy vidsrc + v881_venc`，
业务代码一行不改。
