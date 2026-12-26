#!/bin/sh
# ============================================================================
#  板子联网（在板子上跑，不是 PC）
#
#  为什么要有这个脚本：板子的根分区是 squashfs 只读，/etc 改不了，
#  没有开机自启脚本可用；eth0 默认还是 DOWN 的。所以每次开机后手动跑一次：
#
#      sh /mnt/UDISK/netup.sh          # 默认 eth0
#      sh /mnt/UDISK/netup.sh wlan0    # 万一以后要用 WiFi
#
#  说明：udhcpc 会报 "can't create /etc/resolv.conf: Read-only file system"，
#  这是正常的（根分区只读），不影响拿 IP。SIP 用 IP 直呼，不需要 DNS。
# ============================================================================

IF=${1:-eth0}

ifconfig "$IF" up 2>/dev/null

# -n 拿不到就退出（不驻留）  -q 结束就退  -t 重试次数  -T 每次间隔秒
udhcpc -i "$IF" -n -q -t 5 -T 2 >/dev/null 2>&1

ADDR=$(ifconfig "$IF" 2>/dev/null | awk '/inet addr/ {print $2}' | cut -d: -f2)

if [ -z "$ADDR" ]; then
    echo "!! $IF 没拿到地址"
    echo "   1) 网线插好了吗（看网口灯）"
    echo "   2) 路由器/交换机 DHCP 开了吗"
    echo "   3) 手动指定试试: ifconfig $IF 192.168.1.71 netmask 255.255.255.0"
    exit 1
fi

GW=$(ip route 2>/dev/null | awk '/default/ {print $3; exit}')

echo "ok  $IF = $ADDR${GW:+  (网关 $GW)}"
echo "    手机拨 sip:board@$ADDR:5060"

# --- 阿里云 NTP 后台校时 ----------------------------------------------------
# 无电池 RTC，开机停在 1970；联网后由 ntpsync.sh 后台校时（失败重试，
# 成功后每小时复查）。脚本内有单实例保护，run.sh 里再拉起也不会跑两份。
if [ -f /mnt/UDISK/ntpsync.sh ]; then
    sh /mnt/UDISK/ntpsync.sh >/dev/null 2>&1 </dev/null &
    echo "    已启动 NTP 后台校时（ntp.aliyun.com，日志 /mnt/UDISK/ntpsync.log）"
fi
