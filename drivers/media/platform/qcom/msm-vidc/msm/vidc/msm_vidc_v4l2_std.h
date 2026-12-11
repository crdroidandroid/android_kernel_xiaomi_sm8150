/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Standard V4L2 stateful codec interface for msm_vidc.
 *
 * msm_vidc speaks a Qualcomm dialect of V4L2: USERPTR buffers whose dma-buf
 * fd travels in v4l2_plane.reserved[], private events, flush commands and an
 * extradata plane. Generic clients (v4l2_codec2, GStreamer, FFmpeg) expect
 * the stateful decoder/encoder API from Documentation/userspace-api/media/
 * v4l/dev-decoder.rst and dev-encoder.rst instead.
 *
 * The standard API is served on separate video nodes. An instance opened on
 * one of them has inst->std_api set for its lifetime; every behaviour that
 * differs from the Qualcomm dialect is implemented here, and the shared code
 * only calls in where inst->std_api is true.
 */

#ifndef _MSM_VIDC_V4L2_STD_H_
#define _MSM_VIDC_V4L2_STD_H_

#include <linux/completion.h>
#include <linux/types.h>
#include <linux/videodev2.h>
#include "msm_vidc.h"

struct msm_vidc_inst;
struct msm_vidc_buffer;
struct msm_vidc_cb_event;

/* Video node number of the standard decoder (v4l2_codec2 scans 0-9). */
#define MSM_VIDC_STD_DEC_NODE	8
/* Video node number of the standard encoder */
#define MSM_VIDC_STD_ENC_NODE	9

/* largest parameter-set prefix kept for the encoder (SPS/PPS, VPS/SPS/PPS) */
#define MSM_VIDC_STD_ENC_HDR_MAX	4096

struct msm_vidc_std {
	/* signalled from the SESSION_FLUSH_DONE response */
	struct completion flush_done;
	u32 flush_type;		/* HAL flush type being waited for */
	bool seq_seen;		/* first sequence change reported */
	/* CAPTURE was reallocated (REQBUFS) since the last resolution change */
	bool reconfig_bufs;
	/* visible rectangle reported by the last sequence-changed event */
	struct v4l2_rect crop;
	bool crop_valid;
	/*
	 * The crop each CAPTURE buffer was decoded with, and the one of the
	 * buffer dequeued last: G_SELECTION after DQBUF must describe that
	 * buffer even when later frames (a new sequence) are already done.
	 */
	struct v4l2_rect buf_crop[VIDEO_MAX_FRAME];
	bool buf_crop_valid[VIDEO_MAX_FRAME];
	struct v4l2_rect sel_crop;
	bool sel_crop_valid;
	/* crop of the last sequence-changed event, see msm_vidc_std_streamoff() */
	struct v4l2_rect seq_crop;
	bool seq_crop_valid;
	/*
	 * VP8/VP9 frames carry no crop: a sequence-changed event's crop waits
	 * here until the first frame of that sequence (its frame size differs
	 * from the previous frame's), since frames of the old sequence may
	 * still be completing after the event.
	 */
	struct v4l2_rect pending_crop;
	bool pending_crop_valid;
	u32 last_frame_w, last_frame_h;
	/* firmware metadata sink for CAPTURE buffers, see the .c file */
	struct msm_smem extradata;

	/* encoder: parameter sets of the CODECCONFIG buffer, see .c */
	u8 *enc_hdr;
	u32 enc_hdr_len;
	/* the next keyframe must start with the parameter sets */
	bool enc_need_hdr;
	/* a keyframe was requested while the session was not running */
	bool enc_kf_pending;
	/* V4L2_CID_MPEG_VIDEO_HEADER_MODE */
	s32 enc_header_mode;
	/* the client set the operating rate itself; S_PARM leaves it alone */
	bool enc_op_rate_set;
	/* the firmware session was (re)started by the last STREAMON */
	bool enc_fresh;
};

int msm_vidc_std_open(struct msm_vidc_inst *inst);

int msm_vidc_std_querycap(struct msm_vidc_inst *inst,
		struct v4l2_capability *cap);
int msm_vidc_std_querybuf(struct msm_vidc_inst *inst, struct v4l2_buffer *b);
int msm_vidc_std_g_selection(struct msm_vidc_inst *inst,
		struct v4l2_selection *s);
int msm_vidc_std_try_decoder_cmd(struct msm_vidc_inst *inst,
		struct v4l2_decoder_cmd *dec);
int msm_vidc_std_decoder_cmd(struct msm_vidc_inst *inst,
		struct v4l2_decoder_cmd *dec);
int msm_vidc_std_streamoff(struct msm_vidc_inst *inst,
		enum v4l2_buf_type type);

/* encoder node */
int msm_vidc_std_enum_fmt(struct msm_vidc_inst *inst, struct v4l2_fmtdesc *f);
int msm_vidc_std_enum_framesizes(struct msm_vidc_inst *inst,
		struct v4l2_frmsizeenum *fsize);
int msm_vidc_std_queryctrl(struct msm_vidc_inst *inst,
		struct v4l2_queryctrl *qc);
int msm_vidc_std_query_ext_ctrl(struct msm_vidc_inst *inst,
		struct v4l2_query_ext_ctrl *qc);
int msm_vidc_std_querymenu(struct msm_vidc_inst *inst,
		struct v4l2_querymenu *qm);
int msm_vidc_std_g_ctrl(struct msm_vidc_inst *inst, struct v4l2_control *c);
int msm_vidc_std_s_ctrl(struct msm_vidc_inst *inst, struct v4l2_control *c);
int msm_vidc_std_g_ext_ctrls(struct msm_vidc_inst *inst,
		struct v4l2_ext_controls *c);
int msm_vidc_std_s_ext_ctrls(struct msm_vidc_inst *inst,
		struct v4l2_ext_controls *c);
int msm_vidc_std_try_ext_ctrls(struct msm_vidc_inst *inst,
		struct v4l2_ext_controls *c);
int msm_vidc_std_g_parm(struct msm_vidc_inst *inst, struct v4l2_streamparm *a);
int msm_vidc_std_s_parm(struct msm_vidc_inst *inst, struct v4l2_streamparm *a);
int msm_vidc_std_s_selection(struct msm_vidc_inst *inst,
		struct v4l2_selection *s);
int msm_vidc_std_try_encoder_cmd(struct msm_vidc_inst *inst,
		struct v4l2_encoder_cmd *enc);
int msm_vidc_std_encoder_cmd(struct msm_vidc_inst *inst,
		struct v4l2_encoder_cmd *enc);

/* hooks called from the shared driver code */
void msm_vidc_std_prepare_fmt(struct msm_vidc_inst *inst, struct v4l2_format *f);
void msm_vidc_std_fixup_fmt(struct msm_vidc_inst *inst, struct v4l2_format *f);
int msm_vidc_std_prepare_extradata(struct msm_vidc_inst *inst);
void msm_vidc_std_release(struct msm_vidc_inst *inst);
void msm_vidc_std_queue_setup(struct msm_vidc_inst *inst,
		enum v4l2_buf_type type, unsigned int *num_buffers);
bool msm_vidc_std_defer_reconfig(struct msm_vidc_inst *inst,
		enum v4l2_buf_type type);
bool msm_vidc_std_hold_capture(struct msm_vidc_inst *inst,
		struct msm_vidc_buffer *mbuf);
void msm_vidc_std_seq_changed(struct msm_vidc_inst *inst,
		struct msm_vidc_cb_event *event, bool insufficient);
struct vidc_hal_fbd;
void msm_vidc_std_fill_buf_done(struct msm_vidc_inst *inst,
		struct msm_vidc_buffer *mbuf, const struct vidc_hal_fbd *fbd);
void msm_vidc_std_flush_done(struct msm_vidc_inst *inst, u32 flush_type);
bool msm_vidc_std_force_reconfig(struct msm_vidc_inst *inst);
void msm_vidc_std_dqbuf_done(struct msm_vidc_inst *inst, unsigned int index);
void msm_vidc_std_session_error(struct msm_vidc_inst *inst);
void msm_vidc_std_queue_sizes(struct msm_vidc_inst *inst,
		enum v4l2_buf_type type, unsigned int sizes[]);
void msm_vidc_std_streamon(struct msm_vidc_inst *inst, enum v4l2_buf_type type);
int msm_vidc_std_enc_prepare(struct msm_vidc_inst *inst);
int msm_vidc_std_vendor_s_ctrl(struct msm_vidc_inst *inst,
		struct v4l2_control *c);
struct vidc_frame_data;
void msm_vidc_std_frame_data(struct msm_vidc_inst *inst,
		struct msm_vidc_buffer *mbuf, struct vidc_frame_data *data);

#endif
