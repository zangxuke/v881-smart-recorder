/**
 * @file    cx_http_upload.c
 * @brief   HTTP 文件上传实现 (libcurl easy 接口): 视频 / 照片 / 任意文件.
 *
 * 依赖: libcurl (>= 7.56, 需要 curl_mime_* 系列接口)
 *       gcc ... -lcurl -D_FILE_OFFSET_BITS=64
 *
 * 说明:
 *   1) 500MB 文件全程流式发送, 进程内存占用与文件大小无关;
 *   2) 不做 curl_global_init/cleanup 的重复调用, 由 cx_upload_init 统一管理,
 *      避免多线程场景下的隐患;
 *   3) 不设 CURLOPT_TIMEOUT (大文件耗时不可预估), 只用"连接超时 + 低速保护"
 *      来兜住死连接, 防止线程永久挂死;
 *   4) 上传前先做一次 TCP 预检(CONNECT_ONLY), 目标不通立即返回 -9,
 *      既不白等 10s 连接超时, 也不会传出半个报文. 可用 req.precheck = 0 关掉;
 *   5) Content-Type 按扩展名自动判定, 不再写死 video/mp4 —— 这是加照片支持时
 *      改掉的老问题(以前传 jpg 会被标成 video/mp4, 服务端存下来的文件类型是错的);
 *   6) 多文件走同一个 multipart 报文(多个同名 file 分片), 一次 HTTP 请求传完一批,
 *      服务端只落一次盘、只做一次认证.
 */

#include "cx_http_upload.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

/* 兼容两种 SDK 头文件布局: <curl/curl.h> 或直接 <curl.h> (有些交叉工具链只给了后者) */
#if defined(__has_include)
#  if __has_include(<curl/curl.h>)
#    include <curl/curl.h>
#  elif __has_include(<curl.h>)
#    include <curl.h>
#  else
#    include <curl/curl.h>
#  endif
#else
#  include <curl/curl.h>
#endif

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#include <sys/select.h>
#endif

#ifndef CURL_ZERO_TERMINATED
#define CURL_ZERO_TERMINATED ((size_t)-1)
#endif

/* Windows 的 msvcrt 不认 %llu/%lld(会打出乱码), 统一用宏切格式串 */
#if defined(_WIN32)
#  define CX_U64_FMT "%I64u"
#  define CX_I64_FMT "%I64d"
#else
#  define CX_U64_FMT "%llu"
#  define CX_I64_FMT "%lld"
#endif

/* 默认值 */
#define CX_UP_DEF_PORT            8000
#define CX_UP_DEF_URLPATH         "/upload"
#define CX_UP_DEF_CONNECT_MS      10000
#define CX_UP_DEF_PROBE_MS        3000
#define CX_UP_DEF_LOWSPEED_LIMIT  1024
#define CX_UP_DEF_LOWSPEED_TIME   120
#define CX_UP_RESP_MAX            (8 * 1024)   /* 只保留响应体前 8KB */
#define CX_UP_BUFSIZE             (256 * 1024)

/* multipart 里文件分片的字段名, 服务端按这个名字收 */
#define CX_UP_FIELD_FILE          "file"

/* ------------------------------------------------------------------ */
/* 内部结构                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} cx_buf_t;

typedef struct {
    const cx_upload_req_t *req;
    cx_upload_result_t    *res;
    unsigned long long     total;        /* 整批文件字节数(不含 multipart 开销) */
    int                    file_count;
    time_t                 t_start;
    time_t                 t_last_cb;    /* 上次回调时间, 用于限频 */
    double                 last_sent;    /* 上次回调时已发字节 */
    int                    finished;
} cx_up_ctx_t;

/* ------------------------------------------------------------------ */
/* 扩展名 -> Content-Type                                              */
/*   只按文件名猜, 不读文件头: 现场的照片经常是设备直接写出来的,      */
/*   扩展名比魔数更可信(也更省一次 open).                              */
/* ------------------------------------------------------------------ */
typedef struct {
    const char *ext;
    const char *mime;
} cx_mime_entry_t;

static const cx_mime_entry_t cx_up_mime_tab[] = {
    /* 视频 */
    { "mp4",  "video/mp4" },
    { "m4v",  "video/mp4" },
    { "mov",  "video/quicktime" },
    { "avi",  "video/x-msvideo" },
    { "mkv",  "video/x-matroska" },
    { "webm", "video/webm" },
    { "flv",  "video/x-flv" },
    { "wmv",  "video/x-ms-wmv" },
    { "ts",   "video/mp2t" },
    { "mpeg", "video/mpeg" },
    { "mpg",  "video/mpeg" },
    /* 照片 */
    { "jpg",  "image/jpeg" },
    { "jpeg", "image/jpeg" },
    { "jpe",  "image/jpeg" },
    { "png",  "image/png" },
    { "gif",  "image/gif" },
    { "bmp",  "image/bmp" },
    { "webp", "image/webp" },
    { "heic", "image/heic" },
    { "heif", "image/heif" },
    { "avif", "image/avif" },
    { "tif",  "image/tiff" },
    { "tiff", "image/tiff" },
    { "dng",  "image/x-adobe-dng" },
    { "svg",  "image/svg+xml" }
};

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */

static void cx_up_sleep_ms(int ms)
{
    if (ms <= 0) {
        return;
    }
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    {
        struct timeval tv;
        tv.tv_sec  = ms / 1000;
        tv.tv_usec = (ms % 1000) * 1000;
        (void)select(0, NULL, NULL, NULL, &tv);
    }
#endif
}

/* 取路径中的文件名部分 */
static const char *cx_up_basename(const char *path)
{
    const char *p = path;
    const char *last = path;

    if (path == NULL) {
        return "";
    }
    while (*p != '\0') {
        if (*p == '/' || *p == '\\') {
            last = p + 1;
        }
        p++;
    }
    return last;
}

/* 取最后一个 '.' 之后的扩展名(小写无关比较, 所以直接返回原指针) */
static const char *cx_up_ext(const char *path)
{
    const char *base;
    const char *dot;

    if (path == NULL) {
        return "";
    }
    base = cx_up_basename(path);
    dot = strrchr(base, '.');
    if (dot == NULL || dot[1] == '\0') {
        return "";
    }
    return dot + 1;
}

/* 大小写无关比较(避免 strcasecmp 的平台差异) */
static int cx_up_strcasecmp(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0') {
        int ca = (*a >= 'A' && *a <= 'Z') ? (*a + 32) : *a;
        int cb = (*b >= 'A' && *b <= 'Z') ? (*b + 32) : *b;
        if (ca != cb) {
            return ca - cb;
        }
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

/* URL 百分号编码, 用于 ?name= 参数 */
static void cx_up_url_encode(const char *src, char *dst, size_t dstsz)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t oi = 0;
    size_t i;

    if (dstsz == 0) {
        return;
    }
    for (i = 0; src != NULL && src[i] != '\0'; i++) {
        unsigned char c = (unsigned char)src[i];
        int plain = ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                     (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                     c == '.' || c == '~');
        if (plain) {
            if (oi + 1 >= dstsz) {
                break;
            }
            dst[oi++] = (char)c;
        } else {
            if (oi + 3 >= dstsz) {
                break;
            }
            dst[oi++] = '%';
            dst[oi++] = hex[(c >> 4) & 0x0F];
            dst[oi++] = hex[c & 0x0F];
        }
    }
    dst[oi] = '\0';
}

/* 把 host 拼成 URL, IPv6 字面量自动加方括号 */
static int cx_up_build_url(const cx_upload_req_t *req, const char *remote_name,
                           char *url, size_t urlsz)
{
    const char *scheme = req->use_https ? "https" : "http";
    const char *path = (req->url_path[0] != '\0') ? req->url_path : CX_UP_DEF_URLPATH;
    const char *host = req->host;
    int is_v6 = (strchr(host, ':') != NULL && host[0] != '[');
    const char *sep = (strchr(path, '?') != NULL) ? "&" : "?";
    int n;

    if (req->mode == CX_UP_MODE_RAW_PUT) {
        /* 原始 PUT: 文件名走 query 参数, 服务端按 ?name= 落盘 */
        char enc[CX_UP_NAME_MAX * 3 + 4];

        cx_up_url_encode(remote_name, enc, sizeof(enc));
        n = snprintf(url, urlsz, "%s://%s%s%s:%d%s%sname=%s",
                     scheme,
                     is_v6 ? "[" : "", host, is_v6 ? "]" : "",
                     req->port, path, sep, enc);
    } else {
        n = snprintf(url, urlsz, "%s://%s%s%s:%d%s",
                     scheme,
                     is_v6 ? "[" : "", host, is_v6 ? "]" : "",
                     req->port, path);
    }

    if (n < 0 || (size_t)n >= urlsz) {
        return CX_UP_ERR_PARAM;
    }
    return CX_UP_OK;
}

/* ------------------------------------------------------------------ */
/* 响应体收集                                                          */
/* ------------------------------------------------------------------ */

static size_t cx_up_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
    size_t n = size * nmemb;
    size_t room;
    cx_buf_t *b = (cx_buf_t *)userdata;

    if (b == NULL || n == 0) {
        return n;
    }
    /* 首次进来先给个小缓冲, 避免后面 ptr 拷到 NULL */
    if (b->data == NULL) {
        b->cap = 1024;
        b->data = (char *)malloc(b->cap);
        if (b->data == NULL) {
            return 0;
        }
        b->data[0] = '\0';
        b->len = 0;
    }

    /* 只保留前 CX_UP_RESP_MAX-1 字节, 超出部分丢弃但仍然告诉 curl 已消费 */
    room = (CX_UP_RESP_MAX - 1) - b->len;
    if (n > room) {
        n = room;
    }
    if (n > 0) {
        if (b->len + n + 1 > b->cap) {
            size_t cap = b->cap;
            char *p;

            while (cap < b->len + n + 1) {
                cap *= 2;
            }
            if (cap > CX_UP_RESP_MAX) {
                cap = CX_UP_RESP_MAX;
            }
            p = (char *)realloc(b->data, cap);
            if (p == NULL) {
                return 0;
            }
            b->data = p;
            b->cap = cap;
        }
        memcpy(b->data + b->len, ptr, n);
        b->len += n;
        b->data[b->len] = '\0';
    }
    return size * nmemb;
}

/* 从 JSON 里取 "key": 之后的值起始位置 (极简实现, 够用即可) */
static const char *cx_up_json_value(const char *json, const char *key)
{
    size_t klen;
    const char *p;

    if (json == NULL || key == NULL) {
        return NULL;
    }
    klen = strlen(key);
    p = json;
    while ((p = strchr(p, '"')) != NULL) {
        p++;
        if (strncmp(p, key, klen) == 0 && p[klen] == '"') {
            const char *q = p + klen + 1;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') {
                q++;
            }
            if (*q != ':') {
                continue;
            }
            q++;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') {
                q++;
            }
            return q;
        }
    }
    return NULL;
}

static int cx_up_json_str(const char *json, const char *key, char *out, size_t outsz)
{
    const char *v = cx_up_json_value(json, key);
    size_t i = 0;

    if (v == NULL || *v != '"' || outsz == 0) {
        return -1;
    }
    v++;
    while (*v != '\0' && *v != '"' && i + 1 < outsz) {
        if (*v == '\\' && (v[1] == '"' || v[1] == '\\')) {
            v++;
        }
        out[i++] = *v++;
    }
    out[i] = '\0';
    return 0;
}

static int cx_up_json_int(const char *json, const char *key, long long *out)
{
    const char *v = cx_up_json_value(json, key);
    char *end = NULL;
    long long n;

    if (v == NULL || out == NULL) {
        return -1;
    }
    n = strtoll(v, &end, 10);
    if (end == v) {
        return -1;
    }
    *out = n;
    return 0;
}

/* ------------------------------------------------------------------ */
/* 进度                                                                */
/* ------------------------------------------------------------------ */

static void cx_up_report_progress(cx_up_ctx_t *ctx, unsigned long long sent,
                                  unsigned long long total)
{
    time_t now;
    double speed = 0.0;

    if (ctx == NULL || total == 0) {
        return;
    }
    if (sent > total) {
        sent = total;
    }
    now = time(NULL);
    if (now - ctx->t_last_cb < 1) {
        return;
    }
    if (now > ctx->t_last_cb) {
        speed = (double)(sent - (unsigned long long)ctx->last_sent) /
                (double)(now - ctx->t_last_cb);
    }
    ctx->t_last_cb = now;
    ctx->last_sent = (double)sent;

    if (ctx->req != NULL && ctx->req->progress_cb != NULL) {
        ctx->req->progress_cb(sent, total, speed, ctx->req->progress_user);
    }
}

static int cx_up_xferinfo_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                             curl_off_t ultotal, curl_off_t ulnow)
{
    cx_up_ctx_t *ctx = (cx_up_ctx_t *)clientp;
    unsigned long long total;

    (void)dltotal;
    (void)dlnow;
    if (ctx != NULL) {
        /* curl 给的 ultotal 含 multipart 边界, 比"文件字节和"更贴近实际进度;
         * 拿不到(0)时退回文件总字节 */
        total = (ultotal > 0) ? (unsigned long long)ultotal : ctx->total;
        cx_up_report_progress(ctx, (unsigned long long)ulnow, total);
    }
    return 0;   /* 非 0 会中止传输 */
}

/* PUT 模式的读回调: 直接从 FILE* 流式喂给 curl */
static size_t cx_up_read_cb(char *buffer, size_t size, size_t nitems, void *userdata)
{
    FILE *fp = (FILE *)userdata;
    size_t n;

    if (fp == NULL) {
        return CURL_READFUNC_ABORT;
    }
    n = fread(buffer, 1, size * nitems, fp);
    if (ferror(fp)) {
        return CURL_READFUNC_ABORT;
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* 连通性预检                                                          */
/* ------------------------------------------------------------------ */

/**
 * 只做 TCP 连接(https 顺带把 TLS 握手做完), 不发送任何应用层数据.
 * quiet=1 时不打印(供调用方自己决定输出).
 * 返回 CX_UP_OK / CX_UP_ERR_UNREACH / CX_UP_ERR_PARAM / CX_UP_ERR_INIT
 */
static int cx_up_probe_once(const char *host, int port, int use_https,
                            int timeout_ms, int quiet)
{
    CURL *curl = NULL;
    CURLcode rc;
    char url[CX_UP_HOST_MAX + 32];
    char errbuf[CURL_ERROR_SIZE];
    int is_v6;
    int tmo = (timeout_ms > 0) ? timeout_ms : CX_UP_DEF_PROBE_MS;

    if (host == NULL || host[0] == '\0' || port <= 0 || port > 65535) {
        return CX_UP_ERR_PARAM;
    }

    is_v6 = (strchr(host, ':') != NULL && host[0] != '[');
    snprintf(url, sizeof(url), "%s://%s%s%s:%d/",
             use_https ? "https" : "http",
             is_v6 ? "[" : "", host, is_v6 ? "]" : "", port);

    curl = curl_easy_init();
    if (curl == NULL) {
        return CX_UP_ERR_INIT;
    }
    errbuf[0] = '\0';

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 1L);      /* 连上就停, 不发请求 */
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, (long)tmo);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_PROXY, "");             /* 忽略 http_proxy, 直连 */
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_VERBOSE, 0L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "cx-http-upload/" CX_UPLOAD_VERSION);

    if (use_https) {
        /* 预检只判"端口通不通", 不对证书做安全判断(上传时仍按 verify_tls 校验证书) */
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    }

#if LIBCURL_VERSION_NUM >= 0x075500  /* 7.85.0 */
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, use_https ? "https" : "http");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS,
                     use_https ? (long)CURLPROTO_HTTPS : (long)CURLPROTO_HTTP);
#endif

    rc = curl_easy_perform(curl);
    curl_easy_cleanup(curl);

    if (rc == CURLE_OK) {
        if (!quiet) {
            printf("[预检] %s:%d 可达\n", host, port);
            fflush(stdout);
        }
        return CX_UP_OK;
    }

    if (!quiet) {
        switch (rc) {
        case CURLE_COULDNT_RESOLVE_HOST:
            fprintf(stderr, "[预检] 域名解析失败: %s, 不上传\n", host);
            break;
        case CURLE_COULDNT_CONNECT:
            fprintf(stderr, "[预检] 连不上 %s:%d, 不上传 (%s)\n", host, port,
                    (errbuf[0] != '\0') ? errbuf : "连接被拒绝或网络不可达");
            break;
        case CURLE_OPERATION_TIMEDOUT:
            fprintf(stderr, "[预检] 连接 %s:%d 超时 %dms, 视为不通, 不上传\n",
                    host, port, tmo);
            break;
        default:
            fprintf(stderr, "[预检] %s:%d 探测失败(%d): %s, 不上传\n", host, port,
                    (int)rc,
                    (errbuf[0] != '\0') ? errbuf : curl_easy_strerror(rc));
            break;
        }
        fflush(stderr);
    }
    return CX_UP_ERR_UNREACH;
}

/* ------------------------------------------------------------------ */
/* 单个文件的本地检查                                                  */
/* ------------------------------------------------------------------ */
static int cx_up_check_item(const cx_upload_item_t *item, int idx, int count,
                            unsigned long long *size_out)
{
    struct stat st;
    const char *path = item->file_path;

    if (path[0] == '\0') {
        fprintf(stderr, "[错误] 第 %d/%d 个文件: 路径为空\n", idx + 1, count);
        return CX_UP_ERR_PARAM;
    }
    if (stat(path, &st) != 0) {
        fprintf(stderr, "[错误] 第 %d/%d 个文件打不开: %s (errno=%d)\n",
                idx + 1, count, path, errno);
        return CX_UP_ERR_FILE;
    }
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr, "[错误] 第 %d/%d 个不是普通文件: %s\n", idx + 1, count, path);
        return CX_UP_ERR_FILE;
    }
    if (st.st_size <= 0) {
        fprintf(stderr, "[错误] 第 %d/%d 个文件为空: %s\n", idx + 1, count, path);
        return CX_UP_ERR_FILE;
    }
    *size_out = (unsigned long long)st.st_size;
    return CX_UP_OK;
}

/* 取一个文件项最终用的保存名 */
static void cx_up_item_name(const cx_upload_item_t *item, char *out, size_t outsz)
{
    const char *n = (item->remote_name[0] != '\0') ? item->remote_name
                                                   : cx_up_basename(item->file_path);
    snprintf(out, outsz, "%s", n);
    if (out[0] == '\0') {
        snprintf(out, outsz, "upload.bin");
    }
}

/* 取一个文件项最终用的 Content-Type */
static void cx_up_item_mime(const cx_upload_item_t *item, char *out, size_t outsz)
{
    if (item->mime[0] != '\0') {
        snprintf(out, outsz, "%s", item->mime);
    } else {
        snprintf(out, outsz, "%s", cx_upload_mime_type(item->file_path));
    }
}

/* 给 multipart 加普通表单字段: 每项 "key=value" */
static void cx_up_add_extra_fields(curl_mime *mime, const cx_upload_req_t *req)
{
    int i;

    for (i = 0; i < CX_UP_EXTRA_MAX && req->extra_fields[i] != NULL; i++) {
        const char *kv = req->extra_fields[i];
        const char *eq = strchr(kv, '=');
        char key[64];
        size_t klen;
        curl_mimepart *part;

        if (eq == NULL) {
            continue;                      /* 没有 '=' 的条目直接忽略, 不报错 */
        }
        klen = (size_t)(eq - kv);
        if (klen == 0 || klen >= sizeof(key)) {
            continue;
        }
        memcpy(key, kv, klen);
        key[klen] = '\0';

        part = curl_mime_addpart(mime);
        if (part == NULL) {
            continue;
        }
        curl_mime_name(part, key);
        curl_mime_data(part, eq + 1, CURL_ZERO_TERMINATED);
    }
}

/* ------------------------------------------------------------------ */
/* 单次上传 (支持一批文件)                                             */
/* ------------------------------------------------------------------ */

static int cx_up_once_multi(const cx_upload_req_t *req,
                            const cx_upload_item_t *items, int count,
                            cx_upload_result_t *res)
{
    CURL *curl = NULL;
    CURLcode rc;
    struct curl_slist *hdrs = NULL;
    curl_mime *mime = NULL;
    cx_up_ctx_t ctx;
    cx_buf_t body;
    char url[CX_UP_HOST_MAX + CX_UP_URLPATH_MAX + CX_UP_NAME_MAX * 3 + 64];
    char errbuf[CURL_ERROR_SIZE];
    char first_remote_name[CX_UP_NAME_MAX];
    unsigned long long *sizes = NULL;
    FILE *fp = NULL;
    long http_code = 0;
    double total_time = 0.0;
    int ret = CX_UP_OK;
    int connect_ms;
    int low_limit;
    int low_time;
    int i;

    memset(&ctx, 0, sizeof(ctx));
    memset(&body, 0, sizeof(body));
    errbuf[0] = '\0';
    first_remote_name[0] = '\0';

    sizes = (unsigned long long *)calloc((size_t)count, sizeof(*sizes));
    if (sizes == NULL) {
        fprintf(stderr, "[错误] 内存不足(文件数 %d)\n", count);
        return CX_UP_ERR_INIT;
    }

    ctx.req        = req;
    ctx.res        = res;
    ctx.file_count = count;
    ctx.t_start    = time(NULL);
    ctx.t_last_cb  = ctx.t_start - 1;

    /* ---- 1. 逐个检查本地文件, 汇总总字节 (传之前就得知道能不能传完) ---- */
    for (i = 0; i < count; i++) {
        ret = cx_up_check_item(&items[i], i, count, &sizes[i]);
        if (ret != CX_UP_OK) {
            goto cleanup;
        }
        ctx.total += sizes[i];
    }

    if (res != NULL) {
        memset(res, 0, sizeof(*res));
        res->file_size  = ctx.total;
        res->total_size = ctx.total;
    }

    /* PUT 只能一个文件: 原始字节流没有"多文件"的概念 */
    if (req->mode == CX_UP_MODE_RAW_PUT && count != 1) {
        fprintf(stderr, "[错误] RAW_PUT 模式只支持单文件, 当前 %d 个; "
                        "多文件请用 multipart(默认)\n", count);
        ret = CX_UP_ERR_PARAM;
        goto cleanup;
    }

    /* ---- 2. 连通性预检: 地址不通就别传, 一个字节都不发 ---- */
    if (req->precheck) {
        int prc = cx_up_probe_once(req->host, req->port, req->use_https,
                                   req->precheck_timeout_ms, 0);
        if (prc != CX_UP_OK) {
            if (res != NULL) {
                res->rc = prc;
            }
            ret = prc;
            goto cleanup;
        }
    }

    /* ---- 3. 拼 URL ---- */
    cx_up_item_name(&items[0], first_remote_name, sizeof(first_remote_name));
    if (req->mode == CX_UP_MODE_RAW_PUT && req->remote_name[0] != '\0') {
        snprintf(first_remote_name, sizeof(first_remote_name), "%s", req->remote_name);
    }
    ret = cx_up_build_url(req, first_remote_name, url, sizeof(url));
    if (ret != CX_UP_OK) {
        fprintf(stderr, "[错误] URL 过长或参数非法\n");
        goto cleanup;
    }

    connect_ms = (req->connect_timeout_ms > 0) ? req->connect_timeout_ms : CX_UP_DEF_CONNECT_MS;
    if (req->low_speed_limit < 0) {
        low_limit = 0;                                  /* <0: 关闭低速保护 */
    } else if (req->low_speed_limit == 0) {
        low_limit = CX_UP_DEF_LOWSPEED_LIMIT;           /* 0 : 用默认值 */
    } else {
        low_limit = req->low_speed_limit;
    }
    low_time   = (req->low_speed_time > 0) ? req->low_speed_time : CX_UP_DEF_LOWSPEED_TIME;

    /* ---- 4. curl 初始化 ---- */
    curl = curl_easy_init();
    if (curl == NULL) {
        fprintf(stderr, "[错误] curl_easy_init 失败\n");
        ret = CX_UP_ERR_INIT;
        goto cleanup;
    }

    if (req->verbose) {
        printf("[调试] URL=%s  模式=%s  文件数=%d  总大小=" CX_U64_FMT " 首件=%s\n",
               url,
               (req->mode == CX_UP_MODE_RAW_PUT) ? "RAW-PUT" : "MULTIPART",
               count, ctx.total, first_remote_name);
        for (i = 0; i < count; i++) {
            char mime_buf[CX_UP_MIME_MAX];
            cx_up_item_mime(&items[i], mime_buf, sizeof(mime_buf));
            printf("[调试]   #%d %s  " CX_U64_FMT " 字节  %s\n",
                   i + 1, items[i].file_path, sizes[i], mime_buf);
        }
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);          /* 多线程下必须 */
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, (long)connect_ms);
    if (low_limit > 0) {
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, (long)low_limit);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, (long)low_time);
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, cx_up_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, cx_up_xferinfo_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_UPLOAD_BUFFERSIZE, (long)CX_UP_BUFSIZE);
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, (long)CX_UP_BUFSIZE);
    curl_easy_setopt(curl, CURLOPT_VERBOSE, req->verbose ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "cx-http-upload/" CX_UPLOAD_VERSION);
    /* TCP keepalive: 长传输中防止 NAT/防火墙把空闲连接踢掉 */
    (void)curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    (void)curl_easy_setopt(curl, CURLOPT_TCP_KEEPIDLE, 60L);
    (void)curl_easy_setopt(curl, CURLOPT_TCP_KEEPINTVL, 30L);

#if LIBCURL_VERSION_NUM >= 0x075500  /* 7.85.0 */
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, req->use_https ? "https" : "http");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS,
                     req->use_https ? (long)CURLPROTO_HTTPS : (long)CURLPROTO_HTTP);
#endif

    /* Basic 认证: 只允许 BASIC, curl 会预置 Authorization 头, 省掉一次 401 往返 */
    curl_easy_setopt(curl, CURLOPT_HTTPAUTH, (long)CURLAUTH_BASIC);
    curl_easy_setopt(curl, CURLOPT_USERNAME, req->user);
    curl_easy_setopt(curl, CURLOPT_PASSWORD, req->password);

    if (req->use_https) {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, req->verify_tls ? 1L : 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, req->verify_tls ? 2L : 0L);
    }

    /* 限速(默认不限): 现场压测、模拟弱网、观察进度回调时很有用 */
    if (req->max_send_speed > 0) {
        curl_easy_setopt(curl, CURLOPT_MAX_SEND_SPEED_LARGE,
                         (curl_off_t)req->max_send_speed);
    }

    /* ---- 5. 组报文 ---- */
    if (req->mode == CX_UP_MODE_RAW_PUT) {
        char mime_buf[CX_UP_MIME_MAX];

        cx_up_item_mime(&items[0], mime_buf, sizeof(mime_buf));
        fp = fopen(items[0].file_path, "rb");
        if (fp == NULL) {
            fprintf(stderr, "[错误] fopen 失败: %s\n", items[0].file_path);
            ret = CX_UP_ERR_FILE;
            goto cleanup;
        }
        {
            char hdr[CX_UP_NAME_MAX + 32];   /* "Content-Type: ..." / "X-File-Name: ..." */

            snprintf(hdr, sizeof(hdr), "Content-Type: %s", mime_buf);
            hdrs = curl_slist_append(hdrs, hdr);
            snprintf(hdr, sizeof(hdr), "X-File-Name: %s", first_remote_name);
            hdrs = curl_slist_append(hdrs, hdr);
            if (req->md5[0] != '\0') {
                snprintf(hdr, sizeof(hdr), "X-File-Md5: %s", req->md5);
                hdrs = curl_slist_append(hdrs, hdr);
            }
        }
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
        curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
        curl_easy_setopt(curl, CURLOPT_READFUNCTION, cx_up_read_cb);
        curl_easy_setopt(curl, CURLOPT_READDATA, fp);
        curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, (curl_off_t)sizes[0]);
    } else {
        curl_mimepart *part;

        mime = curl_mime_init(curl);
        if (mime == NULL) {
            fprintf(stderr, "[错误] curl_mime_init 失败\n");
            ret = CX_UP_ERR_INIT;
            goto cleanup;
        }

        /* 先把普通字段加上(服务端 parse 顺序无所谓, 但业务字段在前更好读) */
        cx_up_add_extra_fields(mime, req);

        for (i = 0; i < count; i++) {
            char remote_name[CX_UP_NAME_MAX];
            char mime_buf[CX_UP_MIME_MAX];

            cx_up_item_name(&items[i], remote_name, sizeof(remote_name));
            cx_up_item_mime(&items[i], mime_buf, sizeof(mime_buf));

            part = curl_mime_addpart(mime);
            if (part == NULL) {
                fprintf(stderr, "[错误] 第 %d/%d 个文件: curl_mime_addpart 失败\n",
                        i + 1, count);
                ret = CX_UP_ERR_INIT;
                goto cleanup;
            }
            curl_mime_name(part, CX_UP_FIELD_FILE);
            curl_mime_filename(part, remote_name);
            curl_mime_type(part, mime_buf);
            /* filedata 由 libcurl 自己开文件、按块读, 不会把 500MB 读进内存 */
            rc = curl_mime_filedata(part, items[i].file_path);
            if (rc != CURLE_OK) {
                fprintf(stderr, "[错误] 第 %d/%d 个文件绑定失败(%s): %s\n",
                        i + 1, count, items[i].file_path, curl_easy_strerror(rc));
                ret = CX_UP_ERR_FILE;
                goto cleanup;
            }
        }

        /* 单文件带上 MD5 字段, 让服务端校验(多文件时每个文件各有各的 md5,
         * 一个字段放不下, 由服务端自己算并回传, 客户端比总数/总大小) */
        if (count == 1) {
            const char *md5 = (items[0].md5[0] != '\0') ? items[0].md5 : req->md5;
            if (md5[0] != '\0') {
                part = curl_mime_addpart(mime);
                if (part != NULL) {
                    curl_mime_name(part, "md5");
                    curl_mime_data(part, md5, CURL_ZERO_TERMINATED);
                }
            }
        }

        curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
    }

    /* ---- 6. 执行 ---- */
    if (count == 1) {
        printf("[上传] %s -> %s (" CX_U64_FMT " 字节, %.2f MB)\n",
               items[0].file_path, url, ctx.total, (double)ctx.total / (1024.0 * 1024.0));
    } else {
        printf("[上传] %d 个文件 -> %s (共 " CX_U64_FMT " 字节, %.2f MB)\n",
               count, url, ctx.total, (double)ctx.total / (1024.0 * 1024.0));
    }
    fflush(stdout);

    rc = curl_easy_perform(curl);

    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_easy_getinfo(curl, CURLINFO_TOTAL_TIME, &total_time);

    if (res != NULL) {
        res->http_code   = http_code;
        res->elapsed_sec = total_time;
        if (total_time > 0.0) {
            res->speed_bps = (double)ctx.total / total_time;
        }
        if (body.data != NULL) {
            snprintf(res->server_msg, sizeof(res->server_msg), "%s", body.data);
            /* 服务端没回 md5 就留空, 后面的 MD5 比对会自动跳过 */
            (void)cx_up_json_str(body.data, "md5", res->md5_server,
                                 sizeof(res->md5_server));
        }
    }

    /* ---- 7. 判定结果 ---- */
    if (rc != CURLE_OK) {
        if (rc == CURLE_OPERATION_TIMEDOUT) {
            fprintf(stderr, "[失败] 超时: %s\n",
                    (errbuf[0] != '\0') ? errbuf : curl_easy_strerror(rc));
            ret = CX_UP_ERR_TIMEOUT;
        } else if (rc == CURLE_ABORTED_BY_CALLBACK || rc == CURLE_WRITE_ERROR) {
            fprintf(stderr, "[失败] 传输被中断: %s\n", curl_easy_strerror(rc));
            ret = CX_UP_ERR_CONNECT;
        } else {
            fprintf(stderr, "[失败] 传输失败(%d): %s\n", (int)rc,
                    (errbuf[0] != '\0') ? errbuf : curl_easy_strerror(rc));
            ret = CX_UP_ERR_CONNECT;
        }
        goto cleanup;
    }

    if (http_code == 401 || http_code == 403) {
        fprintf(stderr, "[失败] 认证失败 HTTP %ld, 检查账号密码\n", http_code);
        ret = CX_UP_ERR_AUTH;
        goto cleanup;
    }
    if (http_code < 200 || http_code >= 300) {
        fprintf(stderr, "[失败] 服务端返回 HTTP %ld: %s\n", http_code,
                (body.data != NULL) ? body.data : "(空)");
        ret = CX_UP_ERR_SERVER;
        goto cleanup;
    }

    /* 业务层 code 判定 + 数量/大小/MD5 校验 */
    if (body.data != NULL) {
        long long code = 0;
        long long size = -1;
        long long cnt  = -1;

        if (cx_up_json_int(body.data, "code", &code) == 0 && code != 0 && code != 200) {
            fprintf(stderr, "[失败] 服务端业务码 code=" CX_I64_FMT ": %s\n", code, body.data);
            ret = CX_UP_ERR_SERVER;
            goto cleanup;
        }
        if (cx_up_json_int(body.data, "count", &cnt) == 0 && cnt >= 0) {
            if (cnt != (long long)count) {
                fprintf(stderr, "[失败] 数量校验不一致: 本地 %d, 服务端 " CX_I64_FMT "\n",
                        count, cnt);
                ret = CX_UP_ERR_VERIFY;
                goto cleanup;
            }
        }
        if (cx_up_json_int(body.data, "size", &size) == 0 && size >= 0) {
            if ((unsigned long long)size != ctx.total) {
                fprintf(stderr, "[失败] 大小校验不一致: 本地 " CX_U64_FMT
                                ", 服务端 " CX_I64_FMT "\n", ctx.total, size);
                ret = CX_UP_ERR_VERIFY;
                goto cleanup;
            }
        }
        {
            const char *md5 = (count == 1 && items[0].md5[0] != '\0')
                              ? items[0].md5 : req->md5;
            if (md5[0] != '\0' && res != NULL && res->md5_server[0] != '\0' &&
                cx_up_strcasecmp(md5, res->md5_server) != 0) {
                fprintf(stderr, "[失败] MD5 校验不一致: 本地 %s, 服务端 %s\n",
                        md5, res->md5_server);
                ret = CX_UP_ERR_VERIFY;
                goto cleanup;
            }
        }
    }

    ret = CX_UP_OK;
    if (res != NULL) {
        res->uploaded_count = count;
    }
    if (count == 1) {
        printf("[成功] HTTP %ld, " CX_U64_FMT " 字节, 用时 %.2fs, 平均 %.2f MB/s\n",
               http_code, ctx.total, total_time,
               (total_time > 0.0) ? ((double)ctx.total / total_time / (1024.0 * 1024.0)) : 0.0);
    } else {
        printf("[成功] HTTP %ld, %d 个文件, " CX_U64_FMT " 字节, 用时 %.2fs, 平均 %.2f MB/s\n",
               http_code, count, ctx.total, total_time,
               (total_time > 0.0) ? ((double)ctx.total / total_time / (1024.0 * 1024.0)) : 0.0);
    }

cleanup:
    if (fp != NULL) {
        fclose(fp);
    }
    if (mime != NULL) {
        curl_mime_free(mime);
    }
    if (hdrs != NULL) {
        curl_slist_free_all(hdrs);
    }
    if (curl != NULL) {
        curl_easy_cleanup(curl);
    }
    if (body.data != NULL) {
        free(body.data);
    }
    if (sizes != NULL) {
        free(sizes);
    }
    if (ret != CX_UP_OK && res != NULL) {
        res->uploaded_count = 0;
    }
    return ret;
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                            */
/* ------------------------------------------------------------------ */

static int cx_up_global_inited = 0;

CX_API int cx_upload_init(void)
{
    if (cx_up_global_inited) {
        return 0;
    }
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        fprintf(stderr, "[错误] curl_global_init 失败\n");
        return CX_UP_ERR_INIT;
    }
    cx_up_global_inited = 1;
    return 0;
}

CX_API void cx_upload_cleanup(void)
{
    if (cx_up_global_inited) {
        curl_global_cleanup();
        cx_up_global_inited = 0;
    }
}

CX_API void cx_upload_req_default(cx_upload_req_t *req)
{
    if (req == NULL) {
        return;
    }
    memset(req, 0, sizeof(*req));
    req->port               = CX_UP_DEF_PORT;
    req->mode               = CX_UP_MODE_MULTIPART;
    req->use_https          = 0;
    req->verify_tls         = 1;
    req->connect_timeout_ms = CX_UP_DEF_CONNECT_MS;
    req->low_speed_limit    = CX_UP_DEF_LOWSPEED_LIMIT;
    req->low_speed_time     = CX_UP_DEF_LOWSPEED_TIME;
    req->retries            = 0;
    req->precheck           = 1;
    req->precheck_timeout_ms = CX_UP_DEF_PROBE_MS;
    req->verbose            = 0;
}

CX_API void cx_upload_item_default(cx_upload_item_t *item)
{
    if (item == NULL) {
        return;
    }
    memset(item, 0, sizeof(*item));
}

CX_API const char *cx_upload_mime_type(const char *path)
{
    const char *ext = cx_up_ext(path);
    size_t i;

    if (ext[0] == '\0') {
        return "application/octet-stream";
    }
    for (i = 0; i < sizeof(cx_up_mime_tab) / sizeof(cx_up_mime_tab[0]); i++) {
        if (cx_up_strcasecmp(ext, cx_up_mime_tab[i].ext) == 0) {
            return cx_up_mime_tab[i].mime;
        }
    }
    return "application/octet-stream";
}

CX_API int cx_upload_is_photo(const char *path)
{
    const char *mime = cx_upload_mime_type(path);

    return (strncmp(mime, "image/", 6) == 0) ? 1 : 0;
}

CX_API int cx_http_upload_files(const cx_upload_req_t *req,
                                const cx_upload_item_t *items, int count,
                                cx_upload_result_t *res)
{
    int tries;
    int i;
    int rc = CX_UP_ERR_PARAM;

    if (res != NULL) {
        memset(res, 0, sizeof(*res));
    }
    if (req == NULL || items == NULL) {
        return CX_UP_ERR_PARAM;
    }
    if (req->host[0] == '\0' || req->port <= 0) {
        fprintf(stderr, "[错误] 参数不完整: host/port 必填\n");
        if (res != NULL) {
            res->rc = CX_UP_ERR_PARAM;
        }
        return CX_UP_ERR_PARAM;
    }
    if (count <= 0) {
        fprintf(stderr, "[错误] 文件数为 0\n");
        if (res != NULL) {
            res->rc = CX_UP_ERR_PARAM;
        }
        return CX_UP_ERR_PARAM;
    }
    if (count > CX_UP_MAX_FILES) {
        fprintf(stderr, "[错误] 一次最多 %d 个文件, 当前 %d 个; 请分批\n",
                CX_UP_MAX_FILES, count);
        if (res != NULL) {
            res->rc = CX_UP_ERR_TOOMANY;
        }
        return CX_UP_ERR_TOOMANY;
    }

    if (cx_upload_init() != 0) {
        if (res != NULL) {
            res->rc = CX_UP_ERR_INIT;
        }
        return CX_UP_ERR_INIT;
    }

    tries = (req->retries > 0) ? (req->retries + 1) : 1;
    for (i = 0; i < tries; i++) {
        if (i > 0) {
            printf("[重试] 第 %d/%d 次重传\n", i, tries - 1);
            fflush(stdout);
            cx_up_sleep_ms(2000);
        }
        rc = cx_up_once_multi(req, items, count, res);
        if (rc == CX_UP_OK) {
            break;
        }
        /* 参数/文件/认证类错误重试没有意义 */
        if (rc == CX_UP_ERR_PARAM || rc == CX_UP_ERR_FILE ||
            rc == CX_UP_ERR_AUTH  || rc == CX_UP_ERR_INIT ||
            rc == CX_UP_ERR_VERIFY || rc == CX_UP_ERR_TOOMANY) {
            break;
        }
    }

    if (res != NULL) {
        res->rc = rc;
    }
    return rc;
}

CX_API int cx_http_upload_file(const cx_upload_req_t *req, cx_upload_result_t *res)
{
    cx_upload_item_t item;

    if (req == NULL) {
        if (res != NULL) {
            memset(res, 0, sizeof(*res));
            res->rc = CX_UP_ERR_PARAM;
        }
        return CX_UP_ERR_PARAM;
    }
    if (req->file_path[0] == '\0') {
        fprintf(stderr, "[错误] 参数不完整: file_path 必填\n");
        if (res != NULL) {
            memset(res, 0, sizeof(*res));
            res->rc = CX_UP_ERR_PARAM;
        }
        return CX_UP_ERR_PARAM;
    }

    cx_upload_item_default(&item);
    snprintf(item.file_path, sizeof(item.file_path), "%s", req->file_path);
    snprintf(item.remote_name, sizeof(item.remote_name), "%s", req->remote_name);
    snprintf(item.md5, sizeof(item.md5), "%s", req->md5);
    /* mime 留空: 由 cx_up_item_mime 按扩展名判定 */

    return cx_http_upload_files(req, &item, 1, res);
}

CX_API int cx_http_upload_photos(const cx_upload_req_t *req,
                                 const char *const *paths, int count,
                                 cx_upload_result_t *res)
{
    cx_upload_item_t *items;
    int i;
    int rc;

    if (res != NULL) {
        memset(res, 0, sizeof(*res));
        res->rc = CX_UP_ERR_PARAM;
    }
    if (req == NULL || paths == NULL) {
        return CX_UP_ERR_PARAM;
    }
    if (count <= 0) {
        fprintf(stderr, "[错误] 照片张数为 0\n");
        return CX_UP_ERR_PARAM;
    }
    if (count > CX_UP_MAX_FILES) {
        fprintf(stderr, "[错误] 一次最多 %d 张, 当前 %d 张; 请分批\n",
                CX_UP_MAX_FILES, count);
        if (res != NULL) {
            res->rc = CX_UP_ERR_TOOMANY;
        }
        return CX_UP_ERR_TOOMANY;
    }

    items = (cx_upload_item_t *)calloc((size_t)count, sizeof(*items));
    if (items == NULL) {
        fprintf(stderr, "[错误] 内存不足(照片 %d 张)\n", count);
        if (res != NULL) {
            res->rc = CX_UP_ERR_INIT;
        }
        return CX_UP_ERR_INIT;
    }

    for (i = 0; i < count; i++) {
        if (paths[i] == NULL) {
            fprintf(stderr, "[错误] 第 %d/%d 张路径为 NULL\n", i + 1, count);
            free(items);
            return CX_UP_ERR_PARAM;
        }
        snprintf(items[i].file_path, sizeof(items[i].file_path), "%s", paths[i]);
        /* mime 留空, 后面按扩展名自动填 image/jpeg 之类 */
    }

    rc = cx_http_upload_files(req, items, count, res);
    free(items);
    return rc;
}

CX_API int cx_http_upload_simple(const char *host, int port,
                          const char *user, const char *password,
                          const char *file_path,
                          cx_upload_result_t *res)
{
    cx_upload_req_t req;

    cx_upload_req_default(&req);
    if (host != NULL) {
        snprintf(req.host, sizeof(req.host), "%s", host);
    }
    if (user != NULL) {
        snprintf(req.user, sizeof(req.user), "%s", user);
    }
    if (password != NULL) {
        snprintf(req.password, sizeof(req.password), "%s", password);
    }
    if (file_path != NULL) {
        snprintf(req.file_path, sizeof(req.file_path), "%s", file_path);
    }
    req.port = port;

    return cx_http_upload_file(&req, res);
}

CX_API int cx_upload_probe(const char *host, int port, int use_https, int timeout_ms)
{
    if (host == NULL || host[0] == '\0' || port <= 0 || port > 65535) {
        fprintf(stderr, "[预检] 参数非法: host/port\n");
        return CX_UP_ERR_PARAM;
    }
    if (cx_upload_init() != 0) {
        return CX_UP_ERR_INIT;
    }
    return cx_up_probe_once(host, port, use_https, timeout_ms, 0);
}

CX_API const char *cx_upload_strerror(int code)
{
    switch (code) {
    case CX_UP_OK:            return "成功";
    case CX_UP_ERR_PARAM:     return "参数非法";
    case CX_UP_ERR_FILE:      return "本地文件不可用";
    case CX_UP_ERR_INIT:      return "curl 初始化失败";
    case CX_UP_ERR_CONNECT:   return "连接或传输失败";
    case CX_UP_ERR_TIMEOUT:   return "超时";
    case CX_UP_ERR_AUTH:      return "认证失败(账号/密码)";
    case CX_UP_ERR_SERVER:    return "服务端返回错误";
    case CX_UP_ERR_VERIFY:    return "上传后校验不一致";
    case CX_UP_ERR_UNREACH:   return "目标地址不通(预检失败, 未上传)";
    case CX_UP_ERR_TOOMANY:   return "文件数量超出上限";
    default:                  return "未知错误";
    }
}

CX_API const char *cx_upload_libcurl_version(void)
{
    return curl_version();
}
