/* SPDX-License-Identifier: GPL-2.0-only */
/* msm-5.4 <linux/qcom_scm.h> for msm_vidc: the upstream SCM calls */
#ifndef _MSM_VIDC_COMPAT_QCOM_SCM_H
#define _MSM_VIDC_COMPAT_QCOM_SCM_H

#include <linux/firmware/qcom/qcom_scm.h>

/* msm-5.4 name of the video memory-protection call (same SCM call) */
static inline int qcom_scm_mem_protect_video(u32 cp_start, u32 cp_size,
					     u32 cp_nonpixel_start,
					     u32 cp_nonpixel_size)
{
	return qcom_scm_mem_protect_video_var(cp_start, cp_size,
					      cp_nonpixel_start,
					      cp_nonpixel_size);
}

#endif
