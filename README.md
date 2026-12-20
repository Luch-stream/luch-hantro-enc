# luch-hantro-enc

H.264 encoding on the Rockchip RK3399 video encoder (VEPU2), as an
out-of-tree build of the mainline `hantro-vpu` V4L2 driver.

Mainline Linux drives the RK3399 VPU for decoding (H.264, VP8, MPEG-2) and
for JPEG encoding only. This module is the mainline driver from Linux
v6.18.29 (`drivers/media/platform/verisilicon`) plus an H.264 encoder for
VEPU2: one frame in, one H.264 slice out, written by the hardware.

It was written for [Luch](https://github.com/Luch-stream/luch-linux), whose
`luchd` uses it to mirror a PinePhone Pro screen at 60 fps.

[Русский](README.ru.md)

## Hardware

- Rockchip RK3399 (`rockchip,rk3399-vpu`): PinePhone Pro, Pinebook Pro,
  RockPro64, Rock Pi 4 and others. Tested on a PinePhone Pro.
- Only the RK3399 variant gets the encoder. Every other SoC the driver
  supports (other Rockchips, i.MX8M, Allwinner, SAMA5D4) builds and works as
  in mainline.

## What the encoder does

- H.264 with I (IDR) and P frames and one reference frame: CAVLC or CABAC,
  optional 8x8 transform (Constrained Baseline, Main or High profile,
  depending on what the PPS enables), deblocking control, slices of N
  macroblock rows.
- Input: NV12, NV12M, YUV420M, YUYV, UYVY, XRGB32 and XBGR32 (DRM XRGB8888
  and XBGR8888). The VPU converts RGB to YUV itself with a BT.601 or BT.709
  matrix (full range).
- Input in MMAP or DMA-BUF buffers. A DMA-BUF with a larger stride than the
  picture is accepted (single-plane formats, a multiple of 16 pixels), so a
  compositor's buffers can be encoded without a copy.
- 90 degree rotation, clockwise or counter-clockwise, done by the VPU as it
  reads the picture (for a phone screen on its side).
- Sizes from 96x96 to 1920x1920 in whole macroblocks; a smaller visible
  picture is cropped in the SPS.
- Rate control is done in userspace: a QP per frame, optional macroblock
  checkpoints, and per-frame statistics back from the hardware.

The kernel side programs the registers and writes the slice. The SPS, the
PPS and the rate control are userspace's work.

## uAPI

The interface is private: `driver/luch-h264e.h` describes it in full.

- The encoder is the VPU's existing encoder node (`/dev/videoN` whose name is
  `rockchip,rk3399-vpu-enc`), a V4L2 memory-to-memory device.
- CAPTURE format: the private FourCC `LH64` (`V4L2_PIX_FMT_LUCH_H264`). It is
  private on purpose: GStreamer and browsers must not take the node for a
  stateful H.264 encoder, which it is not.
- `LUCH_CID_H264E_PARAMS`: a U8 array control holding
  `struct luch_h264e_params`, set before each frame (frame type, QP and QP
  range, PPS fields, slice header fields, rotation, colour matrix,
  checkpoint rate control).
- `LUCH_CID_H264E_FEEDBACK`: a read-only, volatile U8 array control holding
  `struct luch_h264e_feedback` for the last finished frame (bytes written,
  QP sum, checkpoint results, hardware time).

Per frame: set the params, queue one OUTPUT and one CAPTURE buffer, wait for
both, read the feedback. The CAPTURE buffer holds one Annex B slice NAL unit;
userspace puts its SPS/PPS in front of IDR frames. The header lists the SPS
and PPS fields the hardware assumes. Every params field is range-checked; a
frame with bad params, or a P frame without a reference, comes back with
`V4L2_BUF_FLAG_ERROR`, and so does a frame the hardware fails (the reference
stays as it was, so send an IDR next).

## Install

Needs the kernel headers for the running kernel (`kernel-headers-modules-*`
on ALT, `linux-headers-*` elsewhere), `make` and `gcc`.

The module replaces the kernel's own `hantro_vpu` by being installed under
`/lib/modules/<kernel>/updates/`, which `modprobe` prefers. The stock module
is not touched; removing ours brings it back.

With the script, as root:

```sh
./install.sh install     # build for the running kernel, install, load
./install.sh status      # which module modprobe picks, which is loaded
./install.sh uninstall   # back to the stock module
```

`install.sh install <kernel version>` builds for another installed kernel. If
the VPU is in use the new module is loaded at the next boot. Without DKMS,
run `install` again after each kernel update.

With DKMS, so the module is rebuilt for each new kernel:

```sh
sudo cp -r . /usr/src/luch-hantro-enc-0.5
sudo dkms install luch-hantro-enc/0.5
```

`modinfo hantro_vpu` shows `version: 0.5-luch-h264e` for this module.

### ALT Linux p11 headers

ALT p11's `kernel-headers-modules-pine` 6.18 lacks `scripts/module.lds` and
`scripts/module-common.c`, which every out-of-tree build of a 6.12+ kernel
needs. `driver/Makefile` builds against a symlink overlay of the headers that
adds both (`driver/kbuild-fixup`); the system headers are not modified.
Sisyphus `kernel-headers-modules-pine` 6.18.68 has the files.

### In the kernel instead

`alt-kernel/` has the encoder as a patch series against the kernel tree
(`drivers/media/platform/verisilicon/`), for ALT's `kernel-image-pine`. See
its cover letter.

## Test tool

`tools/h264e-test.c` encodes a raw file to an H.264 elementary stream and
prints the time per frame. It writes its own SPS/PPS (constant QP, CAVLC).

```sh
gcc -O2 -o h264e-test tools/h264e-test.c
./h264e-test -i in.nv12 -o out.h264 -w 720 -h 1440 -f nv12 -q 28 -n 300 -g 60
```

Options: `-f nv12|yuyv|xrgb|xbgr`, `-q` QP, `-n` frames, `-g` IDR interval,
`-d /dev/videoN` (found by name otherwise), `-s` a larger input stride in
pixels. `tools/psnr.py` compares a decoded NV12 file with the source.
`tools/smoke.sh` checks that the rest of the driver still works (JPEG encode,
VP8 and MPEG-2 decode against software decoders).

## Numbers

Measured on a PinePhone Pro (RK3399):

| Picture | Time per frame (hardware) |
|---|---|
| 720x1440 (the phone's screen) | 8.3–8.8 ms |
| 1920x1088 | 16.4 ms |

With Luch on a PinePhone Pro this gives 60 fps screen mirroring: the
compositor's buffers go to the VPU as DMA-BUFs, RGB and rotated, without a
copy or a CPU colour conversion.

## Status

- Private uAPI, made for Luch. It is stable within its ABI number
  (`LUCH_H264E_ABI`); the reserved fields must be zero.
- Not for mainline as it is. Mainline wants hardware encoders behind the
  V4L2 stateless encoder uAPI, which is still an RFC on linux-media. When it
  lands, this encoder should move to it.
- The rest of the driver is mainline v6.18.29 with two fixes from this work
  (a runtime PM and clock leak when a codec run fails, a kernel-doc
  placement), see the git log.

## License

GPL-2.0, as the Linux driver it is built from. See `LICENSE`. The uAPI
header is GPL-2.0 WITH Linux-syscall-note.
