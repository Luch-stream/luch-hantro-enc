#!/bin/sh
# Smoke test for hantro-vpu on RK3399: JPEG encode, VP8 and MPEG-2 decode.
# Prints one line per test. Decodes are compared with software decoders
# (bit-exact codecs), so "match" means identical frames.
set -u
T=${TMPDIR:-/tmp}/hantro-smoke; mkdir -p $T; cd $T
N=30
q() { "$@" >/dev/null 2>&1; }

# JPEG encode (v4l2jpegenc -> /dev/video2), check jpegdec can read it back.
rm -f enc.jpg
q gst-launch-1.0 videotestsrc num-buffers=1 pattern=smpte ! video/x-raw,format=NV12,width=640,height=480 ! v4l2jpegenc ! filesink location=enc.jpg
if [ -s enc.jpg ] && q gst-launch-1.0 filesrc location=enc.jpg ! jpegdec ! fakesink; then
	echo "jpegenc: OK $(stat -c %s enc.jpg) bytes"; else echo "jpegenc: FAIL"; fi

# Sources for decoders (software encoders), once.
[ -s in.webm ] || q gst-launch-1.0 videotestsrc num-buffers=$N pattern=ball ! video/x-raw,format=I420,width=320,height=240,framerate=30/1 ! vp8enc ! webmmux ! filesink location=in.webm
[ -s in.m2v ] || q gst-launch-1.0 videotestsrc num-buffers=$N pattern=ball ! video/x-raw,format=I420,width=320,height=240,framerate=30/1 ! avenc_mpeg2video ! mpegvideoparse ! filesink location=in.m2v

sum() { gst-launch-1.0 -q filesrc location=$1 ! $2 ! $3 ! videoconvert ! video/x-raw,format=I420 ! filesink location=$4 >/dev/null 2>&1; [ -s $4 ] && md5sum < $4 | cut -c1-12 || echo none; }
a=$(sum in.webm matroskademux v4l2slvp8dec hw8.yuv); b=$(sum in.webm matroskademux avdec_vp8 sw8.yuv)
[ "$a" = "$b" ] && [ "$a" != none ] && echo "vp8dec: OK match $a ($(($(stat -c %s hw8.yuv)/115200)) frames)" || echo "vp8dec: FAIL hw=$a sw=$b"
a=$(sum in.m2v mpegvideoparse v4l2slmpeg2dec hw2.yuv); b=$(sum in.m2v mpegvideoparse avdec_mpeg2video sw2.yuv)
# MPEG-2 IDCT is not bit-exact between decoders: compare by PSNR.
p=$(python3 -c 'import sys,math
a=open(sys.argv[1],"rb").read(); b=open(sys.argv[2],"rb").read()
if not a or len(a)!=len(b): print(0); sys.exit()
se=sum((x-y)*(x-y) for x,y in zip(a,b)); print(99 if se==0 else round(10*math.log10(255*255*len(a)/se),1))' hw2.yuv sw2.yuv)
echo "mpeg2dec: $(python3 -c "print('OK' if $p>=40 else 'FAIL')") PSNR vs avdec $p dB ($(($(stat -c %s hw2.yuv)/115200)) frames)"
