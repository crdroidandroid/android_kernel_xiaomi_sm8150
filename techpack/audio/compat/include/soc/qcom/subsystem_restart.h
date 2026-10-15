/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 subsystem_get()/subsystem_put() for the audio-kernel on Linux
 * 6.12, mapped onto the upstream SM8150 PAS remoteprocs: the handle is
 * the struct rproc, found through its DT node.
 *
 * Only the DSPs the audio-kernel may load are resolved; the modem is
 * refused, it is never started or stopped from the audio drivers.
 */
#ifndef __AUDIO_COMPAT_SUBSYSTEM_RESTART_H
#define __AUDIO_COMPAT_SUBSYSTEM_RESTART_H

#include <linux/err.h>
#include <linux/of.h>
#include <linux/remoteproc.h>
#include <linux/string.h>
#include <soc/qcom/subsystem_notif.h>

struct subsys_device;	/* really a struct rproc */

static inline struct rproc *audio_compat_rproc_get(const char *name)
{
	static const struct {
		const char *name;
		const char *compatible;
	} map[] = {
		{ "adsp", "qcom,sm8150-adsp-pas" },
		{ "cdsp", "qcom,sm8150-cdsp-pas" },
		{ "slpi", "qcom,sm8150-slpi-pas" },
	};
	struct device_node *np = NULL;
	struct rproc *rproc;
	int i;

	for (i = 0; i < ARRAY_SIZE(map); i++) {
		if (!strcmp(name, map[i].name)) {
			np = of_find_compatible_node(NULL, NULL,
						     map[i].compatible);
			break;
		}
	}
	if (i == ARRAY_SIZE(map))
		return ERR_PTR(-EPERM);
	if (!np)
		return ERR_PTR(-ENODEV);

	rproc = rproc_get_by_phandle(np->phandle);
	of_node_put(np);

	return rproc ? rproc : ERR_PTR(-EPROBE_DEFER);
}

static inline void *subsystem_get(const char *name)
{
	struct rproc *rproc = audio_compat_rproc_get(name);
	int ret;

	if (IS_ERR(rproc))
		return rproc;

	ret = rproc_boot(rproc);
	if (ret) {
		rproc_put(rproc);
		return ERR_PTR(ret);
	}

	return rproc;
}

static inline void *subsystem_get_with_fwname(const char *name,
					      const char *fw_name)
{
	/* the firmware name comes from the remoteproc's DT */
	return subsystem_get(name);
}

static inline void subsystem_put(void *subsystem)
{
	struct rproc *rproc = subsystem;

	if (IS_ERR_OR_NULL(rproc))
		return;

	rproc_shutdown(rproc);
	rproc_put(rproc);
}

static inline int subsystem_restart_dev(struct subsys_device *dev)
{
	if (IS_ERR_OR_NULL(dev))
		return -EINVAL;

	/* runs the remoteproc recovery work, like msm-5.4's restart worker */
	rproc_report_crash((struct rproc *)dev, RPROC_FATAL_ERROR);
	return 0;
}

#endif
