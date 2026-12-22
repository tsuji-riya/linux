#!/bin/zsh
# jump.sh KO IMAGE DTB [insmod args] : needs rootd running; stages, dry-runs, jumps, then watches for 45 s
S=${0:a:h}; A=192.168.1.191; T=$A:5555
adb -s $T push $1 /data/local/tmp/kexec64_tt01.ko >/dev/null; adb -s $T push $2 /data/local/tmp/Image >/dev/null; adb -s $T push $3 /data/local/tmp/hi3798cv200-tt01-a64.dtb >/dev/null
[ "$(adb -s $T shell md5sum /data/local/tmp/Image | cut -d' ' -f1)" = "$(md5 -q $2)" ] || { echo "bad copy"; exit 1; }
zsh $S/r.sh 'cd /data/local/tmp; grep -i "HIFB_Fb0\"" /proc/media-mem; insmod kexec64_tt01.ko; dmesg | grep kexec64_tt01: | tail -7' | tee $S/dry.txt
grep -q "copies, 0 blocks rejected" $S/dry.txt || { echo "dry run failed"; exit 1; }
# Android mounts the USB rootfs disk read-write
adb -s $T shell 'for v in $(sm list-volumes public | cut -d" " -f1); do sm unmount $v; done; grep -c "^/dev/block/vold/public" /proc/mounts'
n=$(( $(cat $S/rcn)+1 )); echo $n > $S/rcn; echo "cd /data/local/tmp; sync; for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do echo performance > \$g; done; sleep 1; (sleep 5; for p in \$(ps -A | grep -E ' D |insmod|cpuhp' | awk '{print \$2}'); do echo \"== \$p \$(cat /proc/\$p/comm)\"; cat /proc/\$p/stack; done > /data/local/tmp/stk.txt; dmesg | tail -40 >> /data/local/tmp/stk.txt; chmod 644 /data/local/tmp/stk.txt) & insmod kexec64_tt01.ko do_jump=1 $4" > $S/$n.sh
adb -s $T push $S/$n.sh /data/local/tmp/rc/ >/dev/null; echo "jump $(date +%T)"; timeout 3 adb -s $T shell touch /data/local/tmp/rc/$n.go
last=x; t=$(date +%s); while [ $(( $(date +%s)-t )) -lt ${WATCH:-45} ]; do s=""; ping -c1 -t1 $A >/dev/null 2>&1 && s="$s ping"; [ -n "$s" ] && { nc -z -G 1 $A 23 2>/dev/null && s="$s telnet"; nc -z -G 1 $A 5555 2>/dev/null && s="$s adb"; }; [ "$s" != "$last" ] && echo "$(date +%T) [$s ]"; last=$s; case "$s" in *telnet*) break;; *adb*) [ $(( $(date +%s)-t )) -gt 14 ] && break;; esac; sleep .5; done
[ "$last" = " ping adb" ] && timeout 5 adb -s $T shell cat /data/local/tmp/stk.txt > $S/stk.txt && echo "HUNG in Android, see stk.txt"
true
