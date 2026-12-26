#!/bin/sh
# ============================================================================
#  阿里云 NTP 后台校时（在板子上跑，不是 PC）
#
#  ntp.aliyun.com 当前解析到 203.107.6.88。板子 /etc 是只读 squashfs，
#  没有 resolv.conf，域名解析不了，所以默认写 IP；换服务器用 NTP_SERVER 覆盖。
#
#  行为：
#    开机后由 netup.sh / run.sh 拉起；没网（无默认路由）就每 NTP_RETRY 秒等；
#    有网就向阿里云 NTP 校时，失败也按 NTP_RETRY 秒重试；
#    校时成功后每 NTP_INTERVAL 秒再校一次（默认 1 小时）。
#    多个入口重复调用只跑一份（PID 文件保护）。
#
#  可调环境变量：
#    NTP_SERVER    默认 203.107.6.88（ntp.aliyun.com）
#    NTP_RETRY     默认 30 秒（失败/离线重试间隔）
#    NTP_INTERVAL  默认 3600 秒（成功后复查间隔）
#    NTP_TIMEOUT   默认 20 秒（单次 ntpd 超时，防离线时卡死）
#    NTP_LOG       默认 /mnt/UDISK/ntpsync.log
# ============================================================================

NTP_SERVER=${NTP_SERVER:-203.107.6.88}
NTP_RETRY=${NTP_RETRY:-30}
NTP_INTERVAL=${NTP_INTERVAL:-3600}
NTP_TIMEOUT=${NTP_TIMEOUT:-20}
NTP_LOG=${NTP_LOG:-/mnt/UDISK/ntpsync.log}
PIDFILE=${NTP_PIDFILE:-/mnt/UDISK/ntpsync.pid}

export TZ=${TZ:-CST-8}

log() {
    echo "[$(date '+%Y-%m-%d %H:%M:%S')] $*" >>"$NTP_LOG" 2>/dev/null
}

# 单实例：netup.sh 和 run.sh 都会拉起，已在跑就直接退出
if [ -f "$PIDFILE" ]; then
    old=$(cat "$PIDFILE" 2>/dev/null)
    if [ -n "$old" ] && [ "$old" != "$$" ] && kill -0 "$old" 2>/dev/null; then
        log "已在运行（pid $old），本次退出"
        exit 0
    fi
fi
echo "$$" >"$PIDFILE" 2>/dev/null
trap 'rm -f "$PIDFILE"' EXIT INT TERM HUP

# 有默认路由才算联网，没网时别白等 ntpd 超时
online() {
    ip route 2>/dev/null | grep -q '^default'
}

# 板载 busybox 没有 timeout：用看门狗杀掉卡住的 ntpd，避免永久阻塞
ntp_once() {
    ntpd -n -q -p "$NTP_SERVER" >/dev/null 2>&1 &
    ntp_pid=$!
    (
        sleep "$NTP_TIMEOUT"
        kill -0 "$ntp_pid" 2>/dev/null && kill "$ntp_pid" 2>/dev/null
    ) &
    watch_pid=$!
    wait "$ntp_pid"
    rc=$?
    kill "$watch_pid" 2>/dev/null
    wait "$watch_pid" 2>/dev/null
    return "$rc"
}

log "启动 server=$NTP_SERVER (ntp.aliyun.com) retry=${NTP_RETRY}s interval=${NTP_INTERVAL}s"
while :; do
    if ! online; then
        log "未联网（无默认路由），${NTP_RETRY}s 后重试"
        sleep "$NTP_RETRY"
        continue
    fi
    if ntp_once; then
        log "校时成功: $(date '+%Y-%m-%d %H:%M:%S %Z')，${NTP_INTERVAL}s 后再校"
        sleep "$NTP_INTERVAL"
    else
        log "校时失败或超时，${NTP_RETRY}s 后重试"
        sleep "$NTP_RETRY"
    fi
done
