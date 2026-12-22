# runs as root (started once by le1x): executes /data/local/tmp/rc/N.sh, output to N.out, then N.done. Gone after a reboot.
cd /data/local/tmp
( trap '' HUP; n=1
while :; do
  if [ -e rc/$n.go ]; then sh rc/$n.sh > rc/$n.out 2>&1 </dev/null; echo $? > rc/$n.done; chmod 666 rc/$n.*; n=$((n+1)); fi
  sleep 0.2
done ) >/dev/null 2>&1 </dev/null &
echo ROOTD $(id -u)
