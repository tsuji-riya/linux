#!/bin/sh
# setup.sh ROOT : turn a fresh debootstrap tree (Debian 13 arm64) into the TT01 rootfs. Run in tt01build.
set -e
# After unpacking, "/" itself must be root:root 755: busybox tar leaves the mount point as it was.
R=$1; [ -x "$R/sbin/init" ] || { echo "no rootfs in '$R'"; exit 1; }
echo tt01 > $R/etc/hostname
printf '127.0.0.1\tlocalhost\n127.0.1.1\ttt01\n::1\tlocalhost ip6-localhost ip6-loopback\n' > $R/etc/hosts
echo '/dev/sda / ext4 rw,relatime 0 1' > $R/etc/fstab
ln -sf /usr/share/zoneinfo/Asia/Tokyo $R/etc/localtime
cat > $R/etc/apt/sources.list <<'X'
deb https://deb.debian.org/debian trixie main contrib non-free-firmware
deb https://deb.debian.org/debian trixie-updates main contrib non-free-firmware
deb https://security.debian.org/debian-security trixie-security main contrib non-free-firmware
X
# same address as in the initramfs: the DHCP server knows us by MAC
cat > $R/etc/systemd/network/10-eth0.network <<'X'
[Match]
Name=eth0
[Network]
DHCP=yes
KeepConfiguration=yes
[DHCPv4]
ClientIdentifier=mac
X
# keep the names eth0 and wlan0
ln -sf /dev/null $R/etc/systemd/network/99-default.link
echo 'options rtl8821ae msi=0 fwlps=0' > $R/etc/modprobe.d/tt01.conf
# the initramfs armed the SoC watchdog; reaching multi-user stops it
cat > $R/usr/local/sbin/tt01-wdt-stop <<'X'
#!/bin/sh
b="/usr/local/bin/busybox devmem"
$b 0xf8a2cc00 32 0x1acce551; $b 0xf8a2c008 32 0
X
chmod 755 $R/usr/local/sbin/tt01-wdt-stop
cat > $R/etc/systemd/system/tt01-boot-ok.service <<'X'
[Unit]
Description=Stop the boot watchdog
After=ssh.service
[Service]
Type=oneshot
ExecStart=/usr/local/sbin/tt01-wdt-stop
[Install]
WantedBy=multi-user.target
X
install -m755 /initramfs64/bin/busybox $R/usr/local/bin/busybox
rm -rf $R/usr/lib/modules/7.3.0; mkdir -p $R/usr/lib/modules $R/usr/lib/firmware
cp -a /initramfs64/lib/modules/7.3.0 $R/usr/lib/modules/
cp -a /initramfs64/lib/firmware/. $R/usr/lib/firmware/
chroot $R systemctl enable systemd-networkd systemd-resolved systemd-timesyncd ssh tt01-boot-ok
mkdir -p -m700 $R/root/.ssh; install -m600 /tmp/authorized_keys $R/root/.ssh/authorized_keys
rm -f $R/etc/ssh/ssh_host_*; chroot $R ssh-keygen -A
: > $R/etc/machine-id
ln -sf ../run/systemd/resolve/stub-resolv.conf $R/etc/resolv.conf
