/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Hantro VPU codec driver
 *
 * Copyright (C) 2018 Rockchip Electronics Co., Ltd.
 *	Alpha Lin <Alpha.Lin@rock-chips.com>
 *	Jeffy Chen <jeffy.chen@rock-chips.com>
 *
 * Copyright 2018 Google LLC.
 *	Tomasz Figa <tfiga@chromium.org>
 *
 * Based on s5p-mfc driver by Samsung Electronics Co., Ltd.
 * Copyright (C) 2011 Samsung Electronics Co., Ltd.
 */

#ifndef HANTRO_V4L2_H_
#define HANTRO_V4L2_H_

#include "hantro.h"

#define HANTRO_FORCE_POSTPROC	true
#define HANTRO_AUTO_POSTPROC	false

extern const struct v4l2_ioctl_ops hantro_ioctl_ops;
extern const struct v4l2_ioctl_ops hantro_venc_ioctl_ops;
extern const struct vb2_ops hantro_queue_ops;

int hantro_reset_raw_fmt(struct hantro_ctx *ctx, int bit_depth, bool need_postproc);
void hantro_reset_fmts(struct hantro_ctx *ctx);
int hantro_get_format_depth(u32 fourcc);
const struct hantro_fmt *
hantro_get_default_fmt(const struct hantro_ctx *ctx, bool bitstream,
		       int bit_depth, bool need_postproc);

/* Stateful H.264 encoder node (hantro_venc.c). */
void hantro_venc_reset_fmts(struct hantro_ctx *ctx);
int hantro_venc_ctrls_setup(struct hantro_ctx *ctx);
int hantro_venc_try_fmt_cap(struct file *file, void *priv, struct v4l2_format *f);
int hantro_venc_try_fmt_out(struct file *file, void *priv, struct v4l2_format *f);
int hantro_venc_s_fmt_cap(struct file *file, void *priv, struct v4l2_format *f);
int hantro_venc_s_fmt_out(struct file *file, void *priv, struct v4l2_format *f);
int hantro_venc_g_fmt_cap(struct file *file, void *priv, struct v4l2_format *f);
int hantro_venc_g_fmt_out(struct file *file, void *priv, struct v4l2_format *f);
int hantro_venc_enum_framesizes(struct file *file, void *priv,
				struct v4l2_frmsizeenum *fsize);
int hantro_venc_g_selection(struct file *file, void *priv,
			    struct v4l2_selection *sel);
int hantro_venc_s_selection(struct file *file, void *priv,
			    struct v4l2_selection *sel);
int hantro_venc_g_parm(struct file *file, void *priv, struct v4l2_streamparm *a);
int hantro_venc_s_parm(struct file *file, void *priv, struct v4l2_streamparm *a);
int hantro_venc_subscribe_event(struct v4l2_fh *fh,
				const struct v4l2_event_subscription *sub);

#endif /* HANTRO_V4L2_H_ */
