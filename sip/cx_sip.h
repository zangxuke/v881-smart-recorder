/**
 * @file    cx_sip.h
 * @brief   SIP 语音/视频通话封装 (基于 baresip), 纯 C, Linux.
 *
 * 能力:
 *   - 注册 / 呼叫 / 接听 / 挂断 / 来电事件, 全部走一个回调, 业务侧不碰 baresip 内部;
 *   - 音频双向 (G.711 起步), 视频双向 (H.264, PC 上有摄像头即可);
 *   - 线程模型封在库内: 调用方在自己的线程里调 API 即可, 不需要懂 re/baresip 的事件循环;
 *   - 支持点对点直呼 (无 SIP 服务器), 方便和手机软电话联调。
 *
 * 依赖:
 *   - baresip 4.x (libre, 4.x 起 rem 已并入 re), BSD-3;
 *   - 运行时模块: alsa + g711 + auconv + auresamp (音频必需),
 *     avcodec + v4l2 + x11 (开视频时), webrtc_aec (可选);
 *   - 构建见 scripts/build_baresip.sh, 联调见 docs/03-手机联调.md。
 *
 * 最简用法:
 *      cx_sip_cfg_t cfg = {0};
 *      cfg.server = "192.168.1.100:5060";
 *      cfg.user   = "cx";
 *      cfg.pass   = "secret";
 *      cfg.video  = 1;
 *      cx_sip_init(&cfg, on_ev, NULL);
 *      cx_sip_register();
 *      cx_sip_call("sip:alice@192.168.1.50:5060");
 *
 * 注意:
 *   1. 本库是单例 (baresip 的配置本身是全局的), 一个进程只能 init 一次;
 *   2. 事件回调运行在 baresip 的事件循环线程上, 里面不要做阻塞操作
 *      (sleep / 大文件 IO / 网络等待), 否则会卡住媒体收发;
 *   3. 回调里可以安全地调本文件的任何 API (内部会判断线程并转投)。
 */

#ifndef CX_SIP_H
#define CX_SIP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CX_SIP_VERSION "0.1.0"

/* ------------------------------------------------------------------ */
/* 返回码 (0 = 成功, 负数 = 失败)                                       */
/* ------------------------------------------------------------------ */
#define CX_SIP_OK            0
#define CX_SIP_ERR_PARAM   (-1)   /* 入参非法: 缺 server/user, 端口越界 */
#define CX_SIP_ERR_STATE   (-2)   /* 状态不对: 未 init / 已 init / 不在通话中 */
#define CX_SIP_ERR_MEM     (-3)   /* 内存不足 */
#define CX_SIP_ERR_INIT    (-4)   /* libre/baresip 初始化失败 */
#define CX_SIP_ERR_UA      (-5)   /* 账号创建失败 (AOR 拼错/认证参数非法) */
#define CX_SIP_ERR_THREAD  (-6)   /* 事件循环线程起不来 */
#define CX_SIP_ERR_NOREG   (-7)   /* 还没注册成功, 不能呼出 */
#define CX_SIP_ERR_BUSY    (-8)   /* 已有通话在进行 */
#define CX_SIP_ERR_MODULE  (-9)   /* 必需模块加载失败 (alsa / avcodec) */
#define CX_SIP_ERR_NOCALL  (-10)  /* 当前没有通话可操作 */
#define CX_SIP_ERR_UNSUP   (-11)  /* 该能力在本构建里未启用 (如板端自定义编码) */

/* ------------------------------------------------------------------ */
/* 事件                                                               */
/* ------------------------------------------------------------------ */
typedef enum {
    CX_SIP_EV_REGISTERING = 0,  /* 正在注册 */
    CX_SIP_EV_REGISTERED,       /* 注册成功, 可以呼出 */
    CX_SIP_EV_REGISTER_FAIL,    /* 注册失败, detail = 原因 (401/超时/网络不可达) */
    CX_SIP_EV_UNREGISTERED,     /* 已注销 */
    CX_SIP_EV_INCOMING,         /* 来电, detail = 对端 URI, 此时调 cx_sip_answer() */
    CX_SIP_EV_RINGING,          /* 对方振铃 (呼出方向) */
    CX_SIP_EV_ESTABLISHED,      /* 通话建立, detail = 对端 URI, 音频/视频开始流动 */
    CX_SIP_EV_CLOSED,           /* 通话结束, detail = 挂断原因 (可能为空) */
    CX_SIP_EV_ERROR,            /* 运行期错误, detail = 描述 (常见: 音频设备打不开) */
    CX_SIP_EV_SHUTDOWN,         /* 事件循环已退出, 之后 API 只剩 cx_sip_close() */
    CX_SIP_EV_MESSAGE,          /* 收到 SIP MESSAGE, detail = 正文; 发送者见消息回调 */
    CX_SIP_EV_VIDEO_NEGO        /* 视频参数协商完成, detail = "1280x720@15/1200"
                                 * (宽x高@帧率/码率kbps), 最终生效值 */
} cx_sip_event_t;

/**
 * 事件回调.
 * @param ev      事件类型
 * @param detail  事件附带文本, 可为 NULL; 生命周期只在本次回调内, 需要就自己拷走
 * @param user    cx_sip_init() 传进来的指针
 */
typedef void (*cx_sip_event_cb)(cx_sip_event_t ev, const char *detail, void *user);

/** 单条 SIP 消息正文的最大长度 (超出截断); SIP MESSAGE 本来就是短消息 */
#define CX_SIP_MSG_MAX 2048

/**
 * 收到 SIP MESSAGE 的回调 (RFC 3428 即时消息, 不建立通话)。
 * 运行在 baresip 事件循环线程上, 不要在里面做阻塞操作。
 * @param from  发送者 URI, 如 "sip:1004@203.0.113.10"; 可能为空串
 * @param ctype Content-Type, 如 "text/plain"; 可能为空串
 * @param body  正文 (UTF-8), 最长 CX_SIP_MSG_MAX
 * @param user  cx_sip_set_msg_cb() 传进来的指针
 */
typedef void (*cx_sip_msg_cb)(const char *from, const char *ctype,
                              const char *body, void *user);

/**
 * 心跳报文的"附加字段"回调 (可选).
 *
 * 库自己会写基础字段 (设备号/时间戳/uptime/注册状态/通话状态/音量),
 * 应用层想再塞点自己的东西 (视频帧数、GPS、电量、温度…) 就挂这个回调,
 * 直接把 JSON 片段写进 buf, 注意**要以逗号开头**:
 *
 *      static int hb_extra(char *buf, size_t len, void *user)
 *      {
 *          return snprintf(buf, len, ",\"frames\":%u,\"fps\":%.1f", n, fps);
 *      }
 *
 * 运行在心跳线程上 (不是事件循环线程), 不要在里面做阻塞操作。
 * @return 写入的字节数 (不含结尾 0); 返回负数表示本轮不加字段
 */
typedef int (*cx_sip_hb_extra_cb)(char *buf, size_t len, void *user);

/* ------------------------------------------------------------------ */
/* 配置                                                               */
/* ------------------------------------------------------------------ */

/* 视频方向: 决定 SDP 里 m=video 的 a= 行 */
typedef enum {
    CX_SIP_VDIR_SENDRECV = 0,  /* 双向 (默认) */
    CX_SIP_VDIR_SENDONLY,      /* 只发不收: 板端安全帽用 */
    CX_SIP_VDIR_RECVONLY       /* 只收不发: PC 没摄像头时, 只看对方 */
} cx_sip_video_dir_t;

typedef struct {
    /* ---- 账号 (server/user 必填) ---- */
    const char *server;        /* "192.168.1.100:5060" 或 "sip.example.com"; 不带端口默认 5060 */
    const char *user;          /* 认证用户名, 也是 AOR 的 user 部分 */
    const char *pass;          /* 密码; 点对点不收认证时可以留 NULL */
    const char *transport;     /* "udp" (默认) / "tcp" */
    unsigned    local_port;    /* 本地 SIP 监听端口, 0 = 用 server 里的端口(缺省 5060) */

    /* ---- 音频 ---- */
    const char *audio_src_dev; /* ALSA 采集设备, NULL = "default" */
    const char *audio_play_dev;/* ALSA 播放设备, NULL = "default" */
    int         aec;           /* 1 = 加载 webrtc_aec 做回声消除 (对讲建议开) */

    /* ---- 视频 (video = 0 时以下全部忽略) ---- */
    int         video;         /* 0/1 */
    unsigned    video_w;       /* 0 = 640 */
    unsigned    video_h;       /* 0 = 480 */
    double      video_fps;     /* 0 = 25 */
    unsigned    video_kbps;    /* 0 = 800 */
    const char *video_src;     /* "v4l2" (默认) / "mpp" (板端全志 VI+VENC 硬编) */
    const char *video_src_dev; /* v4l2: NULL = /dev/video0
                                * mpp : "<vipp>[,<宽x高>[,<fps>[,<kbps>]]]"
                                *       例 "0,1280x720,15,768" */
    const char *video_disp;    /* "x11" (默认) / "cxdump" (存 BMP) / "" (不显示) */
    const char *video_disp_dev;/* 显示后端的设备参数:
                                *   x11    —— 忽略
                                *   cxdump —— 存帧目录, NULL = /tmp/cx_sip_frames
                                * 板端接屏后由我们自己的后端解释 */
    const char *video_codec;   /* 期望编码 "h264" (默认) / "h265"; 见下方说明 */
    int         video_dir;     /* cx_sip_video_dir_t; 0 = 双向 */

    /* ---- 视频参数协商 (对端 SDP 说要多大的画面就给多大的) ---- */
    /* 默认开启: 每次通话从对端 SDP 读分辨率/帧率/码率, 收敛到下面的范围后
     * 交给编码器。对端什么都没说时用上面的 video_w/h/fps/kbps 默认值。
     * 具体读哪些 SDP 属性见 cx_sip_vneg.h。 */
    int         video_fixed;   /* 1 = 不协商, 永远用写死的参数 (老行为);
                                * 0 = 协商 (默认)。环境变量 CX_VID_FIXED=1 同效 */
    unsigned    video_min_w;   /* 协商下限; 0 = 内置默认 320 */
    unsigned    video_min_h;   /*                    内置默认 180 */
    unsigned    video_max_w;   /* 协商上限; 0 = 内置默认 1920 */
    unsigned    video_max_h;   /*                    内置默认 1080 */
    double      video_min_fps; /* 0 = 内置默认 1 */
    double      video_max_fps; /* 0 = 内置默认 30 (1080p 另外压到 25) */
    unsigned    video_min_kbps;/* 0 = 内置默认 64 */
    unsigned    video_max_kbps;/* 0 = 内置默认 4000 */

    /* ---- 行为 ---- */
    int         catchall;      /* 1 = 接听任何打到本机的来电 (点对点测试必需) */
    int         auto_answer;   /* 1 = 来电自动接听 (无人值守/安全帽场景) */
    int         run_in_caller; /* 1 = 库不建线程, 由调用方自己调 cx_sip_run() 阻塞 */
    int         serve_register;/* 1 = 本机冒充注册服务器, 对 REGISTER 回 200 OK;
                                *     手机软电话(PortSIP UC 等)不发注册成功就不让拨号,
                                *     点对点联调基本都要开。不做鉴权, 勿用于公网 */
    int         trace_sip;     /* 1 = 打印每一条 SIP 收发报文的首行 (排错用) */
    const char *module_path;   /* baresip 模块目录, NULL = 编译时默认 (MOD_PATH) */

    /* ---- 按键呼叫 (板端"呼叫键") ---- */
    const char *dial_uri;      /* 按键直接拨的默认目标, 例 "sip:1004@203.0.113.10:6050";
                                * NULL = 按键不拨号, 只能靠 cx_sip_call() 显式指定 */
    int         dial_need_reg; /* 1 = 未注册成功时拒绝呼出. 走 Asterisk 这类服务器时
                                * 建议开: 否则网络还没通就按键, INVITE 会被 403/404
                                * 拒掉, 现场表现为"按了没反应"; 点对点直呼可留 0 */

    /* ---- 心跳 (定时给对端发一条 JSON 状态报文) ---- */
    int         hb_sec;        /* 间隔秒数; <= 0 = 不启用 (默认). 环境变量 CX_HB_SEC 可覆盖 */
    const char *hb_uri;        /* 心跳目标; NULL = 用 dial_uri. 环境变量 CX_HB_URI 可覆盖 */
} cx_sip_cfg_t;

/*
 * video_codec 说明:
 *   PC 联调阶段, 编码由 baresip 的 avcodec 模块按 SDP 协商决定, 本字段只是
 *   "期望值", 不会强制生效 —— 手机端 Linphone 只支持 H.264/VP8, 所以实测
 *   一定协商成 H.264。
 *   板子阶段换成自定义 vidcodec 模块 (VENC 硬编 + RFC 7798) 后, 这个字段
 *   才由模块读取, 决定 SDP 里报 H264 还是 H265。
 */

/* ------------------------------------------------------------------ */
/* 生命周期                                                           */
/* ------------------------------------------------------------------ */

/**
 * 初始化并启动 (默认会在内部起一个线程跑 baresip 事件循环).
 * @return CX_SIP_OK 或错误码; 失败时用 cx_sip_last_error() 取原因
 */
int cx_sip_init(const cx_sip_cfg_t *cfg, cx_sip_event_cb cb, void *user);

/**
 * run_in_caller = 1 时用它: 在当前线程跑事件循环, 阻塞到 cx_sip_close()/cx_sip_cancel().
 * 普通用法不需要调用。
 */
int cx_sip_run(void);

/** 请求事件循环退出 (可在任何线程调, 非阻塞) */
void cx_sip_cancel(void);

/** 关闭并释放. 幂等; 内部会先挂断通话、注销、停线程再清 baresip */
int cx_sip_close(void);

/* ------------------------------------------------------------------ */
/* 通话控制                                                           */
/* ------------------------------------------------------------------ */

/** 发起注册 (异步, 结果走 CX_SIP_EV_REGISTERED / REGISTER_FAIL) */
int cx_sip_register(void);

/** 注销 */
int cx_sip_unregister(void);

/** 呼出; uri 形如 "sip:alice@192.168.1.50:5060" 或 "sip:alice@example.com" */
int cx_sip_call(const char *uri);

/**
 * 用 cfg.dial_uri 呼出 —— 给板端"呼叫键"用, 应用层不需要自己拼 URI.
 * 未配置 dial_uri 返回 CX_SIP_ERR_PARAM; dial_need_reg=1 且未注册返回 CX_SIP_ERR_NOREG。
 */
int cx_sip_dial_default(void);

/**
 * 一个键搞定三态, 按键回调里直接调它 (任意线程, 非阻塞):
 *   通话中       -> 挂断
 *   来电铃响中   -> 接听
 *   空闲         -> 呼 cfg.dial_uri
 * 返回码同 cx_sip_call(); 事件照常从回调走。
 */
int cx_sip_toggle_call(void);

/* ------------------------------------------------------------------ */
/* 即时消息 (SIP MESSAGE, RFC 3428)                                   */
/* ------------------------------------------------------------------ */

/**
 * 设置收消息回调 (在 cx_sip_init() 之后调; 传 NULL 取消).
 * 同时也会往事件回调里发一个 CX_SIP_EV_MESSAGE, detail 是正文 ——
 * 只用事件、不需要发送者 URI 的应用可以不设这个回调。
 */
int cx_sip_set_msg_cb(cx_sip_msg_cb cb, void *user);

/**
 * 发一条 SIP MESSAGE (纯文本, UTF-8), Content-Type 默认 "text/plain"。
 * 非阻塞: 投递到事件循环线程, 发送结果由协议栈自己重传/超时处理。
 * @param uri  目标, 形如 "sip:1004@203.0.113.10:6050"; NULL 或 "" = 用 cfg.dial_uri
 * @param text 正文; 空串返回 CX_SIP_ERR_PARAM
 */
int cx_sip_message_send(const char *uri, const char *text);

/**
 * 同上, 但显式指定 Content-Type。
 *
 * 先说结论: **走 Asterisk 时不要用这个**, 保持默认 text/plain。
 * 实测 Asterisk 23 (res_pjsip) 对 MESSAGE 只放行 text/plain, 报
 * "application/json" 会被回 415 Unsupported Media Type, 消息死在服务器,
 * 手机侧什么也收不到。心跳的 JSON 靠正文里的 "type" 字段区分, 不靠类型。
 *
 * 留着这个接口是为了两种情况:
 *   1. 点对点直连 (不经过服务器), 对端就是自己的程序;
 *   2. 以后换成不挑类型的 SIP 服务器。
 *
 * @param ctype Content-Type; NULL 或 "" = 退回 cx_sip_message_send() 的默认行为
 *              (环境变量 CX_MSG_CTYPE, 再不然 "text/plain")
 */
int cx_sip_message_send_ctype(const char *uri, const char *text,
                              const char *ctype);

/* ------------------------------------------------------------------ */
/* 心跳 (定时给对端发一条 JSON 状态报文)                                */
/* ------------------------------------------------------------------ */
/*
 * 报文长这样 (单行 UTF-8, 走 SIP MESSAGE, Content-Type: text/plain):
 *
 * 为什么不是 application/json: 实测 Asterisk 23 (res_pjsip) 只放行
 * text/plain 的 MESSAGE, 报 application/json 会直接回 415 Unsupported
 * Media Type, 消息到不了手机。正文本身是合法 JSON, 对端按正文里的
 * "type" 分流就行, 类型字段不用改。只有直连或换服务器时才用 CX_HB_CTYPE。
 *
 *   {"type":"heartbeat","ver":1,"dev":"1003","ts":1764814211,
 *    "time":"2026-12-04 10:10:11","uptime":3600,
 *    "reg":1,"call":0,"spk":50,"mic":48[,"frames":1234,...]}
 *
 *   type   固定 "heartbeat", 方便对端过滤
 *   ver    报文版本, 以后加字段不改 type
 *   dev    本机 SIP 用户名
 *   ts     Unix 秒 (UTC), 对端别用时区猜
 *   time   本机本地时间, 给人看的
 *   uptime 程序运行秒数
 *   reg    1 = 已注册; call 1 = 通话中
 *   spk/mic 喇叭/麦克风音量百分比, -1 = 读不到
 *   之后是 cx_sip_set_hb_extra() 追加的字段
 *
 * 未注册成功、或没有目标号码时本轮跳过 (不攒积压、不补发)。
 * 发送结果由协议栈负责重传/超时, 这里不等待, 不影响媒体线程。
 *
 * Content-Type 取值: 环境变量 CX_HB_CTYPE > CX_MSG_CTYPE > "text/plain"。
 * 默认就是 text/plain (Asterisk 只认这个), 除非直连才需要改。
 */

/**
 * 启动心跳 (0 或负数 = 不启动; 间隔小于 5 秒会被夹到 5)。
 * cfg.hb_sec > 0 时 cx_sip_init() 已自动调用, 一般不用手动调。
 * @param interval_sec 间隔秒
 * @param uri          目标; NULL/"" = 用 cfg.hb_uri, 再退回 cfg.dial_uri
 */
int cx_sip_heartbeat_start(int interval_sec, const char *uri);

/** 停止心跳 (幂等; cx_sip_close() 会自动调) */
int cx_sip_heartbeat_stop(void);

/** 1 = 心跳在跑 */
int cx_sip_heartbeat_active(void);

/** 注册"附加字段"回调; 传 NULL 取消。见 cx_sip_hb_extra_cb 说明 */
void cx_sip_set_hb_extra(cx_sip_hb_extra_cb cb, void *user);

/** 接听来电 (收到 CX_SIP_EV_INCOMING 后调) */
int cx_sip_answer(void);

/** 挂断当前通话 */
int cx_sip_hangup(void);

/** 查询状态: 1 = 已注册 / 在通话 */
int cx_sip_is_registered(void);
int cx_sip_in_call(void);

/** 最近一次错误的原因文本 (静态缓冲区, 不要 free) */
const char *cx_sip_last_error(void);

/**
 * 实际生效的视频显示后端名.
 * 可能与你配置的不同: 没有 DISPLAY 时 x11 会被自动降级成 cxdump 或空串.
 * @return 后端名; 空串表示"只收不显示"
 */
const char *cx_sip_video_disp(void);

/* ------------------------------------------------------------------ */
/* 板端接口                                                            */
/* ------------------------------------------------------------------ */

/**
 * 推一帧"已编码"视频给 SIP 层.
 *
 * 目前不实现: 板端的取流由 video_src="mpp" 的视频源自己完成 (VI->VENC->RTP),
 * 应用侧不需要也不应该再推帧, 否则会和内建取流抢编码器。
 * 这条接口留给"应用自己取流"的未来场景。
 * @param nal_annexb  Annex-B 起始码 (00 00 00 01) 分隔的 NAL 串
 * @param is_key      1 = 关键帧 (IDR)
 * @param pts_ms      采集时间戳 (毫秒)
 */
int cx_sip_video_push(const void *nal_annexb, size_t len, int is_key, uint32_t pts_ms);

/** 请求编码器立刻产一个 IDR (对端发 PLI/FIR 时用; 无 MPP 支持时是空实现) */
void cx_sip_request_idr(void);

/* ------------------------------------------------------------------ */
/* 音量 (板载 codec, ALSA mixer)                                       */
/* ------------------------------------------------------------------ */
/*
 * 刻度统一用 0~100 百分比, 内部按控件实际范围线性映射。
 * 别把百分比当成 dB: 全志 V861 的 DACL/ADC1 是 0~255、每步 0.5dB, 满跨度
 * 127.5dB, 所以 1% ≈ 1.3dB —— 调 5% 就是 6dB 多, 听着会跳。
 * 具体数值: 0dB 在 50%, +16dB 在 63%, 硬件最大 255 是 100%。
 *
 * 这些接口自带锁, 任何线程随时可调 (通话中、待机都行), 不需要经过事件循环,
 * 给"音量+/-"实体按键直接用:
 *      case KEY_VOL_UP:   cx_sip_spk_vol_bump(+5); break;
 *      case KEY_VOL_DOWN: cx_sip_spk_vol_bump(-5); break;
 *
 * 控件名可通过环境变量覆盖 (换板子/换 codec 时不用改代码):
 *      CX_MIXER_DEV=hw:0   CX_SPK_CTRL=DACL   CX_SPK_NUMID=10
 *      CX_MIC_CTRL=ADC1    CX_MIC_NUMID=11
 *
 * 编译时没带 libasound 的话, 全部返回 CX_SIP_ERR_UNSUP, 其它功能不受影响。
 */

/** 喇叭音量, 返回 0~100; 失败返回负的错误码 */
int cx_sip_spk_vol_percent(void);
/** 设置喇叭音量, pct 越界自动夹到 0~100 */
int cx_sip_spk_vol_set_percent(int pct);
/** 在当前音量上增减 delta (可为负), 返回调整后的音量; 失败返回负的错误码 */
int cx_sip_spk_vol_bump(int delta_pct);

/** 麦克风音量, 返回 0~100; 失败返回负的错误码 */
int cx_sip_mic_vol_percent(void);
/** 设置麦克风音量, pct 越界自动夹到 0~100 */
int cx_sip_mic_vol_set_percent(int pct);
/** 在当前音量上增减 delta (可为负), 返回调整后的音量; 失败返回负的错误码 */
int cx_sip_mic_vol_bump(int delta_pct);

/** 关掉 mixer 句柄 (下次调用会重新打开); 进程退出前可调, 不调也无妨 */
int cx_sip_vol_close(void);

#ifdef __cplusplus
}
#endif

#endif /* CX_SIP_H */
