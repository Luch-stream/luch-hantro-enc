// SPDX-License-Identifier: GPL-2.0
/*
 * Hantro VPU codec driver: stateful H.264 encoder on RK3399 VEPU2.
 *
 * A second encoder node, for any V4L2 program (GStreamer v4l2h264enc,
 * FFmpeg h264_v4l2m2m, Chromium): CAPTURE V4L2_PIX_FMT_H264 (Annex B, SPS and
 * PPS in front of IDR frames), OUTPUT raw pictures, the standard codec
 * controls, as Documentation/userspace-api/media/v4l/dev-encoder.rst says.
 * The slices are the VEPU2's (rockchip_vpu2_hw_h264_enc.c); this file writes
 * the SPS and PPS and does the rate control, both ported from Luch's luchd
 * (luchd/src/hantro.rs), which does them in userspace over the private LH64
 * node.
 */

#include <linux/log2.h>
#include <linux/math64.h>
#include <media/v4l2-event.h>
#include <media/v4l2-mem2mem.h>
#include "hantro.h"
#include "hantro_hw.h"
#include "hantro_v4l2.h"

#define VENC_MIN_SIDE		96
#define VENC_MAX_SIDE		1920
#define VENC_DEF_WIDTH		1280
#define VENC_DEF_HEIGHT		720

/* Room the slice gets at least after the headers. */
#define VENC_MIN_SLICE_ROOM	SZ_16K

static const struct v4l2_frmsize_stepwise venc_frmsize = {
	.min_width = VENC_MIN_SIDE,
	.max_width = VENC_MAX_SIDE,
	.step_width = 2,
	.min_height = VENC_MIN_SIDE,
	.max_height = VENC_MAX_SIDE,
	.step_height = 2,
};

/* ---- Bits ---- */

struct venc_bits {
	u8 rbsp[HANTRO_VENC_HDR_MAX];
	u32 n;		/* bits written */
	bool full;
};

static void bits_put(struct venc_bits *b, u32 v, u32 len)
{
	while (len--) {
		u32 byte = b->n / 8;

		if (byte >= sizeof(b->rbsp)) {
			b->full = true;
			return;
		}
		if (b->n % 8 == 0)
			b->rbsp[byte] = 0;
		if ((v >> len) & 1)
			b->rbsp[byte] |= 0x80 >> (b->n % 8);
		b->n++;
	}
}

static void bits_ue(struct venc_bits *b, u32 v)
{
	u32 len = fls(v + 1);

	bits_put(b, 0, len - 1);
	bits_put(b, v + 1, len);
}

static void bits_se(struct venc_bits *b, s32 v)
{
	bits_ue(b, v > 0 ? 2 * v - 1 : -2 * v);
}

/* rbsp_trailing_bits, then the NAL unit with its start code into @out. */
static u32 bits_nal(struct venc_bits *b, u8 *out, u32 room)
{
	u32 i, len, at = 0, zeros = 0;

	bits_put(b, 1, 1);
	while (b->n % 8)
		bits_put(b, 0, 1);
	if (b->full || room < 4)
		return 0;
	len = b->n / 8;
	out[at++] = 0;
	out[at++] = 0;
	out[at++] = 0;
	out[at++] = 1;
	for (i = 0; i < len; i++) {
		/* Emulation prevention: no 00 00 0x (x <= 3) inside. */
		if (zeros >= 2 && b->rbsp[i] <= 3) {
			if (at >= room)
				return 0;
			out[at++] = 3;
			zeros = 0;
		}
		if (at >= room)
			return 0;
		out[at++] = b->rbsp[i];
		zeros = b->rbsp[i] ? 0 : zeros + 1;
	}
	return at;
}

/* ---- Levels ---- */

struct venc_level {
	u8 idc;
	u32 max_mbps;	/* macroblocks a second */
	u32 max_fs;	/* macroblocks a frame */
	u32 max_kbps;	/* Baseline/Main; High is 1.25 times */
};

static const struct venc_level venc_levels[] = {
	[V4L2_MPEG_VIDEO_H264_LEVEL_1_0] = { 10, 1485, 99, 64 },
	[V4L2_MPEG_VIDEO_H264_LEVEL_1B] = { 10, 1485, 99, 64 },
	[V4L2_MPEG_VIDEO_H264_LEVEL_1_1] = { 11, 3000, 396, 192 },
	[V4L2_MPEG_VIDEO_H264_LEVEL_1_2] = { 12, 6000, 396, 384 },
	[V4L2_MPEG_VIDEO_H264_LEVEL_1_3] = { 13, 11880, 396, 768 },
	[V4L2_MPEG_VIDEO_H264_LEVEL_2_0] = { 20, 11880, 396, 2000 },
	[V4L2_MPEG_VIDEO_H264_LEVEL_2_1] = { 21, 19800, 792, 4000 },
	[V4L2_MPEG_VIDEO_H264_LEVEL_2_2] = { 22, 20250, 1620, 4000 },
	[V4L2_MPEG_VIDEO_H264_LEVEL_3_0] = { 30, 40500, 1620, 10000 },
	[V4L2_MPEG_VIDEO_H264_LEVEL_3_1] = { 31, 108000, 3600, 14000 },
	[V4L2_MPEG_VIDEO_H264_LEVEL_3_2] = { 32, 216000, 5120, 20000 },
	[V4L2_MPEG_VIDEO_H264_LEVEL_4_0] = { 40, 245760, 8192, 20000 },
	[V4L2_MPEG_VIDEO_H264_LEVEL_4_1] = { 41, 245760, 8192, 50000 },
	[V4L2_MPEG_VIDEO_H264_LEVEL_4_2] = { 42, 522240, 8704, 50000 },
	[V4L2_MPEG_VIDEO_H264_LEVEL_5_0] = { 50, 589824, 22080, 135000 },
	[V4L2_MPEG_VIDEO_H264_LEVEL_5_1] = { 51, 983040, 36864, 240000 },
};

/*
 * level_idc for the stream: the one asked for, or the least one that holds
 * the picture, its rate and the bit rate if that one is too low.
 */
static u8 venc_level_idc(const struct hantro_venc *v, u32 wmb, u32 hmb,
			 bool high)
{
	u64 mbps = div_u64((u64)wmb * hmb * v->tpf.denominator,
			   max(v->tpf.numerator, 1U));
	u32 i;

	for (i = v->level; i < ARRAY_SIZE(venc_levels); i++) {
		const struct venc_level *l = &venc_levels[i];
		u64 kbps = (u64)l->max_kbps * (high ? 5 : 4) / 4;

		if (i == V4L2_MPEG_VIDEO_H264_LEVEL_1B)
			continue;
		if (wmb * hmb <= l->max_fs && mbps <= l->max_mbps &&
		    wmb * wmb <= 8 * l->max_fs && hmb * hmb <= 8 * l->max_fs &&
		    v->bitrate <= kbps * 1000)
			return l->idc;
	}
	return 51;
}

/* ---- Colour ---- */

static bool venc_rgb_input(const struct hantro_ctx *ctx)
{
	return ctx->vpu_src_fmt &&
	       ctx->vpu_src_fmt->enc_fmt == ROCKCHIP_VPU_ENC_FMT_RGB888;
}

static u32 venc_ycbcr_enc(const struct v4l2_pix_format_mplane *f)
{
	return f->ycbcr_enc != V4L2_YCBCR_ENC_DEFAULT ? f->ycbcr_enc :
	       V4L2_MAP_YCBCR_ENC_DEFAULT(f->colorspace);
}

/* RGB->YUV matrix of the VPU for RGB input. */
static u8 venc_csc(const struct hantro_ctx *ctx)
{
	u32 enc = venc_ycbcr_enc(&ctx->src_fmt);

	return enc == V4L2_YCBCR_ENC_709 || enc == V4L2_YCBCR_ENC_XV709 ?
	       LUCH_H264E_CSC_BT709 : LUCH_H264E_CSC_BT601;
}

struct venc_colour {
	u8 primaries, transfer, matrix;
	bool full;
};

/* The VUI's colour description (H.264 table E-3..E-5) from the OUTPUT format. */
static void venc_colour(const struct hantro_ctx *ctx, struct venc_colour *c)
{
	const struct v4l2_pix_format_mplane *f = &ctx->src_fmt;
	u32 xfer = f->xfer_func != V4L2_XFER_FUNC_DEFAULT ? f->xfer_func :
		   V4L2_MAP_XFER_FUNC_DEFAULT(f->colorspace);
	u32 enc = venc_ycbcr_enc(f);
	bool rgb = venc_rgb_input(ctx);

	switch (f->colorspace) {
	case V4L2_COLORSPACE_REC709:
	case V4L2_COLORSPACE_SRGB:
	case V4L2_COLORSPACE_JPEG:
		c->primaries = 1;
		break;
	case V4L2_COLORSPACE_SMPTE170M:
		c->primaries = 6;
		break;
	case V4L2_COLORSPACE_470_SYSTEM_M:
		c->primaries = 4;
		break;
	case V4L2_COLORSPACE_470_SYSTEM_BG:
		c->primaries = 5;
		break;
	case V4L2_COLORSPACE_SMPTE240M:
		c->primaries = 7;
		break;
	case V4L2_COLORSPACE_BT2020:
		c->primaries = 9;
		break;
	case V4L2_COLORSPACE_DCI_P3:
		c->primaries = 11;
		break;
	default:
		c->primaries = 2;	/* unspecified */
		break;
	}

	switch (xfer) {
	case V4L2_XFER_FUNC_709:
		c->transfer = 1;
		break;
	case V4L2_XFER_FUNC_SRGB:
		c->transfer = 13;
		break;
	case V4L2_XFER_FUNC_SMPTE240M:
		c->transfer = 7;
		break;
	case V4L2_XFER_FUNC_NONE:
		c->transfer = 8;
		break;
	case V4L2_XFER_FUNC_SMPTE2084:
		c->transfer = 16;
		break;
	default:
		c->transfer = 2;
		break;
	}

	if (rgb) {
		/* What the VPU's conversion gives: full range, no offset. */
		c->matrix = venc_csc(ctx) == LUCH_H264E_CSC_BT709 ? 1 : 6;
		c->full = true;
		return;
	}

	switch (enc) {
	case V4L2_YCBCR_ENC_709:
	case V4L2_YCBCR_ENC_XV709:
		c->matrix = 1;
		break;
	case V4L2_YCBCR_ENC_601:
	case V4L2_YCBCR_ENC_XV601:
		c->matrix = 6;
		break;
	case V4L2_YCBCR_ENC_SMPTE240M:
		c->matrix = 7;
		break;
	case V4L2_YCBCR_ENC_BT2020:
		c->matrix = 9;
		break;
	case V4L2_YCBCR_ENC_BT2020_CONST_LUM:
		c->matrix = 10;
		break;
	default:
		c->matrix = 2;
		break;
	}
	c->full = (f->quantization != V4L2_QUANTIZATION_DEFAULT ?
		   f->quantization :
		   V4L2_MAP_QUANTIZATION_DEFAULT(false, f->colorspace, enc)) ==
		  V4L2_QUANTIZATION_FULL_RANGE;
}

/* ---- SPS and PPS ---- */

#define VENC_PIC_INIT_QP	26

/*
 * SPS and PPS for the VPU's slices (the fields its slice header assumes, see
 * luch-h264e.h): one reference frame, no reordering, the crop and the colour
 * of the OUTPUT format, the frame rate. As luchd's sps_pps().
 */
static u32 venc_headers(struct hantro_ctx *ctx, u8 *out, u32 room)
{
	struct hantro_venc *v = &ctx->venc_state;
	u32 w = v->crop.width, h = v->crop.height;
	u32 wmb = MB_WIDTH(w), hmb = MB_HEIGHT(h);
	u32 crop_r = (wmb * MB_DIM - w) / 2, crop_b = (hmb * MB_DIM - h) / 2;
	bool high = v->profile == V4L2_MPEG_VIDEO_H264_PROFILE_HIGH;
	struct venc_colour c;
	struct venc_bits b;
	u32 len, n;
	u8 profile_idc, constraints;

	switch (v->profile) {
	case V4L2_MPEG_VIDEO_H264_PROFILE_HIGH:
		profile_idc = 100;
		constraints = 0;
		break;
	case V4L2_MPEG_VIDEO_H264_PROFILE_MAIN:
		/* CAVLC, no B frames: Main, and Constrained Baseline too. */
		profile_idc = 77;
		constraints = 0xc0;
		break;
	default:
		/* No FMO, ASO or redundant slices: Constrained Baseline. */
		profile_idc = 66;
		constraints = 0xc0;
		break;
	}
	venc_colour(ctx, &c);

	memset(&b, 0, sizeof(b));
	bits_put(&b, 0x67, 8);		/* nal_ref_idc 3, SPS */
	bits_put(&b, profile_idc, 8);
	bits_put(&b, constraints, 8);
	bits_put(&b, venc_level_idc(v, wmb, hmb, high), 8);
	bits_ue(&b, 0);			/* seq_parameter_set_id */
	if (high) {
		bits_ue(&b, 1);		/* chroma_format_idc: 4:2:0 */
		bits_ue(&b, 0);		/* bit_depth_luma_minus8 */
		bits_ue(&b, 0);		/* bit_depth_chroma_minus8 */
		bits_put(&b, 0, 1);	/* qpprime_y_zero_transform_bypass */
		bits_put(&b, 0, 1);	/* seq_scaling_matrix_present_flag */
	}
	bits_ue(&b, 12);		/* log2_max_frame_num_minus4: 16 bits */
	bits_ue(&b, 2);			/* pic_order_cnt_type */
	bits_ue(&b, 1);			/* max_num_ref_frames */
	bits_put(&b, 0, 1);		/* gaps_in_frame_num_value_allowed */
	bits_ue(&b, wmb - 1);
	bits_ue(&b, hmb - 1);
	bits_put(&b, 1, 1);		/* frame_mbs_only_flag */
	bits_put(&b, 1, 1);		/* direct_8x8_inference_flag */
	bits_put(&b, crop_r || crop_b, 1);
	if (crop_r || crop_b) {
		bits_ue(&b, 0);
		bits_ue(&b, crop_r);
		bits_ue(&b, 0);
		bits_ue(&b, crop_b);
	}
	bits_put(&b, 1, 1);		/* vui_parameters_present_flag */
	bits_put(&b, 0, 1);		/* aspect_ratio_info_present_flag */
	bits_put(&b, 0, 1);		/* overscan_info_present_flag */
	bits_put(&b, 1, 1);		/* video_signal_type_present_flag */
	bits_put(&b, 5, 3);		/* video_format: unspecified */
	bits_put(&b, c.full, 1);
	bits_put(&b, 1, 1);		/* colour_description_present_flag */
	bits_put(&b, c.primaries, 8);
	bits_put(&b, c.transfer, 8);
	bits_put(&b, c.matrix, 8);
	bits_put(&b, 0, 1);		/* chroma_loc_info_present_flag */
	bits_put(&b, 1, 1);		/* timing_info_present_flag */
	bits_put(&b, v->tpf.numerator, 32);	/* num_units_in_tick */
	bits_put(&b, 2 * v->tpf.denominator, 32); /* time_scale */
	bits_put(&b, 0, 1);		/* fixed_frame_rate_flag */
	bits_put(&b, 0, 1);		/* nal_hrd_parameters_present_flag */
	bits_put(&b, 0, 1);		/* vcl_hrd_parameters_present_flag */
	bits_put(&b, 0, 1);		/* pic_struct_present_flag */
	bits_put(&b, 1, 1);		/* bitstream_restriction_flag */
	bits_put(&b, 1, 1);		/* motion_vectors_over_pic_boundaries */
	bits_ue(&b, 0);			/* max_bytes_per_pic_denom */
	bits_ue(&b, 0);			/* max_bits_per_mb_denom */
	/* The VEPU2's motion search reaches no further. */
	bits_ue(&b, 9);			/* log2_max_mv_length_horizontal */
	bits_ue(&b, 7);			/* log2_max_mv_length_vertical */
	bits_ue(&b, 0);			/* max_num_reorder_frames */
	bits_ue(&b, 1);			/* max_dec_frame_buffering */
	len = bits_nal(&b, out, room);
	if (!len)
		return 0;

	memset(&b, 0, sizeof(b));
	bits_put(&b, 0x68, 8);		/* nal_ref_idc 3, PPS */
	bits_ue(&b, 0);			/* pic_parameter_set_id */
	bits_ue(&b, 0);			/* seq_parameter_set_id */
	bits_put(&b, 0, 1);		/* entropy_coding_mode_flag: CAVLC */
	bits_put(&b, 0, 1);		/* bottom_field_pic_order_in_frame_present */
	bits_ue(&b, 0);			/* num_slice_groups_minus1 */
	bits_ue(&b, 0);			/* num_ref_idx_l0_default_active_minus1 */
	bits_ue(&b, 0);			/* num_ref_idx_l1_default_active_minus1 */
	bits_put(&b, 0, 1);		/* weighted_pred_flag */
	bits_put(&b, 0, 2);		/* weighted_bipred_idc */
	bits_se(&b, VENC_PIC_INIT_QP - 26);	/* pic_init_qp_minus26 */
	bits_se(&b, 0);			/* pic_init_qs_minus26 */
	bits_se(&b, 0);			/* chroma_qp_index_offset */
	bits_put(&b, 1, 1);		/* deblocking_filter_control_present */
	bits_put(&b, 0, 1);		/* constrained_intra_pred_flag */
	bits_put(&b, 0, 1);		/* redundant_pic_cnt_present_flag */
	if (high) {
		bits_put(&b, v->transform_8x8, 1);
		bits_put(&b, 0, 1);	/* pic_scaling_matrix_present_flag */
		bits_se(&b, 0);		/* second_chroma_qp_index_offset */
	}
	n = bits_nal(&b, out + len, room - len);
	return n ? len + n : 0;
}

/* ---- Rate control ---- */

/*
 * The QP from frame to frame, for the bit rate: luchd's Rate. A frame's bits
 * go roughly as 1/Qstep and Qstep doubles every 6 QP, so bits * 2^(QP/6) is
 * a frame's complexity whatever its QP: smoothed over the P frames, the next
 * QP is the one at which that complexity spends the next frame's target. The
 * target is the bit rate's share less what went over (or under) lately,
 * spread over a window; the step is held to a few QP a frame. IDRs at a
 * slightly coarser QP and out of the model. Integer arithmetic here.
 */
#define RC_IDR_QP_OFFSET	2
#define RC_STEP			4
#define RC_WINDOW_CBR		15
#define RC_WINDOW_VBR		60
/* Bits a macroblock of moving content takes at QP 28 (measured on VEPU2). */
#define RC_BITS_PER_MB_AT_28	43

/* 2^(qp/6) in Q8. */
static u64 rc_qscale(u32 qp)
{
	static const u16 base[6] = { 256, 287, 323, 362, 406, 456 };

	return (u64)base[qp % 6] << (qp / 6);
}

/* round(6 * log2(num / den)), within +-120. */
static int rc_log6(u64 num, u64 den)
{
	bool neg = false;
	u64 thr;
	int q = 0;

	num = max_t(u64, num, 1);
	den = max_t(u64, den, 1);
	if (num < den) {
		swap(num, den);
		neg = true;
	}
	/* Thresholds at 2^((q + 0.5) / 6), in steps of 2^(1/6). */
	thr = mul_u64_u32_div(den, 69433, 65536);
	while (num >= thr && q < 120) {
		q++;
		thr = mul_u64_u32_div(thr, 73562, 65536);
	}
	return neg ? -q : q;
}

static u32 rc_share(const struct hantro_venc *v)
{
	/* bitrate * time per frame */
	u64 bits = div_u64((u64)v->bitrate * v->tpf.numerator,
			   max(v->tpf.denominator, 1U));

	return clamp_t(u64, bits, 64, U32_MAX);
}

/* Within MIN_QP..MAX_QP (whichever way round they are set). */
static u8 rc_clamp(const struct hantro_venc *v, int qp)
{
	return clamp(qp, (int)min(v->qp_min, v->qp_max),
		     (int)max(v->qp_min, v->qp_max));
}

static void rc_start(struct hantro_ctx *ctx)
{
	struct hantro_venc *v = &ctx->venc_state;
	u32 mbs = MB_WIDTH(v->crop.width) * MB_HEIGHT(v->crop.height);

	v->share = rc_share(v);
	v->bucket = 0;
	v->complexity = 0;
	/* Where to begin: the QP at which a typical frame spends its share. */
	v->qp = rc_clamp(v, 28 + rc_log6((u64)RC_BITS_PER_MB_AT_28 * mbs,
					 v->share));
}

static void rc_done(struct hantro_venc *v, u32 bytes, u8 qp, bool key)
{
	s64 bits = max_t(s64, (s64)bytes * 8, 1);
	u32 window = v->rc_mode == V4L2_MPEG_VIDEO_BITRATE_MODE_VBR ?
		     RC_WINDOW_VBR : RC_WINDOW_CBR;
	s64 share = v->share, target;
	u64 c;
	int want;

	v->bucket = clamp_t(s64, v->bucket + bits - share, -2 * share,
			    10 * share);
	if (key)
		return;
	c = (u64)bits * rc_qscale(qp);
	v->complexity = v->complexity ? (v->complexity + c) / 2 : c;
	target = max_t(s64, share - div_s64(v->bucket, window), share / 4);
	want = rc_log6(v->complexity, (u64)target * 256);
	want = clamp(want, (int)v->qp - RC_STEP, (int)v->qp + RC_STEP);
	v->qp = rc_clamp(v, want);
}

static void rc_failed(struct hantro_venc *v)
{
	v->qp = rc_clamp(v, v->qp + 4);
	v->bucket = 0;
}

/* ---- Frames ---- */

void hantro_venc_stream_start(struct hantro_ctx *ctx)
{
	struct hantro_venc *v = &ctx->venc_state;
	unsigned int i;

	v4l2_ctrl_lock(v->fixed[0]);
	v->transform_8x8 = v->profile == V4L2_MPEG_VIDEO_H264_PROFILE_HIGH;
	v->hdr_len = venc_headers(ctx, v->hdr, sizeof(v->hdr));
	rc_start(ctx);
	v4l2_ctrl_unlock(v->fixed[0]);
	WARN_ON(!v->hdr_len);

	v->hdr_sent = false;
	v->frames = 0;
	v->frame_num = 0;
	v->need_idr = true;
	v->busy = false;
	for (i = 0; i < ARRAY_SIZE(v->fixed); i++)
		v4l2_ctrl_grab(v->fixed[i], true);
}

static void venc_stream_stop(struct hantro_ctx *ctx)
{
	struct hantro_venc *v = &ctx->venc_state;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(v->fixed); i++)
		v4l2_ctrl_grab(v->fixed[i], false);
}

/*
 * The next frame's parameters, with the SPS/PPS put at the start of @dst
 * when it gets them (*@hdr_len bytes). HANTRO_VENC_HEADER_ONLY: this job
 * only gives the stream headers (V4L2_MPEG_VIDEO_HEADER_MODE_SEPARATE).
 */
int hantro_venc_frame(struct hantro_ctx *ctx, struct luch_h264e_params *p,
		      u8 *dst, size_t dst_size, u32 *hdr_len)
{
	struct hantro_venc *v = &ctx->venc_state;
	bool force, key, rc, separate;
	u32 period;
	u8 qp, qp_i, qp_p;

	v4l2_ctrl_lock(v->fixed[0]);
	force = v->force_key;
	v->force_key = false;
	rc = v->frame_rc;
	qp_i = rc_clamp(v, v->qp_i);
	qp_p = rc_clamp(v, v->qp_p);
	period = v->i_period ? v->i_period : v->gop_size;
	separate = v->header_mode == V4L2_MPEG_VIDEO_HEADER_MODE_SEPARATE;
	v->share = rc_share(v);
	v4l2_ctrl_unlock(v->fixed[0]);

	*hdr_len = 0;
	if (v->busy) {
		/* The last frame failed: the decoder lost it, begin again. */
		v->busy = false;
		v->need_idr = true;
		rc_failed(v);
	}

	if (separate && !v->hdr_sent) {
		if (dst_size < v->hdr_len)
			return -ENOSPC;
		memcpy(dst, v->hdr, v->hdr_len);
		*hdr_len = v->hdr_len;
		v->hdr_sent = true;
		return HANTRO_VENC_HEADER_ONLY;
	}

	key = v->need_idr || force || !ctx->h264_enc.ref_valid ||
	      (period && v->frames >= period);
	if (rc)
		qp = key ? rc_clamp(v, v->qp + RC_IDR_QP_OFFSET) : v->qp;
	else
		qp = key ? qp_i : qp_p;

	if (key && (!v->hdr_sent || v->repeat_hdr)) {
		if (dst_size < v->hdr_len + VENC_MIN_SLICE_ROOM) {
			v->need_idr = true;
			return -ENOSPC;
		}
		memcpy(dst, v->hdr, v->hdr_len);
		*hdr_len = v->hdr_len;
		v->hdr_sent = true;
	} else if (dst_size < VENC_MIN_SLICE_ROOM) {
		v->need_idr = true;
		return -ENOSPC;
	}

	memset(p, 0, sizeof(*p));
	p->abi = LUCH_H264E_ABI;
	p->frame_type = key ? LUCH_H264E_FRAME_IDR : LUCH_H264E_FRAME_P;
	p->qp = qp;
	p->qp_min = qp;
	p->qp_max = qp;
	p->pic_init_qp = VENC_PIC_INIT_QP;
	p->transform_8x8 = v->transform_8x8;
	p->csc = venc_csc(ctx);
	if (key) {
		v->frame_num = 0;
		v->frames = 1;
		p->idr_pic_id = v->idr_id++ & 0xf;
	} else {
		v->frame_num++;
		v->frames++;
	}
	p->frame_num = v->frame_num;

	v->need_idr = false;
	v->busy = true;
	v->cur_qp = qp;
	v->cur_key = key;
	v->cur_hdr = *hdr_len;
	return 0;
}

/* From the IRQ handler: the frame is @bytes in its CAPTURE buffer. */
void hantro_venc_frame_done(struct hantro_ctx *ctx, u32 bytes)
{
	struct hantro_venc *v = &ctx->venc_state;

	v->busy = false;
	if (v->frame_rc)
		rc_done(v, bytes - min(bytes, v->cur_hdr), v->cur_qp,
			v->cur_key);
}

/* ---- Formats ---- */

static const struct hantro_fmt *venc_raw_fmt(struct hantro_ctx *ctx, u32 fourcc)
{
	const struct hantro_variant *var = ctx->dev->variant;
	const struct hantro_fmt *first = NULL;
	unsigned int i;

	for (i = 0; i < var->num_venc_fmts; i++) {
		const struct hantro_fmt *f = &var->venc_fmts[i];

		if (f->codec_mode != HANTRO_MODE_NONE)
			continue;
		if (f->fourcc == fourcc)
			return f;
		if (!first)
			first = f;
	}
	return first;
}

static const struct hantro_fmt *venc_coded_fmt(struct hantro_ctx *ctx)
{
	const struct hantro_variant *var = ctx->dev->variant;
	unsigned int i;

	for (i = 0; i < var->num_venc_fmts; i++)
		if (var->venc_fmts[i].codec_mode != HANTRO_MODE_NONE)
			return &var->venc_fmts[i];
	return NULL;
}

/*
 * A raw picture of @w x @h: the VPU reads whole macroblocks, so every plane
 * holds the rows up to the next multiple of 16 (they are not shown, the SPS
 * crops them). Chroma planes start where V4L2 says they do for the visible
 * height. A larger stride (bytesperline) is kept for single-plane formats,
 * a multiple of 16 pixels.
 */
static void venc_fill_raw(struct v4l2_pix_format_mplane *pix,
			  const struct hantro_fmt *fmt)
{
	const struct v4l2_format_info *info = v4l2_format_info(fmt->fourcc);
	u32 w = pix->width, h = pix->height;
	u32 aw = round_up(w, MB_DIM), ah = round_up(h, MB_DIM);
	u32 bpp = info->bpp[0], req = pix->plane_fmt[0].bytesperline, bpl;
	unsigned int i;

	bpl = aw * bpp;
	if (info->mem_planes == 1 && req > bpl && req % bpp == 0 &&
	    (req / bpp) % MB_DIM == 0 && req / bpp <= HANTRO_ENC_MAX_ROW_PIXELS)
		bpl = req;

	memset(pix->plane_fmt, 0, sizeof(pix->plane_fmt));
	pix->num_planes = info->mem_planes;
	pix->plane_fmt[0].bytesperline = bpl;

	switch (fmt->fourcc) {
	case V4L2_PIX_FMT_NV12:
		/* UV after h rows; the VPU reads ah / 2 of it. */
		pix->plane_fmt[0].sizeimage = bpl * h + bpl * (ah / 2);
		break;
	case V4L2_PIX_FMT_YUV420:
		pix->plane_fmt[0].sizeimage = bpl * h + bpl * h / 4 +
					      bpl / 2 * (ah / 2);
		break;
	case V4L2_PIX_FMT_NV12M:
		pix->plane_fmt[0].sizeimage = bpl * ah;
		pix->plane_fmt[1].bytesperline = bpl;
		pix->plane_fmt[1].sizeimage = bpl * ah / 2;
		break;
	case V4L2_PIX_FMT_YUV420M:
		pix->plane_fmt[0].sizeimage = bpl * ah;
		for (i = 1; i < 3; i++) {
			pix->plane_fmt[i].bytesperline = bpl / 2;
			pix->plane_fmt[i].sizeimage = bpl / 2 * (ah / 2);
		}
		break;
	default:
		/* Packed YUV 4:2:2 and 32-bit RGB. */
		pix->plane_fmt[0].sizeimage = bpl * ah;
		break;
	}
}

static void venc_try_raw(struct hantro_ctx *ctx,
			 struct v4l2_pix_format_mplane *pix,
			 const struct hantro_fmt **out)
{
	const struct hantro_fmt *fmt = venc_raw_fmt(ctx, pix->pixelformat);

	pix->pixelformat = fmt->fourcc;
	pix->field = V4L2_FIELD_NONE;
	v4l2_apply_frmsize_constraints(&pix->width, &pix->height,
				       &venc_frmsize);
	venc_fill_raw(pix, fmt);
	if (pix->colorspace == V4L2_COLORSPACE_DEFAULT)
		pix->colorspace = fmt->enc_fmt == ROCKCHIP_VPU_ENC_FMT_RGB888 ?
				  V4L2_COLORSPACE_SRGB : V4L2_COLORSPACE_REC709;
	if (pix->colorspace > V4L2_COLORSPACE_DCI_P3)
		pix->colorspace = V4L2_COLORSPACE_REC709;
	if (pix->xfer_func > V4L2_XFER_FUNC_SMPTE2084)
		pix->xfer_func = V4L2_XFER_FUNC_DEFAULT;
	if (pix->ycbcr_enc > V4L2_YCBCR_ENC_SMPTE240M)
		pix->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	if (pix->quantization > V4L2_QUANTIZATION_LIM_RANGE)
		pix->quantization = V4L2_QUANTIZATION_DEFAULT;
	pix->flags = 0;
	if (out)
		*out = fmt;
}

/* CAPTURE: the coded size (the crop in whole macroblocks), read only. */
static void venc_try_coded(struct hantro_ctx *ctx,
			   struct v4l2_pix_format_mplane *pix)
{
	const struct hantro_venc *v = &ctx->venc_state;
	u32 w = round_up(v->crop.width, MB_DIM);
	u32 h = round_up(v->crop.height, MB_DIM);
	u32 min = w * h / 2 + SZ_16K, def = w * h * 3 / 2 + SZ_64K;
	u32 size = pix->plane_fmt[0].sizeimage;

	pix->pixelformat = V4L2_PIX_FMT_H264;
	pix->width = w;
	pix->height = h;
	pix->field = V4L2_FIELD_NONE;
	pix->num_planes = 1;
	pix->flags = 0;
	pix->colorspace = ctx->src_fmt.colorspace;
	pix->xfer_func = ctx->src_fmt.xfer_func;
	pix->ycbcr_enc = ctx->src_fmt.ycbcr_enc;
	pix->quantization = ctx->src_fmt.quantization;
	memset(pix->plane_fmt, 0, sizeof(pix->plane_fmt));
	pix->plane_fmt[0].sizeimage = size ? clamp_t(u32, size, min, SZ_32M) : def;
}

static void venc_update_coded(struct hantro_ctx *ctx)
{
	struct vb2_queue *cap = v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx);
	u32 size = ctx->dst_fmt.plane_fmt[0].sizeimage;

	/*
	 * The buffer size asked for on CAPTURE stays (GStreamer sets CAPTURE
	 * first and allocates what it got then), within what the new size
	 * needs; without one, the new size's default.
	 */
	ctx->dst_fmt.plane_fmt[0].sizeimage = ctx->venc_state.cap_size;
	venc_try_coded(ctx, &ctx->dst_fmt);
	/* Buffers there were made for the old size: keep it. */
	if (vb2_is_busy(cap))
		ctx->dst_fmt.plane_fmt[0].sizeimage = size;
}

void hantro_venc_reset_fmts(struct hantro_ctx *ctx)
{
	struct hantro_venc *v = &ctx->venc_state;
	struct v4l2_pix_format_mplane pix = {
		.width = VENC_DEF_WIDTH,
		.height = VENC_DEF_HEIGHT,
		.pixelformat = V4L2_PIX_FMT_NV12,
	};

	v->tpf.numerator = 1;
	v->tpf.denominator = 30;
	venc_try_raw(ctx, &pix, &ctx->vpu_src_fmt);
	ctx->src_fmt = pix;
	v->crop = (struct v4l2_rect){ 0, 0, pix.width, pix.height };
	ctx->vpu_dst_fmt = venc_coded_fmt(ctx);
	memset(&ctx->dst_fmt, 0, sizeof(ctx->dst_fmt));
	venc_try_coded(ctx, &ctx->dst_fmt);
}

int hantro_venc_try_fmt_cap(struct file *file, void *priv, struct v4l2_format *f)
{
	venc_try_coded(file_to_ctx(file), &f->fmt.pix_mp);
	return 0;
}

int hantro_venc_try_fmt_out(struct file *file, void *priv, struct v4l2_format *f)
{
	venc_try_raw(file_to_ctx(file), &f->fmt.pix_mp, NULL);
	return 0;
}

int hantro_venc_s_fmt_cap(struct file *file, void *priv, struct v4l2_format *f)
{
	struct hantro_ctx *ctx = file_to_ctx(file);

	if (vb2_is_busy(v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx)))
		return -EBUSY;
	ctx->venc_state.cap_size = f->fmt.pix_mp.plane_fmt[0].sizeimage;
	venc_try_coded(ctx, &f->fmt.pix_mp);
	ctx->dst_fmt = f->fmt.pix_mp;
	return 0;
}

int hantro_venc_s_fmt_out(struct file *file, void *priv, struct v4l2_format *f)
{
	struct hantro_ctx *ctx = file_to_ctx(file);
	struct v4l2_pix_format_mplane *pix = &f->fmt.pix_mp;
	const struct hantro_fmt *fmt;

	if (vb2_is_busy(v4l2_m2m_get_src_vq(ctx->fh.m2m_ctx)) ||
	    vb2_is_streaming(v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx)))
		return -EBUSY;
	venc_try_raw(ctx, pix, &fmt);
	ctx->vpu_src_fmt = fmt;
	ctx->src_fmt = *pix;
	ctx->venc_state.crop = (struct v4l2_rect){ 0, 0, pix->width,
						   pix->height };
	venc_update_coded(ctx);
	return 0;
}

int hantro_venc_g_fmt_cap(struct file *file, void *priv, struct v4l2_format *f)
{
	f->fmt.pix_mp = file_to_ctx(file)->dst_fmt;
	return 0;
}

int hantro_venc_g_fmt_out(struct file *file, void *priv, struct v4l2_format *f)
{
	f->fmt.pix_mp = file_to_ctx(file)->src_fmt;
	return 0;
}

int hantro_venc_enum_framesizes(struct file *file, void *priv,
				struct v4l2_frmsizeenum *fsize)
{
	struct hantro_ctx *ctx = file_to_ctx(file);
	const struct hantro_fmt *fmt = venc_raw_fmt(ctx, fsize->pixel_format);

	if (fsize->index)
		return -EINVAL;
	if (fsize->pixel_format != V4L2_PIX_FMT_H264 &&
	    (!fmt || fmt->fourcc != fsize->pixel_format))
		return -EINVAL;
	fsize->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	fsize->stepwise = venc_frmsize;
	return 0;
}

int hantro_venc_g_selection(struct file *file, void *priv,
			    struct v4l2_selection *sel)
{
	struct hantro_ctx *ctx = file_to_ctx(file);

	if (sel->type != V4L2_BUF_TYPE_VIDEO_OUTPUT)
		return -EINVAL;
	switch (sel->target) {
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP_BOUNDS:
		sel->r = (struct v4l2_rect){ 0, 0, ctx->src_fmt.width,
					     ctx->src_fmt.height };
		return 0;
	case V4L2_SEL_TGT_CROP:
		sel->r = ctx->venc_state.crop;
		return 0;
	default:
		return -EINVAL;
	}
}

/*
 * The picture encoded is the crop: from the top left, any even size the
 * encoder takes within the OUTPUT format.
 */
int hantro_venc_s_selection(struct file *file, void *priv,
			    struct v4l2_selection *sel)
{
	struct hantro_ctx *ctx = file_to_ctx(file);
	struct v4l2_rect *r = &sel->r;

	if (sel->type != V4L2_BUF_TYPE_VIDEO_OUTPUT ||
	    sel->target != V4L2_SEL_TGT_CROP)
		return -EINVAL;
	if (vb2_is_streaming(v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx)) ||
	    vb2_is_streaming(v4l2_m2m_get_src_vq(ctx->fh.m2m_ctx)))
		return -EBUSY;
	r->left = 0;
	r->top = 0;
	r->width = clamp(round_up(r->width, 2), VENC_MIN_SIDE,
			 ctx->src_fmt.width);
	r->height = clamp(round_up(r->height, 2), VENC_MIN_SIDE,
			  ctx->src_fmt.height);
	ctx->venc_state.crop = *r;
	venc_update_coded(ctx);
	return 0;
}

/* Time per frame: OUTPUT only (no V4L2_FMT_FLAG_ENC_CAP_FRAME_INTERVAL). */
int hantro_venc_g_parm(struct file *file, void *priv,
		       struct v4l2_streamparm *a)
{
	struct hantro_ctx *ctx = file_to_ctx(file);

	if (!V4L2_TYPE_IS_OUTPUT(a->type))
		return -EINVAL;
	memset(&a->parm.output, 0, sizeof(a->parm.output));
	a->parm.output.capability = V4L2_CAP_TIMEPERFRAME;
	v4l2_ctrl_lock(ctx->venc_state.fixed[0]);
	a->parm.output.timeperframe = ctx->venc_state.tpf;
	v4l2_ctrl_unlock(ctx->venc_state.fixed[0]);
	return 0;
}

int hantro_venc_s_parm(struct file *file, void *priv,
		       struct v4l2_streamparm *a)
{
	struct hantro_ctx *ctx = file_to_ctx(file);
	struct v4l2_fract t = a->parm.output.timeperframe;

	if (!V4L2_TYPE_IS_OUTPUT(a->type))
		return -EINVAL;
	/* 1/240 s to 10 s a frame; nothing (0/x, x/0) is 30 a second. */
	if (!t.numerator || !t.denominator) {
		t.numerator = 1;
		t.denominator = 30;
	} else if (t.denominator > 240 * (u64)t.numerator) {
		t.numerator = 1;
		t.denominator = 240;
	} else if (t.numerator > 10 * (u64)t.denominator) {
		t.numerator = 10;
		t.denominator = 1;
	}
	v4l2_ctrl_lock(ctx->venc_state.fixed[0]);
	ctx->venc_state.tpf = t;
	v4l2_ctrl_unlock(ctx->venc_state.fixed[0]);
	return hantro_venc_g_parm(file, priv, a);
}

int hantro_venc_subscribe_event(struct v4l2_fh *fh,
				const struct v4l2_event_subscription *sub)
{
	if (sub->type == V4L2_EVENT_EOS)
		return v4l2_event_subscribe(fh, sub, 2, NULL);
	return v4l2_ctrl_subscribe_event(fh, sub);
}

/* ---- Controls ---- */

static int venc_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct hantro_ctx *ctx = container_of(ctrl->handler, struct hantro_ctx,
					      ctrl_handler);
	struct hantro_venc *v = &ctx->venc_state;

	switch (ctrl->id) {
	case V4L2_CID_MPEG_VIDEO_BITRATE:
		v->bitrate = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_BITRATE_MODE:
		v->rc_mode = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE:
		v->frame_rc = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_GOP_SIZE:
		v->gop_size = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_H264_I_PERIOD:
		v->i_period = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_H264_MIN_QP:
		v->qp_min = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_H264_MAX_QP:
		v->qp_max = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_H264_I_FRAME_QP:
		v->qp_i = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_H264_P_FRAME_QP:
		v->qp_p = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME:
		v->force_key = true;
		break;
	case V4L2_CID_MPEG_VIDEO_REPEAT_SEQ_HEADER:
	case V4L2_CID_MPEG_VIDEO_PREPEND_SPSPPS_TO_IDR:
		/* Either asks for SPS/PPS before every IDR. */
		v->repeat_hdr = (v->repeat && v->repeat->val) ||
				(v->prepend && v->prepend->val);
		break;
	case V4L2_CID_MPEG_VIDEO_HEADER_MODE:
		v->header_mode = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_H264_PROFILE:
		v->profile = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_H264_LEVEL:
		v->level = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_B_FRAMES:
	case V4L2_CID_MPEG_VIDEO_H264_ENTROPY_MODE:
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static const struct v4l2_ctrl_ops venc_ctrl_ops = {
	.s_ctrl = venc_s_ctrl,
};

int hantro_venc_ctrls_setup(struct hantro_ctx *ctx)
{
	struct v4l2_ctrl_handler *hdl = &ctx->ctrl_handler;
	const struct v4l2_ctrl_ops *ops = &venc_ctrl_ops;
	struct hantro_venc *v = &ctx->venc_state;

	v4l2_ctrl_handler_init(hdl, 20);
	v4l2_ctrl_new_std(hdl, ops, V4L2_CID_MPEG_VIDEO_BITRATE,
			  10000, 100000000, 1, 4000000);
	v4l2_ctrl_new_std_menu(hdl, ops, V4L2_CID_MPEG_VIDEO_BITRATE_MODE,
			       V4L2_MPEG_VIDEO_BITRATE_MODE_CBR,
			       ~(BIT(V4L2_MPEG_VIDEO_BITRATE_MODE_VBR) |
				 BIT(V4L2_MPEG_VIDEO_BITRATE_MODE_CBR)),
			       V4L2_MPEG_VIDEO_BITRATE_MODE_CBR);
	v4l2_ctrl_new_std(hdl, ops, V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE,
			  0, 1, 1, 1);
	v4l2_ctrl_new_std(hdl, ops, V4L2_CID_MPEG_VIDEO_GOP_SIZE,
			  0, 65535, 1, 60);
	v4l2_ctrl_new_std(hdl, ops, V4L2_CID_MPEG_VIDEO_H264_I_PERIOD,
			  0, 65535, 1, 0);
	v4l2_ctrl_new_std(hdl, ops, V4L2_CID_MPEG_VIDEO_B_FRAMES, 0, 0, 1, 0);
	v4l2_ctrl_new_std(hdl, ops, V4L2_CID_MPEG_VIDEO_H264_MIN_QP,
			  0, 51, 1, 10);
	v4l2_ctrl_new_std(hdl, ops, V4L2_CID_MPEG_VIDEO_H264_MAX_QP,
			  0, 51, 1, 51);
	v4l2_ctrl_new_std(hdl, ops, V4L2_CID_MPEG_VIDEO_H264_I_FRAME_QP,
			  0, 51, 1, 28);
	v4l2_ctrl_new_std(hdl, ops, V4L2_CID_MPEG_VIDEO_H264_P_FRAME_QP,
			  0, 51, 1, 28);
	v4l2_ctrl_new_std(hdl, ops, V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME,
			  0, 0, 0, 0);
	v->repeat = v4l2_ctrl_new_std(hdl, ops,
				      V4L2_CID_MPEG_VIDEO_REPEAT_SEQ_HEADER,
				      0, 1, 1, 1);
	v->prepend = v4l2_ctrl_new_std(hdl, ops,
				       V4L2_CID_MPEG_VIDEO_PREPEND_SPSPPS_TO_IDR,
				       0, 1, 1, 0);
	v4l2_ctrl_new_std_menu(hdl, ops, V4L2_CID_MPEG_VIDEO_H264_ENTROPY_MODE,
			       V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CAVLC, 0,
			       V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CAVLC);
	v->fixed[0] = v4l2_ctrl_new_std_menu(hdl, ops,
		V4L2_CID_MPEG_VIDEO_HEADER_MODE,
		V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME, 0,
		V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME);
	v->fixed[1] = v4l2_ctrl_new_std_menu(hdl, ops,
		V4L2_CID_MPEG_VIDEO_H264_PROFILE,
		V4L2_MPEG_VIDEO_H264_PROFILE_HIGH,
		BIT(V4L2_MPEG_VIDEO_H264_PROFILE_EXTENDED),
		V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_BASELINE);
	v->fixed[2] = v4l2_ctrl_new_std_menu(hdl, ops,
		V4L2_CID_MPEG_VIDEO_H264_LEVEL,
		V4L2_MPEG_VIDEO_H264_LEVEL_5_1,
		BIT(V4L2_MPEG_VIDEO_H264_LEVEL_1B),
		V4L2_MPEG_VIDEO_H264_LEVEL_4_0);
	v4l2_ctrl_new_std(hdl, NULL, V4L2_CID_MIN_BUFFERS_FOR_OUTPUT, 1, 32, 1, 1);
	if (hdl->error) {
		int ret = hdl->error;

		v4l2_ctrl_handler_free(hdl);
		return ret;
	}
	return v4l2_ctrl_handler_setup(hdl);
}

void hantro_venc_exit(struct hantro_ctx *ctx)
{
	venc_stream_stop(ctx);
}
