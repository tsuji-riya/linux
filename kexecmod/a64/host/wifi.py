#!/usr/bin/env python3
# wifi.py SSID : ask for the passphrase and join a WPA2 network from the arm64 initramfs.
# Only the derived key goes over telnet, and it stays in wpa_supplicant's memory.
# Needs wpa_supplicant running on the box with its files in /tmp/w.
import getpass, hashlib, os, re, subprocess, sys

def psk(p, ssid): return hashlib.pbkdf2_hmac('sha1', p.encode(), ssid.encode(), 4096, 32).hex()
assert psk('password', 'IEEE') == 'f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e'

if len(sys.argv) != 2 or not re.fullmatch(r'[\w .-]{1,32}', sys.argv[1], re.A): sys.exit('usage: wifi.py SSID')
ssid = sys.argv[1]
p = getpass.getpass(f'Wi-Fi password for {ssid}: ')
if not re.fullmatch(r'[ -~]{8,63}', p): sys.exit('a WPA2 password has 8 to 63 ASCII characters')
script = f'''
c() {{ /tmp/w/ld-linux-aarch64.so.1 --library-path /tmp/w /tmp/w/wpa_cli -p /tmp/ctl -i wlan0 "$@"; }}
# or wlan0 answers ARP for eth0's address on the same LAN
echo 1 > /proc/sys/net/ipv4/conf/all/arp_ignore; echo 2 > /proc/sys/net/ipv4/conf/all/arp_announce
for m in aes ctr ccm; do insmod /lib/modules/$(uname -r)/kernel/crypto/$m.ko 2>/dev/null; done
c remove_network all; c add_network; c set_network 0 ssid '"{ssid}"'; c set_network 0 key_mgmt WPA-PSK
c set_network 0 psk {psk(p, ssid)}; c enable_network 0
i=0; while [ $i -lt 20 ] && ! c status | grep -q wpa_state=COMPLETED; do sleep 1; i=$((i+1)); done
c status | grep -E '^(wpa_state|ssid|freq|key_mgmt|pairwise)'
printf '#!/bin/sh\\n[ "$1" = bound ] && ifconfig $interface $ip netmask $subnet\\n' > /tmp/dhcp.sh; chmod +x /tmp/dhcp.sh
c status | grep -q wpa_state=COMPLETED && udhcpc -i wlan0 -n -q -s /tmp/dhcp.sh; ifconfig wlan0
'''
# the script goes over stdin so that the key does not show in ps
d = os.path.dirname(os.path.abspath(__file__))
r = subprocess.run([sys.executable, d + '/tn.py', '45', '-'], input=script, capture_output=True, text=True)
print(re.sub(r'\b[0-9a-f]{64}\b', '<key>', r.stdout + r.stderr))
