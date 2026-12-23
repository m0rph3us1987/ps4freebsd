#!/bin/sh
# Monitor GPU health: vblank counter, glxgears FPS and watchdog activity.
LOG=/root/gpu-monitor.log
: > "$LOG"
i=0
while [ $i -lt 120 ]; do
	i=$((i + 1))
	ts=$(date +%H:%M:%S)
	vb=$(sysctl hw.dri.0.vblank 2>/dev/null | awk '$1=="00" {print $3}')
	fps=$(DISPLAY=:0 XAUTHORITY=/var/run/lightdm/root/:0 timeout 8 glxgears 2>/dev/null | tail -1)
	wd=$(dmesg | grep -c mn86471a_watchdog)
	echo "$ts vblank=$vb watchdog=$wd $fps" >> "$LOG"
	sleep 30
done
