/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 subsystem_notif on top of the 6.12 remoteproc SSR notifiers.
 *
 * msm-5.4 registered for "modem" subsystem notifications; 6.12's qcom
 * remoteproc drivers publish the same four events through
 * qcom_register_ssr_notifier() under the SSR name "mpss" (q6v5-pas), in
 * the same order (stop: BEFORE/AFTER_SHUTDOWN, start: BEFORE/AFTER_POWERUP).
 */
#ifndef _IPA_SUBSYS_COMPAT_H_
#define _IPA_SUBSYS_COMPAT_H_

#include <linux/err.h>
#include <linux/string.h>
#include <linux/remoteproc/qcom_rproc.h>

#define SUBSYS_BEFORE_SHUTDOWN	QCOM_SSR_BEFORE_SHUTDOWN
#define SUBSYS_AFTER_SHUTDOWN	QCOM_SSR_AFTER_SHUTDOWN
#define SUBSYS_BEFORE_POWERUP	QCOM_SSR_BEFORE_POWERUP
#define SUBSYS_AFTER_POWERUP	QCOM_SSR_AFTER_POWERUP

static inline void *subsys_notif_register_notifier(const char *name,
						   struct notifier_block *nb)
{
	if (!strcmp(name, "modem"))
		name = "mpss";
	return qcom_register_ssr_notifier(name, nb);
}

static inline int subsys_notif_unregister_notifier(void *handle,
						   struct notifier_block *nb)
{
	return qcom_unregister_ssr_notifier(handle, nb);
}

#endif
