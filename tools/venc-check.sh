#!/bin/sh
# venc-check.sh: the stateful H.264 encoder node with ordinary programs.
# Run as a user who can open /dev/video* (the video group), on the device.
#
# Needs gst-launch-1.0 with the good, bad and libav plugins, gcc and python3;
# ffmpeg and v4l2-compliance when they are in PATH (or in $TB/bin, with their
# libraries in $TB/lib). One line per check, OK or FAIL; exit status 1 if
# any failed.
#
#   tools/venc-check.sh [W H]      default 1280 720
# The files (about 1 GB at 1280x720) go to $VENC_CHECK_DIR, by default
# $TMPDIR/venc-check: on a tmpfs /tmp point it at a disk.
set -u
here=$(cd "$(dirname "$0")" && pwd)
W=${1:-1280} H=${2:-720} N=90
T=${VENC_CHECK_DIR:-${TMPDIR:-/tmp}/venc-check}; mkdir -p "$T"; cd "$T" || exit 2
[ -n "${TB:-}" ] && PATH=$TB/bin:$PATH && export LD_LIBRARY_PATH=$TB/lib
fails=0
ok() { echo "OK   $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }
q() { "$@" >/dev/null 2>&1; }
have() { command -v "$1" >/dev/null 2>&1; }

node=
for d in /sys/class/video4linux/video*; do
	[ "$(cat "$d/name" 2>/dev/null)" = rockchip,rk3399-vpu-enc-h264 ] && node=/dev/$(basename "$d")
done
[ -n "$node" ] || { echo "no rockchip,rk3399-vpu-enc-h264 node: is luch-hantro-enc 0.6 loaded?"; exit 2; }
echo "node $node ($(cat /sys/module/hantro_vpu/version 2>/dev/null)), ${W}x$H"

gcc -O2 -o venc-test "$here/venc-test.c" || exit 2

# PSNR of two NV12 files (all frames): ffmpeg's filter, or Python on 10 frames.
# PF1/PF2 give other pixel formats (ffmpeg only).
psnr() {
	if have ffmpeg; then
		ffmpeg -hide_banner -nostats -f rawvideo -pix_fmt ${PF1:-nv12} -s ${W}x$H -i "$1" \
			-f rawvideo -pix_fmt ${PF2:-nv12} -s ${W}x$H -i "$2" -lavfi psnr=shortest=1 -f null - 2>&1 |
			sed -n 's/.*average:\([0-9.inf]*\).*min:\([0-9.inf]*\).*/\1 \2/p' | tail -1
	else
		python3 - "$1" "$2" $W $H <<'EOF'
import math, sys
a, b = open(sys.argv[1], 'rb'), open(sys.argv[2], 'rb')
fs = int(sys.argv[3]) * int(sys.argv[4]) * 3 // 2
v = []
for _ in range(10):
    x, y = a.read(fs), b.read(fs)
    if len(x) < fs or len(y) < fs: break
    se = sum((i - j) * (i - j) for i, j in zip(x[::7], y[::7]))
    v.append(99 if se == 0 else 10 * math.log10(255 * 255 * len(x[::7]) / se))
print(f"{sum(v)/len(v):.2f} {min(v):.2f}" if v else "0 0")
EOF
	fi
}
# NAL unit types of an Annex B file: "idr" frame numbers, comma separated.
idrs() {
	python3 - "$1" <<'EOF'
import sys
d = open(sys.argv[1], 'rb').read()
i, n, out = 0, 0, []
while True:
    i = d.find(b'\x00\x00\x01', i)
    if i < 0 or i + 3 >= len(d): break
    t = d[i + 3] & 0x1f
    if t in (1, 5):
        if t == 5: out.append(str(n))
        n += 1
    i += 3
print(','.join(out) or 'none', n)
EOF
}
ge() { python3 -c "import sys; sys.exit(0 if float('$1') >= float('$2') else 1)"; }

SRC="videotestsrc num-buffers=$N pattern=smpte horizontal-speed=3 ! video/x-raw,format=NV12,width=$W,height=$H,framerate=30/1"
q gst-launch-1.0 $SRC ! filesink location=src.nv12
# The source again from the file: smpte's noise patch differs on every run.
FILE="filesrc location=src.nv12 ! rawvideoparse format=nv12 width=$W height=$H framerate=30/1"

# 1. GStreamer finds the node as v4l2h264enc, the MP4 decodes back.
if gst-inspect-1.0 v4l2h264enc 2>/dev/null | grep -q "$node"; then
	ok "gst: v4l2h264enc is $node"
else
	bad "gst: v4l2h264enc is not $node ($(gst-inspect-1.0 2>/dev/null | grep -o 'v4l2[a-z0-9]*h264enc' | tr '\n' ' '))"
fi
rm -f gst.mp4 gst.nv12 gsthw.nv12
q gst-launch-1.0 $FILE ! v4l2h264enc extra-controls="c,video_bitrate=4000000" ! h264parse ! mp4mux ! filesink location=gst.mp4
# videoconvert to another format, so that filesink gets packed frames.
q gst-launch-1.0 filesrc location=gst.mp4 ! qtdemux ! h264parse ! avdec_h264 ! videoconvert ! video/x-raw,format=NV12 ! filesink location=gst.nv12
frames=$(( $(stat -c %s gst.nv12 2>/dev/null || echo 0) / (W * H * 3 / 2) ))
set -- $(psnr gst.nv12 src.nv12)
if [ "$frames" = $N ] && ge "${1:-0}" 32; then
	ok "gst: v4l2h264enc -> mp4mux -> avdec_h264: $frames frames, PSNR ${1} dB (min ${2}), $(stat -c %s gst.mp4) bytes"
else
	bad "gst: $frames of $N frames, PSNR ${1:-?} dB"
fi
# The stream on the VPU's own decoder (the decoder node, untouched).
q gst-launch-1.0 filesrc location=gst.mp4 ! qtdemux ! h264parse ! v4l2slh264dec ! videoconvert ! video/x-raw,format=I420 ! filesink location=gsthw.yuv
set -- $(PF1=yuv420p psnr gsthw.yuv gst.nv12)
if [ -s gsthw.yuv ] && ge "${1:-0}" 60; then ok "gst: v4l2slh264dec decodes it as avdec does (${1} dB)"
else bad "gst: v4l2slh264dec gives ${1:-nothing} dB against avdec"; fi

# 2. Bit rate (CBR) on a moving picture with noise in it, 10 s.
for br in 1000000 3000000 8000000; do
	q gst-launch-1.0 videotestsrc num-buffers=300 pattern=smpte horizontal-speed=3 ! \
		video/x-raw,format=NV12,width=$W,height=$H,framerate=30/1 ! \
		v4l2h264enc extra-controls="c,video_bitrate=$br,video_bitrate_mode=1" ! h264parse ! \
		video/x-h264,stream-format=byte-stream ! filesink location=br.h264
	got=$(( $(stat -c %s br.h264 2>/dev/null || echo 0) * 8 / 10 ))
	pct=$(( got * 100 / br ))
	if [ $pct -ge 60 ] && [ $pct -le 125 ]; then ok "bitrate: asked $((br / 1000)) kbit/s, got $((got / 1000)) ($pct%)"
	else bad "bitrate: asked $((br / 1000)) kbit/s, got $((got / 1000)) ($pct%)"; fi
done

# 3. GOP through GStreamer: an IDR every 30 frames.
q gst-launch-1.0 $SRC ! v4l2h264enc extra-controls="c,video_gop_size=30" ! h264parse ! \
	video/x-h264,stream-format=byte-stream ! filesink location=gop.h264
set -- $(idrs gop.h264)
[ "${1:-}" = 0,30,60 ] && ok "gop 30: IDRs at $1" || bad "gop 30: IDRs at ${1:-none} (${2:-0} frames)"

# 3b. A height that is not a multiple of 16, through GStreamer's buffer pool.
for f in NV12 I420 YUY2; do
	rm -f h1080.h264
	timeout -s KILL 60 gst-launch-1.0 -q videotestsrc num-buffers=30 ! \
		video/x-raw,format=$f,width=1920,height=1080,framerate=30/1 ! v4l2h264enc ! \
		h264parse ! video/x-h264,stream-format=byte-stream ! filesink location=h1080.h264 >/dev/null 2>&1
	rc=$?
	set -- $(idrs h1080.h264)
	[ $rc = 0 ] && [ "${2:-0}" = 30 ] && ok "gst 1920x1080 $f: 30 frames" || bad "gst 1920x1080 $f: exit $rc, ${2:-0} frames"
done

# 4. FFmpeg.
if have ffmpeg && ffmpeg -hide_banner -encoders 2>/dev/null | grep -q h264_v4l2m2m; then
	rm -f ff.mp4 ff.nv12 ff.h264
	if ffmpeg -hide_banner -loglevel error -y -f rawvideo -pix_fmt nv12 -s ${W}x$H -r 30 -i src.nv12 \
		-c:v h264_v4l2m2m -b:v 4M ff.mp4 &&
	   ffmpeg -hide_banner -loglevel error -y -i ff.mp4 -f rawvideo -pix_fmt nv12 ff.nv12; then
		frames=$(( $(stat -c %s ff.nv12) / (W * H * 3 / 2) ))
		set -- $(psnr ff.nv12 src.nv12)
		if [ "$frames" = $N ] && ge "${1:-0}" 32; then ok "ffmpeg: h264_v4l2m2m -> mp4 -> h264: $frames frames, PSNR ${1} dB (min ${2})"
		else bad "ffmpeg: $frames of $N frames, PSNR ${1:-?} dB"; fi
	else
		bad "ffmpeg: h264_v4l2m2m failed"
	fi
	# yuv420p (I420) input and a forced key frame at 45 (GOP 1000).
	if ffmpeg -hide_banner -loglevel error -y -f rawvideo -pix_fmt nv12 -s ${W}x$H -r 30 -i src.nv12 \
		-pix_fmt yuv420p -c:v h264_v4l2m2m -g 1000 -force_key_frames 'expr:eq(n,45)' -f h264 ff.h264; then
		set -- $(idrs ff.h264)
		[ "${1:-}" = 0,45 ] && ok "ffmpeg: yuv420p in, forced key frame: IDRs at $1" || bad "ffmpeg: forced key frame: IDRs at ${1:-none}"
	else
		bad "ffmpeg: yuv420p input failed"
	fi
else
	echo "SKIP ffmpeg (no h264_v4l2m2m)"
fi

# 5. venc-test: timestamps, KEYFRAME flags, SPS/PPS, forced IDR, drain/EOS, profiles, crop.
for args in "-p cb -g 30 -k 45" "-p main -m separate -k 10" "-p high -q 3 -g 25" "-p cb -x $((W - 6)):$((H - 10))"; do
	out=$(./venc-test -i src.nv12 -o vt.h264 -w $W -h $H -n $N $args 2>&1)
	rc=$?
	dec=$(gst-launch-1.0 -q filesrc location=vt.h264 ! h264parse ! avdec_h264 ! fakesink sync=false 2>&1 | grep -ci error)
	if [ $rc = 0 ] && [ "$dec" = 0 ]; then ok "venc-test $args: $(echo "$out" | tail -1)"
	else bad "venc-test $args: $(echo "$out" | tail -3 | tr '\n' ' ') decode errors $dec"; fi
done
# High profile, decoded against the source.
./venc-test -i src.nv12 -o hi.h264 -w $W -h $H -n $N -p high -b 4000000 >/dev/null 2>&1
q gst-launch-1.0 filesrc location=hi.h264 ! h264parse ! avdec_h264 ! videoconvert ! video/x-raw,format=NV12 ! filesink location=hi.nv12
set -- $(psnr hi.nv12 src.nv12)
ge "${1:-0}" 32 && ok "high profile: PSNR ${1} dB" || bad "high profile: PSNR ${1:-?} dB"

# 6. v4l2-compliance.
if have v4l2-compliance; then
	for s in "" "-s"; do
		r=$(v4l2-compliance -d $node $s 2>&1 | grep -E '^Total')
		case "$r" in *"Failed: 0"*) ok "v4l2-compliance $s: $r";; *) bad "v4l2-compliance $s: ${r:-did not run}";; esac
	done
else
	echo "SKIP v4l2-compliance (not installed)"
fi

# 7. The private LH64 node still works.
gcc -O2 -I"$here/../driver" -o h264e-test "$here/h264e-test.c" &&
r=$(./h264e-test -i src.nv12 -o lh64.h264 -w $W -h $H -n 30 -g 10 2>&1 | tail -1) &&
q gst-launch-1.0 filesrc location=lh64.h264 ! h264parse ! avdec_h264 ! videoconvert ! video/x-raw,format=NV12 ! filesink location=lh64.nv12 &&
set -- $(psnr lh64.nv12 src.nv12) && ge "${1:-0}" 32 &&
ok "LH64: $r, PSNR ${1} dB" || bad "LH64: ${r:-failed}"

echo "$fails failed"
[ $fails = 0 ]
