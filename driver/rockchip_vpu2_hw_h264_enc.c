// SPDX-License-Identifier: GPL-2.0
/*
 * Hantro VPU codec driver: H.264 encoder for Rockchip VEPU2 (RK3399).
 *
 * Register programming follows the ChromeOS 4.4 rockchip-vpu driver
 * (rk3399_vpu_hw_h264e.c, (C) 2016 Rockchip Electronics Co., Ltd.),
 * cross-checked against Bootlin's hantro/h264-encoding-v5.11 branch and
 * Rockchip MPP hal_h264e_vepu2_v2.c.
 *
 * The hardware writes the slice NAL (start code, NAL header, slice header
 * and data). On the node with the private LH64 format SPS/PPS and rate
 * control are done in userspace, see luch-h264e.h; on the stateful H.264
 * node hantro_venc.c does them and its SPS/PPS go in front of the slice.
 */

#include <linux/ktime.h>
#include <linux/unaligned.h>
#include <media/v4l2-common.h>
#include <media/v4l2-mem2mem.h>
#include "hantro.h"
#include "hantro_v4l2.h"
#include "hantro_hw.h"
#include "rockchip_vpu2_regs.h"

/* VEPU2 ENCODE_START picture type field (bits 7:6), as in ChromeOS. */
#define VEPU_REG_PIC_TYPE(x)		(((x) & 0x3) << 6)

static const u32 h264_prev_mode_favor[52] = {
	7, 7, 8, 8, 9, 9, 10, 10, 11, 12, 12, 13, 14, 15, 16, 17, 18,
	19, 20, 21, 22, 24, 25, 27, 29, 30, 32, 34, 36, 38, 41, 43, 46,
	49, 51, 55, 58, 61, 65, 69, 73, 78, 82, 87, 93, 98, 104, 110,
	117, 124, 132, 140
};

static const u32 h264_diff_mv_penalty[52] = {
	2, 2, 3, 3, 3, 4, 4, 4, 5, 6,
	6, 7, 8, 9, 10, 11, 13, 14, 16, 18,
	20, 23, 26, 29, 32, 36, 40, 45, 51, 57,
	64, 72, 81, 91, 102, 114, 128, 144, 161, 181,
	203, 228, 256, 287, 323, 362, 406, 456, 512, 575,
	645, 724
};

static const u32 h264_diff_mv_penalty4p[52] = {
	2, 2, 2, 3, 3, 3, 4, 4, 5, 5,
	6, 7, 8, 9, 10, 11, 12, 14, 16, 17,
	20, 22, 25, 28, 31, 35, 39, 44, 49, 55,
	62, 70, 78, 88, 98, 110, 124, 139, 156, 175,
	197, 221, 248, 278, 312, 351, 394, 442, 496, 557,
	625, 701
};

static const u32 h264_intra16_favor[52] = {
	24, 24, 24, 26, 27, 30, 32, 35, 39, 43, 48, 53, 58, 64, 71, 78,
	85, 93, 102, 111, 121, 131, 142, 154, 167, 180, 195, 211, 229,
	248, 271, 296, 326, 361, 404, 457, 523, 607, 714, 852, 1034,
	1272, 1588, 2008, 2568, 3318, 4323, 5672, 7486, 9928, 13216,
	17648
};

static const u32 h264_inter_favor[52] = {
	40, 40, 41, 42, 43, 44, 45, 48, 51, 53, 55, 60, 62, 67, 69, 72,
	78, 84, 90, 96, 110, 120, 135, 152, 170, 189, 210, 235, 265,
	297, 335, 376, 420, 470, 522, 572, 620, 670, 724, 770, 820,
	867, 915, 970, 1020, 1076, 1132, 1180, 1230, 1275, 1320, 1370
};

static const u32 h264_skip_sad_penalty[52] = {
	255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 233, 205, 182, 163,
	146, 132, 120, 109, 100,  92,  84,  78,  71,  66,  61,  56,  52,  48,
	44,  41,  38,  35,  32,  30,  27,  25,  23,  21,  19,  17,  15,  14,
	12,  11,   9,   8,   7,   5,   4,   3,   2,   1
};

/*
 * RGB->YUV coefficients (Q16): Y = A*R + B*G + C*B, Cb = E*(B-Y) + 128,
 * Cr = F*(R-Y) + 128. Full range: VEPU2 adds no offset. BT.601 from MPP,
 * BT.709 from Kr=0.2126, Kb=0.0722.
 */
static const u32 csc_coefs[2][5] = {
	[LUCH_H264E_CSC_BT601] = { 19589, 38443, 7504, 37008, 46740 },
	[LUCH_H264E_CSC_BT709] = { 13933, 46871, 4732, 35317, 41615 },
};

static s32 exp_golomb_signed(s32 val)
{
	s32 tmp = 0;

	if (val > 0)
		val = 2 * val;
	else
		val = -2 * val + 1;

	while (val >> ++tmp)
		;

	return tmp * 2 - 1;
}

/* The encoded picture: the OUTPUT format, or the crop on the stateful node. */
static u32 enc_width(const struct hantro_ctx *ctx)
{
	return ctx->venc ? ctx->venc_state.crop.width : ctx->src_fmt.width;
}

static u32 enc_height(const struct hantro_ctx *ctx)
{
	return ctx->venc ? ctx->venc_state.crop.height : ctx->src_fmt.height;
}

static size_t rec_luma_size(const struct hantro_ctx *ctx)
{
	return round_up(enc_width(ctx), MB_DIM) *
	       round_up(enc_height(ctx), MB_DIM);
}

/*
 * VEPU_REG_STR_BUF_LIMIT for a stream buffer of @size bytes: in units of
 * 8 bytes and a multiple of 8 of them, as Rockchip MPP programs it (a byte
 * count lets the VEPU2 write past the end of a small buffer).
 */
static u32 stream_limit(size_t size)
{
	return (min_t(size_t, size, U32_MAX) / 8) & ~7U;
}

int rockchip_vpu2_h264_enc_init(struct hantro_ctx *ctx)
{
	struct hantro_dev *vpu = ctx->dev;
	struct hantro_h264_enc_hw_ctx *h = &ctx->h264_enc;
	size_t size = rec_luma_size(ctx) * 3 / 2;
	int i;

	memset(h, 0, sizeof(*h));
	for (i = 0; i < ARRAY_SIZE(h->rec); i++) {
		h->rec[i].size = size;
		h->rec[i].cpu = dma_alloc_coherent(vpu->dev, size,
						   &h->rec[i].dma, GFP_KERNEL);
		if (!h->rec[i].cpu)
			goto err;
	}
	if (ctx->venc) {
		hantro_venc_stream_start(ctx);
		return 0;
	}
	h->params = v4l2_ctrl_find(&ctx->ctrl_handler, LUCH_CID_H264E_PARAMS);
	if (!h->params)
		goto err;
	return 0;

err:
	rockchip_vpu2_h264_enc_exit(ctx);
	return -ENOMEM;
}

void rockchip_vpu2_h264_enc_exit(struct hantro_ctx *ctx)
{
	struct hantro_dev *vpu = ctx->dev;
	struct hantro_h264_enc_hw_ctx *h = &ctx->h264_enc;
	int i;

	if (ctx->venc)
		hantro_venc_exit(ctx);
	for (i = 0; i < ARRAY_SIZE(h->rec); i++) {
		if (h->rec[i].cpu)
			dma_free_coherent(vpu->dev, h->rec[i].size,
					  h->rec[i].cpu, h->rec[i].dma);
		h->rec[i].cpu = NULL;
	}
}

static void set_src(struct hantro_dev *vpu, struct hantro_ctx *ctx,
		    struct vb2_buffer *src)
{
	const u32 regs[] = { VEPU_REG_ADDR_IN_PLANE_0, VEPU_REG_ADDR_IN_PLANE_1,
			     VEPU_REG_ADDR_IN_PLANE_2 };
	struct v4l2_pix_format_mplane *fmt = &ctx->src_fmt;
	unsigned int i;
	const struct v4l2_format_info *info = v4l2_format_info(fmt->pixelformat);
	/* Bytes per pixel of the first plane: 1 for NV12/I420, 2 YUYV, 4 RGB. */
	u32 bpp = info ? info->bpp[0] : 1;
	dma_addr_t base = vb2_dma_contig_plane_dma_addr(src, 0);
	u32 reg;

	for (i = 0; i < 3; i++)
		vepu_write_relaxed(vpu, 0, regs[i]);

	if (fmt->num_planes > 1) {
		for (i = 0; i < fmt->num_planes; i++)
			vepu_write_relaxed(vpu, vb2_dma_contig_plane_dma_addr(src, i),
					   regs[i]);
	} else {
		/* Single-plane NV12 / I420 / packed: derive plane offsets. */
		u32 ysize = fmt->plane_fmt[0].bytesperline * fmt->height;

		vepu_write_relaxed(vpu, base, regs[0]);
		if (ctx->vpu_src_fmt->enc_fmt == ROCKCHIP_VPU_ENC_FMT_YUV420SP) {
			vepu_write_relaxed(vpu, base + ysize, regs[1]);
		} else if (ctx->vpu_src_fmt->enc_fmt ==
			   ROCKCHIP_VPU_ENC_FMT_YUV420P) {
			vepu_write_relaxed(vpu, base + ysize, regs[1]);
			vepu_write_relaxed(vpu, base + ysize + ysize / 4,
					   regs[2]);
		}
	}

	/* Row length is in pixels. */
	reg = VEPU_REG_IN_IMG_CHROMA_OFFSET(0) |
	      VEPU_REG_IN_IMG_LUMA_OFFSET(0) |
	      VEPU_REG_IN_IMG_CTRL_ROW_LEN(fmt->plane_fmt[0].bytesperline / bpp);
	vepu_write_relaxed(vpu, reg, VEPU_REG_INPUT_LUMA_INFO);
}

static bool h264e_params_valid(const struct luch_h264e_params *p)
{
	unsigned int i;

	if (p->abi != LUCH_H264E_ABI ||
	    p->frame_type > LUCH_H264E_FRAME_IDR ||
	    p->qp > 51 || p->qp_min > p->qp_max || p->qp_max > 51 ||
	    p->pic_init_qp > 51 ||
	    p->chroma_qp_index_offset < -12 || p->chroma_qp_index_offset > 12 ||
	    p->disable_deblocking > 1 ||
	    p->slice_alpha_c0_offset_div2 < -6 ||
	    p->slice_alpha_c0_offset_div2 > 6 ||
	    p->slice_beta_offset_div2 < -6 || p->slice_beta_offset_div2 > 6 ||
	    p->cabac > 1 || p->cabac_init_idc > 2 ||
	    p->transform_8x8 > 1 || p->constrained_intra_pred > 1 ||
	    p->slice_size_mb_rows > 127 ||
	    p->csc >= ARRAY_SIZE(csc_coefs) ||
	    p->cp_distance_mbs > 0xfff ||
	    p->mad_threshold > 0x3f ||
	    p->mad_qp_delta < -8 || p->mad_qp_delta > 7 ||
	    p->rotate > LUCH_H264E_ROTATE_CCW)
		return false;

	for (i = 0; i < ARRAY_SIZE(p->cp_qp_delta); i++)
		if (p->cp_qp_delta[i] < -8 || p->cp_qp_delta[i] > 7)
			return false;

	return !memchr_inv(p->reserved8, 0, sizeof(p->reserved8)) &&
	       !memchr_inv(p->reserved, 0, sizeof(p->reserved));
}

/* Fails a frame before the hardware is started. */
static int h264e_reject(struct hantro_ctx *ctx, const char *why)
{
	dev_warn_ratelimited(ctx->dev->dev, "h264e: %s\n", why);
	hantro_end_prepare_run(ctx);
	/* No job runs: stop the watchdog hantro_end_prepare_run() kicked. */
	cancel_delayed_work(&ctx->dev->watchdog_work);
	return -EINVAL;
}

int rockchip_vpu2_h264_enc_run(struct hantro_ctx *ctx)
{
	struct hantro_dev *vpu = ctx->dev;
	struct hantro_h264_enc_hw_ctx *h = &ctx->h264_enc;
	struct luch_h264e_params params;
	const struct luch_h264e_params *p = &params;
	struct vb2_v4l2_buffer *src_buf, *dst_buf;
	u32 mbs_in_row = MB_WIDTH(enc_width(ctx));
	u32 mbs_in_col = MB_HEIGHT(enc_height(ctx));
	size_t luma = rec_luma_size(ctx);
	u32 hdr = 0, base = 0, rem_msb = 0, rem_lsb = 0;
	struct hantro_aux_buf *rec, *ref;
	bool idr, rgb;
	u32 reg, qp, skip_penalty, scaler, size;
	u8 dmv_penalty[128], dmv_qpel_penalty[128];
	unsigned int i;

	src_buf = hantro_get_src_buf(ctx);
	dst_buf = hantro_get_dst_buf(ctx);

	hantro_start_prepare_run(ctx);

	if (ctx->venc) {
		u8 *va = vb2_plane_vaddr(&dst_buf->vb2_buf, 0);
		size_t cap = vb2_plane_size(&dst_buf->vb2_buf, 0);
		u8 rem[8] = { 0 };
		int ret;

		if (!va)
			return h264e_reject(ctx, "CAPTURE buffer not mapped");
		/* SPS/PPS, if this frame gets them, are written into @va. */
		ret = hantro_venc_frame(ctx, &params, va, cap, &hdr);
		if (ret == HANTRO_VENC_HEADER_ONLY) {
			hantro_end_prepare_run(ctx);
			cancel_delayed_work(&ctx->dev->watchdog_work);
			hantro_header_job_done(ctx, hdr);
			return 0;
		}
		if (ret)
			return h264e_reject(ctx, "no room for the frame");
		/*
		 * The VPU writes from an 8-byte aligned address: the bytes
		 * of the headers after it go in the HDR_REM registers and
		 * the slice starts at the first free bit.
		 */
		base = hdr & ~7;
		memcpy(rem, va + base, hdr - base);
		rem_msb = get_unaligned_be32(rem);
		rem_lsb = get_unaligned_be32(rem + 4);
	} else {
		/*
		 * Take a copy under the control's lock: VIDIOC_S_EXT_CTRLS
		 * may run concurrently with device_run(), and the values are
		 * used as table indices after they have been checked.
		 */
		v4l2_ctrl_lock(h->params);
		memcpy(&params, h->params->p_cur.p_u8, sizeof(params));
		v4l2_ctrl_unlock(h->params);
	}

	if (!h264e_params_valid(p))
		return h264e_reject(ctx, "bad params");
	idr = p->frame_type == LUCH_H264E_FRAME_IDR;
	if (!idr && !h->ref_valid)
		return h264e_reject(ctx, "P frame without reference");
	/*
	 * The reconstruction buffers were sized for the OUTPUT format at
	 * STREAMON of CAPTURE. The encoder lets the OUTPUT format change
	 * as long as the OUTPUT queue has no buffers, so check that the
	 * picture the VPU is about to write still fits.
	 */
	if (luma * 3 / 2 > h->rec[0].size)
		return h264e_reject(ctx, "picture larger than at STREAMON");
	/*
	 * A turned picture: the macroblock registers keep the source's size
	 * (src_fmt), the VPU turns it as it reads it.
	 */
	qp = p->qp;
	rgb = ctx->vpu_src_fmt->enc_fmt == ROCKCHIP_VPU_ENC_FMT_RGB888;

	/* Ping-pong reconstruction buffers; ref is the previous recon. */
	rec = &h->rec[h->cur];
	ref = &h->rec[h->cur ^ 1];

	/* Select the H.264 encoder before writing other registers. */
	vepu_write_relaxed(vpu, VEPU_REG_ENCODE_FORMAT_H264,
			   VEPU_REG_ENCODE_START);

	vepu_write_relaxed(vpu, 0, VEPU_REG_INTRA_AREA_CTRL);
	vepu_write_relaxed(vpu, rem_msb, VEPU_REG_STR_HDR_REM_MSB);
	vepu_write_relaxed(vpu, rem_lsb, VEPU_REG_STR_HDR_REM_LSB);
	size = vb2_plane_size(&dst_buf->vb2_buf, 0);
	vepu_write_relaxed(vpu, stream_limit(size - base), VEPU_REG_STR_BUF_LIMIT);
	h->base = base;

	reg = VEPU_REG_AXI_CTRL_READ_ID(0) | VEPU_REG_AXI_CTRL_WRITE_ID(0) |
	      VEPU_REG_AXI_CTRL_BURST_LEN(16) |
	      VEPU_REG_AXI_CTRL_INCREMENT_MODE(0) |
	      VEPU_REG_AXI_CTRL_BIRST_DISCARD(0);
	vepu_write_relaxed(vpu, reg, VEPU_REG_AXI_CTRL);

	vepu_write_relaxed(vpu, p->mad_qp_delta & 0xf,
			   VEPU_QP_ADJUST_MAD_DELTA_ROI);

	reg = 0;
	if (mbs_in_row * mbs_in_col > 3600)
		reg |= VEPU_REG_DISABLE_QUARTER_PIXEL_MV;
	reg |= VEPU_REG_CABAC_INIT_IDC(p->cabac_init_idc);
	if (p->cabac)
		reg |= VEPU_REG_ENTROPY_CODING_MODE;
	if (p->transform_8x8)
		reg |= VEPU_REG_H264_TRANS8X8_MODE;
	/*
	 * No 4x4 inter partitions: from level 3.1 on, H.264 limits the motion
	 * vectors of two macroblocks to 16, which 4x4 blocks can exceed.
	 */
	reg |= VEPU_REG_H264_INTER4X4_MODE;
	reg |= VEPU_REG_H264_SLICE_SIZE(p->slice_size_mb_rows);
	vepu_write_relaxed(vpu, reg, VEPU_REG_ENC_CTRL0);

	scaler = max(1U, 200 / (mbs_in_row + mbs_in_col));
	skip_penalty = min(255U, h264_skip_sad_penalty[qp] * scaler);
	reg = VEPU_REG_STREAM_START_OFFSET((hdr - base) * 8) |
	      VEPU_REG_SKIP_MACROBLOCK_PENALTY(skip_penalty) |
	      VEPU_REG_IN_IMG_CTRL_OVRFLR_D4(0) |
	      VEPU_REG_IN_IMG_CTRL_OVRFLB(0);
	vepu_write_relaxed(vpu, reg, VEPU_REG_ENC_OVER_FILL_STRM_OFFSET);

	set_src(vpu, ctx, &src_buf->vb2_buf);

	for (i = 0; i < 5; i++) {
		reg = VEPU_REG_CHECKPOINT_CHECK1(p->cp_target[2 * i]) |
		      VEPU_REG_CHECKPOINT_CHECK0(p->cp_target[2 * i + 1]);
		vepu_write_relaxed(vpu, reg, VEPU_REG_CHECKPOINT(i));
	}
	for (i = 0; i < 3; i++) {
		reg = VEPU_REG_CHKPT_WORD_ERR_CHK1(p->cp_target_error[2 * i]) |
		      VEPU_REG_CHKPT_WORD_ERR_CHK0(p->cp_target_error[2 * i + 1]);
		vepu_write_relaxed(vpu, reg, VEPU_REG_CHKPT_WORD_ERR(i));
	}
	reg = VEPU_REG_CHKPT_DELTA_QP_CHK6(p->cp_qp_delta[6]) |
	      VEPU_REG_CHKPT_DELTA_QP_CHK5(p->cp_qp_delta[5]) |
	      VEPU_REG_CHKPT_DELTA_QP_CHK4(p->cp_qp_delta[4]) |
	      VEPU_REG_CHKPT_DELTA_QP_CHK3(p->cp_qp_delta[3]) |
	      VEPU_REG_CHKPT_DELTA_QP_CHK2(p->cp_qp_delta[2]) |
	      VEPU_REG_CHKPT_DELTA_QP_CHK1(p->cp_qp_delta[1]) |
	      VEPU_REG_CHKPT_DELTA_QP_CHK0(p->cp_qp_delta[0]);
	vepu_write_relaxed(vpu, reg, VEPU_REG_CHKPT_DELTA_QP);

	reg = VEPU_REG_MAD_THRESHOLD(p->mad_threshold) |
	      VEPU_REG_IN_IMG_CTRL_FMT(ctx->vpu_src_fmt->enc_fmt) |
	      VEPU_REG_IN_IMG_ROTATE_MODE(p->rotate);
	vepu_write_relaxed(vpu, reg, VEPU_REG_ENC_CTRL1);

	reg = VEPU_REG_INTRA16X16_MODE(h264_intra16_favor[qp]) |
	      VEPU_REG_INTER_MODE(h264_inter_favor[qp]);
	vepu_write_relaxed(vpu, reg, VEPU_REG_INTRA_INTER_MODE);

	reg = VEPU_REG_PPS_INIT_QP(p->pic_init_qp) |
	      VEPU_REG_SLICE_FILTER_ALPHA(p->slice_alpha_c0_offset_div2) |
	      VEPU_REG_SLICE_FILTER_BETA(p->slice_beta_offset_div2) |
	      VEPU_REG_CHROMA_QP_OFFSET(p->chroma_qp_index_offset) |
	      VEPU_REG_IDR_PIC_ID(p->idr_pic_id);
	if (p->disable_deblocking)
		reg |= VEPU_REG_FILTER_DISABLE;
	if (p->constrained_intra_pred)
		reg |= VEPU_REG_CONSTRAINED_INTRA_PREDICTION;
	vepu_write_relaxed(vpu, reg, VEPU_REG_ENC_CTRL2);

	vepu_write_relaxed(vpu, 0, VEPU_REG_ADDR_NEXT_PIC);
	vepu_write_relaxed(vpu, 0, VEPU_REG_ADDR_MV_OUT);
	vepu_write_relaxed(vpu, 0, VEPU_REG_ADDR_CABAC_TBL);
	/* ROI regions outside of the picture (as MPP does). */
	vepu_write_relaxed(vpu, VEPU_REG_ROI1_TOP_MB(mbs_in_col) |
			   VEPU_REG_ROI1_BOTTOM_MB(mbs_in_col) |
			   VEPU_REG_ROI1_LEFT_MB(mbs_in_row) |
			   VEPU_REG_ROI1_RIGHT_MB(mbs_in_row), VEPU_REG_ROI1);
	vepu_write_relaxed(vpu, VEPU_REG_ROI2_TOP_MB(mbs_in_col) |
			   VEPU_REG_ROI2_BOTTOM_MB(mbs_in_col) |
			   VEPU_REG_ROI2_LEFT_MB(mbs_in_row) |
			   VEPU_REG_ROI2_RIGHT_MB(mbs_in_row), VEPU_REG_ROI2);
	vepu_write_relaxed(vpu, 0, VEPU_REG_STABILIZATION_OUTPUT);

	if (rgb) {
		const u32 *k = csc_coefs[p->csc];

		vepu_write_relaxed(vpu, VEPU_REG_RGB2YUV_CONVERSION_COEFB(k[1]) |
				   VEPU_REG_RGB2YUV_CONVERSION_COEFA(k[0]),
				   VEPU_REG_RGB2YUV_CONVERSION_COEF1);
		vepu_write_relaxed(vpu, VEPU_REG_RGB2YUV_CONVERSION_COEFE(k[3]) |
				   VEPU_REG_RGB2YUV_CONVERSION_COEFC(k[2]),
				   VEPU_REG_RGB2YUV_CONVERSION_COEF2);
		vepu_write_relaxed(vpu, VEPU_REG_RGB2YUV_CONVERSION_COEFF(k[4]),
				   VEPU_REG_RGB2YUV_CONVERSION_COEF3);
		/* Bit position of each channel's MSB in the 32-bit word. */
		reg = VEPU_REG_RGB_MASK_B_MSB(ctx->vpu_src_fmt->rgb_b_msb) |
		      VEPU_REG_RGB_MASK_G_MSB(ctx->vpu_src_fmt->rgb_g_msb) |
		      VEPU_REG_RGB_MASK_R_MSB(ctx->vpu_src_fmt->rgb_r_msb);
		vepu_write_relaxed(vpu, reg, VEPU_REG_RGB_MASK_MSB);
	} else {
		vepu_write_relaxed(vpu, 0, VEPU_REG_RGB2YUV_CONVERSION_COEF1);
		vepu_write_relaxed(vpu, 0, VEPU_REG_RGB2YUV_CONVERSION_COEF2);
		vepu_write_relaxed(vpu, 0, VEPU_REG_RGB2YUV_CONVERSION_COEF3);
		vepu_write_relaxed(vpu, 0, VEPU_REG_RGB_MASK_MSB);
	}

	reg = VEPU_REG_1MV_PENALTY(h264_diff_mv_penalty[qp]) |
	      VEPU_REG_QMV_PENALTY(h264_diff_mv_penalty[qp]) |
	      VEPU_REG_4MV_PENALTY(h264_diff_mv_penalty4p[qp]) |
	      VEPU_REG_SPLIT_MV_MODE_EN;
	vepu_write_relaxed(vpu, reg, VEPU_REG_MV_PENALTY);

	reg = VEPU_REG_H264_LUMA_INIT_QP(qp) |
	      VEPU_REG_H264_QP_MAX(p->qp_max) |
	      VEPU_REG_H264_QP_MIN(p->qp_min) |
	      VEPU_REG_H264_CHKPT_DISTANCE(p->cp_distance_mbs);
	vepu_write_relaxed(vpu, reg, VEPU_REG_QP_VAL);

	vepu_write_relaxed(vpu, VEPU_REG_ZERO_MV_FAVOR_D2(10),
			   VEPU_REG_MVC_RELATE);

	/* Input swap: 8/16/32 for YUV, only 32 for 32-bit RGB (MPP). */
	reg = VEPU_REG_OUTPUT_SWAP32 | VEPU_REG_OUTPUT_SWAP16 |
	      VEPU_REG_OUTPUT_SWAP8 | VEPU_REG_INPUT_SWAP32;
	if (!rgb)
		reg |= VEPU_REG_INPUT_SWAP8 | VEPU_REG_INPUT_SWAP16;
	vepu_write_relaxed(vpu, reg, VEPU_REG_DATA_ENDIAN);

	reg = VEPU_REG_PPS_ID(p->pps_id) |
	      VEPU_REG_INTRA_PRED_MODE(h264_prev_mode_favor[qp]) |
	      VEPU_REG_FRAME_NUM(p->frame_num);
	vepu_write_relaxed(vpu, reg, VEPU_REG_ENC_CTRL3);

	vepu_write_relaxed(vpu, VEPU_REG_INTERRUPT_TIMEOUT_EN,
			   VEPU_REG_INTERRUPT);

	for (i = 0; i < 128; i++) {
		dmv_penalty[i] = i;
		dmv_qpel_penalty[i] = min(255, exp_golomb_signed(i));
	}
	for (i = 0; i < 128; i += 4) {
		reg = VEPU_REG_DMV_PENALTY_TABLE_BIT(dmv_penalty[i], 3) |
		      VEPU_REG_DMV_PENALTY_TABLE_BIT(dmv_penalty[i + 1], 2) |
		      VEPU_REG_DMV_PENALTY_TABLE_BIT(dmv_penalty[i + 2], 1) |
		      VEPU_REG_DMV_PENALTY_TABLE_BIT(dmv_penalty[i + 3], 0);
		vepu_write_relaxed(vpu, reg, VEPU_REG_DMV_PENALTY_TBL(i / 4));

		reg = VEPU_REG_DMV_Q_PIXEL_PENALTY_TABLE_BIT(dmv_qpel_penalty[i], 3) |
		      VEPU_REG_DMV_Q_PIXEL_PENALTY_TABLE_BIT(dmv_qpel_penalty[i + 1], 2) |
		      VEPU_REG_DMV_Q_PIXEL_PENALTY_TABLE_BIT(dmv_qpel_penalty[i + 2], 1) |
		      VEPU_REG_DMV_Q_PIXEL_PENALTY_TABLE_BIT(dmv_qpel_penalty[i + 3], 0);
		vepu_write_relaxed(vpu, reg,
				   VEPU_REG_DMV_Q_PIXEL_PENALTY_TBL(i / 4));
	}

	/* Buffers. */
	vepu_write_relaxed(vpu, vb2_dma_contig_plane_dma_addr(&dst_buf->vb2_buf, 0) +
			   base, VEPU_REG_ADDR_OUTPUT_STREAM);
	vepu_write_relaxed(vpu, 0, VEPU_REG_ADDR_OUTPUT_CTRL);
	vepu_write_relaxed(vpu, ref->dma, VEPU_REG_ADDR_REF_LUMA);
	vepu_write_relaxed(vpu, ref->dma + luma, VEPU_REG_ADDR_REF_CHROMA);
	vepu_write_relaxed(vpu, rec->dma, VEPU_REG_ADDR_REC_LUMA);
	vepu_write_relaxed(vpu, rec->dma + luma, VEPU_REG_ADDR_REC_CHROMA);

	if (idr)
		dst_buf->flags |= V4L2_BUF_FLAG_KEYFRAME;
	else
		dst_buf->flags |= V4L2_BUF_FLAG_PFRAME;

	reg = VEPU_REG_MB_HEIGHT(mbs_in_col) |
	      VEPU_REG_MB_WIDTH(mbs_in_row) |
	      VEPU_REG_PIC_TYPE(idr ? 1 : 0) |
	      VEPU_REG_ENCODE_FORMAT_H264 |
	      VEPU_REG_ENCODE_ENABLE;

	hantro_end_prepare_run(ctx);
	/* All the relaxed register writes land before the encoder starts. */
	wmb();
	h->start = ktime_get();
	vepu_write(vpu, reg, VEPU_REG_ENCODE_START);
	return 0;
}

/* Called from the IRQ handler, only on success. */
void rockchip_vpu2_h264_enc_done(struct hantro_ctx *ctx)
{
	struct hantro_dev *vpu = ctx->dev;
	struct hantro_h264_enc_hw_ctx *h = &ctx->h264_enc;
	struct luch_h264e_feedback *fb = &h->fb;
	struct vb2_v4l2_buffer *dst_buf = hantro_get_dst_buf(ctx);
	u32 i, reg = VEPU_REG_CHECKPOINT(0), prev = 0, overflow = 0;

	fb->hw_ns = ktime_to_ns(ktime_sub(ktime_get(), h->start));
	fb->abi = LUCH_H264E_ABI;
	fb->status = vpu->enc_irq_status;
	fb->sequence = ctx->sequence_cap;
	/*
	 * The register counts the bits written from the stream base (the
	 * header bytes there included); never report more than the buffer
	 * holds.
	 */
	fb->bytes = min_t(u32, vepu_read(vpu, VEPU_REG_STR_BUF_LIMIT) / 8,
			  vb2_plane_size(&dst_buf->vb2_buf, 0) - h->base);
	fb->qp_sum = ((vepu_read(vpu, VEPU_REG_QP_SUM_DIV2) >> 11) & 0x1fffff) * 2;
	fb->mad_count = (vepu_read(vpu, VEPU_REG_MB_CTRL) >> 16) & 0xffff;
	fb->rlc_count = (vepu_read(vpu, VEPU_REG_RLC_SUM) & 0x3fffff) * 4;
	for (i = 0; i < 10; i++) {
		u32 cp = VEPU_REG_CHECKPOINT_RESULT(vepu_read(vpu, reg));

		if (cp < prev)
			overflow += 1 << 21;
		fb->cp[i] = cp + overflow;
		reg += (i & 1) * 4;
		prev = cp;
	}

	vb2_set_plane_payload(&dst_buf->vb2_buf, 0, h->base + fb->bytes);

	h->ref_valid = true;
	h->cur ^= 1;

	if (ctx->venc)
		hantro_venc_frame_done(ctx, h->base + fb->bytes);
}
