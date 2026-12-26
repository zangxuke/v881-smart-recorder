/**
 * @file    cx_http_upload_test.c
 * @brief   cx_http_upload 的命令行测试入口 (client 端)
 *
 * 用法:
 *   ./cx_upload -H 192.168.1.100 -p 8000 -u admin -P 123456 -f ./a.mp4
 *   ./cx_upload -H 127.0.0.1 -p 18181 -u admin -P 123456 \
 *               -f ./a.jpg -f ./b.png -f ./c.heic        # 一次传多张照片
 *   ./cx_upload -H 127.0.0.1 -p 18181 -u admin -P 123456 --photos ./pic
 *
 * 参数:
 *   -H, --host   <ip>       服务器 IP 或域名          (必填)
 *   -p, --port   <port>     服务器端口, 默认 8000
 *   -u, --user   <user>     账号                     (必填)
 *   -P, --pass   <pass>     密码                     (必填)
 *   -f, --file   <path>     本地文件路径, 可重复写多次, 最多 64 个   (必填其一)
 *       --photos <dir>      把目录下的照片(jpg/png/heic...)全部加进来, 可重复
 *   -n, --name   <name>     服务端保存名, 默认取文件名 (只对单文件有意义)
 *       --field  <k=v>      附带普通表单字段, 可重复, 最多 8 个 (如 device_id=CAM01)
 *       --md5    <md5>      预先算好的 MD5, 填了会让服务端校验 (只对单文件有意义)
 *       --raw               用原始 PUT 上传(默认 multipart; 只支持单文件)
 *       --https             走 https
 *       --retries <n>       失败整批重传次数, 默认 0
 *       --limit-rate <mb>   发送限速 MB/s, 默认不限 (弱网模拟/压测用)
 *       --path   <path>     接口路径, 默认 /upload
 *       --no-precheck       跳过上传前的连通性预检(默认会先探一下端口通不通)
 *       --precheck <ms>     预检超时毫秒, 默认 3000
 *       --probe             只探测目标通不通, 不上传(file 可省)
 *   -v, --verbose           打印 curl 详细报文
 *   -h, --help              显示帮助
 */

#include "cx_http_upload.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <dirent.h>

/* Windows 的 msvcrt 不认 %llu, 这里切一下格式串 */
#if defined(_WIN32)
#  define T_U64_FMT "%I64u"
#else
#  define T_U64_FMT "%llu"
#endif

typedef struct {
    time_t t_last;
    int    last_pct;
    int    line_open;
} prog_state_t;

static void on_progress(unsigned long long sent, unsigned long long total,
                        double speed_bps, void *user)
{
    prog_state_t *st = (prog_state_t *)user;
    double pct = (total > 0) ? ((double)sent * 100.0 / (double)total) : 0.0;
    time_t now = time(NULL);

    if (sent < total && now == st->t_last) {
        return;   /* 每秒最多刷一次 */
    }
    st->t_last = now;
    st->last_pct = (int)pct;

    printf("\r[进度] %5.1f%%   %8.2f / %8.2f MB   %7.2f MB/s   ",
           pct,
           (double)sent / (1024.0 * 1024.0),
           (double)total / (1024.0 * 1024.0),
           speed_bps / (1024.0 * 1024.0));
    fflush(stdout);
    st->line_open = 1;

    if (sent >= total) {
        printf("\n");
        st->line_open = 0;
    }
}

static void usage(const char *prog)
{
    printf("用法: %s -H <ip> -p <port> -u <user> -P <pass> -f <file> [-f <file> ...] [选项]\n", prog);
    printf("      %s -H <ip> -p <port> -u <user> -P <pass> --photos <dir> [选项]\n\n", prog);
    printf("  -H, --host    <ip>     服务器 IP 或域名 (必填)\n");
    printf("  -p, --port    <port>   服务器端口, 默认 8000\n");
    printf("  -u, --user    <user>   账号 (必填)\n");
    printf("  -P, --pass    <pass>   密码 (必填)\n");
    printf("  -f, --file    <path>   本地文件路径, 可重复写多次(最多 %d 个)\n", CX_UP_MAX_FILES);
    printf("      --photos  <dir>    把目录下所有照片加进来, 可重复\n");
    printf("  -n, --name    <name>   服务端保存名, 默认取文件名(单文件)\n");
    printf("      --field   <k=v>    附带表单字段, 可重复(最多 %d 个)\n", CX_UP_EXTRA_MAX);
    printf("      --md5     <md5>    预先算好的文件 MD5, 用于服务端校验(单文件)\n");
    printf("      --raw              用原始 PUT 上传 (默认 multipart/form-data, 只支持单文件)\n");
    printf("      --https            走 HTTPS\n");
    printf("      --path    <path>   接口路径, 默认 /upload\n");
    printf("      --retries <n>      失败整批重传次数, 默认 0\n");
    printf("      --limit-rate <mb>  发送限速 MB/s, 默认不限\n");
    printf("      --no-precheck      跳过上传前的连通性预检\n");
    printf("      --precheck <ms>    预检超时毫秒, 默认 3000\n");
    printf("      --probe            只探测目标通不通, 不上传\n");
    printf("  -v, --verbose          打印 curl 详细报文\n");
    printf("  -h, --help             显示本帮助\n\n");
    printf("示例:\n");
    printf("  %s -H 192.168.1.100 -p 8000 -u admin -P 123456 -f ./test.mp4\n", prog);
    printf("  %s -H 127.0.0.1 -p 18181 -u admin -P 123456 -f a.jpg -f b.png\n", prog);
    printf("  %s -H 127.0.0.1 -p 18181 -u admin -P 123456 --photos ./pic --field device_id=CAM01\n", prog);
    printf("  %s -H 10.0.0.9 -p 9000 --probe        # 只问通不通\n", prog);
}

/* 目录下所有照片按名字排序后加入列表 (返回新增个数, <0 表示目录打不开) */
static int collect_photos(const char *dir, const char **out, int max)
{
    DIR *d;
    struct dirent *e;
    int n = 0;
    int i;
    int j;

    d = opendir(dir);
    if (d == NULL) {
        fprintf(stderr, "[错误] 打不开目录: %s\n", dir);
        return -1;
    }
    while ((e = readdir(d)) != NULL) {
        char full[CX_UP_PATH_MAX];
        int len;

        if (e->d_name[0] == '.') {
            continue;
        }
        len = snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        if (len <= 0 || (size_t)len >= sizeof(full)) {
            continue;
        }
        if (!cx_upload_is_photo(full)) {
            continue;
        }
        if (n >= max) {
            fprintf(stderr, "[警告] 目录里照片超过 %d 张, 只取前 %d 张\n", max, max);
            break;
        }
        out[n] = (char *)malloc(strlen(full) + 1);
        if (out[n] == NULL) {
            break;
        }
        strcpy((char *)out[n], full);
        n++;
    }
    closedir(d);

    /* readdir 顺序不定, 排一下便于比对日志 */
    for (i = 1; i < n; i++) {
        for (j = i; j > 0 && strcmp(out[j - 1], out[j]) > 0; j--) {
            const char *t = out[j - 1];
            out[j - 1] = out[j];
            out[j] = t;
        }
    }
    return n;
}

int main(int argc, char **argv)
{
    cx_upload_req_t req;
    cx_upload_result_t res;
    cx_upload_item_t *items;
    prog_state_t st;
    /* 允许命令行收到的文件数比库上限多一点, 这样库的 -10 能被真实测到 */
    const char *files[CX_UP_MAX_FILES + 8];
    const char *host = NULL;
    const char *user = NULL;
    const char *pass = NULL;
    const char *name = NULL;
    const char *md5 = NULL;
    int file_count = 0;
    int port = 8000;
    int probe_only = 0;
    int rc;
    int i;

    cx_upload_req_default(&req);
    memset(&st, 0, sizeof(st));
    memset(files, 0, sizeof(files));

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *next = (i + 1 < argc) ? argv[i + 1] : NULL;

        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if (strcmp(a, "-H") == 0 || strcmp(a, "--host") == 0) {
            if (next == NULL) { usage(argv[0]); return 1; }
            host = next; i++;
        } else if (strcmp(a, "-p") == 0 || strcmp(a, "--port") == 0) {
            if (next == NULL) { usage(argv[0]); return 1; }
            port = atoi(next); i++;
        } else if (strcmp(a, "-u") == 0 || strcmp(a, "--user") == 0) {
            if (next == NULL) { usage(argv[0]); return 1; }
            user = next; i++;
        } else if (strcmp(a, "-P") == 0 || strcmp(a, "--pass") == 0) {
            if (next == NULL) { usage(argv[0]); return 1; }
            pass = next; i++;
        } else if (strcmp(a, "-f") == 0 || strcmp(a, "--file") == 0) {
            if (next == NULL) { usage(argv[0]); return 1; }
            if (file_count >= (int)(sizeof(files) / sizeof(files[0]))) {
                printf("[错误] -f 参数太多(上限 %d)\n", (int)(sizeof(files) / sizeof(files[0])));
                return 1;
            }
            files[file_count++] = next;
            i++;
        } else if (strcmp(a, "--photos") == 0) {
            int n;
            if (next == NULL) { usage(argv[0]); return 1; }
            n = collect_photos(next, &files[file_count],
                               (int)(sizeof(files) / sizeof(files[0])) - file_count);
            if (n < 0) {
                return 1;
            }
            file_count += n;
            printf("[照片] 目录 %s 里找到 %d 张\n", next, n);
            i++;
        } else if (strcmp(a, "-n") == 0 || strcmp(a, "--name") == 0) {
            if (next == NULL) { usage(argv[0]); return 1; }
            name = next; i++;
        } else if (strcmp(a, "--md5") == 0) {
            if (next == NULL) { usage(argv[0]); return 1; }
            md5 = next; i++;
        } else if (strcmp(a, "--field") == 0) {
            int slot = -1;
            int k;
            if (next == NULL) { usage(argv[0]); return 1; }
            for (k = 0; k < CX_UP_EXTRA_MAX; k++) {
                if (req.extra_fields[k] == NULL) { slot = k; break; }
            }
            if (slot < 0) {
                printf("[错误] --field 最多 %d 个\n", CX_UP_EXTRA_MAX);
                return 1;
            }
            req.extra_fields[slot] = next;
            i++;
        } else if (strcmp(a, "--path") == 0) {
            if (next == NULL) { usage(argv[0]); return 1; }
            snprintf(req.url_path, sizeof(req.url_path), "%s", next); i++;
        } else if (strcmp(a, "--retries") == 0) {
            if (next == NULL) { usage(argv[0]); return 1; }
            req.retries = atoi(next); i++;
        } else if (strcmp(a, "--limit-rate") == 0) {
            if (next == NULL) { usage(argv[0]); return 1; }
            req.max_send_speed = (int)(atof(next) * 1024.0 * 1024.0); i++;
        } else if (strcmp(a, "--raw") == 0) {
            req.mode = CX_UP_MODE_RAW_PUT;
        } else if (strcmp(a, "--no-precheck") == 0) {
            req.precheck = 0;
        } else if (strcmp(a, "--precheck") == 0) {
            if (next == NULL) { usage(argv[0]); return 1; }
            req.precheck_timeout_ms = atoi(next); i++;
        } else if (strcmp(a, "--probe") == 0) {
            probe_only = 1;
        } else if (strcmp(a, "--https") == 0) {
            req.use_https = 1;
        } else if (strcmp(a, "-v") == 0 || strcmp(a, "--verbose") == 0) {
            req.verbose = 1;
        } else {
            printf("[错误] 未知参数: %s\n\n", a);
            usage(argv[0]);
            return 1;
        }
    }

    if (host == NULL || (!probe_only && (user == NULL || pass == NULL || file_count == 0))) {
        printf("[错误] %s 均为必填\n\n",
               probe_only ? "-H (--probe 模式只需要 host)" : "-H / -u / -P / -f");
        usage(argv[0]);
        return 1;
    }

    snprintf(req.host, sizeof(req.host), "%s", host);
    snprintf(req.user, sizeof(req.user), "%s", user != NULL ? user : "");
    snprintf(req.password, sizeof(req.password), "%s", pass != NULL ? pass : "");
    if (name != NULL) {
        snprintf(req.remote_name, sizeof(req.remote_name), "%s", name);
    }
    if (md5 != NULL) {
        snprintf(req.md5, sizeof(req.md5), "%s", md5);
    }
    req.port = port;
    req.progress_cb = on_progress;
    req.progress_user = &st;

    /* ---- 只探测不上传 ---- */
    if (probe_only) {
        printf("===== 连通性探测 %s:%d%s =====\n",
               req.host, req.port, req.use_https ? " (https)" : "");
        rc = cx_upload_probe(req.host, req.port, req.use_https,
                             req.precheck_timeout_ms);
        printf(" 结果     : %d (%s)\n", rc, cx_upload_strerror(rc));
        return (rc == CX_UP_OK) ? 0 : 1;
    }

    items = (cx_upload_item_t *)calloc((size_t)file_count, sizeof(*items));
    if (items == NULL) {
        printf("[错误] 内存不足, 文件数 %d\n", file_count);
        return 1;
    }
    for (i = 0; i < file_count; i++) {
        snprintf(items[i].file_path, sizeof(items[i].file_path), "%s", files[i]);
    }
    if (file_count == 1) {
        /* 单文件时把 -n / --md5 带上, 保持老行为 */
        snprintf(items[0].remote_name, sizeof(items[0].remote_name), "%s", req.remote_name);
        snprintf(items[0].md5, sizeof(items[0].md5), "%s", req.md5);
        snprintf(req.file_path, sizeof(req.file_path), "%s", items[0].file_path);
    }

    printf("=================================================\n");
    printf(" 服务器   : %s:%d%s\n", req.host, req.port, req.use_https ? " (https)" : "");
    printf(" 接口     : %s\n", (req.url_path[0] != '\0') ? req.url_path : "/upload");
    printf(" 账号     : %s\n", req.user);
    printf(" 文件数   : %d\n", file_count);
    for (i = 0; i < file_count && i < 10; i++) {
        printf("   #%-2d    : %s  (%s)\n", i + 1, files[i],
               cx_upload_mime_type(files[i]));
    }
    if (file_count > 10) {
        printf("   ...    : 还有 %d 个\n", file_count - 10);
    }
    printf(" 模式     : %s\n", (req.mode == CX_UP_MODE_RAW_PUT) ? "RAW-PUT" : "MULTIPART");
    printf(" 预检     : %s\n", req.precheck ? "开启(先探端口再传)" : "跳过");
    printf(" HTTP库   : %s\n", cx_upload_libcurl_version());
    printf("=================================================\n\n");

    if (file_count == 1) {
        rc = cx_http_upload_file(&req, &res);
    } else {
        rc = cx_http_upload_files(&req, items, file_count, &res);
    }

    if (st.line_open) {
        printf("\n");
    }
    printf("\n---------------- 结果 ----------------\n");
    printf(" 返回码   : %d (%s)\n", rc, cx_upload_strerror(rc));
    printf(" HTTP    : %ld\n", res.http_code);
    printf(" 成功个数 : %d / %d\n", res.uploaded_count, file_count);
    printf(" 总大小   : " T_U64_FMT " 字节\n", res.total_size);
    printf(" 耗时     : %.2f 秒\n", res.elapsed_sec);
    printf(" 平均速率 : %.2f MB/s\n",
           res.speed_bps / (1024.0 * 1024.0));
    if (res.md5_server[0] != '\0') {
        printf(" 服务端MD5: %s\n", res.md5_server);
    }
    if (res.server_msg[0] != '\0') {
        printf(" 服务端响应: %s\n", res.server_msg);
    }
    printf("--------------------------------------\n");

    i = (rc == CX_UP_OK) ? 0 : 1;
    free(items);
    return i;
}
