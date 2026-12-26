#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
upload_server.py —— 文件上传测试服务端 (只依赖 Python 标准库, 无需 pip install)

对接 cx_http_upload.c 的两种上传模式:

  1) POST /upload            multipart/form-data
                             - 文件字段名: file  (可以重复出现多个, 一次收一批照片)
                             - 可选字段:   md5   (客户端算好的 MD5, 单文件时服务端校验)
                             - 其它普通字段(device_id/shot_time...)原样回显给客户端
  2) PUT  /upload?name=xxx   原始字节流 (C 客户端 --raw 模式, 只支持单文件)
                             - 可选头: X-File-Md5 / X-File-Name

  另: GET /health  健康检查, GET /  已上传文件列表

认证: HTTP Basic, 默认 admin/123456
特性: 边收边落盘, 内存占用恒定(约 256KB), 支持 500MB+ 文件; 收完算 MD5 回传.
      一次请求可以带多个文件(上限 MAX_FILES), 逐个落盘, 重名自动加 _1/_2 后缀.

用法:
  python3 upload_server.py
  python3 upload_server.py --host 0.0.0.0 --port 8000 --user admin --password 123456 --dir ./uploads
  python3 upload_server.py --no-auth            # 关闭认证, 方便内网调试
  python3 upload_server.py --max-size 2048      # 限制单个文件 2048MB
"""

import argparse
import base64
import hashlib
import hmac
import json
import os
import socket
import sys
import threading
import time
import traceback
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit

CHUNK = 256 * 1024          # 每次读 256KB
FIELD_MAX = 4096            # 普通表单字段最大长度
MAX_FILES = 64              # 一次 multipart 最多收多少个文件(与 C 库 CX_UP_MAX_FILES 对齐)


# ----------------------------------------------------------------------
# 异常
# ----------------------------------------------------------------------
class MultipartError(Exception):
    """报文格式错误 / 传输中断"""


# ----------------------------------------------------------------------
# 带界线的请求体读取器 (只缓冲一个小窗口, 不会把整个 body 读进内存)
# ----------------------------------------------------------------------
class BodyStream:
    def __init__(self, rfile, length, chunk=CHUNK):
        self.rfile = rfile
        self.left = length          # 还没从 socket 读的字节数
        self.chunk = chunk
        self.buf = b""              # 已读入内存待处理的窗口

    def _fill(self):
        if self.left <= 0:
            return False
        data = self.rfile.read(min(self.chunk, self.left))
        if not data:
            self.left = 0
            return False
        self.left -= len(data)
        self.buf += data
        return True

    def read_line(self, limit=8192):
        """读到 \\n 为止 (含), 返回 bytes; 读不到返回 b'' """
        while b"\n" not in self.buf:
            if len(self.buf) > limit:
                raise MultipartError("请求头行过长")
            if not self._fill():
                line, self.buf = self.buf, b""
                return line
        i = self.buf.index(b"\n") + 1
        line, self.buf = self.buf[:i], self.buf[i:]
        return line

    def copy_until(self, marker, sink):
        """把数据写给 sink, 直到遇到 marker; 消费掉 marker. 返回是否找到."""
        m = len(marker)
        while True:
            i = self.buf.find(marker)
            if i >= 0:
                if i:
                    sink.write(self.buf[:i])
                self.buf = self.buf[i + m:]
                return True
            keep = m - 1
            if len(self.buf) > keep:
                data = self.buf[:-keep]
                self.buf = self.buf[-keep:]
                if data:
                    sink.write(data)
            if not self._fill():
                if self.buf:
                    sink.write(self.buf)
                    self.buf = b""
                return False

    def drain(self):
        """丢弃剩余字节, 保证连接可复用"""
        self.buf = b""
        while self.left > 0:
            data = self.rfile.read(min(self.chunk, self.left))
            if not data:
                break
            self.left -= len(data)


class FileSink:
    """边收边写盘 + 计算 MD5 + 打印进度"""

    def __init__(self, path, max_size=0):
        self.path = path
        self.max_size = max_size
        self.fp = open(path, "wb")
        self.hash = hashlib.md5()
        self.size = 0
        self.t0 = time.time()
        self.t_print = self.t0
        self.printed = False

    def write(self, data):
        self.size += len(data)
        if self.max_size and self.size > self.max_size:
            raise MultipartError("文件超过上限 %d 字节" % self.max_size)
        self.fp.write(data)
        self.hash.update(data)
        now = time.time()
        if now - self.t_print >= 1.0:
            self.t_print = now
            cost = max(now - self.t0, 1e-6)
            sys.stdout.write("\r    接收中: %8.2f MB   %7.2f MB/s   "
                             % (self.size / 1048576.0, self.size / cost / 1048576.0))
            sys.stdout.flush()
            self.printed = True

    def end_progress(self):
        """有进度行输出过才需要擦掉"""
        if self.printed:
            sys.stdout.write("\r" + " " * 72 + "\r")
            sys.stdout.flush()
            self.printed = False

    def close(self):
        try:
            self.fp.close()
        except Exception:
            pass

    def digest(self):
        return self.hash.hexdigest()


class BufferSink:
    """普通表单字段 (md5 / name), 超长报错"""

    def __init__(self, limit=FIELD_MAX):
        self.data = bytearray()
        self.limit = limit

    def write(self, data):
        if len(self.data) + len(data) > self.limit:
            raise MultipartError("表单字段过长")
        self.data.extend(data)


# ----------------------------------------------------------------------
# multipart 解析
# ----------------------------------------------------------------------
def parse_content_disposition(value):
    name = None
    filename = None
    for item in value.split(";")[1:]:
        k, _, v = item.partition("=")
        k = k.strip().lower()
        v = v.strip()
        if len(v) >= 2 and v[0] == '"' and v[-1] == '"':
            v = v[1:-1]
        if k == "name":
            name = v
        elif k == "filename":
            filename = v
    return name, filename


def safe_filename(name, default="upload.bin"):
    name = (name or "").replace("\\", "/").split("/")[-1].strip()
    name = name.replace("\x00", "")
    if name in ("", ".", ".."):
        return default
    return name[:200]


def unique_path(dest_dir, name):
    """同名文件不覆盖, 自动加 _1 / _2 后缀"""
    base, ext = os.path.splitext(name)
    cand = os.path.join(dest_dir, name)
    i = 1
    while os.path.exists(cand):
        cand = os.path.join(dest_dir, "%s_%d%s" % (base, i, ext))
        i += 1
    return cand


def parse_multipart(stream, boundary, dest_dir, max_size):
    """流式解析 multipart, 返回 {"fields": {...}, "files": [...]}"""
    marker = b"\r\n--" + boundary
    result = {"fields": {}, "files": []}

    line = stream.read_line()
    if not line:
        raise MultipartError("请求体为空")
    if not line.startswith(b"--" + boundary):
        raise MultipartError("首个分隔符不匹配: %r" % line[:40])
    if line.rstrip(b"\r\n").endswith(b"--"):
        raise MultipartError("空的 multipart 报文")

    while True:
        headers = {}
        while True:
            hl = stream.read_line()
            if not hl:
                raise MultipartError("读取分片头时请求体结束")
            hl = hl.rstrip(b"\r\n")
            if hl == b"":
                break
            key, _, val = hl.partition(b":")
            headers[key.strip().lower().decode("latin-1")] = \
                val.strip().decode("utf-8", "replace")

        disp = headers.get("content-disposition", "")
        field_name, filename = parse_content_disposition(disp)

        if filename is not None:
            fname = safe_filename(filename)
            tmp = os.path.join(dest_dir, ".part-" + uuid.uuid4().hex)
            sink = FileSink(tmp, max_size)
            try:
                found = stream.copy_until(marker, sink)
            finally:
                sink.close()
            if not found:
                try:
                    os.unlink(tmp)
                except OSError:
                    pass
                raise MultipartError("没找到文件结束分隔符 (客户端可能中断了)")
            sink.end_progress()
            if len(result["files"]) >= MAX_FILES:
                try:
                    os.unlink(tmp)
                except OSError:
                    pass
                raise MultipartError("一次最多 %d 个文件" % MAX_FILES)
            result["files"].append({
                "name": fname,
                "tmp": tmp,
                "size": sink.size,
                "md5": sink.digest(),
            })
        else:
            buf = BufferSink()
            if not stream.copy_until(marker, buf):
                raise MultipartError("没找到字段结束分隔符")
            if field_name:
                result["fields"][field_name] = bytes(buf.data).decode("utf-8", "replace")

        # marker 之后: b"--\r\n"(整体结束) 或 b"\r\n"(还有下一片)
        tail = stream.read_line()
        if not tail:
            raise MultipartError("分隔符后请求体结束")
        if tail.startswith(b"--"):
            break
        if tail.strip() == b"":
            continue
        raise MultipartError("分隔符格式异常: %r" % tail[:40])

    return result


# ----------------------------------------------------------------------
# HTTP 处理
# ----------------------------------------------------------------------
class UploadHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "CxUploadServer/1.0"
    sys_version = ""

    # 由 main() 注入
    AUTH_USER = "admin"
    AUTH_PASS = "123456"
    NO_AUTH = False
    DEST_DIR = "uploads"
    MAX_SIZE = 0
    VERBOSE = False

    # ---------------- 基础设施 ----------------
    def log_message(self, fmt, *args):
        sys.stdout.write("%s [%s] %s\n" % (time.strftime("%m-%d %H:%M:%S"),
                                           self.client_address[0], fmt % args))
        sys.stdout.flush()

    def _send_json(self, code, obj, extra=None, close=False):
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        try:
            self.send_response(code)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            if extra:
                for k, v in extra.items():
                    self.send_header(k, v)
            if close:
                self.send_header("Connection", "close")
                self.close_connection = True
            self.end_headers()
            self.wfile.write(body)
            self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            self.close_connection = True

    def _auth_ok(self):
        if self.NO_AUTH:
            return True
        header = self.headers.get("Authorization", "")
        if not header.lower().startswith("basic "):
            return False
        try:
            raw = base64.b64decode(header[6:].strip(), validate=False).decode("utf-8", "replace")
        except Exception:
            return False
        user, _, pwd = raw.partition(":")
        ok_u = hmac.compare_digest(user, self.AUTH_USER)
        ok_p = hmac.compare_digest(pwd, self.AUTH_PASS)
        return ok_u and ok_p

    def _reject_auth(self):
        self.log_message("认证失败")
        self._send_json(401, {"code": 401, "msg": "unauthorized: bad user/password"},
                        extra={"WWW-Authenticate": 'Basic realm="upload"'}, close=True)

    def handle_expect_100(self):
        # 客户端(含 libcurl)发大 body 前会先发 Expect: 100-continue,
        # 在这里先判权限, 密码错了就不用把 500MB 传完了
        if not self._auth_ok():
            self._reject_auth()
            return False
        return super().handle_expect_100()

    def _content_length(self):
        raw = self.headers.get("Content-Length", "")
        if not raw:
            return -1
        try:
            return int(raw)
        except ValueError:
            return -1

    # ---------------- 路由 ----------------
    def do_GET(self):
        path = urlsplit(self.path).path
        if path.rstrip("/") == "/health":
            self._send_json(200, {"code": 0, "msg": "ok", "time": int(time.time())})
            return
        if path == "/" or path == "":
            files = []
            try:
                for n in sorted(os.listdir(self.DEST_DIR)):
                    if n.startswith("."):
                        continue
                    p = os.path.join(self.DEST_DIR, n)
                    if os.path.isfile(p):
                        files.append({"name": n, "size": os.path.getsize(p)})
            except OSError:
                pass
            body = json.dumps({"code": 0, "dir": os.path.abspath(self.DEST_DIR),
                               "count": len(files), "files": files},
                              ensure_ascii=False, indent=2).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        self._send_json(404, {"code": 404, "msg": "not found"}, close=True)

    def do_POST(self):
        path = urlsplit(self.path).path
        if path.rstrip("/") != "/upload":
            self._send_json(404, {"code": 404, "msg": "not found, 请用 /upload"}, close=True)
            return
        if not self._auth_ok():
            self._reject_auth()
            return

        ctype = self.headers.get("Content-Type", "")
        if not ctype.lower().startswith("multipart/form-data"):
            self._send_json(415, {"code": 415, "msg": "需要 multipart/form-data"}, close=True)
            return
        boundary = None
        for item in ctype.split(";")[1:]:
            k, _, v = item.partition("=")
            if k.strip().lower() == "boundary":
                boundary = v.strip().strip('"')
        if not boundary:
            self._send_json(400, {"code": 400, "msg": "缺少 boundary"}, close=True)
            return

        length = self._content_length()
        if length <= 0:
            self._send_json(411, {"code": 411, "msg": "需要 Content-Length"}, close=True)
            return
        # 粗筛: 单文件上限 * 最大文件数; 单个文件的精确上限由 FileSink 逐个卡
        if self.MAX_SIZE and length > self.MAX_SIZE * MAX_FILES:
            self._send_json(413, {"code": 413, "msg": "请求体超过上限"}, close=True)
            return

        self.log_message("开始接收 multipart, Content-Length=%.2f MB",
                         length / 1048576.0)
        t0 = time.time()
        stream = BodyStream(self.rfile, length)
        try:
            info = parse_multipart(stream, boundary.encode("latin-1"),
                                   self.DEST_DIR, self.MAX_SIZE)
        except MultipartError as e:
            self.log_message("报文错误: %s", e)
            self._send_json(400, {"code": 400, "msg": str(e)}, close=True)
            return
        except Exception as e:                      # noqa: BLE001
            traceback.print_exc()
            self._send_json(500, {"code": 500, "msg": "服务端异常: %s" % e}, close=True)
            return
        stream.drain()

        self._finish(info, t0, "multipart")

    def do_PUT(self):
        parts = urlsplit(self.path)
        if parts.path.rstrip("/") != "/upload":
            self._send_json(404, {"code": 404, "msg": "not found, 请用 /upload"}, close=True)
            return
        if not self._auth_ok():
            self._reject_auth()
            return

        qs = parse_qs(parts.query)
        name = (qs.get("name", [""])[0]
                or self.headers.get("X-File-Name", "")
                or "upload.bin")
        fname = safe_filename(name)

        length = self._content_length()
        if length <= 0:
            self._send_json(411, {"code": 411, "msg": "需要 Content-Length"}, close=True)
            return
        if self.MAX_SIZE and length > self.MAX_SIZE:
            self._send_json(413, {"code": 413, "msg": "请求体超过上限"}, close=True)
            return

        self.log_message("开始接收 PUT, 文件名=%s, %.2f MB", fname, length / 1048576.0)
        t0 = time.time()
        tmp = os.path.join(self.DEST_DIR, ".part-" + uuid.uuid4().hex)
        sink = FileSink(tmp, self.MAX_SIZE)
        left = length
        try:
            while left > 0:
                data = self.rfile.read(min(CHUNK, left))
                if not data:
                    raise MultipartError("连接中断, 还差 %d 字节" % left)
                left -= len(data)
                sink.write(data)
        except (MultipartError, ConnectionResetError, BrokenPipeError) as e:
            sink.close()
            try:
                os.unlink(tmp)
            except OSError:
                pass
            self.log_message("接收失败: %s", e)
            self._send_json(400, {"code": 400, "msg": str(e)}, close=True)
            return
        sink.close()
        sink.end_progress()

        info = {"fields": {}, "files": [{"name": fname, "tmp": tmp,
                                         "size": sink.size, "md5": sink.digest()}]}
        cli_md5 = self.headers.get("X-File-Md5", "").strip()
        if cli_md5:
            info["fields"]["md5"] = cli_md5
        self._finish(info, t0, "raw-put")

    # ---------------- 收尾: 校验 + 落盘 + 应答 ----------------
    def _finish(self, info, t0, mode):
        files = info.get("files") or []
        if not files:
            self._send_json(400, {"code": 400, "msg": "没有收到 file 字段"}, close=True)
            return

        def drop_tmp(items):
            for it in items:
                try:
                    os.unlink(it["tmp"])
                except OSError:
                    pass

        cost = max(time.time() - t0, 1e-6)
        cli_md5 = (info["fields"].get("md5") or "").strip().lower()

        # 整包 MD5 只有单文件时才有意义(一个 md5 字段对不上多份文件)
        if len(files) == 1 and cli_md5 and cli_md5 != files[0]["md5"]:
            drop_tmp(files)
            self.log_message("MD5 不一致: 客户端 %s, 服务端 %s", cli_md5, files[0]["md5"])
            self._send_json(400, {"code": 400, "msg": "md5 mismatch",
                                  "size": files[0]["size"],
                                  "server_md5": files[0]["md5"]}, close=True)
            return

        saved = []
        total = 0
        for idx, f in enumerate(files):
            final = unique_path(self.DEST_DIR, f["name"])
            try:
                os.replace(f["tmp"], final)
            except OSError as e:
                # 本批还没落盘的临时文件清掉, 已落盘的保留(便于排查)
                drop_tmp(files[idx:])
                self.log_message("保存失败: %s", e)
                self._send_json(500, {"code": 500, "msg": "保存失败: %s" % e}, close=True)
                return

            got = os.path.basename(final)
            saved.append({"name": got, "size": f["size"], "md5": f["md5"]})
            total += f["size"]
            if len(files) > 1:
                self.log_message("[完成] %s  %d/%d  %s  %.2f MB  md5=%s",
                                 mode, idx + 1, len(files), got,
                                 f["size"] / 1048576.0, f["md5"])
            else:
                self.log_message("[完成] %s  %s  %.2f MB  %.2f MB/s  md5=%s",
                                 mode, got, f["size"] / 1048576.0,
                                 total / cost / 1048576.0, f["md5"])

        resp = {
            "code": 0,
            "msg": "ok",
            "count": len(saved),
            "size": total,
            "fields": info["fields"],     # 放在 files 之前: 客户端只保留响应前 512 字节
            "files": saved,
            "elapsed": round(cost, 3),
            "speed_mbps": round(total / cost / 1048576.0, 2),
        }
        # 单文件时把顶层 name/md5 也带上, 兼容只认这两个字段的老客户端
        if len(saved) == 1:
            resp["name"] = saved[0]["name"]
            resp["md5"] = saved[0]["md5"]
        self._send_json(200, resp)


class UploadServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True
    request_queue_size = 32


def main():
    ap = argparse.ArgumentParser(description="文件上传测试服务端(视频/照片/批量)")
    ap.add_argument("--host", default="0.0.0.0", help="监听地址, 默认 0.0.0.0")
    ap.add_argument("--port", type=int, default=8000, help="监听端口, 默认 8000")
    ap.add_argument("--user", default="admin", help="认证账号, 默认 admin")
    ap.add_argument("--password", default="123456", help="认证密码, 默认 123456")
    ap.add_argument("--dir", default="uploads", help="文件保存目录, 默认 ./uploads")
    ap.add_argument("--max-size", type=int, default=0,
                    help="单文件上限(MB), 0 表示不限制")
    ap.add_argument("--no-auth", action="store_true", help="关闭 Basic 认证")
    args = ap.parse_args()

    dest = os.path.abspath(args.dir)
    os.makedirs(dest, exist_ok=True)

    UploadHandler.AUTH_USER = args.user
    UploadHandler.AUTH_PASS = args.password
    UploadHandler.NO_AUTH = args.no_auth
    UploadHandler.DEST_DIR = dest
    UploadHandler.MAX_SIZE = args.max_size * 1024 * 1024

    # 拼一个对外可用地址提示
    try:
        ip = socket.gethostbyname(socket.gethostname())
    except OSError:
        ip = "127.0.0.1"

    print("=" * 62)
    print(" 大文件上传测试服务端")
    print(" 监听      : %s:%d" % (args.host, args.port))
    print(" 本机地址  : http://%s:%d" % (ip, args.port))
    print(" 保存目录  : %s" % dest)
    print(" 认证      : %s" % ("关闭" if args.no_auth else "%s / %s" % (args.user, args.password)))
    print(" 上限      : %s" % ("不限" if not args.max_size else "%d MB" % args.max_size))
    print("-" * 62)
    print(" 接口:")
    print("   POST /upload           multipart, 字段名 file (可重复, 一次最多 %d 个)" % MAX_FILES)
    print("   PUT  /upload?name=xxx  原始字节流")
    print("   GET  /health           健康检查")
    print("=" * 62)
    sys.stdout.flush()

    srv = UploadServer((args.host, args.port), UploadHandler)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        print("\n退出中...")
    finally:
        srv.server_close()


if __name__ == "__main__":
    main()
