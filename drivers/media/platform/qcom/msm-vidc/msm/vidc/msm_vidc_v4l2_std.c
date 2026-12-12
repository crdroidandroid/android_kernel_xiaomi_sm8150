// SPDX-License-Identifier: GPL-2.0-only
/*
 * Standard V4L2 stateful codec interface for msm_vidc; see
 * msm_vidc_v4l2_std.h for the split between this file and the shared code.
 *
 * Mapping of the standard decoder sequences onto the firmware session:
 *
 *  - buffers are DMABUF; the driver maps them by fd like the Qualcomm
 *    dialect does, so the vb2 dmabuf ops only satisfy vb2's bookkeeping.
 *  - a sequence change that needs new capture buffers raises
 *    V4L2_EVENT_SOURCE_CHANGE; the client then does STREAMOFF/REQBUFS/S_FMT/
 *    STREAMON on CAPTURE, which is the driver's existing port reconfig.
 *  - V4L2_DEC_CMD_STOP queues the driver's EOS buffer; the capture buffer
 *    carrying the firmware EOS flag is returned with V4L2_BUF_FLAG_LAST.
 *  - STREAMOFF on a queue while the session runs flushes the firmware and
 *    keeps the session; it is torn down when the file is closed. Only a
 *    CAPTURE STREAMOFF during a resolution change flushes CAPTURE alone.
 *  - formats, buffer counts and the extradata pointer the firmware needs
 *    are filled in by the hooks below (prepare_fmt, queue_setup,
 *    prepare_extradata, hold_capture); each one says why.
 */

#include <linux/dma-buf.h>
#include <linux/iosys-map.h>
#include <linux/jiffies.h>
#include <linux/ratelimit.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <media/v4l2-event.h>
#include <media/videobuf2-v4l2.h>

#include "msm_vidc_internal.h"
#include "msm_vidc_common.h"
#include "msm_vidc_debug.h"
#include "msm_vidc_buffer_calculations.h"
#include "msm_vidc_clocks.h"
#include "msm_vdec.h"
#include "msm_venc.h"
#include "msm_vidc_v4l2_std.h"

/* a flush normally completes within a few milliseconds */
#define MSM_VIDC_STD_FLUSH_TIMEOUT_MS	1000

/* buffer flags a standard client is told about */
#define MSM_VIDC_STD_BUF_FLAGS \
	(V4L2_BUF_FLAG_KEYFRAME | V4L2_BUF_FLAG_PFRAME | \
	 V4L2_BUF_FLAG_BFRAME | V4L2_BUF_FLAG_ERROR | V4L2_BUF_FLAG_LAST)

/*
 * The driver maps every queued buffer itself (msm_comm_get_vidc_buffer()
 * looks the dma-buf up by fd), so vb2 only needs a non-NULL private pointer.
 */
static void *msm_vidc_std_attach_dmabuf(struct vb2_buffer *vb,
		struct device *dev, struct dma_buf *dbuf, unsigned long size)
{
	return dbuf;
}

static void msm_vidc_std_detach_dmabuf(void *buf_priv)
{
}

static int msm_vidc_std_map_dmabuf(void *buf_priv)
{
	return 0;
}

static void msm_vidc_std_unmap_dmabuf(void *buf_priv)
{
}

static const struct vb2_mem_ops msm_vidc_std_mem_ops = {
	.attach_dmabuf = msm_vidc_std_attach_dmabuf,
	.detach_dmabuf = msm_vidc_std_detach_dmabuf,
	.map_dmabuf = msm_vidc_std_map_dmabuf,
	.unmap_dmabuf = msm_vidc_std_unmap_dmabuf,
};

static struct buf_queue *capture_q(struct msm_vidc_inst *inst)
{
	return &inst->bufq[OUTPUT_PORT];
}

/*
 * Default CAPTURE format: linear NV12 in one plane, no extradata plane
 * (msm_vdec_set_extradata() turns the firmware extradata off for std_api).
 * This mirrors the CAPTURE half of msm_vdec_s_fmt() without its session
 * check: the codec capabilities are only known once OUTPUT is set, and the
 * client's own S_FMT runs the check.
 */
/*
 * CAPTURE is linear NV12, or Venus P010 for a 10-bit stream: in split mode
 * the firmware writes the OPB at the stream's bit depth and can't dither a
 * 10-bit picture down to 8 bits.
 */
static void msm_vidc_std_set_capture_fourcc(struct msm_vidc_inst *inst,
		u32 fourcc)
{
	struct msm_vidc_format *fmt = &inst->fmts[OUTPUT_PORT];
	struct v4l2_pix_format_mplane *pix = &fmt->v4l2_fmt.fmt.pix_mp;
	u32 color_format;

	inst->clk_data.opb_fourcc = fourcc;
	pix->pixelformat = fourcc;
	pix->num_planes = 1;
	pix->plane_fmt[1].sizeimage = 0;
	pix->plane_fmt[0].sizeimage =
		msm_vidc_calculate_dec_output_frame_size(inst);
	color_format = msm_comm_convert_color_fmt(fourcc, inst->sid);
	pix->plane_fmt[0].bytesperline = VENUS_Y_STRIDE(color_format, pix->width);
	pix->plane_fmt[0].reserved[0] =
		VENUS_Y_SCANLINES(color_format, pix->height);
}

/*
 * CAPTURE is UBWC only (combined mode) where the firmware writes no usable
 * separate linear output (OPB):
 * - MPEG-2: the firmware rejects every CAPTURE buffer of a split-mode
 *   session ("OPB is not supported in MPEG2 Decoder", session error 0x1008);
 * - an interlaced sequence (pic_struct from the sequence-changed event): the
 *   linear OPB comes out striped. The vendor client asks for UBWC for these
 *   too and converts to linear itself.
 * Interlaced frames are laid out as two fields in the UBWC buffer (Venus
 * sizes every UBWC buffer up to 1920x1088 for it); the per-frame interlace
 * metadata (v4l2_buffer.field) tells the client which frames are.
 */
static bool msm_vidc_std_ubwc_only(struct msm_vidc_inst *inst)
{
	return inst->session_type == MSM_VIDC_DECODER &&
		(get_v4l2_codec(inst) == V4L2_PIX_FMT_MPEG2 ||
		 inst->pic_struct != MSM_VIDC_PIC_STRUCT_PROGRESSIVE);
}

/* linear or UBWC CAPTURE fourcc for the stream's bit depth */
static u32 msm_vidc_std_capture_fourcc(struct msm_vidc_inst *inst, bool ubwc)
{
	bool ten = inst->bit_depth == MSM_VIDC_BIT_DEPTH_10;

	if (ubwc || msm_vidc_std_ubwc_only(inst))
		return ten ? V4L2_PIX_FMT_NV12_TP10_UBWC :
			V4L2_PIX_FMT_NV12_UBWC;
	return ten ? V4L2_PIX_FMT_SDE_Y_CBCR_H2V2_P010_VENUS :
		V4L2_PIX_FMT_NV12;
}

static int msm_vidc_std_vdec_init(struct msm_vidc_inst *inst)
{
	struct v4l2_ctrl *c;

	inst->prop.extradata_ctrls = EXTRADATA_NONE;
	/* a bitmask, which update_ctrl() does not handle */
	c = get_ctrl(inst, V4L2_CID_MPEG_VIDC_VIDEO_EXTRADATA);
	c->val = c->cur.val = EXTRADATA_NONE;
	/* the stream's HDR10 SEI, with metadata on (see msm_vidc_std_md) */
	inst->std.dec_cll = v4l2_ctrl_new_std_compound(&inst->ctrl_handler,
		NULL, V4L2_CID_COLORIMETRY_HDR10_CLL_INFO,
		v4l2_ctrl_ptr_create(NULL), v4l2_ctrl_ptr_create(NULL),
		v4l2_ctrl_ptr_create(NULL));
	inst->std.dec_mdcv = v4l2_ctrl_new_std_compound(&inst->ctrl_handler,
		NULL, V4L2_CID_COLORIMETRY_HDR10_MASTERING_DISPLAY,
		v4l2_ctrl_ptr_create(NULL), v4l2_ctrl_ptr_create(NULL),
		v4l2_ctrl_ptr_create(NULL));
	/* without them the node still works, just without HDR10 metadata */
	if (inst->ctrl_handler.error) {
		s_vpr_e(inst->sid, "%s: HDR10 ctrls: %d\n", __func__,
			inst->ctrl_handler.error);
		inst->ctrl_handler.error = 0;
	}
	if (inst->std.dec_cll)
		inst->std.dec_cll->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	if (inst->std.dec_mdcv)
		inst->std.dec_mdcv->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	msm_vidc_std_set_capture_fourcc(inst, V4L2_PIX_FMT_NV12);

	return msm_vdec_update_stream_output_mode(inst);
}

/*
 * Encoder OUTPUT (raw) is linear single-plane NV12 in the Venus layout
 * (128-byte stride, 32-line luma scanlines, chroma right after the padded
 * luma plane). The vendor default is UBWC, which generic clients can't
 * produce.
 */
static int msm_vidc_std_enc_ctrls_init(struct msm_vidc_inst *inst);

static int msm_vidc_std_venc_init(struct msm_vidc_inst *inst)
{
	struct msm_vidc_format *fmt = &inst->fmts[INPUT_PORT];
	struct v4l2_pix_format_mplane *pix = &fmt->v4l2_fmt.fmt.pix_mp;

	inst->prop.extradata_ctrls = EXTRADATA_NONE;
	pix->pixelformat = V4L2_PIX_FMT_NV12;
	pix->num_planes = 1;
	pix->plane_fmt[1].sizeimage = 0;
	pix->plane_fmt[0].sizeimage =
		msm_vidc_calculate_enc_input_frame_size(inst);
	pix->plane_fmt[0].bytesperline =
		VENUS_Y_STRIDE(COLOR_FMT_NV12, pix->width);
	pix->plane_fmt[0].reserved[0] =
		VENUS_Y_SCANLINES(COLOR_FMT_NV12, pix->height);
	strscpy(fmt->name, "YCbCr Semiplanar 4:2:0", sizeof(fmt->name));
	strscpy(fmt->description, "Y/CbCr 4:2:0", sizeof(fmt->description));

	inst->std.enc_header_mode =
		V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME;
	inst->std.enc_need_hdr = true;
	return msm_vidc_std_enc_ctrls_init(inst);
}

static void msm_vidc_std_abort_work(struct work_struct *work);

int msm_vidc_std_open(struct msm_vidc_inst *inst)
{
	int port;

	inst->std_api = true;
	init_completion(&inst->std.flush_done);
	INIT_WORK(&inst->std.abort_work, msm_vidc_std_abort_work);

	for (port = INPUT_PORT; port < MAX_PORT_NUM; port++) {
		struct vb2_queue *q = &inst->bufq[port].vb2_bufq;

		q->io_modes = VB2_DMABUF;
		q->mem_ops = &msm_vidc_std_mem_ops;
	}

	if (inst->session_type == MSM_VIDC_DECODER)
		return msm_vidc_std_vdec_init(inst);
	if (inst->session_type == MSM_VIDC_ENCODER)
		return msm_vidc_std_venc_init(inst);

	return -EINVAL;
}

int msm_vidc_std_querycap(struct msm_vidc_inst *inst,
		struct v4l2_capability *cap)
{
	strscpy(cap->driver, MSM_VIDC_DRV_NAME, sizeof(cap->driver));
	if (inst->session_type == MSM_VIDC_DECODER)
		strscpy(cap->card, MSM_VDEC_DVC_NAME, sizeof(cap->card));
	else
		strscpy(cap->card, MSM_VENC_DVC_NAME, sizeof(cap->card));
	strscpy(cap->bus_info, "platform:msm_vidc", sizeof(cap->bus_info));
	cap->device_caps = V4L2_CAP_VIDEO_M2M_MPLANE | V4L2_CAP_STREAMING;
	cap->capabilities = cap->device_caps | V4L2_CAP_DEVICE_CAPS;
	return 0;
}

int msm_vidc_std_querybuf(struct msm_vidc_inst *inst, struct v4l2_buffer *b)
{
	struct buf_queue *q = msm_comm_get_vb2q(inst, b->type);
	int rc;

	if (!q)
		return -EINVAL;

	mutex_lock(&q->lock);
	rc = vb2_querybuf(&q->vb2_bufq, b);
	mutex_unlock(&q->lock);
	return rc;
}

/*
 * Encoder OUTPUT crop: the firmware encodes the whole OUTPUT format size
 * (it pads to whole macroblocks and signals the crop in the stream), so the
 * crop is always the full frame; a different request is adjusted to it, as
 * the selection API allows. v4l2_codec2 sets the visible size this way and
 * reads the result back.
 */
static int msm_vidc_std_enc_selection(struct msm_vidc_inst *inst,
		struct v4l2_selection *s, bool set)
{
	struct v4l2_pix_format_mplane *pix;

	if (s->type != V4L2_BUF_TYPE_VIDEO_OUTPUT &&
	    s->type != V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
		return -EINVAL;

	switch (s->target) {
	case V4L2_SEL_TGT_CROP:
		break;
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP_BOUNDS:
		if (set)
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}

	mutex_lock(&inst->lock);
	pix = &inst->fmts[INPUT_PORT].v4l2_fmt.fmt.pix_mp;
	s->r = (struct v4l2_rect){ 0, 0, pix->width, pix->height };
	mutex_unlock(&inst->lock);
	return 0;
}

int msm_vidc_std_s_selection(struct msm_vidc_inst *inst,
		struct v4l2_selection *s)
{
	if (inst->session_type != MSM_VIDC_ENCODER)
		return -ENOTTY;
	return msm_vidc_std_enc_selection(inst, s, true);
}

/*
 * Operating rate: Codec2 clients ask for "as fast as possible" with
 * 0xFFFF in Q16 (the vendor clients send INT_MAX), which the control would
 * clamp to its 30 fps minimum. Both mean turbo.
 */
static void msm_vidc_std_fix_op_rate(struct v4l2_control *c)
{
	if (c->id == V4L2_CID_MPEG_VIDC_VIDEO_OPERATING_RATE &&
	    ((u32)c->value >> 16) == 0xFFFF)
		c->value = INT_MAX;
}

/* a new frame or operating rate takes effect on clocks and bus at once */
static void msm_vidc_std_rate_changed(struct msm_vidc_inst *inst, u32 id)
{
	if ((id == V4L2_CID_MPEG_VIDC_VIDEO_OPERATING_RATE ||
	     id == V4L2_CID_MPEG_VIDC_VIDEO_FRAME_RATE) &&
	    inst->state == MSM_VIDC_START_DONE)
		msm_comm_scale_clocks_and_bus(inst, 1);
}

/* S_CTRL through the shared handler (the standard decoder node) */
int msm_vidc_std_vendor_s_ctrl(struct msm_vidc_inst *inst,
		struct v4l2_control *c)
{
	int rc;

	msm_vidc_std_fix_op_rate(c);
	rc = msm_comm_s_ctrl(inst, c);
	if (!rc)
		msm_vidc_std_rate_changed(inst, c->id);
	return rc;
}

int msm_vidc_std_g_selection(struct msm_vidc_inst *inst,
		struct v4l2_selection *s)
{
	struct v4l2_pix_format_mplane *pix;
	struct v4l2_rect full;

	if (inst->session_type == MSM_VIDC_ENCODER)
		return msm_vidc_std_enc_selection(inst, s, false);
	if (inst->session_type != MSM_VIDC_DECODER)
		return -ENOTTY;
	if (s->type != V4L2_BUF_TYPE_VIDEO_CAPTURE &&
	    s->type != V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
		return -EINVAL;

	mutex_lock(&inst->lock);
	pix = &inst->fmts[OUTPUT_PORT].v4l2_fmt.fmt.pix_mp;
	full = (struct v4l2_rect){ 0, 0, pix->width, pix->height };

	switch (s->target) {
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_COMPOSE_BOUNDS:
	case V4L2_SEL_TGT_COMPOSE_PADDED:
		s->r = full;
		break;
	case V4L2_SEL_TGT_CROP:
	case V4L2_SEL_TGT_COMPOSE:
	case V4L2_SEL_TGT_COMPOSE_DEFAULT:
		if (inst->std.sel_crop_valid)
			s->r = inst->std.sel_crop;
		else
			s->r = inst->std.crop_valid ? inst->std.crop : full;
		break;
	default:
		mutex_unlock(&inst->lock);
		return -EINVAL;
	}
	mutex_unlock(&inst->lock);
	return 0;
}

int msm_vidc_std_try_decoder_cmd(struct msm_vidc_inst *inst,
		struct v4l2_decoder_cmd *dec)
{
	if (inst->session_type != MSM_VIDC_DECODER)
		return -ENOTTY;

	switch (dec->cmd) {
	case V4L2_DEC_CMD_STOP:
		dec->stop.pts = 0;
		break;
	case V4L2_DEC_CMD_START:
		dec->start.speed = 0;
		dec->start.format = V4L2_DEC_START_FMT_NONE;
		break;
	default:
		return -EINVAL;
	}
	dec->flags = 0;
	return 0;
}

int msm_vidc_std_decoder_cmd(struct msm_vidc_inst *inst,
		struct v4l2_decoder_cmd *dec)
{
	struct buf_queue *q = capture_q(inst);
	int rc;

	rc = msm_vidc_std_try_decoder_cmd(inst, dec);
	if (rc)
		return rc;

	if (dec->cmd == V4L2_DEC_CMD_START) {
		/* resume after a drain: CAPTURE DQBUF stops returning -EPIPE */
		mutex_lock(&q->lock);
		vb2_clear_last_buffer_dequeued(&q->vb2_bufq);
		mutex_unlock(&q->lock);
		return 0;
	}

	/*
	 * Before the session runs nothing is in flight, so the drain is
	 * already complete: report it the way a returned LAST buffer would.
	 */
	if (inst->state != MSM_VIDC_START_DONE) {
		s_vpr_h(inst->sid, "%s: stop before start, drained\n",
			__func__);
		mutex_lock(&q->lock);
		q->vb2_bufq.last_buffer_dequeued = true;
		wake_up_all(&q->vb2_bufq.done_wq);
		mutex_unlock(&q->lock);
		return 0;
	}

	return msm_vidc_comm_cmd(inst, (union msm_v4l2_cmd *)dec);
}

static int msm_vidc_std_flush_port(struct msm_vidc_inst *inst,
		enum v4l2_buf_type type)
{
	u32 flags = V4L2_CMD_FLUSH_CAPTURE;
	int rc;

	/*
	 * A CAPTURE-only flush completes only while the firmware is paused at
	 * a sequence change; during decoding it never does. So, outside a
	 * reconfiguration, flush both ports: STREAMOFF on CAPTURE then stops
	 * the bitstream too and decoding restarts from the next sync frame,
	 * which is what a seek (STREAMOFF CAPTURE + OUTPUT) wants anyway.
	 */
	if (type == INPUT_MPLANE || !inst->in_reconfig)
		flags |= V4L2_CMD_FLUSH_OUTPUT;

	/* msm_comm_flush sends HAL_FLUSH_ALL whenever the bitstream is flushed */
	inst->std.flush_type = flags & V4L2_CMD_FLUSH_OUTPUT ?
		HAL_FLUSH_ALL : HAL_FLUSH_OUTPUT;
	reinit_completion(&inst->std.flush_done);
	rc = msm_comm_flush(inst, flags);
	if (rc)
		return rc;

	if (!wait_for_completion_timeout(&inst->std.flush_done,
			msecs_to_jiffies(MSM_VIDC_STD_FLUSH_TIMEOUT_MS))) {
		s_vpr_e(inst->sid, "%s: flush %#x timed out\n",
			__func__, flags);
		msm_comm_kill_session(inst);
		return -EIO;
	}
	return 0;
}

int msm_vidc_std_streamoff(struct msm_vidc_inst *inst,
		enum v4l2_buf_type type)
{
	struct buf_queue *q = msm_comm_get_vb2q(inst, type);
	int rc = 0, rc2;

	if (!q)
		return -EINVAL;

	s_vpr_h(inst->sid, "std: streamoff type %d streaming %d state %d in_reconfig %d seq_seen %d reconfig_bufs %d\n",
		type, q->vb2_bufq.streaming, inst->state, inst->in_reconfig,
		inst->std.seq_seen, inst->std.reconfig_bufs);
	/* get every buffer back from firmware before vb2 takes them */
	if (q->vb2_bufq.streaming && inst->state == MSM_VIDC_START_DONE)
		rc = msm_vidc_std_flush_port(inst, type);

	mutex_lock(&q->lock);
	rc2 = vb2_streamoff(&q->vb2_bufq, type);
	mutex_unlock(&q->lock);

	/* every CAPTURE buffer is back: the firmware mode may change now */
	if (inst->session_type == MSM_VIDC_DECODER && type == OUTPUT_MPLANE &&
	    inst->std.output_mode_pending) {
		inst->std.output_mode_pending = false;
		msm_vdec_update_stream_output_mode(inst);
	}

	/*
	 * An encoder flush keeps the firmware session, so the frame after the
	 * restart would be a P frame without parameter sets: ask for a sync
	 * frame at the next STREAMON and make it carry the headers.
	 */
	if (inst->session_type == MSM_VIDC_ENCODER && type == INPUT_MPLANE) {
		inst->std.enc_need_hdr = true;
		inst->std.enc_kf_pending = true;
	}

	/*
	 * No frame is with the client any more: G_SELECTION is about the
	 * sequence CAPTURE restarts with, not the buffer dequeued last.
	 */
	if (inst->session_type == MSM_VIDC_DECODER && type == OUTPUT_MPLANE) {
		mutex_lock(&inst->lock);
		if (inst->std.seq_crop_valid) {
			inst->std.sel_crop = inst->std.seq_crop;
			inst->std.sel_crop_valid = true;
		}
		mutex_unlock(&inst->lock);
	}

	return rc ? rc : rc2;
}

/*
 * Stateful decoder format rules, applied before the legacy s_fmt:
 * - OUTPUT (bitstream): a client may leave the coded size at 0x0 and let the
 *   decoder parse it. The firmware takes this as the initial frame size and
 *   stalls on 0x0, so start from the driver default; the sequence-changed
 *   event reports the real size. Sizes no decoder supports count as unset
 *   too: v4l2_codec2 passes ui::Size(), which is -1x-1 (0xffffffff).
 *   A non-zero sizeimage sizes the bitstream buffers (0: driver default).
 * - CAPTURE: the resolution belongs to the decoder (initial default, then
 *   whatever the stream reports); the client only picks the pixel format.
 *   A client placeholder such as 128x128 would size the DPB below the coded
 *   size and the firmware asserts.
 */
/* larger than any decoder's CAP_FRAME_WIDTH/HEIGHT maximum */
#define MSM_VIDC_STD_MAX_DIM	8192

/*
 * Encoder OUTPUT (raw) formats. Linear NV12 is the default; the others are
 * what the firmware reads besides it: Venus NV12 with 512-aligned planes
 * (the HEIC grid input), NV12 and 10-bit TP10 UBWC as the camera and
 * gralloc produce them (also under the generic names QC08C/QC10C), and
 * 10-bit P010 (Venus layout: chroma after the padded luma plane), for
 * HEVC Main10. There is no RGB input on this firmware.
 */
static const struct {
	u32 fourcc;
	const char *desc;
} msm_vidc_std_enc_raw[] = {
	{ V4L2_PIX_FMT_NV12, "Y/CbCr 4:2:0" },
	{ V4L2_PIX_FMT_P010, "Y/CbCr 4:2:0 10bit" },
	{ V4L2_PIX_FMT_NV12_UBWC, "UBWC Y/CbCr 4:2:0" },
	{ V4L2_PIX_FMT_NV12_TP10_UBWC, "UBWC Y/CbCr 4:2:0 10bit" },
	{ V4L2_PIX_FMT_NV12_512, "Y/CbCr 4:2:0 512 aligned" },
};

/* the driver's fourcc for a raw encoder format, 0 if not one */
static u32 msm_vidc_std_enc_raw_fourcc(struct msm_vidc_inst *inst, u32 f,
		bool set)
{
	switch (f) {
	case V4L2_PIX_FMT_QC08C:
	case V4L2_PIX_FMT_QC10C:
		if (set)
			inst->std.enc_raw_generic = true;
		return f == V4L2_PIX_FMT_QC08C ? V4L2_PIX_FMT_NV12_UBWC :
			V4L2_PIX_FMT_NV12_TP10_UBWC;
	case V4L2_PIX_FMT_P010:
		f = V4L2_PIX_FMT_SDE_Y_CBCR_H2V2_P010_VENUS;
		fallthrough;
	case V4L2_PIX_FMT_NV12:
	case V4L2_PIX_FMT_NV12_UBWC:
	case V4L2_PIX_FMT_NV12_TP10_UBWC:
	case V4L2_PIX_FMT_NV12_512:
		if (set)
			inst->std.enc_raw_generic = false;
		return f;
	default:
		return 0;
	}
}

/*
 * Compressed (UBWC) CAPTURE, opt-in: a client that sets NV12_UBWC or
 * TP10_UBWC (or the generic QC08C/QC10C names for them) gets the Venus
 * UBWC layout in one plane, as gralloc lays out
 * HAL_PIXEL_FORMAT_YCbCr_420_SP_VENUS_UBWC / _TP10_UBWC for the same size.
 * The firmware then writes its reference frames straight into the client
 * buffers (combined mode, no separate DPB). Either name stands for the
 * family: the bit depth of the stream picks the 8- or 10-bit format, also
 * across resolution changes. Linear stays the default. A reference frame
 * the client gets back is held from the firmware when queued again until
 * the firmware releases it (RBR), invisibly to the client.
 */
static void msm_vidc_std_pick_ubwc(struct msm_vidc_inst *inst, u32 *fourcc)
{
	struct msm_vidc_std *std = &inst->std;

	switch (*fourcc) {
	case V4L2_PIX_FMT_QC08C:
	case V4L2_PIX_FMT_QC10C:
		std->cap_ubwc_generic = true;
		break;
	case V4L2_PIX_FMT_NV12_UBWC:
	case V4L2_PIX_FMT_NV12_TP10_UBWC:
		std->cap_ubwc_generic = false;
		break;
	default:
		/* linear CAPTURE where there is none: S_FMT adjusts to UBWC */
		if (!msm_vidc_std_ubwc_only(inst))
			return;
		std->cap_ubwc_generic = false;
		break;
	}
	*fourcc = msm_vidc_std_capture_fourcc(inst, true);
}

/*
 * After S_FMT: setting the coded format to MPEG-2 moves a linear CAPTURE
 * (the default) to UBWC, see msm_vidc_std_ubwc_only().
 */
void msm_vidc_std_s_fmt_done(struct msm_vidc_inst *inst, struct v4l2_format *f)
{
	u32 cur = inst->fmts[OUTPUT_PORT].v4l2_fmt.fmt.pix_mp.pixelformat;

	if (f->type != INPUT_MPLANE || !msm_vidc_std_ubwc_only(inst) ||
	    cur == V4L2_PIX_FMT_NV12_UBWC || cur == V4L2_PIX_FMT_NV12_TP10_UBWC)
		return;
	inst->std.cap_ubwc_generic = false;
	msm_vidc_std_set_capture_fourcc(inst,
		msm_vidc_std_capture_fourcc(inst, true));
	msm_vdec_update_stream_output_mode(inst);
}

void msm_vidc_std_prepare_fmt(struct msm_vidc_inst *inst, struct v4l2_format *f)
{
	struct v4l2_pix_format_mplane *pix = &f->fmt.pix_mp;
	const struct v4l2_pix_format_mplane *cur;

	/* the encoder's raw formats, see above; S_FMT adjusts anything else */
	if (inst->session_type == MSM_VIDC_ENCODER) {
		if (f->type == INPUT_MPLANE) {
			pix->pixelformat = msm_vidc_std_enc_raw_fourcc(inst,
				pix->pixelformat, true) ?: V4L2_PIX_FMT_NV12;
			/* the VUI colour description, see apply_color */
			inst->std.colorspace = pix->colorspace;
			inst->std.xfer_func = pix->xfer_func;
			inst->std.ycbcr_enc = pix->ycbcr_enc;
			inst->std.quantization = pix->quantization;
		}
		return;
	}
	if (inst->session_type != MSM_VIDC_DECODER)
		return;

	if (f->type == INPUT_MPLANE) {
		if (!pix->width || !pix->height ||
		    pix->width > MSM_VIDC_STD_MAX_DIM ||
		    pix->height > MSM_VIDC_STD_MAX_DIM) {
			pix->width = DEFAULT_WIDTH;
			pix->height = DEFAULT_HEIGHT;
		}
		/* the driver default covers a worst-case 4K frame (18 MB for VP9) */
		inst->buffer_size_limit = pix->plane_fmt[0].sizeimage;
	} else if (f->type == OUTPUT_MPLANE) {
		cur = &inst->fmts[OUTPUT_PORT].v4l2_fmt.fmt.pix_mp;
		pix->width = cur->width;
		pix->height = cur->height;
		if (pix->pixelformat == V4L2_PIX_FMT_P010)
			pix->pixelformat = V4L2_PIX_FMT_SDE_Y_CBCR_H2V2_P010_VENUS;
		msm_vidc_std_pick_ubwc(inst, &pix->pixelformat);
	}
}

void msm_vidc_std_fixup_fmt(struct msm_vidc_inst *inst, struct v4l2_format *f)
{
	struct v4l2_pix_format_mplane *pix = &f->fmt.pix_mp;
	int i;

	/*
	 * Report the padded (stride x scanline) size: the chroma plane then sits
	 * at bytesperline * height, as single-plane NV12 clients expect, and
	 * clients that allocate from width/height (v4l2_codec2 sizes its
	 * gralloc buffers this way) get buffers as large as the firmware
	 * writes. A 320x240 stream has a 384-byte stride; a 320-wide buffer is
	 * too small and fails to map. The visible size comes from G_SELECTION.
	 * Derived from the current size because plane_fmt[].reserved may still
	 * hold a previous resolution.
	 */
	if (inst->session_type == MSM_VIDC_DECODER && f->type == OUTPUT_MPLANE &&
	    pix->pixelformat == V4L2_PIX_FMT_NV12) {
		pix->height = VENUS_Y_SCANLINES(COLOR_FMT_NV12, pix->height);
		pix->width = VENUS_Y_STRIDE(COLOR_FMT_NV12, pix->width);
	}
	/*
	 * Venus P010 goes out as standard P010: 16-bit samples, the stride in
	 * bytes is twice the padded width and the chroma plane follows the
	 * padded luma plane, as gralloc lays out YCBCR_P010.
	 */
	if (inst->session_type == MSM_VIDC_DECODER && f->type == OUTPUT_MPLANE &&
	    pix->pixelformat == V4L2_PIX_FMT_SDE_Y_CBCR_H2V2_P010_VENUS) {
		pix->pixelformat = V4L2_PIX_FMT_P010;
		pix->height = VENUS_Y_SCANLINES(COLOR_FMT_P010, pix->height);
		pix->width = VENUS_Y_STRIDE(COLOR_FMT_P010, pix->width) / 2;
	}

	/*
	 * UBWC CAPTURE keeps the coded size: gralloc derives the same Venus
	 * UBWC size, strides and metadata planes from it.
	 */
	if (inst->session_type == MSM_VIDC_DECODER && f->type == OUTPUT_MPLANE &&
	    inst->std.cap_ubwc_generic) {
		if (pix->pixelformat == V4L2_PIX_FMT_NV12_UBWC)
			pix->pixelformat = V4L2_PIX_FMT_QC08C;
		else if (pix->pixelformat == V4L2_PIX_FMT_NV12_TP10_UBWC)
			pix->pixelformat = V4L2_PIX_FMT_QC10C;
	}

	/*
	 * Encoder OUTPUT: like the decoder's CAPTURE, report the padded Venus
	 * layout (width = stride, height = luma scanlines) with sizeimage the
	 * exact NV12 footprint. A client that allocates width x height x 3/2
	 * then gets the size the firmware reads, and its chroma offset
	 * (bytesperline * height) is the one the firmware uses. The visible
	 * size is the crop (G/S_SELECTION).
	 */
	if (inst->session_type == MSM_VIDC_ENCODER && f->type == INPUT_MPLANE &&
	    pix->pixelformat == V4L2_PIX_FMT_NV12) {
		pix->width = VENUS_Y_STRIDE(COLOR_FMT_NV12, pix->width);
		pix->height = VENUS_Y_SCANLINES(COLOR_FMT_NV12, pix->height);
		pix->num_planes = 1;
		pix->plane_fmt[0].bytesperline = pix->width;
		pix->plane_fmt[0].sizeimage = pix->width * pix->height * 3 / 2;
	}
	/* the other raw formats: the padded Venus layout as for decoding */
	if (inst->session_type == MSM_VIDC_ENCODER && f->type == INPUT_MPLANE) {
		switch (pix->pixelformat) {
		case V4L2_PIX_FMT_NV12_512:
			pix->width = VENUS_Y_STRIDE(COLOR_FMT_NV12_512,
				pix->width);
			pix->height = VENUS_Y_SCANLINES(COLOR_FMT_NV12_512,
				pix->height);
			break;
		case V4L2_PIX_FMT_SDE_Y_CBCR_H2V2_P010_VENUS:
			pix->pixelformat = V4L2_PIX_FMT_P010;
			pix->height = VENUS_Y_SCANLINES(COLOR_FMT_P010,
				pix->height);
			pix->width = VENUS_Y_STRIDE(COLOR_FMT_P010,
				pix->width) / 2;
			break;
		case V4L2_PIX_FMT_NV12_UBWC:
			if (inst->std.enc_raw_generic)
				pix->pixelformat = V4L2_PIX_FMT_QC08C;
			break;
		case V4L2_PIX_FMT_NV12_TP10_UBWC:
			if (inst->std.enc_raw_generic)
				pix->pixelformat = V4L2_PIX_FMT_QC10C;
			break;
		}
	}
	/* the vendor format has no colorimetry: report the client's */
	if (inst->session_type == MSM_VIDC_ENCODER && f->type == INPUT_MPLANE) {
		pix->colorspace = inst->std.colorspace;
		pix->xfer_func = inst->std.xfer_func;
		pix->ycbcr_enc = inst->std.ycbcr_enc;
		pix->quantization = inst->std.quantization;
	}

	for (i = 0; i < VIDEO_MAX_PLANES; i++)
		memset(pix->plane_fmt[i].reserved, 0,
		       sizeof(pix->plane_fmt[i].reserved));
	memset(pix->reserved, 0, sizeof(pix->reserved));
}

/*
 * Extradata sink. The firmware writes per-frame metadata through each output
 * buffer's extradata pointer and VP9 rejects a null one
 * (HFI_ERR_SESSION_BAD_POINTER) even with all extradata disabled. Standard
 * clients have no extradata plane, so every CAPTURE buffer gets this one
 * driver-owned buffer; nothing reads it. Sized for the current output
 * format, grown when a larger stream starts.
 */
int msm_vidc_std_prepare_extradata(struct msm_vidc_inst *inst)
{
	struct msm_smem *x = &inst->std.extradata;
	u32 size;
	int rc;

	if (inst->session_type != MSM_VIDC_DECODER)
		return 0;
	size = ALIGN(msm_vidc_calculate_dec_output_extra_size(inst), SZ_4K);
	if (x->dma_buf && x->size >= size)
		return 0;
	if (x->dma_buf)
		msm_comm_smem_free(inst, x);
	memset(x, 0, sizeof(*x));

	rc = msm_comm_smem_alloc(inst, size, 1, 0,
			msm_comm_get_hal_output_buffer(inst), 0, x);
	if (rc) {
		s_vpr_e(inst->sid, "%s: %u bytes: %d\n", __func__, size, rc);
		memset(x, 0, sizeof(*x));
	}
	return rc;
}

void msm_vidc_std_release(struct msm_vidc_inst *inst)
{
	int i;

	for (i = 0; inst->std.md_buf && i < VIDEO_MAX_FRAME; i++)
		if (inst->std.md_buf[i].dma_buf)
			msm_comm_smem_free(inst, &inst->std.md_buf[i]);
	kfree(inst->std.md_buf);
	inst->std.md_buf = NULL;
	for (i = 0; inst->std.roi_buf && i < VIDEO_MAX_FRAME; i++)
		if (inst->std.roi_buf[i].dma_buf)
			msm_comm_smem_free(inst, &inst->std.roi_buf[i]);
	kfree(inst->std.roi_buf);
	inst->std.roi_buf = NULL;
	if (inst->std.extradata.dma_buf)
		msm_comm_smem_free(inst, &inst->std.extradata);
	memset(&inst->std.extradata, 0, sizeof(inst->std.extradata));
	kfree(inst->std.enc_hdr);
	inst->std.enc_hdr = NULL;
	/* frees the standard controls and the references to vendor ones */
	v4l2_ctrl_handler_free(&inst->std.enc_hdl);
	inst->std.enc_hdr_len = 0;
}

/*
 * The vb2 count is what the firmware is told as the actual buffer count, and
 * it should not be below the firmware minimum (the vendor client always asks
 * for 64). REQBUFS may return more buffers than requested, so round up to the
 * host minimum, as mainline venus does; v4l2_codec2's one-buffer placeholder
 * queue becomes count_min_host small buffers.
 */
void msm_vidc_std_queue_setup(struct msm_vidc_inst *inst,
		enum v4l2_buf_type type, unsigned int *num_buffers)
{
	const struct msm_vidc_format *fmt =
		&inst->fmts[type == INPUT_MPLANE ? INPUT_PORT : OUTPUT_PORT];

	*num_buffers = max(*num_buffers, fmt->count_min_host);

	if (type == OUTPUT_MPLANE && inst->in_reconfig)
		inst->std.reconfig_bufs = true;
}

/*
 * A resolution change resumes the firmware (the reconfig start sequence and
 * session_continue) only with CAPTURE buffers allocated for it. A client that
 * seeks while a change is pending restarts CAPTURE with its old buffers first
 * and handles SOURCE_CHANGE afterwards; that STREAMON must leave the session
 * waiting and the buffers held, or the firmware is resumed with buffers too
 * small for the new sequence and fails fatally ("Unsupported bitstream").
 */
bool msm_vidc_std_defer_reconfig(struct msm_vidc_inst *inst,
		enum v4l2_buf_type type)
{
	/* either port: a seek restarts OUTPUT too, before CAPTURE */
	return inst->std_api && inst->in_reconfig && !inst->std.reconfig_bufs;
}

/* the firmware output mode the current CAPTURE format asks for */
static enum multi_stream msm_vidc_std_output_mode(struct msm_vidc_inst *inst)
{
	u32 format = inst->fmts[OUTPUT_PORT].v4l2_fmt.fmt.pix_mp.pixelformat;

	return format == V4L2_PIX_FMT_NV12 ||
		format == V4L2_PIX_FMT_SDE_Y_CBCR_H2V2_P010_VENUS ?
		HAL_VIDEO_DECODER_SECONDARY : HAL_VIDEO_DECODER_PRIMARY;
}

/*
 * vb2_streamon() hands queued buffers to the driver before start_streaming().
 * During a resolution change the session is still started with the old
 * buffer requirements, so new CAPTURE buffers must wait until
 * start_streaming() has set the new ones and resumed the firmware
 * (session_continue clears in_reconfig); msm_comm_qbufs() then sends them.
 */
bool msm_vidc_std_hold_capture(struct msm_vidc_inst *inst,
		struct msm_vidc_buffer *mbuf)
{
	return inst->std_api && inst->in_reconfig &&
		mbuf->vvb.vb2_buf.type == OUTPUT_MPLANE;
}

void msm_vidc_std_seq_changed(struct msm_vidc_inst *inst,
		struct msm_vidc_cb_event *event, bool insufficient)
{
	const struct v4l2_event src_change = {
		.type = V4L2_EVENT_SOURCE_CHANGE,
		.u.src_change.changes = V4L2_EVENT_SRC_CH_RESOLUTION,
	};
	struct v4l2_rect crop;
	bool crop_valid;

	s_vpr_h(inst->sid, "std: seq_changed insufficient %d %ux%u reconfig_bufs %d\n",
		insufficient, event->width, event->height, inst->std.reconfig_bufs);
	mutex_lock(&inst->lock);
	inst->std.seq_seen = true;
	if (insufficient)
		inst->std.reconfig_bufs = false;
	crop_valid = event->crop_valid && event->crop_width &&
		event->crop_height &&
		event->crop_left + event->crop_width <= event->width &&
		event->crop_top + event->crop_height <= event->height;
	crop = (struct v4l2_rect){
		.left = event->crop_left,
		.top = event->crop_top,
		.width = event->crop_width,
		.height = event->crop_height,
	};
	if (crop_valid && !inst->std.crop_valid) {
		/* the first sequence: nothing is in flight yet */
		inst->std.crop = crop;
		inst->std.crop_valid = true;
	} else if (crop_valid) {
		inst->std.pending_crop = crop;
		inst->std.pending_crop_valid = true;
	}
	/*
	 * Frames of the old sequence are still being dequeued when this event
	 * arrives, and a client reads G_SELECTION after each DQBUF: the new
	 * crop must not show there yet. It takes effect when CAPTURE stops,
	 * which is how the client acts on the event.
	 */
	if (crop_valid) {
		inst->std.seq_crop = crop;
		inst->std.seq_crop_valid = true;
	}
	if (insufficient) {
		/* the client's choice of linear or UBWC stays, if it can */
		u32 cur = inst->fmts[OUTPUT_PORT].v4l2_fmt.fmt.pix_mp.pixelformat;
		u32 fourcc = msm_vidc_std_capture_fourcc(inst,
			cur == V4L2_PIX_FMT_NV12_UBWC ||
			cur == V4L2_PIX_FMT_NV12_TP10_UBWC);

		if (cur != fourcc)
			msm_vidc_std_set_capture_fourcc(inst, fourcc);
	}
	mutex_unlock(&inst->lock);

	/*
	 * The DPB follows the bit depth too (TP10_UBWC for 10-bit). A change
	 * between split (linear) and combined (UBWC) mode waits for CAPTURE to
	 * stop: the buffers of the old sequence are still with the firmware,
	 * and their FILL_BUFFER_DONEs are routed by the current mode, so with
	 * the new one the flush would return OPBs and DPBs the driver can't
	 * find (an interlaced sequence moving a linear client to UBWC).
	 */
	if (insufficient) {
		if (msm_vidc_std_output_mode(inst) != inst->stream_output_mode)
			inst->std.output_mode_pending = true;
		else
			msm_vdec_update_stream_output_mode(inst);
	}

	if (insufficient)
		v4l2_event_queue_fh(&inst->event_handler, &src_change);
}

/*
 * A new sequence that fits the current buffers but moves the crop raises no
 * event, so take the picture rectangle each decoded frame reports. A client
 * reads it with G_SELECTION after DQBUF.
 */
static void msm_vidc_std_frame_crop(struct msm_vidc_inst *inst,
		const struct vidc_hal_fbd *fbd)
{
	struct v4l2_rect r = {
		.left = fbd->start_x_coord,
		.top = fbd->start_y_coord,
		.width = fbd->frame_width,
		.height = fbd->frame_height,
	};
	bool new_size;

	if (inst->session_type != MSM_VIDC_DECODER || !r.width || !r.height ||
	    r.left + r.width > MSM_VIDC_STD_MAX_DIM ||
	    r.top + r.height > MSM_VIDC_STD_MAX_DIM)
		return;
	new_size = r.width != inst->std.last_frame_w ||
		r.height != inst->std.last_frame_h;
	inst->std.last_frame_w = r.width;
	inst->std.last_frame_h = r.height;

	/* VP8/VP9 report the aligned frame here, not the display size */
	if (get_v4l2_codec(inst) != V4L2_PIX_FMT_H264 &&
	    get_v4l2_codec(inst) != V4L2_PIX_FMT_HEVC) {
		if (inst->std.pending_crop_valid && new_size) {
			inst->std.crop = inst->std.pending_crop;
			inst->std.crop_valid = true;
			inst->std.pending_crop_valid = false;
		}
		return;
	}
	/*
	 * Not checked against the CAPTURE format: after a change to a smaller
	 * sequence it already holds the new size while frames of the old one
	 * are still completing.
	 */
	inst->std.crop = r;
	inst->std.crop_valid = true;
}

/*
 * Whether an H.264/HEVC access unit already starts with its parameter sets:
 * walk the NAL units up to the first slice and look for an SPS.
 */
static bool msm_vidc_std_has_param_sets(const u8 *p, u32 len, u32 codec)
{
	u32 i = 0, scan = min_t(u32, len, MSM_VIDC_STD_ENC_HDR_MAX + 64);

	while (i + 3 < scan) {
		u32 type;

		if (p[i] || p[i + 1] || p[i + 2] != 1) {
			i++;
			continue;
		}
		i += 3;
		if (codec == V4L2_PIX_FMT_HEVC) {
			type = (p[i] >> 1) & 0x3f;
			if (type == 32 || type == 33)	/* VPS, SPS */
				return true;
			if (type < 32)			/* slice */
				return false;
		} else {
			type = p[i] & 0x1f;
			if (type == 7)			/* SPS */
				return true;
			if (type >= 1 && type <= 5)	/* slice */
				return false;
		}
	}
	return false;
}

/*
 * Encoder CAPTURE buffers, before they go to the client.
 *
 * Venus answers the first frame with a separate CODECCONFIG buffer that
 * holds only the parameter sets, then the IDR. Standard clients ask for
 * V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME (and v4l2_codec2 takes
 * the codec config from the first buffer and expects it to be the first
 * frame's), so the parameter sets are kept here and the CODECCONFIG buffer
 * goes back empty; the client just requeues it. A keyframe that has to carry
 * them - the first one after a start or flush, or every one with
 * PREPEND_SPSPPS_TO_IDR - gets them prepended unless the firmware already
 * put them there.
 *
 * Clients read the payload from the start of the buffer, so a payload the
 * firmware wrote at an offset is moved to offset 0.
 */
static void msm_vidc_std_enc_fbd(struct msm_vidc_inst *inst,
		struct msm_vidc_buffer *mbuf)
{
	struct vb2_buffer *vb = &mbuf->vvb.vb2_buf;
	struct msm_vidc_std *std = &inst->std;
	struct dma_buf *dbuf = mbuf->smem[0].dma_buf;
	u32 codec = get_v4l2_codec(inst);
	u32 flags = mbuf->vvb.flags;
	u32 off = vb->planes[0].data_offset;
	u32 len = vb->planes[0].bytesused;
	bool ps = codec == V4L2_PIX_FMT_H264 || codec == V4L2_PIX_FMT_HEVC;
	bool cfg = ps && (flags & V4L2_BUF_FLAG_CODECCONFIG);
	bool kf = ps && !cfg && (flags & V4L2_BUF_FLAG_KEYFRAME);
	bool joined = std->enc_header_mode !=
		V4L2_MPEG_VIDEO_HEADER_MODE_SEPARATE;
	struct v4l2_ctrl *prepend;
	struct iosys_map map;
	bool want_hdr;
	u8 *base;
	int rc;

	if (!len) {
		vb->planes[0].data_offset = 0;
		return;
	}

	prepend = get_ctrl(inst, V4L2_CID_MPEG_VIDEO_PREPEND_SPSPPS_TO_IDR);
	want_hdr = kf && std->enc_hdr_len &&
		(std->enc_need_hdr || (prepend && prepend->val));
	if (!(cfg && joined) && !want_hdr && !off) {
		if (kf)
			std->enc_need_hdr = false;
		return;
	}

	if (!dbuf || (u64)off + len > dbuf->size) {
		s_vpr_e(inst->sid, "%s: payload %u+%u outside the buffer\n",
			__func__, off, len);
		return;
	}
	rc = dma_buf_vmap_unlocked(dbuf, &map);
	if (rc || map.is_iomem) {
		s_vpr_e(inst->sid, "%s: no CPU mapping: %d\n", __func__, rc);
		if (!rc)
			dma_buf_vunmap_unlocked(dbuf, &map);
		return;
	}
	base = map.vaddr;
	dma_buf_begin_cpu_access(dbuf, DMA_BIDIRECTIONAL);

	if (cfg && joined && len <= MSM_VIDC_STD_ENC_HDR_MAX) {
		if (!std->enc_hdr)
			std->enc_hdr = kmalloc(MSM_VIDC_STD_ENC_HDR_MAX,
					GFP_KERNEL);
		if (std->enc_hdr) {
			memcpy(std->enc_hdr, base + off, len);
			std->enc_hdr_len = len;
			std->enc_need_hdr = true;
			s_vpr_h(inst->sid, "std: kept %u bytes of codec config\n",
				len);
			len = 0;
			off = 0;
			mbuf->vvb.flags &= ~(V4L2_BUF_FLAG_CODECCONFIG |
				V4L2_BUF_FLAG_KEYFRAME);
		}
	} else if (want_hdr &&
		   !msm_vidc_std_has_param_sets(base + off, len, codec) &&
		   (u64)std->enc_hdr_len + len <= dbuf->size) {
		memmove(base + std->enc_hdr_len, base + off, len);
		memcpy(base, std->enc_hdr, std->enc_hdr_len);
		len += std->enc_hdr_len;
		off = 0;
		std->enc_need_hdr = false;
	} else if (kf) {
		std->enc_need_hdr = false;
	}

	if (off) {
		memmove(base, base + off, len);
		off = 0;
	}

	dma_buf_end_cpu_access(dbuf, DMA_BIDIRECTIONAL);
	dma_buf_vunmap_unlocked(dbuf, &map);

	vb->planes[0].bytesused = len;
	vb->planes[0].data_offset = 0;
}

/*
 * Decoder metadata, opt-in: V4L2_CID_MPEG_VIDC_VIDEO_EXTRADATA set to
 * EXTRADATA_DEFAULT before STREAMON turns the firmware metadata on (it is
 * off for standard clients). Each CAPTURE buffer then gets its own
 * driver-owned metadata buffer, read when the frame is done:
 * - interlace: v4l2_buffer.field of the frame (FIELD_NONE when
 *   progressive or unknown),
 * - HDR10 SEI (HEVC): the COLORIMETRY_HDR10_CLL_INFO and
 *   _MASTERING_DISPLAY controls, updated as the stream carries them.
 * Without it, CAPTURE buffers share one metadata sink that nothing reads.
 */
bool msm_vidc_std_md_on(struct msm_vidc_inst *inst)
{
	return inst->std_api && inst->session_type == MSM_VIDC_DECODER &&
		(inst->prop.extradata_ctrls & EXTRADATA_DEFAULT);
}

/* the metadata buffer for CAPTURE buffer idx, allocated on first use */
struct msm_smem *msm_vidc_std_md_buf(struct msm_vidc_inst *inst,
		unsigned int idx)
{
	struct msm_smem *m;
	u32 size;

	if (!msm_vidc_std_md_on(inst) || idx >= VIDEO_MAX_FRAME)
		return NULL;
	if (!inst->std.md_buf) {
		inst->std.md_buf = kcalloc(VIDEO_MAX_FRAME,
			sizeof(*inst->std.md_buf), GFP_KERNEL);
		if (!inst->std.md_buf)
			return NULL;
	}
	m = &inst->std.md_buf[idx];
	size = ALIGN(msm_vidc_calculate_dec_output_extra_size(inst), SZ_4K);
	if (m->dma_buf && m->size >= size)
		return m;
	if (m->dma_buf)
		msm_comm_smem_free(inst, m);
	memset(m, 0, sizeof(*m));
	if (msm_comm_smem_alloc(inst, size, 1, 0,
			msm_comm_get_hal_output_buffer(inst), 1, m) ||
	    !m->kvaddr) {
		s_vpr_e(inst->sid, "%s: %u bytes failed\n", __func__, size);
		if (m->dma_buf)
			msm_comm_smem_free(inst, m);
		memset(m, 0, sizeof(*m));
		return NULL;
	}
	return m;
}

/*
 * The format is a bitmask: MBAFF (0x20) comes with the field order bits,
 * which decide, as for the vendor client.
 */
static u32 msm_vidc_std_field(u32 format)
{
	switch (format & 0x1F) {
	case MSM_VIDC_INTERLACE_INTERLEAVE_FRAME_TOPFIELDFIRST:
		return V4L2_FIELD_INTERLACED_TB;
	case MSM_VIDC_INTERLACE_INTERLEAVE_FRAME_BOTTOMFIELDFIRST:
		return V4L2_FIELD_INTERLACED_BT;
	case MSM_VIDC_INTERLACE_FRAME_TOPFIELDFIRST:
		return V4L2_FIELD_SEQ_TB;
	case MSM_VIDC_INTERLACE_FRAME_BOTTOMFIELDFIRST:
		return V4L2_FIELD_SEQ_BT;
	default:
		return V4L2_FIELD_NONE;
	}
}

static void msm_vidc_std_hdr10_md(struct msm_vidc_inst *inst, u32 type,
		const void *p, u32 len)
{
	if (type == MSM_VIDC_EXTRADATA_CONTENT_LIGHT_LEVEL_SEI &&
	    len >= sizeof(struct msm_vidc_content_light_level_sei_payload) &&
	    inst->std.dec_cll) {
		const struct msm_vidc_content_light_level_sei_payload *c = p;
		struct v4l2_ctrl_hdr10_cll_info v = {
			.max_content_light_level = c->nMaxContentLight,
			.max_pic_average_light_level = c->nMaxPicAverageLight,
		};

		v4l2_ctrl_s_ctrl_compound(inst->std.dec_cll,
			V4L2_CTRL_TYPE_HDR10_CLL_INFO, &v);
	} else if (type == MSM_VIDC_EXTRADATA_MASTERING_DISPLAY_COLOUR_SEI &&
		   len >= sizeof(struct
			msm_vidc_mastering_display_colour_sei_payload) &&
		   inst->std.dec_mdcv) {
		const struct msm_vidc_mastering_display_colour_sei_payload *m =
			p;
		struct v4l2_ctrl_hdr10_mastering_display v = {
			.white_point_x = m->nWhitePointX,
			.white_point_y = m->nWhitePointY,
			.max_display_mastering_luminance =
				m->nMaxDisplayMasteringLuminance,
			.min_display_mastering_luminance =
				m->nMinDisplayMasteringLuminance,
		};
		int c;

		for (c = 0; c < 3; c++) {
			v.display_primaries_x[c] = m->nDisplayPrimariesX[c];
			v.display_primaries_y[c] = m->nDisplayPrimariesY[c];
		}
		/* the framework refuses values outside the CTA-861 ranges */
		if (v4l2_ctrl_s_ctrl_compound(inst->std.dec_mdcv,
				V4L2_CTRL_TYPE_HDR10_MASTERING_DISPLAY, &v))
			s_vpr_h(inst->sid, "std: mastering display out of range\n");
	}
}

/*
 * MPEG-2 FBDs carry no usable crop: the frame's display rectangle comes in
 * its output crop metadata, as the vendor client takes it.
 */
static void msm_vidc_std_output_crop(struct msm_vidc_inst *inst,
		const u8 *data, u32 len)
{
	const struct msm_vidc_output_crop_payload *c;
	u32 need = sizeof(u32) + offsetof(struct msm_vidc_output_crop_payload,
		display_height) + sizeof(c->display_height);

	if (get_v4l2_codec(inst) != V4L2_PIX_FMT_MPEG2 || len < need ||
	    *(const u32 *)data != MSM_VIDC_EXTRADATA_OUTPUT_CROP)
		return;
	c = (const void *)(data + sizeof(u32));
	if (!c->display_width || !c->display_height ||
	    c->left + c->display_width > MSM_VIDC_STD_MAX_DIM ||
	    c->top + c->display_height > MSM_VIDC_STD_MAX_DIM)
		return;
	inst->std.crop = (struct v4l2_rect){
		.left = c->left,
		.top = c->top,
		.width = c->display_width,
		.height = c->display_height,
	};
	inst->std.crop_valid = true;
	inst->std.pending_crop_valid = false;
}

/* walk the frame's metadata (bounded by the buffer) */
static void msm_vidc_std_parse_md(struct msm_vidc_inst *inst,
		struct msm_vidc_buffer *mbuf)
{
	unsigned int idx = mbuf->vvb.vb2_buf.index;
	struct msm_smem *m;
	const u8 *p, *end;

	mbuf->vvb.field = V4L2_FIELD_NONE;
	if (!inst->std.md_buf || idx >= VIDEO_MAX_FRAME)
		return;
	m = &inst->std.md_buf[idx];
	if (!m->kvaddr)
		return;
	msm_smem_cache_operations(m, SMEM_CACHE_INVALIDATE, 0, m->size,
		inst->sid);
	p = m->kvaddr;
	end = p + m->size;
	while (p + sizeof(struct msm_vidc_extradata_header) <= end) {
		const struct msm_vidc_extradata_header *h = (const void *)p;
		u32 hdr = offsetof(struct msm_vidc_extradata_header, data);

		if (h->type == MSM_VIDC_EXTRADATA_NONE || h->size < hdr ||
		    h->size > end - p || h->data_size > h->size - hdr)
			break;
		if (h->type == MSM_VIDC_EXTRADATA_INTERLACE_VIDEO &&
		    h->data_size >= sizeof(struct msm_vidc_interlace_payload))
			mbuf->vvb.field = msm_vidc_std_field(
				((const struct msm_vidc_interlace_payload *)
				 h->data)->format);
		else if (h->type == MSM_VIDC_EXTRADATA_INDEX)
			msm_vidc_std_output_crop(inst, (const u8 *)h->data,
				h->data_size);
		else
			msm_vidc_std_hdr10_md(inst, h->type, h->data,
				h->data_size);
		p += h->size;
	}
}

void msm_vidc_std_fill_buf_done(struct msm_vidc_inst *inst,
		struct msm_vidc_buffer *mbuf, const struct vidc_hal_fbd *fbd)
{
	u32 flags;
	unsigned int idx = mbuf->vvb.vb2_buf.index;

	if (inst->session_type == MSM_VIDC_ENCODER) {
		msm_vidc_std_enc_fbd(inst, mbuf);
		flags = mbuf->vvb.flags;
		if (flags & V4L2_BUF_FLAG_EOS)
			flags |= V4L2_BUF_FLAG_LAST;
		mbuf->vvb.flags = flags & MSM_VIDC_STD_BUF_FLAGS;
		return;
	}

	flags = mbuf->vvb.flags;
	if (fbd && fbd->filled_len1)
		msm_vidc_std_frame_crop(inst, fbd);
	mbuf->vvb.field = V4L2_FIELD_NONE;
	if (msm_vidc_std_md_on(inst) && fbd && fbd->filled_len1)
		msm_vidc_std_parse_md(inst, mbuf);
	if (idx < VIDEO_MAX_FRAME) {
		inst->std.buf_crop[idx] = inst->std.crop;
		inst->std.buf_crop_valid[idx] = inst->std.crop_valid;
	}

	if (flags & V4L2_BUF_FLAG_EOS)
		flags |= V4L2_BUF_FLAG_LAST;
	if (flags & V4L2_BUF_FLAG_DATA_CORRUPT)
		flags |= V4L2_BUF_FLAG_ERROR;
	/*
	 * READONLY (UBWC CAPTURE, the buffer is still a reference frame) is
	 * kept for msm_comm_put_vidc_buffer(), which holds the buffer back
	 * from the firmware until it is released, and cleared before the
	 * client sees the buffer.
	 */
	mbuf->vvb.flags = flags &
		(MSM_VIDC_STD_BUF_FLAGS | V4L2_BUF_FLAG_READONLY);
}

void msm_vidc_std_flush_done(struct msm_vidc_inst *inst, u32 flush_type)
{
	s_vpr_h(inst->sid, "std: flush_done %#x waiting %#x\n", flush_type,
		inst->std.flush_type);
	/* a stale or narrower flush must not end the wait for this one */
	if ((flush_type & inst->std.flush_type) == inst->std.flush_type)
		complete(&inst->std.flush_done);
}

/*
 * The CAPTURE format starts at the driver default, not at the stream size, so
 * the first sequence must reach the client as SOURCE_CHANGE even when the
 * firmware finds the default sufficient (a stream of exactly that size).
 */
bool msm_vidc_std_force_reconfig(struct msm_vidc_inst *inst)
{
	/*
	 * The CAPTURE format follows each event, but the client's buffers only
	 * do once it reallocates: a flush before that (a seek right after
	 * start) makes the firmware report the same sequence again, and it
	 * must reach the client again or decoding stalls on the old buffers.
	 */
	return inst->std_api &&
		(!inst->std.seq_seen || !inst->std.reconfig_bufs);
}

void msm_vidc_std_dqbuf_done(struct msm_vidc_inst *inst, unsigned int index)
{
	if (index >= VIDEO_MAX_FRAME)
		return;
	mutex_lock(&inst->lock);
	if (inst->std.buf_crop_valid[index]) {
		inst->std.sel_crop = inst->std.buf_crop[index];
		inst->std.sel_crop_valid = true;
	}
	mutex_unlock(&inst->lock);
}

void msm_vidc_std_session_error(struct msm_vidc_inst *inst)
{
	int port;

	if (inst->std.dead)
		return;
	inst->std.dead = true;
	s_vpr_e(inst->sid, "%s: session error, queues failed\n", __func__);
	for (port = INPUT_PORT; port < MAX_PORT_NUM; port++)
		vb2_queue_error(&inst->bufq[port].vb2_bufq);
}

/* a session error after the first one: drop it */
bool msm_vidc_std_session_dead(struct msm_vidc_inst *inst)
{
	static DEFINE_RATELIMIT_STATE(rs, 5 * HZ, 1);

	if (!inst->std.dead)
		return false;
	if (__ratelimit(&rs))
		s_vpr_e(inst->sid, "%s: dropping repeated session error\n",
			__func__);
	return true;
}

static void msm_vidc_std_abort_work(struct work_struct *work)
{
	struct msm_vidc_inst *inst = container_of(work,
			struct msm_vidc_inst, std.abort_work);

	mutex_lock(&inst->sync_lock);
	if (!inst->std.closing && inst->session)
		msm_comm_kill_session(inst);
	mutex_unlock(&inst->sync_lock);
	put_inst(inst);
}

/*
 * The firmware keeps sending the error of a failed session until the session
 * is aborted, flooding the message queue shared with every other session.
 * Abort it now instead of at close (the response thread cannot wait for the
 * abort itself). The work holds an instance reference.
 */
void msm_vidc_std_session_abort(struct msm_vidc_inst *inst)
{
	if (!inst->session || inst->std.closing)
		return;
	kref_get(&inst->kref);
	if (!schedule_work(&inst->std.abort_work))
		put_inst(inst);
}

void msm_vidc_std_close(struct msm_vidc_inst *inst)
{
	mutex_lock(&inst->sync_lock);
	inst->std.closing = true;
	mutex_unlock(&inst->sync_lock);
	if (cancel_work_sync(&inst->std.abort_work))
		put_inst(inst);
}

/* ---- encoder node ---- */

static const struct {
	u32 fourcc;
	const char *desc;
} msm_vidc_std_enc_coded[] = {
	{ V4L2_PIX_FMT_H264, "H.264" },
	{ V4L2_PIX_FMT_VP8, "VP8" },
	{ V4L2_PIX_FMT_HEVC, "HEVC" },
};

/*
 * The encoder lists the coded formats on CAPTURE and the raw formats above
 * on OUTPUT (the vendor list adds NV21 and flags the raw side as
 * compressed).
 */
int msm_vidc_std_enum_fmt(struct msm_vidc_inst *inst, struct v4l2_fmtdesc *f)
{
	int rc;

	if (inst->session_type != MSM_VIDC_ENCODER) {
		/*
		 * Decoder CAPTURE: NV12, P010, then NV12_UBWC and TP10_UBWC.
		 * P010 under the name S/G_FMT use for it.
		 */
		/* only UBWC, see msm_vidc_std_ubwc_only() */
		if (f->type == OUTPUT_MPLANE && msm_vidc_std_ubwc_only(inst)) {
			if (f->index)
				return -EINVAL;
			memset(f->reserved, 0, sizeof(f->reserved));
			f->flags = 0;
			f->pixelformat = msm_vidc_std_capture_fourcc(inst, true);
			strscpy(f->description, "UBWC YCbCr 4:2:0",
				sizeof(f->description));
			return 0;
		}
		rc = msm_vidc_enum_fmt(inst, f);
		if (!rc && f->type == OUTPUT_MPLANE && f->pixelformat ==
				V4L2_PIX_FMT_SDE_Y_CBCR_H2V2_P010_VENUS)
			f->pixelformat = V4L2_PIX_FMT_P010;
		return rc;
	}

	memset(f->reserved, 0, sizeof(f->reserved));
	if (f->type == OUTPUT_MPLANE) {
		if (f->index >= ARRAY_SIZE(msm_vidc_std_enc_coded))
			return -EINVAL;
		f->pixelformat = msm_vidc_std_enc_coded[f->index].fourcc;
		strscpy(f->description, msm_vidc_std_enc_coded[f->index].desc,
			sizeof(f->description));
		f->flags = V4L2_FMT_FLAG_COMPRESSED;
		return 0;
	}
	if (f->type == INPUT_MPLANE) {
		if (f->index >= ARRAY_SIZE(msm_vidc_std_enc_raw))
			return -EINVAL;
		f->pixelformat = msm_vidc_std_enc_raw[f->index].fourcc;
		strscpy(f->description, msm_vidc_std_enc_raw[f->index].desc,
			sizeof(f->description));
		f->flags = 0;
		return 0;
	}
	return -EINVAL;
}

/*
 * Frame size range of a coded format (or of a raw one, for which H.264's is
 * used). Clients query it right after open, before any S_FMT has picked a
 * codec, so take it from the core's encoder capabilities rather than the
 * instance's (still empty) ones.
 */
int msm_vidc_std_enum_framesizes(struct msm_vidc_inst *inst,
		struct v4l2_frmsizeenum *fsize)
{
	struct msm_vidc_core *core = inst->core;
	struct msm_vidc_capability *cap = NULL;
	u32 fourcc = fsize->pixel_format;
	int i;

	if (inst->session_type != MSM_VIDC_ENCODER)
		return msm_vidc_enum_framesizes(inst, fsize);
	if (fsize->index)
		return -EINVAL;
	if (msm_vidc_std_enc_raw_fourcc(inst, fourcc, false))
		fourcc = V4L2_PIX_FMT_H264;
	for (i = 0; i < ARRAY_SIZE(msm_vidc_std_enc_coded); i++)
		if (msm_vidc_std_enc_coded[i].fourcc == fourcc)
			break;
	if (i == ARRAY_SIZE(msm_vidc_std_enc_coded))
		return -EINVAL;

	for (i = 0; core->capabilities && i < core->resources.codecs_count;
	     i++) {
		if (core->capabilities[i].codec ==
				get_hal_codec(fourcc, inst->sid) &&
		    core->capabilities[i].domain ==
				get_hal_domain(MSM_VIDC_ENCODER, inst->sid)) {
			cap = &core->capabilities[i];
			break;
		}
	}
	if (!cap || !cap->cap[CAP_FRAME_WIDTH].max ||
	    !cap->cap[CAP_FRAME_HEIGHT].max)
		return -EINVAL;

	fsize->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	fsize->stepwise.min_width = cap->cap[CAP_FRAME_WIDTH].min;
	fsize->stepwise.max_width = cap->cap[CAP_FRAME_WIDTH].max;
	fsize->stepwise.step_width =
		max_t(u32, cap->cap[CAP_FRAME_WIDTH].step_size, 1);
	fsize->stepwise.min_height = cap->cap[CAP_FRAME_HEIGHT].min;
	fsize->stepwise.max_height = cap->cap[CAP_FRAME_HEIGHT].max;
	fsize->stepwise.step_height =
		max_t(u32, cap->cap[CAP_FRAME_HEIGHT].step_size, 1);
	return 0;
}

/*
 * Controls. The encoder node has its own handler, enc_hdl: the standard
 * controls below, then references to every vendor control (the vendor
 * nodes' handler is not touched). Standard controls whose vendor
 * counterpart has another meaning, or which only make sense once the codec
 * and the format are known, live in enc_hdl; their values are turned into
 * the vendor controls when they are set (once the session is open, so the
 * codec capabilities are known) and again right before the session starts
 * (msm_vidc_std_enc_prepare()). Everything else - including all
 * V4L2_CID_MPEG_VIDC_* controls - reaches the vendor control unchanged.
 *
 * Clients send optional controls in batches and ignore a failed batch, so
 * the controls are applied one at a time: one control the firmware has no
 * use for must not drop the others.
 */
#define MSM_VIDC_STD_GOP_MAX		0xFFFFFFF	/* MAX_GOP in msm_venc.c */
/* the vendor header redefines V4L2_MPEG_VIDEO_BITRATE_MODE_CQ as 5 */
#define MSM_VIDC_STD_RC_CQ		2
#define MSM_VIDC_VENDOR_RC_CQ		5
#define MSM_VIDC_STD_MAX_BITRATE	1200000000
#define MSM_VIDC_STD_MAX_IR_PERIOD	65535

/*
 * Bitrate mode: the standard menu (VBR, CBR, CQ). VBR and CBR have the
 * same values in the vendor menu; standard CQ (2) is vendor CBR_VFR there,
 * vendor CQ is 5. The vendor-only modes are not offered here.
 */
static s32 msm_vidc_std_rc_to_vendor(s32 v)
{
	return v == MSM_VIDC_STD_RC_CQ ? MSM_VIDC_VENDOR_RC_CQ : v;
}

enum { STD_EC_INT, STD_EC_MENU, STD_EC_COMPOUND };

static const struct msm_vidc_std_ec_desc {
	u32 id;
	u8 kind;
	s64 min, max, def;
	u64 skip;	/* menus: items not offered */
} msm_vidc_std_ec_descs[MSM_VIDC_STD_EC_NUM] = {
	[STD_EC_GOP] = { V4L2_CID_MPEG_VIDEO_GOP_SIZE, STD_EC_INT,
		0, MSM_VIDC_STD_GOP_MAX, 2 * DEFAULT_FPS },
	[STD_EC_RC_MODE] = { V4L2_CID_MPEG_VIDEO_BITRATE_MODE,
		STD_EC_MENU, 0, MSM_VIDC_STD_RC_CQ,
		V4L2_MPEG_VIDEO_BITRATE_MODE_VBR },
	[STD_EC_HEADER_MODE] = { V4L2_CID_MPEG_VIDEO_HEADER_MODE, STD_EC_MENU,
		0, V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME,
		V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME },
	[STD_EC_MB_RC] = { V4L2_CID_MPEG_VIDEO_MB_RC_ENABLE, STD_EC_INT,
		0, 1, 1 },
	[STD_EC_PEAK] = { V4L2_CID_MPEG_VIDEO_BITRATE_PEAK, STD_EC_INT,
		0, MSM_VIDC_STD_MAX_BITRATE, 0 },
	[STD_EC_QUALITY] = { V4L2_CID_MPEG_VIDEO_CONSTANT_QUALITY, STD_EC_INT,
		MIN_FRAME_QUALITY, MAX_FRAME_QUALITY, DEFAULT_FRAME_QUALITY },
#define QP(i, cid, max, def) [i] = { cid, STD_EC_INT, 0, max, def }
	QP(STD_EC_H264_MIN_QP, V4L2_CID_MPEG_VIDEO_H264_MIN_QP, 51, 0),
	QP(STD_EC_H264_MAX_QP, V4L2_CID_MPEG_VIDEO_H264_MAX_QP, 51, 51),
	QP(STD_EC_H264_I_MIN_QP, V4L2_CID_MPEG_VIDEO_H264_I_FRAME_MIN_QP, 51, 0),
	QP(STD_EC_H264_I_MAX_QP, V4L2_CID_MPEG_VIDEO_H264_I_FRAME_MAX_QP, 51, 51),
	QP(STD_EC_H264_P_MIN_QP, V4L2_CID_MPEG_VIDEO_H264_P_FRAME_MIN_QP, 51, 0),
	QP(STD_EC_H264_P_MAX_QP, V4L2_CID_MPEG_VIDEO_H264_P_FRAME_MAX_QP, 51, 51),
	QP(STD_EC_H264_B_MIN_QP, V4L2_CID_MPEG_VIDEO_H264_B_FRAME_MIN_QP, 51, 0),
	QP(STD_EC_H264_B_MAX_QP, V4L2_CID_MPEG_VIDEO_H264_B_FRAME_MAX_QP, 51, 51),
	QP(STD_EC_HEVC_MIN_QP, V4L2_CID_MPEG_VIDEO_HEVC_MIN_QP, 51, 0),
	QP(STD_EC_HEVC_MAX_QP, V4L2_CID_MPEG_VIDEO_HEVC_MAX_QP, 51, 51),
	QP(STD_EC_HEVC_I_MIN_QP, V4L2_CID_MPEG_VIDEO_HEVC_I_FRAME_MIN_QP, 51, 0),
	QP(STD_EC_HEVC_I_MAX_QP, V4L2_CID_MPEG_VIDEO_HEVC_I_FRAME_MAX_QP, 51, 51),
	QP(STD_EC_HEVC_P_MIN_QP, V4L2_CID_MPEG_VIDEO_HEVC_P_FRAME_MIN_QP, 51, 0),
	QP(STD_EC_HEVC_P_MAX_QP, V4L2_CID_MPEG_VIDEO_HEVC_P_FRAME_MAX_QP, 51, 51),
	QP(STD_EC_HEVC_B_MIN_QP, V4L2_CID_MPEG_VIDEO_HEVC_B_FRAME_MIN_QP, 51, 0),
	QP(STD_EC_HEVC_B_MAX_QP, V4L2_CID_MPEG_VIDEO_HEVC_B_FRAME_MAX_QP, 51, 51),
	QP(STD_EC_VPX_MIN_QP, V4L2_CID_MPEG_VIDEO_VPX_MIN_QP, 127, 0),
	QP(STD_EC_VPX_MAX_QP, V4L2_CID_MPEG_VIDEO_VPX_MAX_QP, 127, 127),
	QP(STD_EC_H264_I_QP, V4L2_CID_MPEG_VIDEO_H264_I_FRAME_QP, 51, 10),
	QP(STD_EC_H264_P_QP, V4L2_CID_MPEG_VIDEO_H264_P_FRAME_QP, 51, 20),
	QP(STD_EC_H264_B_QP, V4L2_CID_MPEG_VIDEO_H264_B_FRAME_QP, 51, 20),
	QP(STD_EC_HEVC_I_QP, V4L2_CID_MPEG_VIDEO_HEVC_I_FRAME_QP, 51, 10),
	QP(STD_EC_HEVC_P_QP, V4L2_CID_MPEG_VIDEO_HEVC_P_FRAME_QP, 51, 20),
	QP(STD_EC_HEVC_B_QP, V4L2_CID_MPEG_VIDEO_HEVC_B_FRAME_QP, 51, 20),
	QP(STD_EC_VPX_I_QP, V4L2_CID_MPEG_VIDEO_VPX_I_FRAME_QP, 127, 20),
	QP(STD_EC_VPX_P_QP, V4L2_CID_MPEG_VIDEO_VPX_P_FRAME_QP, 127, 40),
#undef QP
	[STD_EC_H264_HIER] = { V4L2_CID_MPEG_VIDEO_H264_HIERARCHICAL_CODING,
		STD_EC_INT, 0, 1, 0 },
	/* the firmware layers P frames only */
	[STD_EC_H264_HIER_TYPE] = {
		V4L2_CID_MPEG_VIDEO_H264_HIERARCHICAL_CODING_TYPE, STD_EC_MENU,
		0, V4L2_MPEG_VIDEO_H264_HIERARCHICAL_CODING_P,
		V4L2_MPEG_VIDEO_H264_HIERARCHICAL_CODING_P,
		BIT(V4L2_MPEG_VIDEO_H264_HIERARCHICAL_CODING_B) },
	[STD_EC_H264_HIER_LAYERS] = {
		V4L2_CID_MPEG_VIDEO_H264_HIERARCHICAL_CODING_LAYER, STD_EC_INT,
		0, MSM_VIDC_STD_MAX_LAYERS, 0 },
#define BR(i, cid) [i] = { cid, STD_EC_INT, 0, MSM_VIDC_STD_MAX_BITRATE, 0 }
	BR(STD_EC_H264_L0_BR + 0, V4L2_CID_MPEG_VIDEO_H264_HIER_CODING_L0_BR),
	BR(STD_EC_H264_L0_BR + 1, V4L2_CID_MPEG_VIDEO_H264_HIER_CODING_L1_BR),
	BR(STD_EC_H264_L0_BR + 2, V4L2_CID_MPEG_VIDEO_H264_HIER_CODING_L2_BR),
	BR(STD_EC_H264_L0_BR + 3, V4L2_CID_MPEG_VIDEO_H264_HIER_CODING_L3_BR),
	BR(STD_EC_H264_L0_BR + 4, V4L2_CID_MPEG_VIDEO_H264_HIER_CODING_L4_BR),
	BR(STD_EC_H264_L0_BR + 5, V4L2_CID_MPEG_VIDEO_H264_HIER_CODING_L5_BR),
	BR(STD_EC_HEVC_L0_BR + 0, V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L0_BR),
	BR(STD_EC_HEVC_L0_BR + 1, V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L1_BR),
	BR(STD_EC_HEVC_L0_BR + 2, V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L2_BR),
	BR(STD_EC_HEVC_L0_BR + 3, V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L3_BR),
	BR(STD_EC_HEVC_L0_BR + 4, V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L4_BR),
	BR(STD_EC_HEVC_L0_BR + 5, V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L5_BR),
#undef BR
	/* LTR maxima are set from the platform capability at open */
	[STD_EC_LTR_COUNT] = { V4L2_CID_MPEG_VIDEO_LTR_COUNT, STD_EC_INT,
		0, 0, 0 },
	[STD_EC_LTR_INDEX] = { V4L2_CID_MPEG_VIDEO_FRAME_LTR_INDEX, STD_EC_INT,
		0, 0, 0 },
	[STD_EC_USE_LTR] = { V4L2_CID_MPEG_VIDEO_USE_LTR_FRAMES, STD_EC_INT,
		0, 0, 0 },
	[STD_EC_IR_PERIOD] = { V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD,
		STD_EC_INT, 0, MSM_VIDC_STD_MAX_IR_PERIOD, 0 },
	[STD_EC_IR_TYPE] = { V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD_TYPE,
		STD_EC_MENU, 0,
		V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD_TYPE_CYCLIC,
		V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD_TYPE_CYCLIC },
	[STD_EC_HDR10_CLL] = { V4L2_CID_COLORIMETRY_HDR10_CLL_INFO,
		STD_EC_COMPOUND },
	[STD_EC_HDR10_MDCV] = { V4L2_CID_COLORIMETRY_HDR10_MASTERING_DISPLAY,
		STD_EC_COMPOUND },
};

#define EC_BIT(i)	BIT_ULL(i)
#define EC_RANGE(first, n)	GENMASK_ULL((first) + (n) - 1, (first))

/*
 * Value of a standard control: the new value of the one being set (from
 * its s_ctrl), the current value of the others.
 */
static s32 ecv(struct msm_vidc_inst *inst, int i)
{
	struct v4l2_ctrl *c = inst->std.ec[i];

	if (!c)	/* not registered, see msm_vidc_std_enc_ctrls_init() */
		return msm_vidc_std_ec_descs[i].def;
	return c == inst->std.ec_busy ? c->val : c->cur.val;
}

static bool ec_set(struct msm_vidc_inst *inst, u64 mask)
{
	return inst->std.ec_set & mask;
}

/* set a vendor control the way its own S_CTRL would */
static int msm_vidc_std_vendor_set(struct msm_vidc_inst *inst, u32 id, s32 v)
{
	struct v4l2_ctrl *ctrl = get_ctrl(inst, id);
	int rc;

	rc = v4l2_ctrl_s_ctrl(ctrl, v);
	if (rc)
		s_vpr_e(inst->sid, "std: vendor ctrl %#x = %d: %d\n", id, v, rc);
	else
		s_vpr_h(inst->sid, "std: vendor ctrl %#x = %d (%#x)\n", id, v, v);
	return rc;
}

static const u32 msm_vidc_std_qp_caps[3] = {
	CAP_I_FRAME_QP, CAP_P_FRAME_QP, CAP_B_FRAME_QP,
};

/*
 * QP range: the vendor controls take the I, P and B bounds packed in one
 * value (I | P << 8 | B << 16); the standard ones are a bound for all frame
 * types plus optional per-type bounds. A bound the client did not set is
 * the codec's limit.
 */
static int msm_vidc_std_apply_qp_range(struct msm_vidc_inst *inst)
{
	static const int h264[] = { STD_EC_H264_MIN_QP, STD_EC_H264_MAX_QP,
		STD_EC_H264_I_MIN_QP, STD_EC_H264_I_MAX_QP,
		STD_EC_H264_P_MIN_QP, STD_EC_H264_P_MAX_QP,
		STD_EC_H264_B_MIN_QP, STD_EC_H264_B_MAX_QP };
	static const int hevc[] = { STD_EC_HEVC_MIN_QP, STD_EC_HEVC_MAX_QP,
		STD_EC_HEVC_I_MIN_QP, STD_EC_HEVC_I_MAX_QP,
		STD_EC_HEVC_P_MIN_QP, STD_EC_HEVC_P_MAX_QP,
		STD_EC_HEVC_B_MIN_QP, STD_EC_HEVC_B_MAX_QP };
	static const int vpx[] = { STD_EC_VPX_MIN_QP, STD_EC_VPX_MAX_QP,
		-1, -1, -1, -1, -1, -1 };
	const int *ids;
	u32 codec = get_v4l2_codec(inst), lo_p = 0, hi_p = 0;
	u64 mask = 0;
	int t, i, rc;

	if (codec == V4L2_PIX_FMT_H264)
		ids = h264;
	else if (codec == V4L2_PIX_FMT_HEVC)
		ids = hevc;
	else if (codec == V4L2_PIX_FMT_VP8)
		ids = vpx;
	else
		return 0;
	for (i = 0; i < 8; i++)
		if (ids[i] >= 0)
			mask |= EC_BIT(ids[i]);
	if (!ec_set(inst, mask))
		return 0;

	for (t = 0; t < 3; t++) {
		struct hal_capability_supported *cap =
			&inst->capability.cap[msm_vidc_std_qp_caps[t]];
		int tmin = ids[2 + 2 * t], tmax = ids[3 + 2 * t];
		s32 lo = cap->min, hi = cap->max;

		if (ec_set(inst, EC_BIT(ids[0])))
			lo = ecv(inst, ids[0]);
		if (ec_set(inst, EC_BIT(ids[1])))
			hi = ecv(inst, ids[1]);
		if (tmin >= 0 && ec_set(inst, EC_BIT(tmin)))
			lo = ecv(inst, tmin);
		if (tmax >= 0 && ec_set(inst, EC_BIT(tmax)))
			hi = ecv(inst, tmax);
		lo = clamp_t(s32, lo, cap->min, cap->max);
		hi = clamp_t(s32, hi, cap->min, cap->max);
		if (lo > hi)
			lo = hi;
		lo_p |= (u32)lo << (8 * t);
		hi_p |= (u32)hi << (8 * t);
	}

	rc = msm_vidc_std_vendor_set(inst, V4L2_CID_MPEG_VIDEO_HEVC_MIN_QP, lo_p);
	if (!rc)
		rc = msm_vidc_std_vendor_set(inst,
				V4L2_CID_MPEG_VIDEO_HEVC_MAX_QP, hi_p);
	if (!rc)
		inst->client_set_ctrls |= CLIENT_SET_MIN_QP | CLIENT_SET_MAX_QP;
	return rc;
}

/* fixed QP per frame type: used with rate control off, I QP also while running */
static int msm_vidc_std_apply_frame_qp(struct msm_vidc_inst *inst)
{
	static const u32 vendor[3] = { V4L2_CID_MPEG_VIDEO_HEVC_I_FRAME_QP,
		V4L2_CID_MPEG_VIDEO_HEVC_P_FRAME_QP,
		V4L2_CID_MPEG_VIDEO_HEVC_B_FRAME_QP };
	static const u32 flag[3] = { CLIENT_SET_I_QP, CLIENT_SET_P_QP,
		CLIENT_SET_B_QP };
	int ids[3], t, rc;
	u32 codec = get_v4l2_codec(inst);

	if (codec == V4L2_PIX_FMT_H264) {
		ids[0] = STD_EC_H264_I_QP;
		ids[1] = STD_EC_H264_P_QP;
		ids[2] = STD_EC_H264_B_QP;
	} else if (codec == V4L2_PIX_FMT_HEVC) {
		ids[0] = STD_EC_HEVC_I_QP;
		ids[1] = STD_EC_HEVC_P_QP;
		ids[2] = STD_EC_HEVC_B_QP;
	} else if (codec == V4L2_PIX_FMT_VP8) {
		ids[0] = STD_EC_VPX_I_QP;
		ids[1] = STD_EC_VPX_P_QP;
		ids[2] = -1;
	} else {
		return 0;
	}

	for (t = 0; t < 3; t++) {
		struct hal_capability_supported *cap =
			&inst->capability.cap[msm_vidc_std_qp_caps[t]];

		if (ids[t] < 0 || !ec_set(inst, EC_BIT(ids[t])))
			continue;
		rc = msm_vidc_std_vendor_set(inst, vendor[t],
			clamp_t(s32, ecv(inst, ids[t]), cap->min, cap->max));
		if (rc)
			return rc;
		/* the vendor handler only notes values that changed */
		inst->client_set_ctrls |= flag[t];
	}
	return 0;
}

static int msm_vidc_std_apply_rc(struct msm_vidc_inst *inst)
{
	int rc = 0;

	if (ec_set(inst, EC_BIT(STD_EC_RC_MODE)) || inst->std.rc_ext_set) {
		/* the vendor mode, if set, takes BITRATE_MODE's place */
		s32 mode = inst->std.rc_ext ?: msm_vidc_std_rc_to_vendor(
			ecv(inst, STD_EC_RC_MODE));

		if (inst->rc_type == RATE_CONTROL_OFF) {
			s_vpr_h(inst->sid, "std: rate control off, mode ignored\n");
		} else {
			rc = msm_vidc_std_vendor_set(inst,
				V4L2_CID_MPEG_VIDEO_BITRATE_MODE, mode);
			if (rc)
				return rc;
		}
	}
	if (ec_set(inst, EC_BIT(STD_EC_QUALITY)))
		rc = msm_vidc_std_vendor_set(inst,
			V4L2_CID_MPEG_VIDC_COMPRESSION_QUALITY,
			ecv(inst, STD_EC_QUALITY));
	return rc;
}

/*
 * GOP_SIZE is the key frame distance in the standard API (0: no automatic
 * key frames, 1: all intra) but the number of P frames between I frames
 * here, each P frame followed by the B frames (0: all intra).
 */
static s32 msm_vidc_std_gop_to_vendor(s32 n, s32 b)
{
	if (!n)
		return MSM_VIDC_STD_GOP_MAX;
	if (n == 1)
		return 0;
	return max_t(s32, (n - 1) / (b + 1), 1);
}

static s32 msm_vidc_std_gop_from_vendor(s32 p, s32 b)
{
	if (p >= MSM_VIDC_STD_GOP_MAX)
		return 0;
	return p * (b + 1) + 1;
}

static int msm_vidc_std_apply_gop(struct msm_vidc_inst *inst)
{
	s32 b = get_ctrl(inst, V4L2_CID_MPEG_VIDEO_B_FRAMES)->val;

	return msm_vidc_std_vendor_set(inst, V4L2_CID_MPEG_VIDEO_GOP_SIZE,
		msm_vidc_std_gop_to_vendor(ecv(inst, STD_EC_GOP), b));
}

/*
 * Hierarchical P coding. H.264 takes the standard enable + layer count,
 * HEVC the shared HEVC_HIER_CODING_LAYER control; both end in the vendor
 * layer count, whose maximum (fixed at start) is raised to it. Layer bit
 * rates are absolute in the standard API but cumulative percentages of
 * the total in the vendor one; the total becomes the session bit rate.
 */
static int msm_vidc_std_apply_hier(struct msm_vidc_inst *inst, bool running)
{
	u32 codec = get_v4l2_codec(inst);
	int base, i, n, rc = 0;
	u64 sum = 0, cum = 0;
	struct v4l2_ctrl *max_layer;
	s32 pct, prev = 0;

	if (codec == V4L2_PIX_FMT_H264 &&
	    ec_set(inst, EC_BIT(STD_EC_H264_HIER) |
			 EC_BIT(STD_EC_H264_HIER_LAYERS))) {
		n = ecv(inst, STD_EC_H264_HIER) ?
			ecv(inst, STD_EC_H264_HIER_LAYERS) : 0;
		rc = msm_vidc_std_vendor_set(inst,
			V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_LAYER, n);
		if (rc)
			return rc;
	}
	if (codec != V4L2_PIX_FMT_H264 && codec != V4L2_PIX_FMT_HEVC)
		return 0;

	n = get_ctrl(inst, V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_LAYER)->val;
	if (!n || running)
		return 0;
	max_layer = get_ctrl(inst,
		V4L2_CID_MPEG_VIDC_VIDEO_HEVC_MAX_HIER_CODING_LAYER);
	if (max_layer->val < n) {
		rc = msm_vidc_std_vendor_set(inst,
			V4L2_CID_MPEG_VIDC_VIDEO_HEVC_MAX_HIER_CODING_LAYER, n);
		if (rc)
			return rc;
	}

	base = codec == V4L2_PIX_FMT_H264 ? STD_EC_H264_L0_BR :
		STD_EC_HEVC_L0_BR;
	if (n > MSM_VIDC_STD_MAX_LAYERS ||
	    !ec_set(inst, EC_RANGE(base, MSM_VIDC_STD_MAX_LAYERS)))
		return 0;
	for (i = 0; i < n; i++) {
		if (ecv(inst, base + i) <= 0) {
			s_vpr_e(inst->sid,
				"std: layer %d has no bit rate, layer rates ignored\n",
				i);
			return 0;
		}
		sum += ecv(inst, base + i);
	}
	for (i = 0; i < n; i++) {
		cum += ecv(inst, base + i);
		pct = i == n - 1 ? 100 : (s32)div64_u64(cum * 100, sum);
		pct = clamp_t(s32, pct, prev + 1, 100);
		prev = pct;
		rc = msm_vidc_std_vendor_set(inst,
			V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_L0_BR + i, pct);
		if (rc)
			return rc;
	}
	return msm_vidc_std_vendor_set(inst, V4L2_CID_MPEG_VIDEO_BITRATE,
		(s32)min_t(u64, sum, MSM_VIDC_STD_MAX_BITRATE));
}

static int msm_vidc_std_apply_ltr(struct msm_vidc_inst *inst)
{
	if (!ec_set(inst, EC_BIT(STD_EC_LTR_COUNT)))
		return 0;
	return msm_vidc_std_vendor_set(inst, V4L2_CID_MPEG_VIDC_VIDEO_LTRCOUNT,
		min_t(s32, ecv(inst, STD_EC_LTR_COUNT),
		      inst->capability.cap[CAP_LTR_COUNT].max));
}

/*
 * Mark the next frame as long-term reference ecv(LTR_INDEX) or make it use
 * the long-term references in the ecv(USE_LTR) mask. Sent at once, so it
 * reaches the firmware before the next frame the client queues; held while
 * the session is not running and sent before the first frame then.
 */
static int msm_vidc_std_ltr_frame(struct msm_vidc_inst *inst, int i)
{
	bool use = i == STD_EC_USE_LTR;
	u32 id = use ? V4L2_CID_MPEG_VIDC_VIDEO_USELTRFRAME :
		V4L2_CID_MPEG_VIDC_VIDEO_MARKLTRFRAME;
	bool *pending = use ? &inst->std.ltr_use_pending :
		&inst->std.ltr_mark_pending;

	if (inst->state != MSM_VIDC_START_DONE) {
		*pending = true;
		return 0;
	}
	*pending = false;
	/* every write counts, also of the same index: bypass the cache */
	update_ctrl(get_ctrl(inst, id), ecv(inst, i), inst->sid);
	return use ? msm_venc_set_ltr_useframe(inst) :
		msm_venc_set_ltr_markframe(inst);
}

/*
 * Intra refresh period: RANDOM is the vendor random refresh, which takes
 * the period itself; CYCLIC refreshes enough macroblocks per frame to
 * cover the frame in that many frames. The firmware refreshes only with
 * CBR rate control.
 */
static int msm_vidc_std_apply_ir(struct msm_vidc_inst *inst)
{
	struct v4l2_pix_format_mplane *pix =
		&inst->fmts[OUTPUT_PORT].v4l2_fmt.fmt.pix_mp;
	s32 p = ecv(inst, STD_EC_IR_PERIOD);
	int rc;

	if (!ec_set(inst, EC_BIT(STD_EC_IR_PERIOD) | EC_BIT(STD_EC_IR_TYPE)))
		return 0;
	if (p && ecv(inst, STD_EC_IR_TYPE) ==
		 V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD_TYPE_RANDOM)
		return msm_vidc_std_vendor_set(inst,
			V4L2_CID_MPEG_VIDC_VIDEO_INTRA_REFRESH_RANDOM, p);
	rc = msm_vidc_std_vendor_set(inst,
		V4L2_CID_MPEG_VIDC_VIDEO_INTRA_REFRESH_RANDOM, 0);
	if (rc || !p)
		return rc;
	return msm_vidc_std_vendor_set(inst,
		V4L2_CID_MPEG_VIDEO_CYCLIC_INTRA_REFRESH_MB,
		DIV_ROUND_UP(NUM_MBS_PER_FRAME(pix->height, pix->width), p));
}

/*
 * The format's colorimetry goes into the VUI (ISO/IEC 23001-8 code points)
 * through the vendor colour controls; DEFAULT leaves the VUI as it is.
 */
static int msm_vidc_std_apply_color(struct msm_vidc_inst *inst)
{
	struct msm_vidc_std *std = &inst->std;
	u32 cs = std->colorspace, xfer, enc, quant;
	s32 prim, tr, mat;
	int rc;

	if (cs == V4L2_COLORSPACE_DEFAULT)
		return 0;
	xfer = std->xfer_func ?: V4L2_MAP_XFER_FUNC_DEFAULT(cs);
	enc = std->ycbcr_enc ?: V4L2_MAP_YCBCR_ENC_DEFAULT(cs);
	quant = std->quantization ?:
		V4L2_MAP_QUANTIZATION_DEFAULT(false, cs, enc);

	switch (cs) {
	case V4L2_COLORSPACE_REC709:
	case V4L2_COLORSPACE_SRGB:
	case V4L2_COLORSPACE_JPEG:
		prim = MSM_VIDC_BT709_5;
		break;
	case V4L2_COLORSPACE_SMPTE170M:
		prim = MSM_VIDC_BT601_6_525;
		break;
	case V4L2_COLORSPACE_470_SYSTEM_M:
		prim = MSM_VIDC_BT470_6_M;
		break;
	case V4L2_COLORSPACE_470_SYSTEM_BG:
		prim = MSM_VIDC_BT601_6_625;
		break;
	case V4L2_COLORSPACE_SMPTE240M:
		prim = MSM_VIDC_SMPTE_240M;
		break;
	case V4L2_COLORSPACE_BT2020:
		prim = MSM_VIDC_BT2020;
		break;
	default:
		prim = MSM_VIDC_UNSPECIFIED;
		break;
	}

	switch (xfer) {
	case V4L2_XFER_FUNC_709:
		/* BT.601 systems use the same curve under their own code */
		tr = cs == V4L2_COLORSPACE_SMPTE170M ||
			cs == V4L2_COLORSPACE_470_SYSTEM_BG ?
			MSM_VIDC_TRANSFER_601_6_625 : MSM_VIDC_TRANSFER_BT709_5;
		break;
	case V4L2_XFER_FUNC_SRGB:
		tr = MSM_VIDC_TRANSFER_SRGB;
		break;
	case V4L2_XFER_FUNC_SMPTE240M:
		tr = MSM_VIDC_TRANSFER_SMPTE_240M;
		break;
	case V4L2_XFER_FUNC_NONE:
		tr = MSM_VIDC_TRANSFER_LINEAR;
		break;
	case V4L2_XFER_FUNC_SMPTE2084:
		tr = MSM_VIDC_TRANSFER_SMPTE_ST2084;
		break;
	default:
		tr = MSM_VIDC_TRANSFER_UNSPECIFIED;
		break;
	}

	switch (enc) {
	case V4L2_YCBCR_ENC_601:
	case V4L2_YCBCR_ENC_XV601:
		mat = cs == V4L2_COLORSPACE_470_SYSTEM_BG ?
			MSM_VIDC_MATRIX_601_6_625 : MSM_VIDC_MATRIX_601_6_525;
		break;
	case V4L2_YCBCR_ENC_709:
	case V4L2_YCBCR_ENC_XV709:
		mat = MSM_VIDC_MATRIX_BT_709_5;
		break;
	case V4L2_YCBCR_ENC_BT2020:
		mat = MSM_VIDC_MATRIX_BT_2020;
		break;
	case V4L2_YCBCR_ENC_BT2020_CONST_LUM:
		mat = MSM_VIDC_MATRIX_BT_2020_CONST;
		break;
	case V4L2_YCBCR_ENC_SMPTE240M:
		mat = MSM_VIDC_MATRIX_SMPTE_240M;
		break;
	default:
		mat = MSM_VIDC_MATRIX_UNSPECIFIED;
		break;
	}

	rc = msm_vidc_std_vendor_set(inst, V4L2_CID_MPEG_VIDC_VIDEO_COLOR_SPACE,
		prim);
	rc = rc ?: msm_vidc_std_vendor_set(inst,
		V4L2_CID_MPEG_VIDC_VIDEO_TRANSFER_CHARS, tr);
	rc = rc ?: msm_vidc_std_vendor_set(inst,
		V4L2_CID_MPEG_VIDC_VIDEO_MATRIX_COEFFS, mat);
	rc = rc ?: msm_vidc_std_vendor_set(inst,
		V4L2_CID_MPEG_VIDC_VIDEO_FULL_RANGE,
		quant == V4L2_QUANTIZATION_FULL_RANGE);
	/* the vendor handler only notes a range that changed */
	if (!rc)
		inst->full_range = quant == V4L2_QUANTIZATION_FULL_RANGE;
	return rc;
}

static void msm_vidc_std_hdr10(struct msm_vidc_inst *inst,
		struct v4l2_ctrl *ctrl, int i)
{
	struct msm_vidc_mastering_display_colour_sei_payload *md =
		&inst->hdr10_sei_params.disp_color_sei;
	struct msm_vidc_content_light_level_sei_payload *cll =
		&inst->hdr10_sei_params.cll_sei;
	int c;

	if (i == STD_EC_HDR10_CLL) {
		const struct v4l2_ctrl_hdr10_cll_info *p =
			ctrl->p_new.p_hdr10_cll;

		cll->nMaxContentLight = p->max_content_light_level;
		cll->nMaxPicAverageLight = p->max_pic_average_light_level;
	} else {
		const struct v4l2_ctrl_hdr10_mastering_display *p =
			ctrl->p_new.p_hdr10_mastering;

		/* both list the primaries as G, B, R, as the SEI does */
		for (c = 0; c < 3; c++) {
			md->nDisplayPrimariesX[c] = p->display_primaries_x[c];
			md->nDisplayPrimariesY[c] = p->display_primaries_y[c];
		}
		md->nWhitePointX = p->white_point_x;
		md->nWhitePointY = p->white_point_y;
		md->nMaxDisplayMasteringLuminance =
			p->max_display_mastering_luminance;
		md->nMinDisplayMasteringLuminance =
			p->min_display_mastering_luminance;
	}
	inst->hdr10_sei_enabled = true;
}

/* apply what standard control i feeds into; running: the session runs */
static int msm_vidc_std_apply(struct msm_vidc_inst *inst, int i, bool running)
{
	switch (i) {
	case STD_EC_GOP:
		return msm_vidc_std_apply_gop(inst);
	case STD_EC_RC_MODE:
		return running ? -EBUSY : msm_vidc_std_apply_rc(inst);
	case STD_EC_QUALITY:
		return msm_vidc_std_apply_rc(inst);
	case STD_EC_H264_MIN_QP ... STD_EC_VPX_MAX_QP:
		return msm_vidc_std_apply_qp_range(inst);
	case STD_EC_H264_I_QP ... STD_EC_VPX_P_QP:
		return msm_vidc_std_apply_frame_qp(inst);
	case STD_EC_H264_HIER_LAYERS:
		return msm_vidc_std_apply_hier(inst, running);
	case STD_EC_H264_HIER:
	case STD_EC_H264_HIER_TYPE:
	case STD_EC_H264_L0_BR ... STD_EC_HEVC_L0_BR +
				MSM_VIDC_STD_MAX_LAYERS - 1:
		return running ? -EBUSY : msm_vidc_std_apply_hier(inst, false);
	case STD_EC_LTR_COUNT:
		return running ? -EBUSY : msm_vidc_std_apply_ltr(inst);
	case STD_EC_IR_PERIOD:
	case STD_EC_IR_TYPE:
		return running ? -EBUSY : msm_vidc_std_apply_ir(inst);
	default:
		return 0;
	}
}

/*
 * ROI QP offsets (V4L2_CID_MPEG_VIDC_VIDEO_ROI_RECTS): kept for the next
 * raw frame, which carries them to the firmware as ROI metadata (the
 * firmware reads it only if ROI was on when the session started).
 */
static int msm_vidc_std_roi_set(struct msm_vidc_inst *inst,
		struct v4l2_ctrl *ctrl)
{
	u32 n = ctrl->new_elems;

	if (n % MSM_VIDC_ROI_RECT_WORDS || n > ARRAY_SIZE(inst->std.roi))
		return -EINVAL;
	if (inst->state == MSM_VIDC_START_DONE && !inst->std.roi_on)
		return -EBUSY;	/* ROI is fixed at session start */
	memcpy(inst->std.roi, ctrl->p_new.p_u32, n * sizeof(u32));
	inst->std.roi_words = n;
	inst->std.roi_pending = true;
	if (inst->state != MSM_VIDC_START_DONE)
		inst->std.roi_on = true;
	return 0;
}

/* ROI map grid: 16x16 macroblocks (H.264) or 32x32 CTBs (HEVC) */
static u32 msm_vidc_std_roi_shift(struct msm_vidc_inst *inst)
{
	switch (get_v4l2_codec(inst)) {
	case V4L2_PIX_FMT_H264:
		return 4;
	case V4L2_PIX_FMT_HEVC:
		return 5;
	default:
		return 0;
	}
}

/*
 * Per-frame ROI metadata in the layout the firmware reads (as the vendor
 * encoder writes it): an extradata record of type ROI_QP whose payload
 * points (data[0], from &data[0]) at a 256-byte aligned map of 16-bit
 * entries, one per block, rows padded to 8 blocks; an entry with bit 11
 * set carries a signed 6-bit QP delta in bits 4-9. A zero record ends the
 * list (a frame without offsets gets only that).
 */
static void msm_vidc_std_roi_frame(struct msm_vidc_inst *inst,
		unsigned int idx, struct vidc_frame_data *data)
{
	const struct v4l2_pix_format_mplane *pix =
		&inst->fmts[OUTPUT_PORT].v4l2_fmt.fmt.pix_mp;
	u32 sh = msm_vidc_std_roi_shift(inst), cols, rows, stride, bytes;
	u32 map_off, size, r;
	struct msm_vidc_extradata_header *h;
	struct msm_vidc_roi_deltaqp_payload *pl;
	struct msm_smem *m;
	u16 *map;

	if (!sh || idx >= VIDEO_MAX_FRAME)
		return;
	cols = ALIGN(pix->width, 1 << sh) >> sh;
	rows = ALIGN(pix->height, 1 << sh) >> sh;
	stride = ALIGN(cols, 8);
	bytes = ALIGN(stride * rows * 2, 4);
	/* header + payload, the map at the next 256 bytes, a zero record */
	map_off = 256;
	size = ALIGN(map_off + bytes + 2 * sizeof(*h), SZ_4K);

	if (!inst->std.roi_buf) {
		inst->std.roi_buf = kcalloc(VIDEO_MAX_FRAME,
			sizeof(*inst->std.roi_buf), GFP_KERNEL);
		if (!inst->std.roi_buf)
			return;
	}
	m = &inst->std.roi_buf[idx];
	if (m->dma_buf && m->size < size) {
		msm_comm_smem_free(inst, m);
		memset(m, 0, sizeof(*m));
	}
	if (!m->dma_buf &&
	    (msm_comm_smem_alloc(inst, size, 1, 0, HAL_BUFFER_INPUT, 1, m) ||
	     !m->kvaddr)) {
		s_vpr_e(inst->sid, "%s: %u bytes failed\n", __func__, size);
		if (m->dma_buf)
			msm_comm_smem_free(inst, m);
		memset(m, 0, sizeof(*m));
		return;
	}

	h = m->kvaddr;
	memset(h, 0, sizeof(*h));
	if (inst->std.roi_pending) {
		pl = (void *)h->data;
		map = (u16 *)((u8 *)m->kvaddr + map_off);
		memset(map, 0, bytes + 2 * sizeof(*h));
		for (r = 0; r + MSM_VIDC_ROI_RECT_WORDS <= inst->std.roi_words;
		     r += MSM_VIDC_ROI_RECT_WORDS) {
			const u32 *q = &inst->std.roi[r];
			u32 x0 = q[0] >> sh, y0 = q[1] >> sh, x1, y1, x, y;
			s32 dq = clamp_t(s32, (s32)q[4], -31, 31);

			if (!q[2] || !q[3] || x0 >= cols || y0 >= rows)
				continue;
			x1 = min_t(u32, (q[0] + q[2] - 1) >> sh, cols - 1);
			y1 = min_t(u32, (q[1] + q[3] - 1) >> sh, rows - 1);
			for (y = y0; y <= y1; y++)
				for (x = x0; x <= x1; x++)
					map[y * stride + x] = BIT(11) |
						((dq & 0x3F) << 4);
		}
		pl->b_roi_info = 1;
		pl->mbi_info_size = bytes;
		pl->data[0] = map_off - ((u8 *)pl->data - (u8 *)h);
		h->version = 0x00000101;
		h->port_index = 0;
		h->type = MSM_VIDC_EXTRADATA_ROI_QP;
		/* sizes as the vendor encoder computes them */
		h->data_size = ALIGN(sizeof(*pl), 256) + bytes;
		h->size = ALIGN(sizeof(*h) + h->data_size, 4);
		inst->std.roi_pending = false;
	}
	data->extradata_addr = m->device_addr;
	data->extradata_size = m->size;
	data->flags |= HAL_BUFFERFLAG_EXTRADATA;
}

static int msm_vidc_std_ec_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct msm_vidc_inst *inst =
		container_of(ctrl->handler, struct msm_vidc_inst, std.enc_hdl);
	u64 old_set;
	int i, rc;

	if (ctrl == inst->std.roi_ctrl)
		return msm_vidc_std_roi_set(inst, ctrl);
	if (ctrl == inst->std.rc_ext_ctrl) {
		s32 old = inst->std.rc_ext;
		bool old_set = inst->std.rc_ext_set;

		if (inst->state == MSM_VIDC_START_DONE)
			return -EBUSY;	/* fixed for the session */
		inst->std.rc_ext = ctrl->val;
		inst->std.rc_ext_set = true;
		rc = msm_vidc_std_apply_rc(inst);
		if (rc) {
			inst->std.rc_ext = old;
			inst->std.rc_ext_set = old_set;
		}
		return rc;
	}
	for (i = 0; i < MSM_VIDC_STD_EC_NUM; i++)
		if (inst->std.ec[i] == ctrl)
			break;
	if (i == MSM_VIDC_STD_EC_NUM)
		return -EINVAL;
	s_vpr_h(inst->sid, "std: ctrl %s = %d\n", ctrl->name, ctrl->val);

	switch (i) {
	case STD_EC_HEADER_MODE:
		inst->std.enc_header_mode = ctrl->val;
		break;
	case STD_EC_MB_RC:	/* the firmware rate control is per MB */
	case STD_EC_PEAK:	/* VBR derives its peak rate itself */
		break;
	case STD_EC_HDR10_CLL:
	case STD_EC_HDR10_MDCV:
		msm_vidc_std_hdr10(inst, ctrl, i);
		break;
	default:
		break;
	}

	old_set = inst->std.ec_set;
	inst->std.ec_set |= EC_BIT(i);
	inst->std.ec_busy = ctrl;
	if (i == STD_EC_LTR_INDEX || i == STD_EC_USE_LTR)
		rc = msm_vidc_std_ltr_frame(inst, i);
	else if (i == STD_EC_RC_MODE || i == STD_EC_QUALITY)
		/* needs no capabilities; S_FMT sizes CQ (image) sessions */
		rc = msm_vidc_std_apply(inst, i,
			inst->state == MSM_VIDC_START_DONE);
	else if (inst->state >= MSM_VIDC_OPEN_DONE)
		/* the codec is known: check and apply now */
		rc = msm_vidc_std_apply(inst, i,
			inst->state == MSM_VIDC_START_DONE);
	else
		rc = 0;	/* applied at session start */
	inst->std.ec_busy = NULL;
	if (rc)
		inst->std.ec_set = old_set;
	return rc;
}

static const struct v4l2_ctrl_ops msm_vidc_std_ec_ops = {
	.s_ctrl = msm_vidc_std_ec_s_ctrl,
};

static struct msm_vidc_capability *msm_vidc_std_core_caps(
		struct msm_vidc_inst *inst, u32 fourcc)
{
	struct msm_vidc_core *core = inst->core;
	int i;

	for (i = 0; core->capabilities && i < core->resources.codecs_count;
	     i++)
		if (core->capabilities[i].codec ==
				get_hal_codec(fourcc, inst->sid) &&
		    core->capabilities[i].domain ==
				get_hal_domain(MSM_VIDC_ENCODER, inst->sid))
			return &core->capabilities[i];
	return NULL;
}

static int msm_vidc_std_enc_ctrls_init(struct msm_vidc_inst *inst)
{
	struct v4l2_ctrl_handler *hdl = &inst->std.enc_hdl;
	struct msm_vidc_capability *cap =
		msm_vidc_std_core_caps(inst, V4L2_PIX_FMT_H264);
	s64 ltr = cap ? cap->cap[CAP_LTR_COUNT].max : 0;
	int i, rc;

	rc = v4l2_ctrl_handler_init(hdl, MSM_VIDC_STD_EC_NUM + 8);
	if (rc)
		return rc;

	for (i = 0; i < MSM_VIDC_STD_EC_NUM; i++) {
		const struct msm_vidc_std_ec_desc *d =
			&msm_vidc_std_ec_descs[i];
		s64 max = d->max;
		struct v4l2_ctrl *c;

		if (i == STD_EC_LTR_COUNT)
			max = ltr;
		else if (i == STD_EC_LTR_INDEX)
			max = ltr ? ltr - 1 : 0;
		else if (i == STD_EC_USE_LTR)	/* a bitmask: max >= 1 */
			max = ltr ? (1 << ltr) - 1 : 1;

		switch (d->kind) {
		case STD_EC_MENU:
			c = v4l2_ctrl_new_std_menu(hdl, &msm_vidc_std_ec_ops,
				d->id, max, d->skip, d->def);
			break;
		case STD_EC_COMPOUND:
			c = v4l2_ctrl_new_std_compound(hdl,
				&msm_vidc_std_ec_ops, d->id,
				v4l2_ctrl_ptr_create(NULL),
				v4l2_ctrl_ptr_create(NULL),
				v4l2_ctrl_ptr_create(NULL));
			break;
		default:
			c = v4l2_ctrl_new_std(hdl, &msm_vidc_std_ec_ops,
				d->id, d->min, max,
				i == STD_EC_USE_LTR ? 0 : 1, d->def);
			break;
		}
		if (!c) {
			/*
			 * Leave it out (the vendor control of that ID, if any,
			 * stays visible): one control must not cost the node.
			 */
			s_vpr_e(inst->sid, "%s: ctrl %#x: %d, skipped\n",
				__func__, d->id, hdl->error);
			hdl->error = 0;
			continue;
		}
		/*
		 * Every write counts: LTR requests are per frame, and a value
		 * equal to the default still has to replace the vendor one.
		 */
		c->flags |= V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
		inst->std.ec[i] = c;
	}

	{
		static const struct v4l2_ctrl_config roi = {
			.ops = &msm_vidc_std_ec_ops,
			.id = V4L2_CID_MPEG_VIDC_VIDEO_ROI_RECTS,
			.name = "ROI QP Offset Rects",
			.type = V4L2_CTRL_TYPE_U32,
			.min = 0,
			.max = U32_MAX,
			.step = 1,
			.def = 0,
			.dims = { MSM_VIDC_ROI_MAX_RECTS *
				  MSM_VIDC_ROI_RECT_WORDS },
			.flags = V4L2_CTRL_FLAG_DYNAMIC_ARRAY |
				 V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
		};

		static const struct v4l2_ctrl_config rc_ext = {
			.ops = &msm_vidc_std_ec_ops,
			.id = V4L2_CID_MPEG_VIDC_VIDEO_RC_MODE_EXT,
			.name = "Vendor Rate Control Mode",
			.type = V4L2_CTRL_TYPE_INTEGER,
			.min = 0,
			.max = MSM_VIDC_VENDOR_RC_CQ,
			.step = 1,
			.def = 0,
			.flags = V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
		};

		inst->std.roi_ctrl = v4l2_ctrl_new_custom(hdl, &roi, NULL);
		if (!inst->std.roi_ctrl) {
			s_vpr_e(inst->sid, "%s: ROI ctrl: %d, skipped\n",
				__func__, hdl->error);
			hdl->error = 0;
		}
		inst->std.rc_ext_ctrl = v4l2_ctrl_new_custom(hdl, &rc_ext,
			NULL);
		if (!inst->std.rc_ext_ctrl) {
			s_vpr_e(inst->sid, "%s: RC mode ctrl: %d, skipped\n",
				__func__, hdl->error);
			hdl->error = 0;
		}
	}

	/* the vendor controls, minus the ones replaced above */
	rc = v4l2_ctrl_add_handler(hdl, &inst->ctrl_handler, NULL, false);
	if (rc)
		s_vpr_e(inst->sid, "%s: vendor controls: %d\n", __func__, rc);
	return rc;
}

/*
 * After the vendor properties went out: report what the firmware got
 * where the driver adjusted it (B frames and layers reshape the GOP, LTR
 * needs CBR or no rate control).
 */
static void msm_vidc_std_enc_sync(struct msm_vidc_inst *inst)
{
	s32 p = get_ctrl(inst, V4L2_CID_MPEG_VIDEO_GOP_SIZE)->val;
	s32 b = get_ctrl(inst, V4L2_CID_MPEG_VIDEO_B_FRAMES)->val;

	if (inst->std.ec[STD_EC_GOP])
		update_ctrl(inst->std.ec[STD_EC_GOP],
			msm_vidc_std_gop_from_vendor(p, b), inst->sid);
	if (inst->std.ec[STD_EC_LTR_COUNT])
		update_ctrl(inst->std.ec[STD_EC_LTR_COUNT],
			get_ctrl(inst, V4L2_CID_MPEG_VIDC_VIDEO_LTRCOUNT)->val,
			inst->sid);
}

static struct video_device *msm_vidc_std_vdev(struct msm_vidc_inst *inst)
{
	return &inst->core->vdev_std[inst->session_type].vdev;
}

static int msm_vidc_std_enc_set_ctrl(struct msm_vidc_inst *inst,
		struct v4l2_ext_control *ec)
{
	struct v4l2_ext_controls one = {
		.which = V4L2_CTRL_WHICH_CUR_VAL,
		.count = 1,
		.controls = ec,
	};
	struct v4l2_control c = { .id = ec->id, .value = ec->value };
	int rc;

	msm_vidc_std_fix_op_rate(&c);
	ec->value = c.value;

	switch (ec->id) {
	case V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME:
		/* only acted on while running; keep it for the next start */
		if (inst->state != MSM_VIDC_START_DONE)
			inst->std.enc_kf_pending = true;
		break;
	case V4L2_CID_MPEG_VIDC_VIDEO_OPERATING_RATE:
		inst->std.enc_op_rate_set = true;
		break;
	default:
		break;
	}

	rc = v4l2_s_ext_ctrls(NULL, &inst->std.enc_hdl,
			msm_vidc_std_vdev(inst), NULL, &one);
	if (!rc)
		msm_vidc_std_rate_changed(inst, ec->id);
	return rc;
}

/* one control per call, see above; a class or WHICH_* value is kept */
static int msm_vidc_std_enc_ctrls_op(struct msm_vidc_inst *inst,
		struct v4l2_ext_controls *c, int op)
{
	u32 which = c->which, i;
	int rc = 0;

	if (inst->session_type != MSM_VIDC_ENCODER)
		return -ENOTTY;
	if (which == V4L2_CTRL_WHICH_REQUEST_VAL)
		return -EINVAL;
	/* the classes of a batch may differ, each control is its own call */
	if (which != V4L2_CTRL_WHICH_DEF_VAL &&
	    which != V4L2_CTRL_WHICH_MIN_VAL &&
	    which != V4L2_CTRL_WHICH_MAX_VAL)
		which = V4L2_CTRL_WHICH_CUR_VAL;

	for (i = 0; i < c->count; i++) {
		struct v4l2_ext_controls one = {
			.which = which,
			.count = 1,
			.controls = &c->controls[i],
		};

		if (op == 0)
			rc = msm_vidc_std_enc_set_ctrl(inst, &c->controls[i]);
		else if (op == 1)
			rc = v4l2_try_ext_ctrls(&inst->std.enc_hdl,
				msm_vidc_std_vdev(inst), NULL, &one);
		else
			rc = v4l2_g_ext_ctrls(&inst->std.enc_hdl,
				msm_vidc_std_vdev(inst), NULL, &one);
		if (rc) {
			if (op == 0)
				s_vpr_e(inst->sid, "std: ctrl %#x = %d failed: %d\n",
					c->controls[i].id, c->controls[i].value,
					rc);
			c->error_idx = i;
			return rc;
		}
	}
	return 0;
}

int msm_vidc_std_s_ext_ctrls(struct msm_vidc_inst *inst,
		struct v4l2_ext_controls *c)
{
	return msm_vidc_std_enc_ctrls_op(inst, c, 0);
}

int msm_vidc_std_try_ext_ctrls(struct msm_vidc_inst *inst,
		struct v4l2_ext_controls *c)
{
	return msm_vidc_std_enc_ctrls_op(inst, c, 1);
}

int msm_vidc_std_g_ext_ctrls(struct msm_vidc_inst *inst,
		struct v4l2_ext_controls *c)
{
	/* decoder: the HDR10 metadata controls and the vendor ones */
	if (inst->session_type == MSM_VIDC_DECODER)
		return v4l2_g_ext_ctrls(&inst->ctrl_handler,
			msm_vidc_std_vdev(inst), NULL, c);
	return msm_vidc_std_enc_ctrls_op(inst, c, 2);
}

int msm_vidc_std_s_ctrl(struct msm_vidc_inst *inst, struct v4l2_control *c)
{
	struct v4l2_ext_control ec = { .id = c->id, .value = c->value };
	int rc;

	if (inst->session_type != MSM_VIDC_ENCODER)
		return -ENOTTY;
	rc = msm_vidc_std_enc_set_ctrl(inst, &ec);
	if (!rc)
		c->value = ec.value;
	return rc;
}

int msm_vidc_std_g_ctrl(struct msm_vidc_inst *inst, struct v4l2_control *c)
{
	if (inst->session_type != MSM_VIDC_ENCODER)
		return -ENOTTY;
	return v4l2_g_ctrl(&inst->std.enc_hdl, c);
}

/* standard QUERYCTRL/QUERYMENU: names, flags and menu holes as usual */
static struct v4l2_ctrl_handler *msm_vidc_std_hdl(struct msm_vidc_inst *inst)
{
	return inst->session_type == MSM_VIDC_ENCODER ? &inst->std.enc_hdl :
		&inst->ctrl_handler;
}

int msm_vidc_std_queryctrl(struct msm_vidc_inst *inst,
		struct v4l2_queryctrl *qc)
{
	return v4l2_queryctrl(msm_vidc_std_hdl(inst), qc);
}

int msm_vidc_std_query_ext_ctrl(struct msm_vidc_inst *inst,
		struct v4l2_query_ext_ctrl *qc)
{
	return v4l2_query_ext_ctrl(msm_vidc_std_hdl(inst), qc);
}

int msm_vidc_std_querymenu(struct msm_vidc_inst *inst,
		struct v4l2_querymenu *qm)
{
	return v4l2_querymenu(msm_vidc_std_hdl(inst), qm);
}

/*
 * Frame rate (S_PARM on either queue; clients use OUTPUT). It drives the
 * firmware rate control through the frame rate control, and - since
 * standard clients have no operating rate control - also the operating rate
 * that clock, bus and DCVS votes follow, as the vendor encoder client sets
 * it to the stream rate. A client that sets the operating rate itself keeps
 * its value. Rates outside the hardware range are clamped, not refused:
 * clients derive them from timestamps.
 */
static void msm_vidc_std_timeperframe(struct msm_vidc_inst *inst,
		struct v4l2_fract *tpf)
{
	u32 q16 = inst->clk_data.frame_rate;

	if (!(q16 & 0xffff)) {
		tpf->numerator = 1;
		tpf->denominator = q16 >> 16;
	} else {
		tpf->numerator = 1 << 16;
		tpf->denominator = q16;
	}
}

static struct v4l2_fract *msm_vidc_std_parm_tpf(struct v4l2_streamparm *a)
{
	if (a->type == INPUT_MPLANE) {
		a->parm.output.capability = V4L2_CAP_TIMEPERFRAME;
		return &a->parm.output.timeperframe;
	}
	if (a->type == OUTPUT_MPLANE) {
		a->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
		return &a->parm.capture.timeperframe;
	}
	return NULL;
}

int msm_vidc_std_g_parm(struct msm_vidc_inst *inst, struct v4l2_streamparm *a)
{
	struct v4l2_fract *tpf;

	if (inst->session_type != MSM_VIDC_ENCODER)
		return -ENOTTY;
	tpf = msm_vidc_std_parm_tpf(a);
	if (!tpf)
		return -EINVAL;
	msm_vidc_std_timeperframe(inst, tpf);
	return 0;
}

int msm_vidc_std_s_parm(struct msm_vidc_inst *inst, struct v4l2_streamparm *a)
{
	struct v4l2_ctrl *ctrl;
	struct v4l2_fract *tpf;
	u64 q16, max;
	int rc;

	if (inst->session_type != MSM_VIDC_ENCODER)
		return -ENOTTY;
	tpf = msm_vidc_std_parm_tpf(a);
	if (!tpf)
		return -EINVAL;
	if (!tpf->numerator || !tpf->denominator)
		goto out;

	max = inst->capability.cap[CAP_FRAMERATE].max ?: MAXIMUM_FPS;
	q16 = div_u64((u64)tpf->denominator << 16, tpf->numerator);
	q16 = clamp_t(u64, q16, (u64)MINIMUM_FPS << 16, max << 16);

	ctrl = get_ctrl(inst, V4L2_CID_MPEG_VIDC_VIDEO_FRAME_RATE);
	rc = v4l2_ctrl_s_ctrl(ctrl, (s32)q16);
	if (rc) {
		s_vpr_e(inst->sid, "%s: frame rate %#llx: %d\n", __func__,
			q16, rc);
		return rc;
	}
	if (!inst->std.enc_op_rate_set) {
		ctrl = get_ctrl(inst, V4L2_CID_MPEG_VIDC_VIDEO_OPERATING_RATE);
		/* never below the control minimum (the default 30 fps vote) */
		v4l2_ctrl_s_ctrl(ctrl, max_t(s32, (s32)q16, ctrl->minimum));
	}
	if (inst->state == MSM_VIDC_START_DONE)
		msm_comm_scale_clocks_and_bus(inst, 1);
out:
	msm_vidc_std_timeperframe(inst, tpf);
	return 0;
}

int msm_vidc_std_try_encoder_cmd(struct msm_vidc_inst *inst,
		struct v4l2_encoder_cmd *enc)
{
	if (inst->session_type != MSM_VIDC_ENCODER)
		return -ENOTTY;

	switch (enc->cmd) {
	case V4L2_ENC_CMD_STOP:
	case V4L2_ENC_CMD_START:
		break;
	default:
		return -EINVAL;
	}
	enc->flags = 0;
	memset(enc->raw.data, 0, sizeof(enc->raw.data));
	return 0;
}

/*
 * Drain (dev-encoder.rst): STOP queues the driver's EOS buffer; the firmware
 * returns everything pending and then an empty CAPTURE buffer with its EOS
 * flag, which goes out with V4L2_BUF_FLAG_LAST. START resumes on the same
 * session.
 */
int msm_vidc_std_encoder_cmd(struct msm_vidc_inst *inst,
		struct v4l2_encoder_cmd *enc)
{
	struct buf_queue *q = capture_q(inst);
	int rc;

	rc = msm_vidc_std_try_encoder_cmd(inst, enc);
	if (rc)
		return rc;

	if (enc->cmd == V4L2_ENC_CMD_START) {
		mutex_lock(&q->lock);
		vb2_clear_last_buffer_dequeued(&q->vb2_bufq);
		mutex_unlock(&q->lock);
		return 0;
	}

	/* nothing is in flight: drained already */
	if (inst->state != MSM_VIDC_START_DONE ||
	    !inst->bufq[INPUT_PORT].vb2_bufq.streaming ||
	    !q->vb2_bufq.streaming) {
		s_vpr_h(inst->sid, "%s: stop while idle, drained\n", __func__);
		mutex_lock(&q->lock);
		q->vb2_bufq.last_buffer_dequeued = true;
		wake_up_all(&q->vb2_bufq.done_wq);
		mutex_unlock(&q->lock);
		return 0;
	}

	return msm_vidc_comm_cmd(inst, (union msm_v4l2_cmd *)enc);
}

/*
 * vb2's minimum OUTPUT plane size: the NV12 footprint the firmware reads
 * (the sizeimage G_FMT reports), not the vendor buffer size, which some
 * clients' allocations don't cover.
 */
void msm_vidc_std_queue_sizes(struct msm_vidc_inst *inst,
		enum v4l2_buf_type type, unsigned int sizes[])
{
	struct v4l2_pix_format_mplane *pix =
		&inst->fmts[INPUT_PORT].v4l2_fmt.fmt.pix_mp;

	if (inst->session_type != MSM_VIDC_ENCODER || type != INPUT_MPLANE ||
	    pix->pixelformat != V4L2_PIX_FMT_NV12)
		return;
	sizes[0] = VENUS_Y_STRIDE(COLOR_FMT_NV12, pix->width) *
		VENUS_Y_SCANLINES(COLOR_FMT_NV12, pix->height) * 3 / 2;
}

/*
 * Encoder session start: called right before the vendor properties are
 * sent, so every standard control that depends on the codec, the format or
 * on other controls is resolved into the vendor controls here.
 */
int msm_vidc_std_enc_prepare(struct msm_vidc_inst *inst)
{
	static int (* const apply[])(struct msm_vidc_inst *inst) = {
		msm_vidc_std_apply_rc,
		msm_vidc_std_apply_qp_range,
		msm_vidc_std_apply_frame_qp,
		msm_vidc_std_apply_gop,
		msm_vidc_std_apply_ltr,
		msm_vidc_std_apply_ir,
		msm_vidc_std_apply_color,
	};
	int i;

	inst->std.enc_fresh = true;
	/* ROI metadata on the raw frames, see msm_vidc_std_roi_frame() */
	if (inst->std.roi_on && msm_vidc_std_roi_shift(inst))
		inst->prop.extradata_ctrls |= EXTRADATA_ENC_INPUT_ROI;
	else
		inst->prop.extradata_ctrls &= ~EXTRADATA_ENC_INPUT_ROI;
	/*
	 * Each was checked when it was set, if the session was open by then;
	 * a value the firmware refuses now is left out, not the session.
	 */
	for (i = 0; i < ARRAY_SIZE(apply); i++)
		apply[i](inst);
	msm_vidc_std_apply_hier(inst, false);
	return 0;
}

/*
 * Send a key frame request held back while the session was not running.
 * A session that has just been started begins with a key frame anyway; a
 * request sent before its first frame is not consumed by that frame on
 * every codec (VP8 then makes the second frame a key frame too), so it is
 * dropped. After a flush the session keeps running and the request is
 * sent before the deferred frames go out.
 */
void msm_vidc_std_streamon(struct msm_vidc_inst *inst, enum v4l2_buf_type type)
{
	if (inst->session_type != MSM_VIDC_ENCODER ||
	    inst->state != MSM_VIDC_START_DONE)
		return;
	if (inst->std.enc_fresh) {
		inst->std.enc_fresh = false;
		inst->std.enc_kf_pending = false;
		msm_vidc_std_enc_sync(inst);
	}
	/* LTR requests made before the start go with the first frame */
	if (inst->std.ltr_mark_pending)
		msm_vidc_std_ltr_frame(inst, STD_EC_LTR_INDEX);
	if (inst->std.ltr_use_pending)
		msm_vidc_std_ltr_frame(inst, STD_EC_USE_LTR);
	if (!inst->std.enc_kf_pending)
		return;
	inst->std.enc_kf_pending = false;
	if (msm_venc_set_request_keyframe(inst))
		s_vpr_e(inst->sid, "%s: key frame request failed\n", __func__);
}

/*
 * Encoder OUTPUT buffer as the firmware sees it: the dma-buf is mapped from
 * its start and the client's data_offset (where the picture starts, e.g. a
 * gralloc buffer's luma offset) goes in the HFI offset. bytesused counts
 * from the start of the plane, filled_len from the offset. alloc_len is the
 * whole dma-buf: the client's plane length only covers the NV12 footprint.
 */
void msm_vidc_std_frame_data(struct msm_vidc_inst *inst,
		struct msm_vidc_buffer *mbuf, struct vidc_frame_data *data)
{
	struct vb2_buffer *vb = &mbuf->vvb.vb2_buf;
	struct dma_buf *dbuf = mbuf->smem[0].dma_buf;
	u32 off = vb->planes[0].data_offset;

	if (inst->session_type != MSM_VIDC_ENCODER || vb->type != INPUT_MPLANE)
		return;
	data->offset = off;
	data->filled_len = vb->planes[0].bytesused > off ?
		vb->planes[0].bytesused - off : 0;
	if (dbuf && dbuf->size > data->alloc_len)
		data->alloc_len = dbuf->size;
	if (inst->std.roi_on)
		msm_vidc_std_roi_frame(inst, vb->index, data);
}
