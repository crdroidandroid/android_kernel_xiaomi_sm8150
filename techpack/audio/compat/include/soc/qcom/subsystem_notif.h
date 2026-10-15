/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 subsystem notifier API for the audio-kernel on Linux 6.12,
 * mapped onto the upstream remoteproc SSR notifiers.
 *
 * The msm-5.4 subsystem names are translated to the upstream SSR names
 * of the SM8150 PAS remoteprocs ("adsp" is "lpass" upstream). The
 * notifier data is upstream's struct qcom_ssr_notify_data; the
 * audio-kernel callbacks only look at the event code.
 */
#ifndef __AUDIO_COMPAT_SUBSYSTEM_NOTIF_H
#define __AUDIO_COMPAT_SUBSYSTEM_NOTIF_H

#include <linux/err.h>
#include <linux/notifier.h>
#include <linux/platform_device.h>
#include <linux/remoteproc/qcom_rproc.h>
#include <linux/string.h>

enum subsys_notif_type {
	SUBSYS_BEFORE_POWERUP = QCOM_SSR_BEFORE_POWERUP,
	SUBSYS_AFTER_POWERUP = QCOM_SSR_AFTER_POWERUP,
	SUBSYS_BEFORE_SHUTDOWN = QCOM_SSR_BEFORE_SHUTDOWN,
	SUBSYS_AFTER_SHUTDOWN = QCOM_SSR_AFTER_SHUTDOWN,
	/* never sent by the upstream SSR notifiers */
	SUBSYS_RAMDUMP_NOTIFICATION = 0x100,
	SUBSYS_POWERUP_FAILURE,
	SUBSYS_PROXY_VOTE,
	SUBSYS_PROXY_UNVOTE,
	SUBSYS_SOC_RESET,
	SUBSYS_NOTIF_TYPE_COUNT
};

struct notif_data {
	bool crashed;
	int enable_ramdump;
	int enable_mini_ramdumps;
	bool no_auth;
	struct platform_device *pdev;
};

static inline const char *audio_compat_ssr_name(const char *subsys_name)
{
	if (!strcmp(subsys_name, "adsp"))
		return "lpass";
	if (!strcmp(subsys_name, "modem"))
		return "mpss";
	if (!strcmp(subsys_name, "slpi"))
		return "dsps";
	return subsys_name;
}

static inline void *subsys_notif_register_notifier(const char *subsys_name,
						   struct notifier_block *nb)
{
	void *h = qcom_register_ssr_notifier(audio_compat_ssr_name(subsys_name),
					     nb);

	return h ? h : ERR_PTR(-ENODEV);
}

static inline int subsys_notif_unregister_notifier(void *subsys_handle,
						   struct notifier_block *nb)
{
	if (IS_ERR_OR_NULL(subsys_handle))
		return -EINVAL;
	return qcom_unregister_ssr_notifier(subsys_handle, nb);
}

#endif
