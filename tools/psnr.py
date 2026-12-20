#!/usr/bin/env python3
"""psnr.py W H decoded.nv12 source.nv12 [frames]: per-frame Y/U/V PSNR."""
import math, sys
w, h = int(sys.argv[1]), int(sys.argv[2])
a = open(sys.argv[3], 'rb').read(); b = open(sys.argv[4], 'rb').read()
fs = w * h * 3 // 2
n = int(sys.argv[5]) if len(sys.argv) > 5 else len(a) // fs
def p(x, y):
    se = sum((i - j) * (i - j) for i, j in zip(x, y))
    return 99.0 if se == 0 else 10 * math.log10(255 * 255 * len(x) / se)
tot = []
for f in range(n):
    A = a[f*fs:(f+1)*fs]; B = b[f*fs:(f+1)*fs]
    y = p(A[:w*h], B[:w*h]); u = p(A[w*h::2], B[w*h::2]); v = p(A[w*h+1::2], B[w*h+1::2])
    yuv = p(A, B); tot.append(yuv)
    print(f"frame {f}: Y {y:.2f} U {u:.2f} V {v:.2f} all {yuv:.2f} dB")
print(f"mean all {sum(tot)/len(tot):.2f} dB, min {min(tot):.2f}")
