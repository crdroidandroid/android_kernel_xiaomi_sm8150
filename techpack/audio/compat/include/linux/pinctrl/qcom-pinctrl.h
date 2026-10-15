/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 TLMM helpers for the audio-kernel on Linux 6.12. The MPM wakeup
 * marking only matters for the WCD codec interrupt across suspend; the
 * upstream TLMM/PDC driver handles wakeup routing by itself.
 */
#ifndef __AUDIO_COMPAT_QCOM_PINCTRL_H
#define __AUDIO_COMPAT_QCOM_PINCTRL_H

#include <linux/types.h>

static inline int msm_gpio_mpm_wake_set(unsigned int gpio, bool enable)
{
	return 0;
}

#endif
