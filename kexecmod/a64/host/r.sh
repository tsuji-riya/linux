#!/bin/zsh
# r.sh 'commands' : run them as root through rootd
S=${0:a:h}; T=192.168.1.191:5555; n=$(( $(cat $S/rcn)+1 )); echo $n > $S/rcn
print -r -- "$1" > $S/$n.sh; adb -s $T push $S/$n.sh /data/local/tmp/rc/ >/dev/null
timeout ${2:-40} adb -s $T shell "cd /data/local/tmp/rc; touch $n.go; while [ ! -e $n.done ]; do sleep 0.1; done; cat $n.out; echo rc=\$(cat $n.done)"
