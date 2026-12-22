#!/bin/zsh
S=${0:a:h}; T=192.168.1.191:5555
adb connect $T >/dev/null
[ "$(timeout 8 adb -s $T shell getenforce | tr -d '\r')" = Enforcing ] || { echo "not a fresh boot"; exit 1; }
u=$(adb -s $T shell cut -d. -f1 /proc/uptime | tr -d '\r'); [ $u -lt 65 ] && sleep $((65-u))
adb -s $T shell 'mkdir -p /data/local/tmp/rc; rm -f /data/local/tmp/rc/[0-9]*.*'
adb -s $T push $S/rootd.sh /data/local/tmp/ >/dev/null; echo 0 > $S/rcn
timeout 60 adb -s $T shell '/data/local/tmp/le1x __permissive sh /data/local/tmp/rootd.sh' 2>&1 | tail -3
