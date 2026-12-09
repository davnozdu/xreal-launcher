#!/bin/sh
# tweaks.sh - runtime kernel tweaks for streaming over the phone's USB tether.
# Runs once per boot from /etc/init.d/swapfile.sh (sysinit); every line is a
# plain runtime setting, a reboot without this script restores vendor values.
# Disable: touch /usrdata/opt/var/tweaks.off

[ -e /usrdata/opt/var/tweaks.off ] && exit 0

# HLS/DASH fetch one segment, idle a few seconds, fetch the next on the same
# keep-alive connection. With the default (1) every segment restarts TCP slow
# start, so on a mobile link a 2-4 MB segment never reaches full speed and the
# player buffer drains -> stutter. Keep the congestion window across idle gaps.
echo 0 > /proc/sys/net/ipv4/tcp_slow_start_after_idle

# UDP live streams (MPEG-TS/RTP): players ask for big receive buffers (ffmpeg
# udp:// 384 KB by default, more with buffer_size=) but the kernel caps
# SO_RCVBUF at rmem_max = 224 KB, so a key-frame burst overflows and packets
# drop -> smearing. Only the cap is raised; the per-socket default stays.
echo 4194304 > /proc/sys/net/core/rmem_max

# Sequential eMMC reads (players, file portal): measured +5..13 % at 512 KB.
echo 512 > /sys/block/mmcblk0/queue/read_ahead_kb

# USB gadget interrupt (dwc2) off CPU0, onto CPU2: the vendor media stack is
# bound to CPUs 0,1,3 (ar_sys bind_cpu_mask=0xb), so CPU2 handles packets
# without waiting behind it. Vendor initcore writes /proc/irq/223 (a stale
# number) for the same purpose; the controller is on 225.
for i in $(awk -F: '/8080000.usb/{print $1}' /proc/interrupts); do
	echo 4 > /proc/irq/$i/smp_affinity 2>/dev/null
done
exit 0
