/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 <linux/fastcvpd.h> for msm_vidc: the CDSP fastcvpd channel used
 * only by the CVP (computer-vision) sessions. Not available on 6.12; CVP
 * offload to the DSP reports -ENODEV.
 */
#ifndef _MSM_VIDC_COMPAT_FASTCVPD_H
#define _MSM_VIDC_COMPAT_FASTCVPD_H

#include <linux/errno.h>
#include <linux/types.h>

static inline int fastcvpd_video_send_cmd_hfi_queue(phys_addr_t *phys_addr,
						    uint32_t size_in_bytes)
{
	return -ENODEV;
}

static inline int fastcvpd_video_suspend(uint32_t session_flag)
{
	return -ENODEV;
}

static inline int fastcvpd_video_resume(uint32_t session_flag)
{
	return -ENODEV;
}

static inline int fastcvpd_video_shutdown(uint32_t session_flag)
{
	return -ENODEV;
}

#endif
