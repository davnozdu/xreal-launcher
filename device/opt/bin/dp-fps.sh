#!/bin/sh
# dp-fps.sh - print the DP rx frame rate, but only while the video clock is up.
#
# Reading dprx_video_attrs/* while cgu_dp_vid_clk is stopped hangs the SoC, and the
# kernel runs with nmi_watchdog=panic plus dw_wdt behind it, so one such read during an
# EDID switch turns into a reset loop. A stopped (or unreadable) clock therefore reads as 0,
# which is exactly what every caller means by "no DP video".
CK=/sys/kernel/debug/clk/cgu_dp_vid_clk/clk_enable_count
FPS=/sys/devices/platform/soc/a0a0000.dp/dprx_video_attrs/fps
c=$(cat "$CK" 2>/dev/null)
case "$c" in ''|*[!0-9]*) echo 0; exit 0 ;; esac
[ "$c" -gt 0 ] || { echo 0; exit 0; }
v=$(cat "$FPS" 2>/dev/null)
case "$v" in ''|*[!0-9]*) echo 0 ;; *) echo "$v" ;; esac
