# HTTP 文件上传（视频 / 照片）

把「上传一个 500MB 的 MP4、或者一批照片到服务器」封装成一个可复用的 C 模块（v1.2.0），
配一个零依赖的 Python 服务端用来联调。

- 全程流式，500MB 传输时进程内存恒定（实测 32MB，20 张照片一批时也是 31MB）
- **一个库同时管视频和照片**：单文件、多文件批量、整个照片目录一次传完
- `Content-Type` 按扩展名自动判定（`.jpg`→`image/jpeg`、`.mp4`→`video/mp4`），
  不再像 1.1.0 那样写死 `video/mp4` —— 这是加照片支持时顺手修掉的老问题
- 上传前先探测目标是否可达，**地址不通直接返回 `-9`，一个字节都不发**
- 一份源码同时产出 `.a` 静态库和 `.so` 动态库，支持交叉编译到嵌入式板子
- 一条命令打出交付包（库 + 一个头文件），对方拿去就能自己部署
- 对接**对方平台**（记录仪接口 v0.0.1，token 鉴权）另有一份完整脚本 + 现成素材，
  见 [第 8 节](#8-记录仪平台对接图片--视频上传)

---

## 1. 文件说明

| 文件 | 作用 |
| --- | --- |
| `cx_http_upload.h` | **核心**：对外接口、请求/结果结构体、返回码 |
| `cx_http_upload.c` | **核心**：libcurl 流式上传、多文件批量、MIME 判定、连通性预检、Basic 认证、进度、超时、重试、校验 |
| `Makefile` | 构建：多编译器/交叉编译、`.a`/`.so`、打包交付 |
| `cx_http_upload_test.c` | 命令行客户端，参数就是 IP/端口/账号/密码/文件名（`-f` 可重复，或 `--photos <目录>`） |
| `upload_server.py` | Python 服务端（仅标准库），流式落盘 + MD5 校验，一次可收多个文件，供联调 |
| `upload_mp4.sh` | **日常上传用这个**，配置写在 `upload.conf`，跑完告诉你文件落在哪 |
| `upload.conf` | `upload_mp4.sh` 的配置（纯文本 `KEY=VALUE`） |
| `run_test.sh` | 一键端到端自测，11 步含照片批量与反向用例 |
| `bootstrap.sh` | 没有 sudo 时用它补齐编译环境（把 libcurl 头文件解到 `third_party/`） |
| `send_media.sh` | **对方平台联调用这个**：换 token + 按 manifest 批量上传图片/视频，见第 8 节 |
| `test_media/` | 测试素材：4 张图片 + 3 段 MP4 + `manifest.tsv`，命名规则见第 8.4 节 |

产物目录（都可以随手删，已在 `.gitignore` 里）：

```
lib/     libcxhttpupload.a  libcxhttpupload.so.1.2.0（+ .so.1 / .so 软链）
build/   cx_upload（测试客户端）
dist/    交付包 cxhttpupload-<版本>-<架构>-{static,shared}.tar.gz
```

---

## 2. 快速开始

```bash
cd http_upload

# ① 环境：有 sudo 就一条命令；没有就跑 bootstrap.sh（不需要 root）
sudo apt install -y gcc make libcurl4-openssl-dev python3
# 或者：./bootstrap.sh

# ② 编译
make

# ③ 传文件（改 upload.conf 或直接给参数）
./upload_mp4.sh -f ~/smart-recorder/http_upload/test.mp4 -n abd.mp4
```

上传成功后文件在 **`uploads/`** 目录：

```
~/smart-recorder/http_upload/uploads/abd.mp4
```

`upload_mp4.sh` 会自己完成：检查文件 → 必要时 `make` → 端口上没有服务端就后台起一个
→ 算本地 MD5 → 上传 → 比对服务端 MD5 → 打印落盘绝对路径。

---

## 3. 配置：三种方式，优先级从高到低

**① 命令行参数**（不改任何文件）

```bash
./upload_mp4.sh -f /path/to/a.mp4 -n a.mp4
./upload_mp4.sh -f /path/to/a.mp4 -H 10.0.0.9 -p 18181 -u admin -P 123456 -d uploads
```

**② `upload.conf`**（推荐，纯文本，一行一个）

```ini
SERVER_IP=127.0.0.1
PORT=18181
USER=admin
PASS=123456
FILE=~/smart-recorder/http_upload/test.mp4
NAME=abd.mp4            # 留空 = 用本地文件名；记得带扩展名
SAVE_DIR=uploads        # 相对脚本目录，也可写绝对路径
```

这个文件是**逐行解析**的，不会被 shell 当代码执行——写错一行最多被忽略并提示，
不会出现 `错误的替换`。Windows 记事本的 CRLF 换行也兼容。

**③ 脚本内默认值**（`upload.conf` 存在时会覆盖它，容易踩坑，不建议）

脚本每次启动会打印 `(脚本 v1.2)` 和 `配置来源: upload.conf (7 项)`，
一眼能确认跑的是哪一版、读了哪份配置。

---

## 4. 手工调用客户端

```bash
# multipart（默认）
./build/cx_upload -H 192.168.1.52 -p 8124 -u admin -P 123456 -f ./big.mp4

# 带 MD5，让服务端一起校验
./build/cx_upload -H 192.168.1.52 -p 8124 -u admin -P 123456 -f ./big.mp4 \
                  --md5 1617a4d029f29317d7c6c2a1cfc024ee

# 原始 PUT 模式 + 失败重传 2 次 + 打印报文
./build/cx_upload -H 192.168.1.52 -p 8124 -u admin -P 123456 -f ./big.mp4 \
                  --raw --retries 2 -v

# 只问通不通，不上传（不需要 -u/-P/-f）
./build/cx_upload -H 192.168.1.52 -p 8124 --probe

# 跳过预检，直接传（老行为）
./build/cx_upload ... --no-precheck
```

`./build/cx_upload -h` 看全部参数。

### 传照片

`-f` 可以重复写，一个请求把几张一起发上去（服务端一次收齐，只做一次认证）：

```bash
# 3 张照片，一个 multipart 请求
./build/cx_upload -H 192.168.1.52 -p 8124 -u admin -P 123456 \
                  -f ./pic/a.jpg -f ./pic/b.png -f ./pic/c.heic

# 整个目录的照片（只挑 jpg/png/heic/gif/bmp/webp/tif/dng，其它文件自动跳过）
./build/cx_upload -H 192.168.1.52 -p 8124 -u admin -P 123456 --photos ./pic

# 顺带把业务字段带上（服务端原样回显，可存进数据库）
./build/cx_upload -H 192.168.1.52 -p 8124 -u admin -P 123456 --photos ./pic \
                  --field device_id=CAM-01 --field shot_time=2026-11-30T12:00:00
```

单个 mp4 和单张照片走的是同一条路径，`-f` 写一次就是单文件上传。

---

## 5. Python 服务端

```bash
python3 upload_server.py                                   # 0.0.0.0:8000, admin/123456
python3 upload_server.py --port 18181 --dir uploads        # 换端口和落盘目录
python3 upload_server.py --no-auth                         # 内网调试关认证
python3 upload_server.py --max-size 2048                   # 单文件上限 2GB
```

接口：

| 方法 | 路径 | 说明 |
| --- | --- | --- |
| POST | `/upload` | `multipart/form-data`，字段 `file`（**可以重复出现多个**，一次最多 64 个），可选字段 `md5` |
| PUT | `/upload?name=xxx.mp4` | 原始字节流，可选头 `X-File-Md5`（只支持单文件） |
| GET | `/health` | 健康检查 |
| GET | `/` | 已上传文件列表 |

单文件成功应答（老格式，字段不变）：

```json
{"code":0,"msg":"ok","count":1,"size":524288000,"fields":{},
 "files":[{"name":"big.mp4","size":524288000,"md5":"1617a4d0..."}],
 "name":"big.mp4","md5":"1617a4d0...","elapsed":0.93,"speed_mbps":535.96}
```

一批照片成功应答：

```json
{"code":0,"msg":"ok","count":3,"size":3756801,
 "fields":{"device_id":"CAM-01","shot_time":"2026-11-30T12:00:00"},
 "files":[{"name":"a.jpg","size":2048000,"md5":"..."},
          {"name":"b.png","size":1100801,"md5":"..."},
          {"name":"c.heic","size":608000,"md5":"..."}],
 "elapsed":0.21,"speed_mbps":17.1}
```

客户端会自己核对 `count` 和 `size`，对不上返回 `-8`（`CX_UP_ERR_VERIFY`）。
落盘重名不覆盖，自动加 `_1`、`_2` 后缀；`fields` 原样回显，便于确认业务字段送达。

失败：`401` 认证失败、`400` 报文/MD5 不一致、`413` 超上限、`411` 缺 `Content-Length`。

---

## 6. 连通性预检（上传前先问"通不通"）

老行为是直接发起上传，地址不通时要等**连接超时才失败**（默认 10 秒），
弱网/断网现场还会反复重试。现在上传前先做一次 TCP 探测：

```
cx_http_upload_file()
   ├── 1. 本地文件检查（打不开直接 -2，不发网络请求）
   ├── 2. 连通性预检（连不上直接 -9，不发一个字节）   ← 新增
   ├── 3. 拼 URL / 认证 / 组报文
   └── 4. 真正上传
```

**默认开启**，用 `req.precheck = 0` 关掉。超时默认 3 秒（`req.precheck_timeout_ms`）。

### 单独调用

```c
/* 传之前先问一句，不通就别传了 */
if (cx_upload_probe("192.168.1.100", 8000, 0 /*use_https*/, 0 /*默认3s*/) != CX_UP_OK) {
    printf("服务器不通，这次不传了\n");
    return;
}
cx_http_upload_file(&req, &res);
```

返回值只有三种：`CX_UP_OK`（通）、`CX_UP_ERR_UNREACH`（-9 不通）、
`CX_UP_ERR_PARAM`（-1 参数错）。

### 这个"通"判的是什么

判的是**端口能不能连上**（TCP 三次握手成功；https 会顺带把 TLS 握手做完，
但预检不校验证书，上传时仍按 `req.verify_tls` 严格校验）。

它**不判断**对端是不是我们的 HTTP 服务：端口开着但跑的是别的程序，
预检会通过，直到上传时由 HTTP 状态码报错（`-7`）。想要更严格的检查，
把 `cx_upload_probe` 换成一次 `GET /health` 即可，但那就和具体服务端耦合了。

### 实现要点

用 libcurl 的 `CURLOPT_CONNECT_ONLY` 做，不自己写 socket：

- 不引入 `winsock2` / `sys/socket.h` 的平台分支，交叉编译到任何板子都一样；
- DNS、IPv6、多地址轮询都由 libcurl 处理（域名解析到多个 IP 时，连上任意一个就算通）；
- 显式设 `CURLOPT_PROXY ""` 强制直连，避免机器上配了 `http_proxy` 把内网探测
  发到代理去，造成"假通"。

---

## 7. 测试

### 一键自测

```bash
chmod +x run_test.sh && ./run_test.sh
```

11 步：环境检查 → 编译 → 产物与链接关系 → 起服务端 → 生成测试文件 → 1MB 冒烟 →
500MB multipart → 500MB PUT → 限速下采样服务端内存 → 反向用例（错密码/错端口/文件不存在）
→ **照片（单张/批量/目录/字段/空文件）** → 局域网 IP 再走一遍。
最后打印 `通过 / 失败 / 跳过` 汇总，退出码 0/1。

照片那一步会现场生成 4 张图（两张 png、一张 jpg、一张中文名 png）外加一个 `readme.txt`，
验证三件事：一个请求能带多张、`--photos` 只挑图片、`--field` 的业务字段真的到了服务端。

```bash
./run_test.sh --size 100          # 小一点，快
./run_test.sh --skip-build        # 已编好，只跑联调
./run_test.sh --port 18181        # 换端口（18080 被占用时）
./run_test.sh --server-ip 10.0.0.9  # 客户端指向另一台机器
```

失败看日志：`_test/server.log`、`_test/c*.log`。

### 手工分阶段验证

原则：**先小后大、先本机后跨机、先正常后异常**。

**阶段 1：冒烟（1 分钟）**

```bash
# 终端 A
python3 upload_server.py --port 8000 --dir ./uploads
# 终端 B
head -c 10M /dev/urandom > /tmp/small.bin
./build/cx_upload -H 127.0.0.1 -p 8000 -u admin -P 123456 -f /tmp/small.bin
```

通过：客户端打印 `返回码 : 0 (成功)`，终端 A 打印 `[完成] multipart small.bin ...`，
`uploads/` 下能看到文件。

**阶段 2：500MB + MD5 双向校验**

```bash
dd if=/dev/urandom of=/tmp/big.mp4 bs=1M count=500     # 或直接用真实录像
md5sum /tmp/big.mp4
./build/cx_upload -H 127.0.0.1 -p 8000 -u admin -P 123456 -f /tmp/big.mp4 \
                  --md5 $(md5sum /tmp/big.mp4 | cut -d' ' -f1)
md5sum uploads/big.mp4
```

通过标准：**三个 32 位十六进制串一模一样**——源文件、客户端打印的 `服务端MD5`、
`uploads/` 里落盘文件。这一步过了，功能就算通了。

> `dd` 造的是随机字节，扩展名虽然叫 mp4 但播放器打不开；验上传链路、MD5、
> 分块、进度完全够用。要"传上去能播"，直接用一段真实录像更省事。

**阶段 3：异常场景（上线前必须过）**

| 场景 | 命令 | 期望 |
| --- | --- | --- |
| **地址不通** | `-p 1` 或错 IP | **`-9`，3 秒内返回，日志显示"预检连不上"** |
| 密码错 | `-P wrongpass` | `-6`，服务端立刻 401，**不会白传 500MB** |
| 文件不存在 | `-f /tmp/none.mp4` | `-2`，不发任何网络请求 |
| MD5 故意写错 | `--md5 000000...` | `-8`，服务端删临时文件，`uploads/` 不多出文件 |
| 传到一半 Ctrl+C | — | 服务端不留 `.part-*` 垃圾 |

预检到底省了多少时间，两条命令就能对比出来：

```bash
time ./build/cx_upload -H 10.255.255.1 -p 8000 -u a -P b -f /tmp/small.bin --no-precheck
time ./build/cx_upload -H 10.255.255.1 -p 8000 -u a -P b -f /tmp/small.bin
```

前者要等连接超时（10 秒），后者 3 秒内就返回 `-9`。

---

## 8. 记录仪平台对接：图片 / 视频上传

这一节对接的是**对方的平台**（《记录仪_上传对接_接口文档 v0.0.1》），
跟本仓库自带的 `upload_server.py` 不是一套协议。差别在鉴权：

| | 本仓库 `upload_server.py` | 对方平台 |
| --- | --- | --- |
| 鉴权 | HTTP Basic（用户名:密码） | 先换 **userToken**，再放进 `Authorization` 头 |
| 字段 | `file` + 可选 `md5` | `file` `fileName` `fileType` `deviceSerialNumber` `startTime` `endTime` `recordDuration` |

### 8.1 三个地址

| 用途 | 方法 | 地址 |
| --- | --- | --- |
| 换 token | POST | `http://203.0.113.10:28081/api/user/getUserToken` |
| 表单上传 | POST | `http://203.0.113.10:28081/api/media/uploadFormDataFile` |
| 原始流上传 | POST | `http://203.0.113.10:28081/api/media/uploadOrionFlow` |

### 8.2 密码怎么算（最容易错的一步）

以下用演示账号 `demo-user` / `DemoPass123!`、密钥 `0123456789abcdef` 举例（实际账号由平台下发，
**不要写进代码仓库**，用 `send_media.conf` 或环境变量传入）。明文密码**不能明文发**：
平台要求「AES-128 ECB PKCS5Padding，加工：双重 Base64 编码」，顺序是「先加密，再 Base64，再 Base64」：

```bash
KEY_HEX=$(printf '0123456789abcdef' | od -An -tx1 | tr -d ' \n')     # 30313233343536373839616263646566
E1=$(printf 'DemoPass123!' | openssl enc -aes-128-ecb -K "$KEY_HEX" -nosalt -a -A)
E2=$(printf '%s' "$E1" | openssl base64 -A)
echo "$E2"
# aEIyWmp5a05KSlF3NDJZTThQM2Nhdz09
```

`aEIyWmp5a05KSlF3NDJZTThQM2Nhdz09` 就是请求里的 `password`。
明文和密钥不变，这个串就一直不变；换账号/密钥后要重新算。

换 token：

```bash
curl -sS -X POST http://203.0.113.10:28081/api/user/getUserToken \
  -H 'Content-Type: application/json' \
  -d '{"userName":"demo-user","password":"aEIyWmp5a05KSlF3NDJZTThQM2Nhdz09"}'
```

```json
{"code":0,"msg":"成功","data":"39a44b7749a218dc88f0...d449dadf"}
```

`data` 就是 token（192 个字符），**直接原样放进 `Authorization` 头，不加 `Bearer `**。

> 踩过的坑：另一种更直觉的理解「先把明文 Base64 一次再加密」是**错的**，
> 实测返回 `{"code":-1,"msg":"未查询到用户信息，无法获取到token"}`。
> 另外 `code:0` 就代表成功，`data` 可能是 `null`，别拿 `data` 判断成败。

### 8.3 上传带哪些字段

两种上传方式字段完全一样，区别只是文件怎么放：

| 字段 | 类型 | 说明 | 示例 |
| --- | --- | --- | --- |
| `file` | MultipartFile | 仅表单方式有，文件本体 | |
| `fileName` | String | **带后缀的全名**，必须和实际上传的名字一致 | `CX-DEV-0001_20261130120000.jpg` |
| `fileType` | String | `picture` 或 `video`，**只有这两个值** | `picture` |
| `deviceSerialNumber` | String | 设备序列号 | `CX-DEV-0001` |
| `startTime` | String | 开始拍录时间，`yyyy-MM-dd HH:mm:ss` | `2026-11-30 12:00:00` |
| `endTime` | String | 结束拍录时间，同上；图片等于 `startTime` | `2026-11-30 12:10:10` |
| `recordDuration` | int | 时长，**秒**；图片填 `0` | `10` |

表单方式（`multipart/form-data`，字段和文件一起提交）：

```bash
curl -X POST http://203.0.113.10:28081/api/media/uploadFormDataFile \
  -H "Authorization: $TOKEN" \
  -F "file=@test_media/CX-DEV-0001_20261130120000.jpg;filename=CX-DEV-0001_20261130120000.jpg" \
  -F "fileName=CX-DEV-0001_20261130120000.jpg" \
  -F "fileType=picture" \
  -F "deviceSerialNumber=CX-DEV-0001" \
  -F "startTime=2026-11-30 12:00:00" \
  -F "endTime=2026-11-30 12:00:00" \
  -F "recordDuration=0"
```

原始流方式（`application/octet-stream`，参数放 **query string**，body 是纯二进制）：

```bash
curl -X POST "http://203.0.113.10:28081/api/media/uploadOrionFlow?fileName=CX-DEV-0001_20261130120000.jpg&fileType=picture&deviceSerialNumber=CX-DEV-0001&startTime=2026-11-30%2012:00:00&endTime=2026-11-30%2012:00:00&recordDuration=0" \
  -H "Authorization: $TOKEN" \
  -H 'Content-Type: application/octet-stream' \
  -T test_media/CX-DEV-0001_20261130120000.jpg
```

> 传大文件一定要用 `-T 文件`（流式，边读边发，内存不涨）。
> `--data-binary @文件` 会把整个文件读进内存，500MB 的 mp4 会直接把进程撑爆。

成功返回都是 `{"code":0,"msg":"成功","data":null}`。

**失败长什么样（实测，和文档写的不一样）**：

| 情况 | 服务端返回 |
| --- | --- |
| 不带 `Authorization` 头 | HTTP `401` |
| `Authorization` 放个非法值（如 `x`、`0000`） | HTTP `500` + **Tomcat 的 HTML 错误页**，不是 JSON |
| 字段缺失 / 类型不对 | 待确认，建议先按 `code != 0` 判 |

也就是说**出错时不一定是 JSON**，客户端别拿「解析 JSON 失败」当成网络问题。
`send_media.sh` 在失败时会原样打印响应体，看到 `<html>` 就知道是服务端 500。

### 8.4 测试素材 `test_media/`

7 个文件，共 8.1MB，命名规则：

```
<设备序列号>_<yyyyMMddHHmmss>.<扩展名>
```

| 文件 | 类型 | 大小 | 时长 |
| --- | --- | --- | --- |
| `CX-DEV-0001_20261130120000.jpg` | picture | 48.4 KB | — (1920×1080) |
| `CX-DEV-0001_20261130120030.jpg` | picture | 47.9 KB | — (1920×1080) |
| `CX-DEV-0001_20261130120100.jpg` | picture | 48.7 KB | — (1920×1080) |
| `CX-DEV-0002_20261130120500.jpg` | picture | 45.8 KB | — (1600×1200) |
| `CX-DEV-0001_20261130121000.mp4` | video | 967.8 KB | 10 秒 H.264 |
| `CX-DEV-0001_20261130121500.mp4` | video | 1.97 MB | 10 秒 H.264 |
| `CX-DEV-0002_20261130130000.mp4` | video | 4.99 MB | 10 秒 H.264 |

命名把「设备号 + 拍摄起始时间」都塞进文件名了，好处是只凭文件名就能推出
`deviceSerialNumber` / `startTime`，出问题对账方便。图片是合成的监控抓拍风格
（带 SN 和时间水印），视频是真实可播放的 H.264 MP4（`ftyp + moov + mdat`，faststart）。

配套的 `manifest.tsv` 把每个文件要发的字段都列好了，脚本直接读它：

```
# fileName	fileType	deviceSerialNumber	startTime	endTime	recordDuration	bytes
CX-DEV-0001_20261130120000.jpg	picture	CX-DEV-0001	2026-11-30 12:00:00	2026-11-30 12:00:00	0	49610
CX-DEV-0001_20261130121000.mp4	video	CX-DEV-0001	2026-11-30 12:10:00	2026-11-30 12:10:10	10	991017
```

### 8.5 一条命令全传

`send_media.sh` 就是干这个的：自动换 token、按 manifest 逐条上传、打印返回码。

```bash
chmod +x send_media.sh
./send_media.sh --dry-run     # 先看看要发哪些请求，不真发
./send_media.sh               # 真的发，7 个文件
./send_media.sh --mode raw    # 换成原始流接口再发一遍
```

实测输出：

```
[ OK ] 已取得 token (f1f70770eb7d6243...  共 192 字符)
[ OK ] CX-DEV-0001_20261130120000.jpg   picture   48.4 KB  1s  成功
[ OK ] CX-DEV-0001_20261130120030.jpg   picture   47.9 KB  0s  成功
...
[ OK ] CX-DEV-0002_20261130130000.mp4   video      4.99 MB  1s  成功
共 7 个文件：成功 7，失败 0
```

两种方式（`form` / `raw`）都实测 7/7 成功。参数：

```
-H/--host      服务器地址      默认 api.example.com
-p/--port      端口            默认 28081
-u/--user      用户名          默认 demo-user
-P/--password  明文密码        默认 DemoPass123!
-k/--key       AES 密钥        默认 0123456789abcdef
-m/--mode      form | raw      默认 form
-d/--dir       素材目录        默认 脚本同目录/test_media
-f/--file      只传某个文件    可重复；不读 manifest，按文件名推字段
-t/--timeout   单文件超时秒    默认 180
    --dry-run  只打印命令
```

想改默认值不用改脚本，在脚本旁边建 `send_media.conf` 就行（键值对，一行一个）：

```ini
HOST=api.example.com
PORT=28081
USER_NAME=demo-user
USER_PASS=DemoPass123!
MODE=form
```

脚本启动时会打印「配置来源」，一眼能看出到底读的是内置默认值还是 conf。
`-f` 传单个文件时，设备号和时间从文件名里拆（拆不出来就用当前时间、时长填 0），
所以要精确控制字段，还是走 manifest。

---

## 9. 在代码里调用

```c
#include "cx_http_upload.h"

cx_upload_req_t req;
cx_upload_result_t res;

cx_upload_req_default(&req);          /* 先填默认值，别省这一步（预检默认就是开的） */
strcpy(req.host, "192.168.1.100");
req.port = 8000;
strcpy(req.user, "admin");
strcpy(req.password, "123456");
strcpy(req.file_path, "/data/record/2026-11-26.mp4");

req.precheck            = 1;          /* 默认 1；置 0 则跳过预检直接传 */
req.precheck_timeout_ms = 3000;       /* 默认 3000 */
req.progress_cb         = my_progress;/* 可选 */
req.retries             = 1;          /* 可选：失败整文件重传一次 */

int rc = cx_http_upload_file(&req, &res);      /* 阻塞，建议放独立线程 */
switch (rc) {
case CX_UP_OK:
    printf("成功 %llu 字节, %.2fs\n", res.file_size, res.elapsed_sec);
    break;
case CX_UP_ERR_UNREACH:
    printf("服务器不通，本次不传（没发任何数据）\n");
    break;
default:
    printf("失败 %d: %s\n", rc, cx_upload_strerror(rc));
    break;
}
```

放进线程（和现有 `pthread_*` 风格一致）：

```c
cx_upload_init();                     /* 进程启动时调一次 */

static void *upload_thread(void *arg)
{
    cx_upload_req_t *req = (cx_upload_req_t *)arg;
    cx_upload_result_t res;
    int rc = cx_http_upload_file(req, &res);
    if (rc != CX_UP_OK) {
        fprintf(stderr, "上传失败: %s\n", cx_upload_strerror(rc));
    }
    return NULL;
}
```

### 传照片

```c
/* 一次传一批照片：一个 HTTP 请求，服务端一次收齐，只做一次认证 */
const char *pics[] = {
    "/data/pic/20261130_120001.jpg",
    "/data/pic/20261130_120005.jpg",
    "/data/pic/20261130_120009.heic"
};

cx_upload_req_default(&req);
strcpy(req.host, "192.168.1.100");
req.port = 8000;
strcpy(req.user, "admin");
strcpy(req.password, "123456");

req.extra_fields[0] = "device_id=CAM-01";                    /* 可选业务字段 */
req.extra_fields[1] = "shot_time=2026-11-30T12:00:00";

int rc = cx_http_upload_photos(&req, pics, 3, &res);
if (rc == CX_UP_OK) {
    printf("传了 %d 张, 共 %llu 字节, %.2fs\n",
           res.uploaded_count, res.total_size, res.elapsed_sec);
}
```

`Content-Type` 由库按扩展名填好（`image/jpeg`、`image/png`、`image/heic`…），
不用自己拼。要逐张控制保存名 / 类型 / 预计算 MD5，就走底层接口：

```c
cx_upload_item_t items[3];

for (i = 0; i < 3; i++) {
    cx_upload_item_default(&items[i]);
    snprintf(items[i].file_path, sizeof(items[i].file_path), "%s", pics[i]);
    /* mime 留空 = 按扩展名自动判定；也可以写死 "image/jpeg" */
    /* remote_name 留空 = 用原文件名；md5 留空 = 不校验 */
}
rc = cx_http_upload_files(&req, items, 3, &res);
```

三者的关系：`cx_http_upload_photos()` 是 `cx_http_upload_files()` 的便捷封装，
`cx_http_upload_files()` 又是 `cx_http_upload_file()` 的多文件版本；
**视频和照片走的是同一套传输代码**，区别只在 Content-Type 和文件个数。

几个约束：

| 事项 | 说明 |
| --- | --- |
| 一批上限 | `CX_UP_MAX_FILES` = 64 个，超了返回 `-10`，请分批 |
| 一批要么全成要么报错 | 不会"传了一半当成功"；中途失败整批算失败，`uploaded_count = 0` |
| `RAW_PUT` | 只支持单文件，多文件必须用 multipart |
| `md5` | 单文件时随请求上送、服务端比对；多文件时由服务端各自算好回传 |
| 内存 | 与文件大小、张数无关，20 张 57MB 一批时服务端 RSS 仍是 31MB |

### 返回码

| 值 | 含义 | 常见原因 |
| --- | --- | --- |
| 0 | 成功 | |
| -1 | 参数非法 | host/port/file 为空，文件数为 0 |
| -2 | 文件不可用 | 路径错、不是普通文件、空文件 |
| -3 | curl 初始化失败 | 没链 libcurl |
| -4 | 连接/传输失败 | 传输中被断开 |
| -5 | 超时 | 传输中触发连接超时或低速保护 |
| -6 | 认证失败 | 401/403，账号密码错 |
| -7 | 服务端错误 | 非 2xx，或 JSON `code != 0` |
| -8 | 校验不一致 | 长度、MD5 或文件个数对不上 |
| **-9** | **目标地址不通** | **预检失败：IP/端口连不上，未发送数据** |
| **-10** | **文件数量超上限** | **一批超过 `CX_UP_MAX_FILES`(64)，需分批** |

`-9` 和 `-4` 的区别：`-9` 是"还没开始传就发现不通"，`-4` 是"传的过程中断了"。
上游逻辑可以据此决定是"稍后重试"还是"换个服务器"。

---

## 10. 构建：静态库、动态库、交叉编译

### 命令速查

```bash
make                  # 编出 .a + .so + 测试程序
make static           # 只出 lib/libcxhttpupload.a
make shared           # 只出 lib/libcxhttpupload.so.1.2.0（含 .so.1 / .so 软链）
make test             # 测试客户端（链接 .so）
make test-static      # 测试客户端（链接 .a，libcurl 仍动态）
make test-allstatic   # 测试客户端（本库 + libcurl + openssl 全静态）
make check            # 只做语法检查（-Werror），不产出文件
make info             # 打印当前编译器、目标架构、实际参数、产物大小
make toolchains       # 列出本机装了哪些交叉编译器
make dist             # 打交付包（静态 + 动态各一个 tar.gz）
make install          # 装到 /usr/local（含 pkg-config）
make clean            # 删 build/ lib/
make distclean        # 再删 dist/
```

### 换编译器

```bash
make CC=clang                                # 本机 clang
make CROSS_COMPILE=aarch64-linux-gnu-        # 交叉编译，前缀方式（最常用）
make CC=/opt/gcc-arm/bin/arm-linux-gcc \
     AR=/opt/gcc-arm/bin/arm-linux-ar        # 路径方式，工具链不在 PATH 里时用
make CFLAGS="-Os -Wall"                      # 换优化等级（-fPIC 等必需参数不会丢）
```

`CROSS_COMPILE` 会自动派生出 `CC`、`AR`、`STRIP`，不用一个个写。
`make info` 能确认最终用的是什么：

```console
$ make CROSS_COMPILE=aarch64-linux-gnu- info
CC          : aarch64-linux-gnu-gcc
CC 版本     : aarch64-linux-gnu-gcc (Ubuntu 11.4.0) 11.4.0
目标架构    : aarch64   (交叉编译: 是)
CFLAGS      : -O2 -g -Wall -Wextra
实际编译参数: -O2 -g -Wall -Wextra -std=gnu99 -D_FILE_OFFSET_BITS=64 -fPIC
CURL_CFLAGS : (空)
CURL_LIBS   : -lcurl
版本        : 1.2.0  (ABI 1)
```

### 交叉编译时 libcurl 怎么给

宿主机上的 `curl-config` 指向的是 **x86 的 libcurl**，交叉编译时绝对不能用它。
所以 `CROSS_COMPILE` 非空时 Makefile 会跳过 `curl-config` 和 `.cxenv`，
改成由你显式指定：

```bash
make CROSS_COMPILE=arm-linux-gnueabihf- \
     CURL_CFLAGS=-I/opt/sysroot/usr/include \
     CURL_LIBS="-L/opt/sysroot/usr/lib -lcurl"
```

如果工具链自带 sysroot（大多数情况），头文件和库都在编译器默认搜索路径里，
那就什么都不用给，直接 `make CROSS_COMPILE=...` 即可。

板子上要先有 libcurl 运行库；没有就得自己交叉编译一份：

```bash
./configure --host=arm-linux-gnueabihf --prefix=/opt/curl-arm \
            --disable-shared --enable-static --without-ssl
make && make install
```

（`--without-ssl` 只支持 http，体积小很多；要 https 就把 openssl 也交叉编了。）

### `.a` 还是 `.so`

- **`.a` 静态库**：把上传能力直接编进主程序/固件，交付一个可执行文件，
  目标机不用装库，不怕现场被换掉；缺点是主程序变大，改库要重编。设备端一般用这个。
- **`.so` 动态库**：多个进程（采集、上传、看门狗）共用一份代码，修 bug 只换 `.so`，
  主程序不用重编；缺点是部署时要保证 `.so` 在 `rpath`/`LD_LIBRARY_PATH` 里，
  且 ABI 不能随便改（所以带 `SONAME .so.1`）。
- **libcurl 本身也能选静态或动态**：目标机没有 libcurl 开发环境时，用 `libcurl.a`
  把 curl/openssl/zlib 一起静态链进去（`make test-allstatic`）。但**不要**对 glibc
  用全 `-static`（DNS 的 NSS 会出问题），"第三方库静态 + C 运行时动态"最稳。

链接方式：

```bash
gcc app.c -I. -L lib -lcxhttpupload -lcurl -Wl,-rpath,'$ORIGIN/lib'   # 动态库
gcc app.c -I. lib/libcxhttpupload.a -lcurl                            # 静态库
gcc app.c -I. lib/libcxhttpupload.a $(curl-config --static-libs)      # 全静态 curl
```

---

## 11. 交付包（一个库 + 一个头文件）

```bash
make dist
```

产出两个包，按对方需要给一个就行：

```
dist/cxhttpupload-1.2.0-x86_64-static.tar.gz
dist/cxhttpupload-1.2.0-x86_64-shared.tar.gz
```

解开后的结构（静态包为例）：

```
cxhttpupload-1.2.0-x86_64-static/
├── include/cx_http_upload.h      ← 唯一的头文件
├── lib/libcxhttpupload.a         ← 静态库
├── USE.txt                       ← 怎么链接、有什么要求
└── README.md
```

对方拿到后：

```bash
tar xzf cxhttpupload-1.2.0-x86_64-static.tar.gz
cd cxhttpupload-1.2.0-x86_64-static
gcc your_app.c -Iinclude lib/libcxhttpupload.a -lcurl -lpthread -D_FILE_OFFSET_BITS=64
```

动态包多两个软链（`.so.1` 和 `.so`），运行时把 `lib/` 加进 `LD_LIBRARY_PATH`
或装到 `/usr/lib` 后 `ldconfig`。包里的 `USE.txt` 写了完整步骤。

**注意**：包是**按架构打的**，名字里的 `x86_64`/`aarch64`/`arm` 就是目标架构。
板子上用，就得用 `make CROSS_COMPILE=... dist` 打一份对应架构的，
x86 的包装到 ARM 板子上跑不起来。

---

## 12. 没有 sudo 时怎么配环境

缺的只有 **libcurl 头文件**（编译器必须有，普通用户装不了，缺了只能找管理员）。
`bootstrap.sh` 会把头文件解到当前目录，全程不写 `/usr`：

```bash
chmod +x bootstrap.sh
./bootstrap.sh            # 体检 + 缺什么补什么
./bootstrap.sh --check    # 只看缺什么，不下载
```

它做四件事：查 `gcc`/`make`/`python3` → 试编 `#include <curl/curl.h>` →
缺头文件就 `apt-get download libcurl4-openssl-dev`（普通用户可用）并 `dpkg-deb -x`
解到 `third_party/curl/` → 生成 `.cxenv`（`CURL_CFLAGS`/`CURL_LIBS`），`Makefile`
自动读取。

链接用的是系统已有的 `libcurl.so.4`（`-l:libcurl.so.4`，GNU ld 的写法：冒号后写
完整文件名），所以不需要只有 dev 包才提供的 `libcurl.so` 软链——这正是免 root
能成立的原因。

**完全离线**时，在别的机器上下载那个 deb 拷进来：

```bash
./bootstrap.sh --deb libcurl4-openssl-dev_8.5.0-2_amd64.deb
# 或者把 deb 扔进工程目录，然后
./bootstrap.sh --offline
```

包必须是带 `-dev` 的那个（`libcurl4` 只有运行库，没有 `curl.h`）。架构要和服务器
一致（`dpkg --print-architecture`）。

---

## 13. 常见问题

| 现象 | 原因 | 处理 |
| --- | --- | --- |
| `-9` 目标地址不通 | IP/端口错、服务端没起、防火墙、网线没插 | 先用 `--probe` 单测连通性；确认服务端监听 `0.0.0.0` |
| 预检通过但上传 `-4` | 端口开着但不是这个服务，或中途断线 | 加 `-v` 看报文 |
| `Address already in use` | 上次的服务端没退干净 | `pkill -f "upload_server.py --port 18080"`，或 `--port 18181` |
| `curl/curl.h: No such file` | 没装 libcurl 开发包 | 装 `libcurl4-openssl-dev`，没 sudo 就 `./bootstrap.sh` |
| `undefined reference to curl_mime_init` | libcurl < 7.56 | 升级，或改用 `curl_formadd` 老接口 |
| `cannot find -lcurl` | 只有运行时库没有开发库 | 同上，装 dev 包 |
| 交叉编译链到了 x86 的 libcurl | 用了宿主的 `curl-config` | 显式给 `CURL_CFLAGS`/`CURL_LIBS` 指向 sysroot |
| 交叉编译报 `-fPIC` 相关错 | 老工具链不支持 | 确认 gcc ≥ 4.x；`.a` 若不需要进 `.so` 可去掉 `-fPIC` |
| 客户端 `-6` | 账号密码错 | 核对服务端启动时的 `--user/--password` |
| 卡在 0% 不动 | 对端不回 `100-continue` | 加 `-v` 看；在 `cx_up_once` 里加 `Expect:` 头关掉 |
| 传到 1MB 就断 | nginx 的 `client_max_body_size` 默认 1m | 调大并放宽 `client_body_timeout` |
| `./xxx.sh` 报 `/usr/bin/env: "bash\r"` | 文件是 Windows 换行（CRLF），shebang 尾部带了 `\r` | `sed -i 's/\r$//' *.sh` 修一次；`bash xxx.sh` 方式跑不受影响，所以容易漏 |
| `send_media.sh` 报 `[FAIL] openssl 加密失败` | 本机 `openssl` 是精简版（busybox）、没配 provider，或压根没装 | 脚本已自动降级：先试 openssl 两种写法，再走内置纯 python 实现。全都不行时用 `--cipher <密文>` 直接给算好的密文 |
| `-8` 校验不一致 | 传输截断 / 写盘失败 | 看服务端日志，查磁盘空间 |
| 一批照片返回 `-2` | 其中某张打不开或为空 | 日志里有"第 N/M 个文件为空"，整批在发送前就停了，一个字节没发 |
| 服务端只收到一个文件 | 用的是老版 `upload_server.py`（它只收一个 `file`） | 换成本仓库这份，能收多个同名 `file` 分片 |
| 部署后 `error while loading shared libraries` | `.so` 不在搜索路径 | `LD_LIBRARY_PATH` 或 `make install && ldconfig` |

**nginx 反代时**必须调大 `client_max_body_size`，并放宽 `client_body_timeout`、
`proxy_read_timeout`，否则 500MB 传一半被切。

---

## 14. 实现要点（为什么能扛 500MB）

1. **不读进内存**：multipart 用 `curl_mime_filedata()` 让 libcurl 自己开文件按块读；
   PUT 用 `CURLOPT_READFUNCTION` 从 `FILE*` 流式喂。进程内存与文件大小无关
   （实测传 500MB 时 RSS 恒定 32MB）。
2. **不设总超时**：500MB 在弱网下耗时不可预估，`CURLOPT_TIMEOUT` 会把正常传输掐死。
   只用 `CONNECTTIMEOUT`（10s）+ `LOW_SPEED_LIMIT/TIME`（1KB/s×120s）兜死连接。
3. **先预检再传**：`CONNECT_ONLY` 探测 3 秒，不通立即 `-9`，省掉 10 秒连接超时
   和一次注定失败的传输。
4. **多线程安全**：`CURLOPT_NOSIGNAL=1`，`curl_global_init` 只在 `cx_upload_init()`
   里做一次。
5. **少一次往返**：`CURLOPT_HTTPAUTH=CURLAUTH_BASIC` 预置 `Authorization` 头，
   不等 401 重试。
6. **省带宽**：libcurl 对大 body 自动带 `Expect: 100-continue`，服务端在发 100 之前
   先验密码，密码错直接 401，500MB 一个字节都不用传。
7. **可校验**：服务端边收边算 MD5 回传，和本地算的一比，`-8` 即说明落盘不完整。
8. **一批文件一个请求**：`cx_http_upload_photos()` / `cx_http_upload_files()` 把多个文件
   挂在同一个 `curl_mime` 上，服务端一次认证、一次循环落盘，省掉 N 次 TCP/TLS 握手。
   发送前先把每个文件 `stat` 一遍汇总总字节，"第 3 张打不开"这种情况在发包前就返回 `-2`，
   不会传上去一半。
9. **类型按扩展名判定**：`cx_upload_mime_type()` 查表（mp4/mov/avi/mkv/webm/ts… 与
   jpg/png/gif/bmp/webp/heic/heif/tif/avif/dng），不读文件头、不多一次 open；
   要强指定就填 `item.mime`。

---

## 15. 版本与兼容性

| 版本 | 变化 |
| --- | --- |
| **1.2.0** | **新增照片上传：`cx_http_upload_photos()` / `cx_http_upload_files()` / `cx_upload_item_t`；Content-Type 按扩展名自动判定（不再写死 `video/mp4`）；`req.extra_fields` 附带业务表单字段；返回码 `-10`；服务端支持一次收多个文件** |
| 1.1.0 | 新增连通性预检 `cx_upload_probe()`、返回码 `-9`、`req.precheck` / `req.precheck_timeout_ms`；Makefile 支持交叉编译与 `make dist` |
| 1.0.0 | 首版：multipart / PUT 双模式、MD5 校验、`.a` + `.so` |

1.2.0 在 `cx_upload_req_t` 末尾加了 `extra_fields`、在 `cx_upload_result_t` 末尾加了
`uploaded_count` / `total_size`，**结构体布局变了**，所以：

- 调用方必须用配套的这份 `cx_http_upload.h` 重新编译（源码级兼容）；
- 已编译好的老程序配新 `.so` 会读错字段，务必一起更新。

ABI 号仍是 1（接口语义没变，只是结构体变长）。如果现场已有 1.1.0 的 `.so` 在用，
建议把 `CX_UPLOAD_ABI` 改成 2 再发版，`SONAME` 会跟着变成 `libcxhttpupload.so.2`，
老程序找不到新库就会立刻报错，而不是安静地读错字段。

---

## 16. 已知限制 / 下一步

- **不支持断点续传**，失败是整文件重传（`req.retries` 控制次数）。弱网传 500MB
  建议加 `CURLOPT_RESUME_FROM_LARGE` + 分片，代码里已留位置。
  **一批文件同理**：一张失败就整批重传，不会只补传失败的那张。
- **一批最多 64 个文件**（`CX_UP_MAX_FILES`）。传整个相册请自己分组循环，
  一组一个请求；分组还能顺带控制单次请求耗时和失败影响面。
- C 端不算 MD5（不想引入 crypto 依赖）。要校验就把算好的塞进 `req.md5`，
  服务端回传后自动比对；多文件时由服务端各自算好回传，客户端只比数量/总大小。
- **不校验图片内容**：MIME 只看扩展名，改名的 txt 也会被当成 jpg 传上去。
  要拦就给服务端加魔数检查（`\xFF\xD8\xFF` / `\x89PNG`）。
- 预检只到 TCP 层，不保证对端是 HTTP 服务；要更强就换成 `GET /health`。
- 多文件队列、`moov` 完整性预检，都还没做。

### 和对方平台还差什么

现在 `cx_http_upload.c` 只会 **HTTP Basic**，**发不出对方平台要的请求**：

- 鉴权是 `Authorization: <userToken>`，不是 Basic；token 还要用 AES + 双重 Base64 换
- 字段名是 `fileName` / `fileType` / `deviceSerialNumber` / `startTime` / `endTime` /
  `recordDuration`，`fileType` 只认 `picture` / `video`
- 出错时可能返回 HTTP `500` + HTML 错误页（不是 JSON），现在按「HTTP 码 + JSON 体」
  判的 `-7` 会认不出这种情况

所以这一轮先用 `send_media.sh` 把链路跑通、把素材和字段验证完；
要不要把 token 换取和这套字段做进 C 库（新增 `cx_upload_platform_t` 之类），
等对方接口稳定到 v1.0 再动，免得来回改结构体。
