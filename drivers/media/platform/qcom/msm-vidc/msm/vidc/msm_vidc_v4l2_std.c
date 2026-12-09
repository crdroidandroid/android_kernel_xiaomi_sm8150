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

#include <linux/jiffies.h>
#include <media/v4l2-event.h>
#include <media/videobuf2-v4l2.h>

#include "msm_vidc_internal.h"
#include "msm_vidc_common.h"
#include "msm_vidc_debug.h"
#include "msm_vidc_buffer_calculations.h"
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

static int msm_vidc_std_vdec_init(struct msm_vidc_inst *inst)
{
	inst->prop.extradata_ctrls = EXTRADATA_NONE;
	msm_vidc_std_set_capture_fourcc(inst, V4L2_PIX_FMT_NV12);

	return msm_vdec_update_stream_output_mode(inst);
}

int msm_vidc_std_open(struct msm_vidc_inst *inst)
{
	int port;

	inst->std_api = true;
	init_completion(&inst->std.flush_done);

	for (port = INPUT_PORT; port < MAX_PORT_NUM; port++) {
		struct vb2_queue *q = &inst->bufq[port].vb2_bufq;

		q->io_modes = VB2_DMABUF;
		q->mem_ops = &msm_vidc_std_mem_ops;
	}

	if (inst->session_type == MSM_VIDC_DECODER)
		return msm_vidc_std_vdec_init(inst);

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

int msm_vidc_std_g_selection(struct msm_vidc_inst *inst,
		struct v4l2_selection *s)
{
	struct v4l2_pix_format_mplane *pix;
	struct v4l2_rect full;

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

	/*
	 * No frame is with the client any more: G_SELECTION is about the
	 * sequence CAPTURE restarts with, not the buffer dequeued last.
	 */
	if (type == OUTPUT_MPLANE) {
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

void msm_vidc_std_prepare_fmt(struct msm_vidc_inst *inst, struct v4l2_format *f)
{
	struct v4l2_pix_format_mplane *pix = &f->fmt.pix_mp;
	const struct v4l2_pix_format_mplane *cur;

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
	u32 size = ALIGN(msm_vidc_calculate_dec_output_extra_size(inst), SZ_4K);
	int rc;

	if (inst->session_type != MSM_VIDC_DECODER)
		return 0;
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
	if (inst->std.extradata.dma_buf)
		msm_comm_smem_free(inst, &inst->std.extradata);
	memset(&inst->std.extradata, 0, sizeof(inst->std.extradata));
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
		u32 fourcc = inst->bit_depth == MSM_VIDC_BIT_DEPTH_10 ?
			V4L2_PIX_FMT_SDE_Y_CBCR_H2V2_P010_VENUS :
			V4L2_PIX_FMT_NV12;

		if (inst->fmts[OUTPUT_PORT].v4l2_fmt.fmt.pix_mp.pixelformat !=
		    fourcc)
			msm_vidc_std_set_capture_fourcc(inst, fourcc);
	}
	mutex_unlock(&inst->lock);

	/* the DPB follows the bit depth too (TP10_UBWC for 10-bit) */
	if (insufficient)
		msm_vdec_update_stream_output_mode(inst);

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

void msm_vidc_std_fill_buf_done(struct msm_vidc_inst *inst,
		struct msm_vidc_buffer *mbuf, const struct vidc_hal_fbd *fbd)
{
	u32 flags = mbuf->vvb.flags;

	unsigned int idx = mbuf->vvb.vb2_buf.index;

	if (fbd && fbd->filled_len1)
		msm_vidc_std_frame_crop(inst, fbd);
	if (idx < VIDEO_MAX_FRAME) {
		inst->std.buf_crop[idx] = inst->std.crop;
		inst->std.buf_crop_valid[idx] = inst->std.crop_valid;
	}

	if (flags & V4L2_BUF_FLAG_EOS)
		flags |= V4L2_BUF_FLAG_LAST;
	if (flags & V4L2_BUF_FLAG_DATA_CORRUPT)
		flags |= V4L2_BUF_FLAG_ERROR;
	mbuf->vvb.flags = flags & MSM_VIDC_STD_BUF_FLAGS;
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

	s_vpr_e(inst->sid, "%s: session error, queues failed\n", __func__);
	for (port = INPUT_PORT; port < MAX_PORT_NUM; port++)
		vb2_queue_error(&inst->bufq[port].vb2_bufq);
}
