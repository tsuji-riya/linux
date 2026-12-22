#!/bin/zsh
# boot.sh DIR : boot DIR/{kexec64_tt01.ko,Image,hi3798cv200-tt01-a64.dtb} from a fresh Android (le1x is already on the box), then wait for ssh
S=${0:a:h}; T=192.168.1.191:5555; D=${1:?usage: boot.sh DIR}
for k in 1 2 3; do
 o=$(zsh $S/start.sh 2>&1); echo "$o" | grep -q "ROOTD 0" && break
 echo "le1x try $k failed: $(echo $o | tail -1)"; [ $k = 3 ] && exit 1; adb -s $T reboot; sleep 12; adb disconnect $T >/dev/null
 until [ "$(timeout 4 adb -s $T shell getenforce 2>/dev/null | tr -d '\r')" = Enforcing ]; do adb disconnect $T >/dev/null 2>&1; timeout 3 adb connect $T >/dev/null 2>&1; sleep 1; done
done
WATCH=60 zsh $S/jump.sh $D/kexec64_tt01.ko $D/Image $D/hi3798cv200-tt01-a64.dtb 2>&1 | grep -E 'copies|jump|\[ |fail|bad|HUNG'
for i in {1..60}; do r=$(ssh -i ~/.ssh/tt01_claude_ed25519 -o BatchMode=yes -o ConnectTimeout=2 -o StrictHostKeyChecking=no -o UserKnownHostsFile=$S/kh root@192.168.1.191 'cat /proc/uptime' 2>&1) && { echo "ssh up $(date +%T) uptime $r"; exit 0; }; sleep 1; done; echo "no ssh: $r"
