# cx_mqtt —— 记录仪 MQTT 通信模块（Paho，独立于 SIP）

按对方文档 `记录仪通信topic和消息.md` 实现四个主题，**与 SIP 完全独立**：不 include baresip/SIP 头、不链接其库、不读 SIP 状态。

## 主题与消息

| 主题 | 方向 | 本模块行为 |
|---|---|---|
| `thing/product/{device_sn}/state` | 记录仪→后台 | 定时上报状态（心跳） |
| `thing/product/{device_sn}/property/set` | 后台→记录仪 | **订阅**，收到后回调业务并回复 |
| `thing/product/{device_sn}/property/set_reply` | 记录仪→后台 | 发布设置结果 |
| `thing/product/{device_sn}/events` | 记录仪→后台 | 发布开始/结束录制事件 |

`device_sn` 默认 `00001`，可用 `-d` 或 `CX_MQTT_DEVICE_SN` 改，四个主题自动跟随。

### state 心跳（字段全部是字符串，timestamp 是 13 位毫秒）

```json
{"qt":"1","1x":"28.1745667778","1y":"112.9164105102","timestamp":"1795767603424","battery":"56"}
```

`qt / 1x / 1y / battery` 本模块不采集，由业务侧调用 `cx_mqtt_state_set()` 填；`timestamp` 取系统 UTC 毫秒，**板子必须先校时**（无电池 RTC）。

### 属性设置回复（timestamp 是数字）

```json
{"tid":"6a7bfe89-c386-4043-b600-b518e10096cc","timestamp":1598411295123,"data":{"fps":{"result":0}}}
```

`result`：0 成功、1 失败、2 超时。收到 `property/set` 后调用业务回调 `cx_mqtt_property_set_cb`；**未注册回调时自动回复 result=1**（表示不支持）。

### 事件（timestamp 是数字，tid 自动生成 UUID v4）

```json
{"tid":"42a19f36-5117-4520-bd13-fd61d818d52e","timestamp":1598411295123,"need_reply":0,"method":"start_recording","data":{}}
```

`need_reply` 固定 0；`data` 默认 `{}`。

## 文件

| 文件 | 作用 |
|---|---|
| `cx_mqtt.c/.h` | 模块本体：连接/重连、订阅、状态上报、设置回复、事件 |
| `cx_mqtt_test.c` | 命令行验证：`-1` state、`-E` 事件、常驻、串口交互 |
| `Makefile` / `build_board.sh` / `build_paho.sh` | 构建（Paho 静态库随模块附带） |

## 默认连接参数（broker 沿用参考工程，主题已按新协议）

```
broker     tcp://mqtt.example.com:1883
user/pass  device-user / device-pass
client_id  00001
QoS 1, clean_session 0, keepalive 600, 重连间隔 5 秒, state 间隔 30 秒
```

环境变量（命令行参数优先）：

| 变量 | 说明 |
|---|---|
| `CX_MQTT_HOST` / `CX_MQTT_PORT` / `CX_MQTT_CLIENT_ID` | broker |
| `CX_MQTT_USER` / `CX_MQTT_PASS` | 账号密码 |
| `CX_MQTT_SSL` | 1 = 启用 MQTTS (`ssl://`)；默认 0 明文。开 TLS 且未显式给端口时自动用 8883 |
| `CX_MQTT_CA_FILE` | 服务端 CA 证书 PEM 路径（校验服务端用；不填走系统默认信任库） |
| `CX_MQTT_CERT` / `CX_MQTT_KEY` | 客户端证书/私钥（双向认证才需要） |
| `CX_MQTT_VERIFY_SERVER` | 0 = 跳过服务端证书校验（仅测试自签证书）；默认 1 |
| `CX_MQTT_KEEPALIVE` / `CX_MQTT_CLEAN_SESSION` / `CX_MQTT_RECONNECT` / `CX_MQTT_QOS` | 连接参数 |
| `CX_MQTT_DEVICE_SN`（或旧名 `CX_MQTT_DEV`） | 设备 SN，决定四个主题 |
| `CX_MQTT_STATE_TOPIC` / `CX_MQTT_PROP_SET_TOPIC` / `CX_MQTT_SET_REPLY_TOPIC` / `CX_MQTT_EVENTS_TOPIC` | 单独覆盖主题 |
| `CX_MQTT_HB_SEC` | state 间隔，0=不发 |
| `CX_MQTT_QT` / `CX_MQTT_LAT` / `CX_MQTT_LON` / `CX_MQTT_BATTERY` | state 字段 |
| `CX_MQTT_VERBOSE` | 1 = 打印报文正文 |

## 编译

所有命令都假设当前目录就是 `mqtt/`：

```bash
# 编译机 (Linux, 对应本机 D:\workspace\linux\demo\mqtt)
cd ~/smart-recorder/mqtt

# 本机文件改动后同步到编译机 (Git Bash)
cp -r /d/workspace/linux/demo/mqtt/. "//192.168.1.21/user/v881/src/demo/mqtt/"

# 编译 (Tina SDK 没装 Paho, 用随附源码编静态库)
bash build_paho.sh             # ① libpaho-mqtt3c.a (已含 SSLSocket.c, -DOPENSSL)
bash build_board.sh            # ② cx_mqtt_test
bash build_board.sh fast       # 增量
```

产物 `build/cx_mqtt_test`、`lib/libcxmqtt.a`。静态链接 Paho，板上**不需要** `libpaho-mqtt3c.so`；
但启用 MQTTS 时板上需有 `libssl.so.1.1` / `libcrypto.so.1.1`（SDK rootfs 默认已带）。

### MQTT / MQTTS 双模式

本模块的 Paho 静态库编入了 SSL，同一个二进制靠开关切换明文与加密：

```bash
# 明文 MQTT (1883)
./run.sh -h <broker> -p 1883 -1 -v

# MQTTS (8883), 自签证书测试: 跳过证书校验
./run.sh -s -h <broker> -k -1 -v

# MQTTS, 带 CA 校验证书
./run.sh -s -h <broker> -p 8883 -c /mnt/UDISK/cxmqtt/ca.crt -1 -v
```

新增命令行参数：`-s` 启用 TLS、`-c <ca.pem>` 服务端 CA、`-k` 跳过证书校验。
Eclipse Paho Utility 等图形工具的地址栏要写完整 URI：`tcp://host:1883` 或 `ssl://host:8883`。

## 板上运行

```bash
cd /mnt/UDISK/cxmqtt
# 无电池 RTC，开机 1970。先跑 sh /mnt/UDISK/netup.sh 联网，它会自动拉起
# /mnt/UDISK/ntpsync.sh：后台向 ntp.aliyun.com 校时，失败重试、成功后每小时复查。
# run.sh 里也会拉起（有单实例保护），日志 /mnt/UDISK/ntpsync.log。
export LD_LIBRARY_PATH=/usr/lib:$LD_LIBRARY_PATH

./cx_mqtt_test -1 -v -d <设备SN> -x 28.174566 -y 112.916410 -b 56   # 验证 state
./cx_mqtt_test -E start_recording -d <设备SN>                       # 验证事件
./cx_mqtt_test -H 30 -d <设备SN> -x ... -y ... -b 56 -v              # 常驻
# 串口交互: hb=补发 state, e1=开始录制, e2=结束录制, s=状态, q=退出
```

后台运行加 `< /dev/null`，避免抢串口 stdin。

**板端 DNS 注意**：当前板子 `/etc/resolv.conf` 不存在且 `/etc` 只读，`mqtt.example.com` 无法解析。
用 `-h <IP>`（PC 上 `nslookup mqtt.example.com` 得到 `203.0.113.10`）或 `CX_MQTT_HOST` 环境变量绕过 DNS；
板上 `run.sh` 已按 IP 写好，若后台换 IP 需同步更新。同理 `ntp.aliyun.com` 也只能用它的 IP
`203.107.6.88`（`ntpsync.sh` 里已固化）；板子 `date` 已是 CST 时间时后台校时也不会改坏。

`-1` / `-E` 是单次模式：连接后模块**不会**自动发首条 state，只发你指定的那一条，避免重复上报。

## 集成示例

```c
cx_mqtt_cfg_t cfg;
cx_mqtt_cfg_default(&cfg);
cx_mqtt_cfg_from_env(&cfg);
cx_mqtt_set_device_sn("REC-0001");                       /* 四个主题自动改 */
cx_mqtt_state_set("1", "28.1745667778", "112.9164105102", "56");
cx_mqtt_property_set_cb_register(on_set, NULL);          /* 收到后台设置时回调 */
cx_mqtt_init(&cfg);
cx_mqtt_start();
...
cx_mqtt_event_start_recording();                         /* 开始上传 */
cx_mqtt_event_end_recording();                           /* 结束上传 */
cx_mqtt_stop();
cx_mqtt_cleanup();
```

## 录像参数控制面（MQTT `property/set`）

测试程序已按后台下发的 `property/set` 实现下面四个属性，**一条消息可以同时下发多个**（原来只取第一个属性，已改成遍历全部）：

| 属性 | 取值 | 生效时机 |
|---|---|---|
| `fps` | 整数 1~30；分辨率 1080p 时上限 25 | 下次启动录像生效 |
| `resolution` | 字符串 `"320x180"` / `"640x360"` / `"1280x720"` / `"1920x1080"` | 下次启动录像生效 |
| `bitrate` | 整数 64~4000，单位 kbit/s | 下次启动录像生效 |
| `volume` | 整数 0~100，**麦克风采集增益**（ADC1 / amixer numid=11） | **立即生效** |

回复 `result=0` 成功、`1` 失败（超范围或 ALSA 不可用）。

**音量说明**：录像文件里的声音来自板载麦克风采集，所以 `volume` 控制的是 **MIC1 / ADC1 采集音量**，不是喇叭 DACL 播放音量。现有现场标定 ADC1=123（约 48%）是 AEC 不削顶的安全值，别设太高。

**重要限制**：VENC 在 `AW_MPI_VENC_CreateChn()` 时定参（`mBitRate` / `mSrcFrmRate` / `mDstFrmRate`），所以运行中改 `fps`/`resolution`/`bitrate` 只保存参数，**不会改变已经建好的编码通道**；下一次启动录像/重建 VENC 通道时读取。本地录像链路（VI→VENC→MP4）目前还没实现，参数由 `cx_rec_ctl.c` 保存，等录像代码落地时在 CreateChn 前调用 `cx_rec_ctl_get()` 取用。

## 需要对方确认的问题（文档里不明确）

1. **timestamp 类型不一致**：state 里是字符串 `"1795767603424"`，设置/事件里是数字 `1598411295123`。本模块严格按文档示例处理，别让后台做隐式转换。
2. **device_sn 取值**：文档没给，默认 `00001`；请确认后台用哪个 SN 识别设备。
3. **GPS/电量来源**：板子有没有 GPS 和电量检测？现在默认填 `"1"/"0"/"0"/"0"`，业务侧必须调用 `cx_mqtt_state_set()` 填真实值，否则后台看到的是假数据。
4. **可设置的属性清单**：文档只举了 `fps`。本模块先按上表实现（`fps`/`resolution`/`bitrate`/`volume`），**属性名和范围还需后台确认**；`result` 暂按 0=成功、1=失败，其它错误码等对方定义。
5. **MQTT 连接参数**：现场 broker 已确认 `203.0.113.10:11883`，账号 `device-user`，板子 `run.sh` 已固化；设备 SN 为 `REC-2026-0001`。代码里的默认值仍是旧参考值，仅作兜底。
6. **QoS/retain/clean_session**：文档未规定，本模块默认 QoS 1、retain 0、clean_session 0。

## 实现备注

- 连接/心跳线程用 `pthread_cond_timedwait` + `CLOCK_MONOTONIC`，有"不足半个周期就丢弃"的节流闸门。
- 断线自动重连；每次连接成功后重新订阅 `property/set`。
- JSON 解析处理文档里的平坦结构，提取 `tid` 并遍历 `data` 里的**每一个**属性，不支持嵌套对象。
- `property/set` 回调里调用 `cx_mqtt_property_set_reply()`（或任何 `cx_mqtt_publish()`）不会阻塞：
  回调线程只把消息放入内部队列，由独立发布线程发给 broker，避免 Paho 同步客户端在回调线程重入发布时死锁。
- 录像控制面 `cx_rec_ctl.c` 独立于 SIP：只多了 ALSA mixer 依赖。构建时从 `staging_dir/target/usr/{include,lib}` 检测 `alsa/asoundlib.h` 和 `libasound.so`（`build_board.sh` 会自动传入路径），二者齐全才启用音量控制；否则音量接口返回失败，其余功能不受影响。
