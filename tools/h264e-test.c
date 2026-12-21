// SPDX-License-Identifier: GPL-2.0
/*
 * h264e-test: drive the luch-hantro-enc H.264 encoder (RK3399 VEPU2).
 *
 *   h264e-test -i in.yuv -o out.h264 -w 720 -h 1440 [-f nv12|yuyv|xrgb|xbgr]
 *              [-q 28] [-n frames] [-g gop] [-d /dev/videoN] [-s stride_px]
 *
 * Reads raw frames (NV12, YUYV, or 32-bit RGB with bytes B,G,R,X / R,G,B,X),
 * writes an Annex B stream: SPS + PPS once, then one slice NAL per frame
 * as produced by the hardware. Constant QP, CAVLC, Baseline profile.
 * The first frame is IDR, then P frames (every -g frames another IDR).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <linux/videodev2.h>

#include "../driver/luch-h264e.h"

#define die(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); exit(1); } while (0)

static int xioctl(int fd, unsigned long req, void *arg, const char *what)
{
	int r;

	do
		r = ioctl(fd, req, arg);
	while (r < 0 && errno == EINTR);
	if (r < 0)
		die("%s: %s", what, strerror(errno));
	return r;
}

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* ---- bit writer with emulation prevention on output ---- */
struct bw { uint8_t buf[256]; int bits; };

static void put(struct bw *b, uint32_t v, int n)
{
	while (n--) {
		if ((v >> n) & 1)
			b->buf[b->bits / 8] |= 0x80 >> (b->bits % 8);
		b->bits++;
	}
}

static void ue(struct bw *b, uint32_t v)
{
	uint32_t x = v + 1;
	int len = 32 - __builtin_clz(x);

	put(b, 0, len - 1);
	put(b, x, len);
}

static void se(struct bw *b, int32_t v)
{
	ue(b, v > 0 ? 2 * v - 1 : -2 * v);
}

static void nal_out(FILE *f, struct bw *b)
{
	int i, n, zeros = 0;

	put(b, 1, 1);			/* rbsp_stop_one_bit */
	while (b->bits % 8)
		put(b, 0, 1);
	n = b->bits / 8;
	fwrite("\0\0\0\1", 1, 4, f);
	for (i = 0; i < n; i++) {
		if (i > 0 && zeros >= 2 && b->buf[i] <= 3) {
			fputc(3, f);
			zeros = 0;
		}
		fputc(b->buf[i], f);
		zeros = b->buf[i] ? 0 : zeros + 1;
	}
}

static void write_sps_pps(FILE *f, int w, int h, int init_qp, int full_range)
{
	int wmb = (w + 15) / 16, hmb = (h + 15) / 16;
	int crop_r = (wmb * 16 - w) / 2, crop_b = (hmb * 16 - h) / 2;
	struct bw b;

	memset(&b, 0, sizeof(b));
	put(&b, 0x67, 8);		/* nal_ref_idc 3, SPS */
	put(&b, 66, 8);			/* Baseline */
	put(&b, 0xc0, 8);		/* constraint_set0/1: Constrained Baseline */
	put(&b, 40, 8);			/* level 4.0 */
	ue(&b, 0);			/* seq_parameter_set_id */
	ue(&b, 12);			/* log2_max_frame_num_minus4 (HW: 16 bits) */
	ue(&b, 2);			/* pic_order_cnt_type (HW) */
	ue(&b, 1);			/* max_num_ref_frames */
	put(&b, 0, 1);			/* gaps_in_frame_num_value_allowed_flag */
	ue(&b, wmb - 1);
	ue(&b, hmb - 1);
	put(&b, 1, 1);			/* frame_mbs_only_flag */
	put(&b, 1, 1);			/* direct_8x8_inference_flag */
	put(&b, crop_r || crop_b, 1);
	if (crop_r || crop_b) {
		ue(&b, 0); ue(&b, crop_r); ue(&b, 0); ue(&b, crop_b);
	}
	/*
	 * VEPU2 RGB->YUV (MPP coefficients) yields full-range BT.601: say so
	 * in the VUI, otherwise players expand the range a second time.
	 */
	put(&b, full_range, 1);		/* vui_parameters_present_flag */
	if (full_range) {
		put(&b, 0, 1);		/* aspect_ratio_info_present_flag */
		put(&b, 0, 1);		/* overscan_info_present_flag */
		put(&b, 1, 1);		/* video_signal_type_present_flag */
		put(&b, 5, 3);		/* video_format: unspecified */
		put(&b, 1, 1);		/* video_full_range_flag */
		put(&b, 1, 1);		/* colour_description_present_flag */
		put(&b, 6, 8);		/* colour_primaries: SMPTE 170M */
		put(&b, 6, 8);		/* transfer_characteristics */
		put(&b, 6, 8);		/* matrix_coefficients: BT.601 */
		put(&b, 0, 1);		/* chroma_loc_info_present_flag */
		put(&b, 0, 1);		/* timing_info_present_flag */
		put(&b, 0, 1);		/* nal_hrd_parameters_present_flag */
		put(&b, 0, 1);		/* vcl_hrd_parameters_present_flag */
		put(&b, 0, 1);		/* pic_struct_present_flag */
		put(&b, 0, 1);		/* bitstream_restriction_flag */
	}
	nal_out(f, &b);

	memset(&b, 0, sizeof(b));
	put(&b, 0x68, 8);		/* PPS */
	ue(&b, 0);			/* pic_parameter_set_id */
	ue(&b, 0);			/* seq_parameter_set_id */
	put(&b, 0, 1);			/* entropy_coding_mode_flag: CAVLC */
	put(&b, 0, 1);			/* bottom_field_pic_order_in_frame_present */
	ue(&b, 0);			/* num_slice_groups_minus1 */
	ue(&b, 0);			/* num_ref_idx_l0_default_active_minus1 */
	ue(&b, 0);			/* num_ref_idx_l1_default_active_minus1 */
	put(&b, 0, 1);			/* weighted_pred_flag */
	put(&b, 0, 2);			/* weighted_bipred_idc */
	se(&b, init_qp - 26);		/* pic_init_qp_minus26 */
	se(&b, 0);			/* pic_init_qs_minus26 */
	se(&b, 0);			/* chroma_qp_index_offset */
	put(&b, 1, 1);			/* deblocking_filter_control_present (HW) */
	put(&b, 0, 1);			/* constrained_intra_pred_flag */
	put(&b, 0, 1);			/* redundant_pic_cnt_present_flag */
	nal_out(f, &b);
}

static int find_dev(void)
{
	char path[64], name[64];
	int i;

	for (i = 0; i < 64; i++) {
		FILE *f;

		snprintf(path, sizeof(path), "/sys/class/video4linux/video%d/name", i);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (fgets(name, sizeof(name), f) && strstr(name, "rk3399-vpu-enc")) {
			fclose(f);
			snprintf(path, sizeof(path), "/dev/video%d", i);
			return open(path, O_RDWR | O_NONBLOCK);
		}
		fclose(f);
	}
	return -1;
}

static void set_ctrl(int fd, uint32_t id, void *p, uint32_t size, int get)
{
	struct v4l2_ext_control c = { .id = id, .size = size, .ptr = p };
	struct v4l2_ext_controls cs = { .which = V4L2_CTRL_WHICH_CUR_VAL,
					.count = 1, .controls = &c };

	xioctl(fd, get ? VIDIOC_G_EXT_CTRLS : VIDIOC_S_EXT_CTRLS, &cs,
	       get ? "G_EXT_CTRLS" : "S_EXT_CTRLS");
}

int main(int argc, char **argv)
{
	const char *in = NULL, *out = NULL, *dev = NULL, *fmtname = "nv12";
	int w = 720, h = 1440, qp = 28, nframes = 1, gop = 0, opt, fd, i, stride_px = 0;
	unsigned capsize = 0, dst_len = 0, errors = 0;
	uint32_t pixfmt;
	size_t frame_size;
	FILE *fin, *fout;
	struct v4l2_format fmt;
	struct v4l2_requestbuffers rb;
	struct v4l2_plane planes[1];
	struct v4l2_buffer buf;
	void *src_map = NULL, *dst_map = NULL;
	size_t src_len;
	uint8_t *frame;
	double hw_sum = 0, rt_sum = 0, hw_max = 0;
	long total = 0;
	int type;

	while ((opt = getopt(argc, argv, "i:o:w:h:f:q:n:g:d:s:c:")) != -1) {
		switch (opt) {
		case 'i': in = optarg; break;
		case 'o': out = optarg; break;
		case 'w': w = atoi(optarg); break;
		case 'h': h = atoi(optarg); break;
		case 'f': fmtname = optarg; break;
		case 'q': qp = atoi(optarg); break;
		case 'n': nframes = atoi(optarg); break;
		case 'g': gop = atoi(optarg); break;
		case 'd': dev = optarg; break;
		case 's': stride_px = atoi(optarg); break;
		case 'c': capsize = strtoul(optarg, NULL, 0); break;
		default: die("bad option");
		}
	}
	if (!in || !out)
		die("usage: %s -i in -o out.h264 [-w W -h H -f nv12|yuyv|xrgb|xbgr -q QP -n N -g GOP -d DEV -s STRIDE -c CAPSIZE]", argv[0]);
	if (!strcmp(fmtname, "nv12")) {
		pixfmt = V4L2_PIX_FMT_NV12; frame_size = (size_t)w * h * 3 / 2;
	} else if (!strcmp(fmtname, "yuyv")) {
		pixfmt = V4L2_PIX_FMT_YUYV; frame_size = (size_t)w * h * 2;
	} else if (!strcmp(fmtname, "xrgb")) {
		pixfmt = V4L2_PIX_FMT_XRGB32; frame_size = (size_t)w * h * 4;
	} else if (!strcmp(fmtname, "xbgr")) {
		pixfmt = V4L2_PIX_FMT_XBGR32; frame_size = (size_t)w * h * 4;
	} else {
		die("unknown format %s", fmtname);
	}

	fd = dev ? open(dev, O_RDWR | O_NONBLOCK) : find_dev();
	if (fd < 0)
		die("cannot open encoder device");

	memset(&fmt, 0, sizeof(fmt));
	fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_LUCH_H264;
	fmt.fmt.pix_mp.width = w;
	fmt.fmt.pix_mp.height = h;
	fmt.fmt.pix_mp.num_planes = 1;
	fmt.fmt.pix_mp.plane_fmt[0].sizeimage = capsize ? capsize : w * h * 3 / 2;
	xioctl(fd, VIDIOC_S_FMT, &fmt, "S_FMT capture");
	if (fmt.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_LUCH_H264)
		die("driver has no LH64 format (stock module loaded?)");

	memset(&fmt, 0, sizeof(fmt));
	fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	fmt.fmt.pix_mp.pixelformat = pixfmt;
	fmt.fmt.pix_mp.width = w;
	fmt.fmt.pix_mp.height = h;
	fmt.fmt.pix_mp.num_planes = 1;
	if (stride_px)
		fmt.fmt.pix_mp.plane_fmt[0].bytesperline =
			stride_px * (pixfmt == V4L2_PIX_FMT_NV12 ? 1 :
				     pixfmt == V4L2_PIX_FMT_YUYV ? 2 : 4);
	xioctl(fd, VIDIOC_S_FMT, &fmt, "S_FMT output");
	if (fmt.fmt.pix_mp.pixelformat != pixfmt || fmt.fmt.pix_mp.width != (unsigned)w ||
	    fmt.fmt.pix_mp.height != (unsigned)h)
		die("output format not accepted: %.4s %ux%u", (char *)&fmt.fmt.pix_mp.pixelformat,
		    fmt.fmt.pix_mp.width, fmt.fmt.pix_mp.height);
	unsigned bpp = pixfmt == V4L2_PIX_FMT_NV12 ? 1 :
		       pixfmt == V4L2_PIX_FMT_YUYV ? 2 : 4;
	unsigned bpl = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
	if (bpl != (unsigned)(stride_px ? stride_px : w) * bpp)
		die("unexpected stride %u", bpl);

	for (type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE; ; type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
		memset(&rb, 0, sizeof(rb));
		rb.count = 1; rb.type = type; rb.memory = V4L2_MEMORY_MMAP;
		xioctl(fd, VIDIOC_REQBUFS, &rb, "REQBUFS");
		memset(&buf, 0, sizeof(buf));
		buf.type = type; buf.memory = V4L2_MEMORY_MMAP; buf.index = 0;
		buf.m.planes = planes; buf.length = 1;
		xioctl(fd, VIDIOC_QUERYBUF, &buf, "QUERYBUF");
		void *m = mmap(NULL, planes[0].length, PROT_READ | PROT_WRITE, MAP_SHARED,
			       fd, planes[0].m.mem_offset);
		if (m == MAP_FAILED)
			die("mmap: %s", strerror(errno));
		if (type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
			dst_map = m;
			dst_len = planes[0].length;
		} else {
			src_map = m; src_len = planes[0].length;
			break;
		}
	}
	if (src_len < frame_size)
		die("source buffer too small: %zu < %zu", src_len, frame_size);

	fin = fopen(in, "rb");
	fout = fopen(out, "wb");
	if (!fin || !fout)
		die("cannot open files");
	frame = malloc(frame_size);
	write_sps_pps(fout, w, h, qp, pixfmt != V4L2_PIX_FMT_NV12 &&
		      pixfmt != V4L2_PIX_FMT_YUYV);

	type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	xioctl(fd, VIDIOC_STREAMON, &type, "STREAMON out");
	type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	xioctl(fd, VIDIOC_STREAMON, &type, "STREAMON cap");

	for (i = 0; i < nframes; i++) {
		struct luch_h264e_params p;
		struct luch_h264e_feedback fb;
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		static int idr_id, frame_num;
		int idr = i == 0 || (gop > 0 && i % gop == 0);
		double t0;

		if (fread(frame, 1, frame_size, fin) != frame_size) {
			if (i == 0)
				die("short input");
			rewind(fin);
			if (fread(frame, 1, frame_size, fin) != frame_size)
				die("short input");
		}
		if (bpl == (unsigned)w * bpp) {
			memcpy(src_map, frame, frame_size);
		} else {
			/* Rows at the device's stride (NV12: luma rows then chroma rows). */
			int rows = pixfmt == V4L2_PIX_FMT_NV12 ? h * 3 / 2 : h, r;

			for (r = 0; r < rows; r++)
				memcpy((uint8_t *)src_map + (size_t)r * bpl,
				       frame + (size_t)r * w * bpp, (size_t)w * bpp);
		}

		memset(&p, 0, sizeof(p));
		p.abi = LUCH_H264E_ABI;
		p.frame_type = idr ? LUCH_H264E_FRAME_IDR : LUCH_H264E_FRAME_P;
		p.qp = p.qp_min = p.qp_max = qp;
		p.pic_init_qp = qp;
		if (idr) {
			frame_num = 0;
			p.idr_pic_id = idr_id++ & 0xf;
		} else {
			frame_num = (frame_num + 1) & 0xffff;
		}
		p.frame_num = frame_num;
		set_ctrl(fd, LUCH_CID_H264E_PARAMS, &p, sizeof(p), 0);

		/*
		 * -c: a canary after the buffer's length, up to the end of its
		 * last page (mapped too): the encoder must not write there.
		 */
		if (capsize)
			memset(dst_map, 0xa5, (dst_len + 4095) & ~4095u);

		t0 = now_ms();
		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE; buf.memory = V4L2_MEMORY_MMAP;
		buf.m.planes = planes; buf.length = 1;
		planes[0].bytesused = 0;
		xioctl(fd, VIDIOC_QBUF, &buf, "QBUF cap");
		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE; buf.memory = V4L2_MEMORY_MMAP;
		buf.m.planes = planes; buf.length = 1;
		planes[0].bytesused = src_len;
		buf.timestamp.tv_usec = i;
		xioctl(fd, VIDIOC_QBUF, &buf, "QBUF out");

		if (poll(&pfd, 1, 3000) <= 0)
			die("timeout waiting for encoder");
		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE; buf.memory = V4L2_MEMORY_MMAP;
		buf.m.planes = planes; buf.length = 1;
		xioctl(fd, VIDIOC_DQBUF, &buf, "DQBUF cap");
		double rt = now_ms() - t0;
		uint32_t used = planes[0].bytesused;
		uint32_t cflags = buf.flags;
		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE; buf.memory = V4L2_MEMORY_MMAP;
		buf.m.planes = planes; buf.length = 1;
		while (ioctl(fd, VIDIOC_DQBUF, &buf) < 0 && errno == EAGAIN)
			usleep(100);

		set_ctrl(fd, LUCH_CID_H264E_FEEDBACK, &fb, sizeof(fb), 1);
		if (capsize) {
			size_t end = (dst_len + 4095) & ~4095u, k, last = 0, first = 0;

			for (k = dst_len; k < end; k++)
				if (((uint8_t *)dst_map)[k] != 0xa5) {
					if (!first)
						first = k;
					last = k + 1;
				}
			if (last)
				fprintf(stderr, "bytes %zu..%zu changed\n", first, last);
			fprintf(stderr, "frame %d: buffer %u bytes, %s, %u used, status 0x%x, %s\n",
				i, dst_len, cflags & V4L2_BUF_FLAG_ERROR ? "error" : "ok", used,
				fb.status, last ? "WRITTEN PAST THE END" : "nothing past the end");
			if (last)
				die("the encoder wrote up to byte %zu of a %u-byte buffer", last, dst_len);
		}
		if (cflags & V4L2_BUF_FLAG_ERROR) {
			if (!capsize)
				die("frame %d: error flag", i);
			errors++;
			continue;
		}
		fwrite(dst_map, 1, used, fout);
		total += used;
		hw_sum += fb.hw_ns / 1e6; rt_sum += rt;
		if (fb.hw_ns / 1e6 > hw_max)
			hw_max = fb.hw_ns / 1e6;
		if (i < 3 || i == nframes - 1)
			fprintf(stderr,
				"frame %d %s: %u bytes (fb %u) hw %.2f ms, roundtrip %.2f ms, status 0x%x, avg qp %.1f, head %02x %02x %02x %02x %02x %02x\n",
				i, idr ? "IDR" : "P", used, fb.bytes, fb.hw_ns / 1e6, rt,
				fb.status, fb.qp_sum / (double)(((w + 15) / 16) * ((h + 15) / 16)),
				((uint8_t *)dst_map)[0], ((uint8_t *)dst_map)[1],
				((uint8_t *)dst_map)[2], ((uint8_t *)dst_map)[3],
				((uint8_t *)dst_map)[4], ((uint8_t *)dst_map)[5]);
	}
	fprintf(stderr, "summary: %d frames %dx%d %s qp %d: %ld bytes, hw avg %.2f ms max %.2f ms, roundtrip avg %.2f ms, %u errors\n",
		nframes, w, h, fmtname, qp, total, hw_sum / nframes, hw_max, rt_sum / nframes, errors);
	fclose(fout);
	return 0;
}
