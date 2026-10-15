/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 soc/qcom/pm.h as far as the audio-kernel uses it: there is no
 * msm cpuidle driver on 6.12, so report no deep-idle latency to vote for
 * (msm-5.4's own !CONFIG_MSM_PM version).
 */
#ifndef __AUDIO_COMPAT_QCOM_PM_H
#define __AUDIO_COMPAT_QCOM_PM_H

#include <linux/types.h>

static inline s32 msm_cpuidle_get_deep_idle_latency(void)
{
	return 0;
}

#endif
