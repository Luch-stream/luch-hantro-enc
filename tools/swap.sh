#!/bin/sh
# swap.sh ours|stock  (run as root). Refuses if /dev/video2,3 are open.
set -e
busy=$(fuser /dev/video2 /dev/video3 2>/dev/null || true)
if [ -n "$busy" ]; then echo "busy: $busy"; exit 1; fi
if lsmod | grep -q '^hantro_vpu '; then rmmod hantro_vpu; fi
case "$1" in
ours)  insmod "$(dirname "$0")/../driver/hantro-vpu.ko" ;;
stock) modprobe hantro_vpu ;;
*) echo "usage: $0 ours|stock"; exit 2 ;;
esac
sleep 1
echo "loaded: $(cat /sys/module/hantro_vpu/version 2>/dev/null || echo stock-intree) taint=$(cat /sys/module/hantro_vpu/taint)"
dmesg | grep -E 'hantro|luch-hantro|video-codec' | tail -4
for d in /sys/class/video4linux/video*; do n=$(cat $d/name); case "$n" in *vpu*) echo "$(basename $d) $n";; esac; done
