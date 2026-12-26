/**
 * @file    cx_http_upload.h
 * @brief   HTTP 文件上传封装 (libcurl): 视频/照片/任意文件, 支持 500MB+ 流式上传.
 *
 * 设计要点:
 *   1. 全程流式, 不把文件读进内存 (libcurl mime/read 回调直接从磁盘读);
 *   2. 入口只需: 服务器 IP、端口、账号、密码、文件路径;
 *   3. 一个库同时管视频和照片:
 *        - 单文件      cx_http_upload_file()     视频、单张照片都走它
 *        - 一批文件    cx_http_upload_files()    任意混传 (照片/视频混在一起也行)
 *        - 一批照片    cx_http_upload_photos()   照片专用便捷封装, MIME 自动识别
 *      Content-Type 不再写死 video/mp4, 按扩展名自动判定 (jpg/png/heic/mp4/mov...);
 *   4. 支持两种报文: multipart/form-data(默认, 通用, 一次可带多个文件) 与 原始 PUT(单文件);
 *   5. 支持 Basic 认证、进度回调、连接超时/低速保护、失败重试、结果校验;
 *   6. 上传前先探测目标端口是否可达(默认开启), 不通直接返回 -9, 不发一个字节;
 *      也可单独调用 cx_upload_probe() 先问"通不通"再决定要不要传.
 *
 * 典型用法一: 传一个视频
 *
 *      cx_upload_req_t req;
 *      cx_upload_result_t res;
 *      cx_upload_req_default(&req);
 *      strcpy(req.host, "192.168.1.100");
 *      req.port = 8000;
 *      strcpy(req.user, "admin");
 *      strcpy(req.password, "123456");
 *      strcpy(req.file_path, "/data/record/2026.mp4");
 *      int rc = cx_http_upload_file(&req, &res);
 *
 * 典型用法二: 一次传一批照片 (一个 HTTP 请求, 服务端一次收齐)
 *
 *      const char *pics[] = {"/data/pic/a.jpg", "/data/pic/b.png", "/data/pic/c.heic"};
 *      cx_upload_req_default(&req);
 *      ... 填 host/port/user/password ...
 *      req.extra_fields[0] = "device_id=CAM-01";      // 选填: 随请求带上业务字段
 *      req.extra_fields[1] = "shot_time=2026-11-30 12:00:00";
 *      int rc = cx_http_upload_photos(&req, pics, 3, &res);
 *      if (rc == CX_UP_OK) printf("传了 %d 张, 共 %llu 字节\n",
 *                                 res.uploaded_count, res.total_size);
 *
 * 编译: gcc -O2 -D_FILE_OFFSET_BITS=64 -o app app.c cx_http_upload.c -lcurl
 */

#ifndef CX_HTTP_UPLOAD_H
#define CX_HTTP_UPLOAD_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* 符号导出控制                                                        */
/*   - 编 .so 时加 -DCX_UPLOAD_BUILD_SHARED -fvisibility=hidden,        */
/*     只有带 CX_API 的函数会被导出;                                   */
/*   - 编 .a / 直接编进程序时不需要任何宏, CX_API 为空.                 */
/* ------------------------------------------------------------------ */
#if defined(_WIN32) || defined(__CYGWIN__)
#  if defined(CX_UPLOAD_BUILD_SHARED)
#    define CX_API __declspec(dllexport)
#  else
#    define CX_API
#  endif
#elif defined(__GNUC__) && (__GNUC__ >= 4)
#  if defined(CX_UPLOAD_BUILD_SHARED)
#    define CX_API __attribute__((visibility("default")))
#  else
#    define CX_API
#  endif
#else
#  define CX_API
#endif

#define CX_UPLOAD_VERSION "1.2.0"
/* 动态库 ABI 版本(so 的 SONAME 后缀), 接口不兼容时才加 1
 * 注意: 1.2.0 起 cx_upload_req_t 末尾新增 extra_fields,
 *       cx_upload_result_t 末尾新增 uploaded_count / total_size,
 *       结构体布局变了, 调用方必须用配套的这份头文件重新编译(源码级兼容, 二进制不兼容). */
#define CX_UPLOAD_ABI     1

/* ------------------------------------------------------------------ */
/* 返回码 (int)                                                        */
/* ------------------------------------------------------------------ */
#define CX_UP_OK           0    /* 成功 */
#define CX_UP_ERR_PARAM   (-1)  /* 入参非法 (ip/端口/路径为空等) */
#define CX_UP_ERR_FILE    (-2)  /* 本地文件打不开、为空、超出限制 */
#define CX_UP_ERR_INIT    (-3)  /* curl 初始化失败 */
#define CX_UP_ERR_CONNECT (-4)  /* 连接失败/DNS 失败/传输中断 */
#define CX_UP_ERR_TIMEOUT (-5)  /* 超时 (连接超时或低速保护触发) */
#define CX_UP_ERR_AUTH    (-6)  /* 401/403, 账号或密码错误 */
#define CX_UP_ERR_SERVER  (-7)  /* 服务端返回非 2xx, 或业务 code != 0 */
#define CX_UP_ERR_VERIFY  (-8)  /* 上传后校验不一致 (大小/MD5/数量) */
#define CX_UP_ERR_UNREACH (-9)  /* 预检不通: 目标 IP/端口连不上, 未发送任何数据 */
#define CX_UP_ERR_TOOMANY (-10) /* 一批文件数量超过 CX_UP_MAX_FILES */

/* 内部使用的尺寸上限 */
#define CX_UP_HOST_MAX   64
#define CX_UP_USER_MAX   64
#define CX_UP_PASS_MAX   96
#define CX_UP_PATH_MAX   512
#define CX_UP_NAME_MAX   256
#define CX_UP_URLPATH_MAX 128
#define CX_UP_MSG_MAX    512
#define CX_UP_MD5_MAX    40
#define CX_UP_MIME_MAX   64

/* 一次 multipart 请求最多带多少个文件.
 * 照片批量上传按这个上限分组; 视频一般一次一个, 64 足够.
 * 想更大就改这个宏并重编(服务端也要能接)。 */
#define CX_UP_MAX_FILES  64

/* req.extra_fields 的槽位数 (普通表单字段, 如设备号/拍摄时间) */
#define CX_UP_EXTRA_MAX  8

/* 上传报文模式 */
typedef enum {
    CX_UP_MODE_MULTIPART = 0,  /* POST multipart/form-data, 字段名 file (默认) */
    CX_UP_MODE_RAW_PUT   = 1   /* PUT 原始字节流, 文件名走 URL 参数 ?name= (只支持单文件) */
} cx_up_mode_t;

/**
 * 进度回调. 由 libcurl 在传输线程中回调, 频率约 1s 一次,
 * 回调内不要做耗时操作(如写文件、申请大内存)。
 * @param sent   已发送字节(多文件时是整批的累计值, 含 multipart 边界开销)
 * @param total  本批总字节
 * @param speed_bps 瞬时速率(字节/秒)
 * @param user   用户私有指针 (req.progress_user)
 */
typedef void (*cx_up_progress_cb)(unsigned long long sent,
                                  unsigned long long total,
                                  double speed_bps,
                                  void *user);

/* 请求参数 */
typedef struct {
    /* ---- 必填 ---- */
    char host[CX_UP_HOST_MAX];        /* 服务器 IP 或域名, 如 "192.168.1.100" */
    int  port;                        /* 端口, 如 8000 */
    char user[CX_UP_USER_MAX];        /* 账号 (HTTP Basic) */
    char password[CX_UP_PASS_MAX];    /* 密码 */
    char file_path[CX_UP_PATH_MAX];   /* 本地待上传文件绝对路径 (单文件接口用) */

    /* ---- 选填 ---- */
    char remote_name[CX_UP_NAME_MAX]; /* 服务端保存名, 空则取文件 basename */
    char url_path[CX_UP_URLPATH_MAX]; /* 接口路径, 空则 "/upload" */
    char md5[CX_UP_MD5_MAX];          /* 调用方预先算好的文件 MD5(可空),
                                         非空时随请求上送并由服务端校验(仅单文件有效) */

    cx_up_mode_t mode;                /* 报文模式, 默认 MULTIPART */
    int  use_https;                   /* 1=https, 0=http(默认) */
    int  verify_tls;                  /* https 下是否校验证书, 默认 1 */

    int  connect_timeout_ms;          /* 连接超时, 默认 10000 */
    int  low_speed_limit;             /* 低速门限 字节/秒, 默认 1024; 0=用默认, -1=关闭 */
    int  low_speed_time;              /* 低于门限持续多少秒判定断流, 默认 120 */
    int  retries;                     /* 失败整批重传次数, 默认 0 */
    int  max_send_speed;              /* 发送限速 字节/秒, 0=不限; 压测/弱网模拟用 */

    int  precheck;                    /* 上传前先探测端口是否可达, 默认 1(开);
                                         0=跳过, 直接上传(老行为) */
    int  precheck_timeout_ms;         /* 预检超时, 默认 3000; 太大会拖慢启动 */

    int  verbose;                     /* 1 打印 curl 详细报文, 默认 0 */

    cx_up_progress_cb progress_cb;    /* 进度回调, 可空 */
    void *progress_user;              /* 回调私有指针 */

    /* 附加的表单字段, 每项写成 "key=value", 最多 CX_UP_EXTRA_MAX 个, 其余填 NULL.
     * 只在 multipart 模式下生效; 照片上传常用来带 device_id / shot_time / gps 等.
     * 字符串由调用方持有, 函数返回前不要释放. */
    const char *extra_fields[CX_UP_EXTRA_MAX];
} cx_upload_req_t;

/* 一个待上传文件 (批量接口用) */
typedef struct {
    char file_path[CX_UP_PATH_MAX];   /* 必填: 本地路径 */
    char remote_name[CX_UP_NAME_MAX]; /* 选填: 服务端保存名, 空则取 basename */
    char mime[CX_UP_MIME_MAX];        /* 选填: Content-Type, 空则按扩展名自动判定 */
    char md5[CX_UP_MD5_MAX];          /* 选填: 预计算的 MD5 */
} cx_upload_item_t;

/* 上传结果 */
typedef struct {
    int         rc;                    /* 同返回值 */
    long        http_code;             /* HTTP 状态码, 0 表示没拿到响应 */
    unsigned long long file_size;      /* 本地文件大小(多文件时为整批总字节) */
    double      elapsed_sec;           /* 总耗时(秒) */
    double      speed_bps;             /* 平均速率(字节/秒) */
    char        md5_server[CX_UP_MD5_MAX]; /* 服务端回传的 MD5(仅单文件, 若有) */
    char        server_msg[CX_UP_MSG_MAX]; /* 服务端返回的原始响应体 */
    int         uploaded_count;        /* 本次成功上传的文件个数 */
    unsigned long long total_size;     /* 本次上传的总字节(与 file_size 一致, 语义更清楚) */
} cx_upload_result_t;

/* ------------------------------------------------------------------ */
/* 接口                                                                */
/* ------------------------------------------------------------------ */

/* 进程启动时调用一次(内部做 curl_global_init), 重复调用安全. 返回 0 成功. */
CX_API int  cx_upload_init(void);

/* 进程退出前调用, 内部 curl_global_cleanup. */
CX_API void cx_upload_cleanup(void);

/* 用默认值填充请求参数 (port=8000, mode=MULTIPART, 超时 10s, 低速保护 120s, 预检开) */
CX_API void cx_upload_req_default(cx_upload_req_t *req);

/* 用默认值清零一个文件项 (可先调它, 再只填 file_path) */
CX_API void cx_upload_item_default(cx_upload_item_t *item);

/**
 * 按文件扩展名推断 Content-Type. 不认识的返回 "application/octet-stream".
 * 覆盖: mp4/mov/avi/mkv/webm/ts/flv/wmv, jpg/jpeg/png/gif/bmp/webp/heic/heif/tif/avif/dng.
 * 只是"按名字猜", 不读文件头; 需要精确类型就自己填 item.mime.
 */
CX_API const char *cx_upload_mime_type(const char *path);

/* 按扩展名判断是不是照片 (1=是, 0=不是). 不读文件内容. */
CX_API int  cx_upload_is_photo(const char *path);

/**
 * 连通性预检: 只做 TCP 连接(https 会顺带把 TLS 握手做完), 不上传任何数据.
 * 用来在"要不要传"之前先问一句"通不通", 避免白等连接超时、白试一次上传.
 *
 * @param host        服务器 IP 或域名
 * @param port        端口 (1~65535)
 * @param use_https   1=https(会做 TLS 握手, 自签证书不校验), 0=纯 TCP
 * @param timeout_ms  超时, <=0 用默认 3000ms
 * @return CX_UP_OK 通; CX_UP_ERR_UNREACH(-9) 不通; CX_UP_ERR_PARAM(-1) 参数错
 *
 * 说明: 判的是"端口能不能连上", 不代表对端一定是我们的 HTTP 服务
 *       (端口开着但跑的是别的程序, 预检会通过, 上传时才由 HTTP 状态码报错).
 */
CX_API int  cx_upload_probe(const char *host, int port, int use_https, int timeout_ms);

/**
 * 上传一个文件(阻塞直到结束). 适合放在独立线程里跑.
 * 视频、单张照片都用它; Content-Type 按扩展名自动判定.
 * 返回值见 CX_UP_xxx; 同时写入 res->rc.
 */
CX_API int  cx_http_upload_file(const cx_upload_req_t *req, cx_upload_result_t *res);

/**
 * 一次上传多个文件 (一个 multipart 请求, 服务端一次收齐).
 *
 * @param req    连接参数 (host/port/user/password/认证/超时...), 必填项同单文件
 * @param items  文件数组, 每项至少有 file_path; mime 留空会自动判定
 * @param count  文件个数, 1 ~ CX_UP_MAX_FILES
 * @param res    可为 NULL
 * @return CX_UP_OK / CX_UP_ERR_TOOMANY(-10) / 其它同单文件
 *
 * 说明: RAW_PUT 模式只支持 count==1; 多个文件必须用 MULTIPART.
 *       整批要么全成功要么报错(不会只传一半就当成功).
 */
CX_API int  cx_http_upload_files(const cx_upload_req_t *req,
                                 const cx_upload_item_t *items, int count,
                                 cx_upload_result_t *res);

/**
 * 一次上传多张照片 (便捷封装, 内部就是 cx_http_upload_files).
 *
 * @param paths  路径数组, 如 {"/data/a.jpg", "/data/b.png"}
 * @param count  张数, 1 ~ CX_UP_MAX_FILES
 *
 * 会把每张照片的 Content-Type 按扩展名填好(image/jpeg、image/png、image/heic...),
 * 并带上 req.extra_fields 里的业务字段. 单张照片也可以直接调 cx_http_upload_file().
 */
CX_API int  cx_http_upload_photos(const cx_upload_req_t *req,
                                  const char *const *paths, int count,
                                  cx_upload_result_t *res);

/**
 * 一步到位的便捷封装 (单文件).
 * @param res 可为 NULL
 */
CX_API int  cx_http_upload_simple(const char *host, int port,
                                  const char *user, const char *password,
                                  const char *file_path,
                                  cx_upload_result_t *res);

/* 返回码的可读描述 */
CX_API const char *cx_upload_strerror(int code);

/* 返回 libcurl 运行时版本, 便于现场排查 */
CX_API const char *cx_upload_libcurl_version(void);

#ifdef __cplusplus
}
#endif

#endif /* CX_HTTP_UPLOAD_H */
