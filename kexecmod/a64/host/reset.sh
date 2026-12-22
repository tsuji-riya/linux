#!/bin/zsh
# from the arm64 initramfs: let the SP805 watchdog reset the SoC, wait for Android
S=${0:a:h}; T=192.168.1.191:5555
python3 $S/tn.py 3 'sync; devmem 0xf8a2cc00 32 0x1acce551; devmem 0xf8a2c000 32 0x1000000; devmem 0xf8a2c008 32 3' >/dev/null 2>&1; echo "reset $(date +%T)"
adb disconnect $T >/dev/null 2>&1; t=$(date +%s)
until timeout 4 adb -s $T shell true 2>/dev/null; do [ $(( $(date +%s)-t )) -gt 80 ] && { echo "no android"; exit 1; }; adb disconnect $T >/dev/null 2>&1; timeout 4 adb connect $T >/dev/null 2>&1; sleep 1; done; echo "android $(date +%T)"
