/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Private uAPI of luch-hantro-enc: H.264 encoding on RK3399 VEPU2.
 *
 * Not a mainline uAPI. The CAPTURE format is a private FourCC so that
 * GStreamer and browsers do not take /dev/videoN for a stateful encoder.
 *
 * Per frame, userspace sets LUCH_CID_H264E_PARAMS (U8 array holding
 * struct luch_h264e_params) with VIDIOC_S_EXT_CTRLS, then queues one OUTPUT
 * (raw) and one CAPTURE buffer, and waits for both to come back before it
 * sets the next frame's params: with one frame in flight the control read at
 * device_run is always that frame's (no media request needed).
 *
 * OUTPUT: NV12, YUV420M, YUYV, UYVY, XRGB32 (bytes B,G,R,X), XBGR32. Width
 * and height are rounded up to whole macroblocks; a smaller visible picture
 * is cropped with the SPS frame_cropping fields. bytesperline may be set
 * larger than the minimum (a DMA-BUF of another stride): a multiple of 16
 * pixels, single-plane formats only. MMAP and DMABUF memory.
 *
 * Rotation (params.rotate, for a screen turned on its side): the OUTPUT format
 * is the picture as it is in memory (W x H), the encoded picture is H x W,
 * turned by the VPU as it reads it. Both sides a multiple of 16 then.
 *
 * Errors: a frame that fails (stream buffer full, bus error, the watchdog's
 * timeout which resets the core) comes back with V4L2_BUF_FLAG_ERROR and
 * leaves the reference as it was; userspace sends an IDR next.
 *
 * The CAPTURE buffer gets one slice NAL unit in Annex B form (start code +
 * NAL header + slice header + data), written by the hardware.
 * SPS/PPS are written by userspace and must match the hardware assumptions:
 *   frame_mbs_only_flag=1, pic_order_cnt_type=2,
 *   log2_max_frame_num_minus4=12, deblocking_filter_control_present_flag=1,
 *   num_ref_idx_l0_default_active_minus1=0, weighted_pred_flag=0,
 *   redundant_pic_cnt_present_flag=0.
 * After DQBUF of CAPTURE, LUCH_CID_H264E_FEEDBACK (read only, volatile)
 * holds the statistics of the last finished frame.
 */
#ifndef LUCH_H264E_H
#define LUCH_H264E_H

#include <linux/types.h>
#include <linux/v4l2-controls.h>
#include <linux/videodev2.h>

#define V4L2_PIX_FMT_LUCH_H264		v4l2_fourcc('L', 'H', '6', '4')

#define LUCH_H264E_ABI			1

#define LUCH_CID_H264E_BASE		(V4L2_CID_CODEC_BASE + 0x1f00)
#define LUCH_CID_H264E_PARAMS		(LUCH_CID_H264E_BASE + 0)
#define LUCH_CID_H264E_FEEDBACK		(LUCH_CID_H264E_BASE + 1)

#define LUCH_H264E_ROTATE_NONE		0
#define LUCH_H264E_ROTATE_CW		1	/* 90 degrees clockwise */
#define LUCH_H264E_ROTATE_CCW		2	/* 90 degrees counter-clockwise */

#define LUCH_H264E_FRAME_P		0
#define LUCH_H264E_FRAME_IDR		1

/*
 * RGB->YUV matrix for 32-bit RGB input. VEPU2 has no offset, so the result
 * is always full range: the VUI must say video_full_range_flag=1.
 */
#define LUCH_H264E_CSC_BT601		0
#define LUCH_H264E_CSC_BT709		1

struct luch_h264e_params {
	__u32 abi;			/* LUCH_H264E_ABI */
	__u8 frame_type;		/* LUCH_H264E_FRAME_* */
	__u8 qp;			/* initial/constant QP, 0..51 */
	__u8 qp_min;
	__u8 qp_max;
	__u8 pic_init_qp;		/* = 26 + PPS pic_init_qp_minus26 */
	__s8 chroma_qp_index_offset;	/* as in PPS */
	__u8 pps_id;
	__u8 disable_deblocking;	/* slice disable_deblocking_filter_idc 0/1 */
	__s8 slice_alpha_c0_offset_div2;
	__s8 slice_beta_offset_div2;
	__u8 cabac;			/* PPS entropy_coding_mode_flag */
	__u8 cabac_init_idc;
	__u8 transform_8x8;		/* PPS transform_8x8_mode_flag */
	__u8 constrained_intra_pred;
	__u8 slice_size_mb_rows;	/* 0 = one slice per frame */
	__u8 csc;			/* RGB input: LUCH_H264E_CSC_* */
	__u16 frame_num;
	__u16 idr_pic_id;		/* hardware keeps 4 bits */
	/* Macroblock rate control (checkpoints), 0 = off. */
	__u32 cp_distance_mbs;
	__u32 cp_target[10];
	__s32 cp_target_error[6];
	__s32 cp_qp_delta[7];
	__u32 mad_threshold;
	__s32 mad_qp_delta;
	__u8 rotate;			/* LUCH_H264E_ROTATE_* */
	__u8 reserved8[3];
	__u32 reserved[7];
};

struct luch_h264e_feedback {
	__u32 abi;
	__u32 sequence;			/* CAPTURE sequence of the frame */
	__u32 status;			/* raw VEPU interrupt register */
	__u32 bytes;			/* bytes written to CAPTURE */
	__u32 qp_sum;
	__u32 rlc_count;
	__u32 mad_count;
	__u32 cp[10];
	__u32 hw_ns;			/* ENCODE_START write -> IRQ */
	__u32 reserved[8];
};

#endif
