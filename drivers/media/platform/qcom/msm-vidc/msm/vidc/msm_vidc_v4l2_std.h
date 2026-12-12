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
#include <media/v4l2-ctrls.h>
#include "msm_vidc.h"

struct msm_vidc_inst;
struct msm_vidc_buffer;
struct msm_vidc_cb_event;

/* Video node number of the standard decoder (v4l2_codec2 scans 0-9). */
#define MSM_VIDC_STD_DEC_NODE	8
/* Video node number of the standard encoder */
#define MSM_VIDC_STD_ENC_NODE	9

/* hierarchical P layers the firmware codes (CAP_HIER_P_NUM_ENH_LAYERS) */
#define MSM_VIDC_STD_MAX_LAYERS	6

/* encoder controls held on the standard node, see the .c file */
enum msm_vidc_std_ec {
	STD_EC_GOP,
	STD_EC_RC_MODE,
	STD_EC_HEADER_MODE,
	STD_EC_MB_RC,
	STD_EC_PEAK,
	STD_EC_QUALITY,
	STD_EC_H264_MIN_QP,
	STD_EC_H264_MAX_QP,
	STD_EC_H264_I_MIN_QP,
	STD_EC_H264_I_MAX_QP,
	STD_EC_H264_P_MIN_QP,
	STD_EC_H264_P_MAX_QP,
	STD_EC_H264_B_MIN_QP,
	STD_EC_H264_B_MAX_QP,
	STD_EC_HEVC_MIN_QP,
	STD_EC_HEVC_MAX_QP,
	STD_EC_HEVC_I_MIN_QP,
	STD_EC_HEVC_I_MAX_QP,
	STD_EC_HEVC_P_MIN_QP,
	STD_EC_HEVC_P_MAX_QP,
	STD_EC_HEVC_B_MIN_QP,
	STD_EC_HEVC_B_MAX_QP,
	STD_EC_VPX_MIN_QP,
	STD_EC_VPX_MAX_QP,
	STD_EC_H264_I_QP,
	STD_EC_H264_P_QP,
	STD_EC_H264_B_QP,
	STD_EC_HEVC_I_QP,
	STD_EC_HEVC_P_QP,
	STD_EC_HEVC_B_QP,
	STD_EC_VPX_I_QP,
	STD_EC_VPX_P_QP,
	STD_EC_H264_HIER,
	STD_EC_H264_HIER_TYPE,
	STD_EC_H264_HIER_LAYERS,
	STD_EC_H264_L0_BR,
	STD_EC_HEVC_L0_BR = STD_EC_H264_L0_BR + MSM_VIDC_STD_MAX_LAYERS,
	STD_EC_LTR_COUNT = STD_EC_HEVC_L0_BR + MSM_VIDC_STD_MAX_LAYERS,
	STD_EC_LTR_INDEX,
	STD_EC_USE_LTR,
	STD_EC_IR_PERIOD,
	STD_EC_IR_TYPE,
	STD_EC_HDR10_CLL,
	STD_EC_HDR10_MDCV,
	MSM_VIDC_STD_EC_NUM
};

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
	/*
	 * A sequence change moved CAPTURE between linear (split mode) and UBWC
	 * (combined mode); the firmware mode follows when CAPTURE stops, see
	 * msm_vidc_std_seq_changed().
	 */
	bool output_mode_pending;
	u32 last_frame_w, last_frame_h;
	/* UBWC CAPTURE was set by its generic QC08C/QC10C name */
	bool cap_ubwc_generic;
	/* the encoder's UBWC OUTPUT was set by its generic name */
	bool enc_raw_generic;
	/* encoder ROI: rects for the next frame, per-OUTPUT-index buffers */
	struct v4l2_ctrl *roi_ctrl;
	/* vendor rate control mode overriding BITRATE_MODE (0: none) */
	struct v4l2_ctrl *rc_ext_ctrl;
	s32 rc_ext;
	bool rc_ext_set;
	/*
	 * A fatal session error is handled once: the queues fail, the
	 * firmware session is aborted from abort_work (the firmware repeats
	 * the error until then) and later errors are dropped.
	 */
	bool dead;
	bool closing;
	struct work_struct abort_work;
	bool roi_on, roi_pending;
	u32 roi_words;
	u32 roi[MSM_VIDC_ROI_MAX_RECTS * MSM_VIDC_ROI_RECT_WORDS];
	struct msm_smem *roi_buf;
	/* decoder metadata (opt-in): per-CAPTURE-index buffers, HDR10 ctrls */
	struct msm_smem *md_buf;
	struct v4l2_ctrl *dec_cll, *dec_mdcv;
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
	/* standard controls and references to the vendor ones */
	struct v4l2_ctrl_handler enc_hdl;
	struct v4l2_ctrl *ec[MSM_VIDC_STD_EC_NUM];
	u64 ec_set;			/* ec[] the client has set */
	struct v4l2_ctrl *ec_busy;	/* ec[] being set */
	/* LTR mark/use requested before the session ran */
	bool ltr_mark_pending, ltr_use_pending;
	/* colorimetry of the encoder's OUTPUT format */
	u32 colorspace, xfer_func, ycbcr_enc, quantization;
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
void msm_vidc_std_s_fmt_done(struct msm_vidc_inst *inst, struct v4l2_format *f);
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
bool msm_vidc_std_session_dead(struct msm_vidc_inst *inst);
void msm_vidc_std_session_abort(struct msm_vidc_inst *inst);
void msm_vidc_std_close(struct msm_vidc_inst *inst);
void msm_vidc_std_queue_sizes(struct msm_vidc_inst *inst,
		enum v4l2_buf_type type, unsigned int sizes[]);
void msm_vidc_std_streamon(struct msm_vidc_inst *inst, enum v4l2_buf_type type);
int msm_vidc_std_enc_prepare(struct msm_vidc_inst *inst);
bool msm_vidc_std_md_on(struct msm_vidc_inst *inst);
struct msm_smem *msm_vidc_std_md_buf(struct msm_vidc_inst *inst,
		unsigned int idx);
int msm_vidc_std_vendor_s_ctrl(struct msm_vidc_inst *inst,
		struct v4l2_control *c);
struct vidc_frame_data;
void msm_vidc_std_frame_data(struct msm_vidc_inst *inst,
		struct msm_vidc_buffer *mbuf, struct vidc_frame_data *data);

#endif
