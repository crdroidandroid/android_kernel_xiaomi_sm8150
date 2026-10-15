/* SPDX-License-Identifier: GPL-2.0-only */
/* msm-5.4 socinfo API for the audio-kernel on Linux 6.12 (SM8150 only) */
#ifndef __AUDIO_COMPAT_SOCINFO_H
#define __AUDIO_COMPAT_SOCINFO_H

#include <linux/types.h>

/* SM8150 msm-id, as qcom,msm-id in the raphael DT */
static inline uint32_t socinfo_get_id(void)
{
	return 339;
}

#endif
