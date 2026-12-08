#!/bin/sh
# netswap-boot.sh - one-boot (or persistent) trial of 169.254.1.1 on NCM (usb0).
# Run from /etc/init.d/swapfile.sh (sysinit), before runit brings up the USB gadget.
#   /usrdata/opt/var/netswap.once : apply for this boot only (flag removed first,
#                                   so any further reboot restores the original)
#   /usrdata/opt/var/netswap.on   : apply on every boot
# Flash is never modified: patched copies in /tmp are bind-mounted over the originals.
V=/usrdata/opt/var
if [ -e $V/netswap.once ]; then rm -f $V/netswap.once; sync
elif [ ! -e $V/netswap.on ]; then exit 0; fi
T=/tmp/netswap; mkdir -p $T
sed 's/interface usb0;/interface usbX;/; s/interface usb1;/interface usb0;/; s/interface usbX;/interface usb1;/' /etc/dhcpd.conf > $T/dhcpd.conf
sed 's/^PCDEV=usb1$/PCDEV=usb0/' /usrdata/opt/net.sh > $T/net.sh
sed 's/ifconfig usb0 169\.254\.2\.1 netmask/ifconfig usb0 169.254.1.1 netmask/' /usrdata/opt/udhcpc.script > $T/udhcpc.script
sed 's/ifconfig usb0 169\.254\.2\.1 netmask/ifconfig usb0 169.254.1.1 netmask/; s/ifconfig usb1 169\.254\.1\.1 netmask/ifconfig usb1 169.254.2.1 netmask/' /etc/usb_gadget_configfs.sh > $T/usb_gadget_configfs.sh
chmod 755 $T/net.sh $T/udhcpc.script $T/usb_gadget_configfs.sh
# only bind a copy that really changed and is not empty
for p in "dhcpd.conf /etc/dhcpd.conf" "net.sh /usrdata/opt/net.sh" "udhcpc.script /usrdata/opt/udhcpc.script" "usb_gadget_configfs.sh /etc/usb_gadget_configfs.sh"; do
	set -- $p
	[ -s $T/$1 ] && ! cmp -s $T/$1 $2 && /bin/mount --bind $T/$1 $2
done
echo "$(cut -d' ' -f1 /proc/uptime) netswap applied" > $T/applied
