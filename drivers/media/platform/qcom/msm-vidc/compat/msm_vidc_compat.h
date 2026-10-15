/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Force-included into every msm_vidc object: msm-5.4 names that were
 * renamed or removed by 6.12, and msm-5.4-only helpers.
 */
#ifndef _MSM_VIDC_COMPAT_H
#define _MSM_VIDC_COMPAT_H

#include <linux/errno.h>
#include <linux/pm_qos.h>
#include <linux/string.h>
#include <linux/videodev2.h>

/* 5.13 renamed the MPEG control class to CODEC (same value) */
#ifndef V4L2_CTRL_CLASS_MPEG
#define V4L2_CTRL_CLASS_MPEG	V4L2_CTRL_CLASS_CODEC
#endif

/* 6.8 removed strlcpy(); every caller here ignores the return value */
#define strlcpy(dst, src, size)	strscpy(dst, src, size)

/*
 * msm-5.4 <linux/of_fdt.h> DDR helpers read the bootloader's /memory
 * properties; msm_vidc only consults them for kona/lito/qcs8250 UBWC and
 * SKU selection, never for msmnile. Raphael has LPDDR4X.
 */
static inline int of_fdt_get_ddrtype(void)
{
	return 7;	/* DDR_TYPE_LPDDR4X */
}

static inline int of_fdt_get_ddrrank(int channel)
{
	return -ENOENT;
}

/* 5.7 replaced the PM QoS classes with the CPU latency QoS API */
#define pm_qos_add_request(req, class, value) \
	cpu_latency_qos_add_request(req, value)
#define pm_qos_remove_request(req)	cpu_latency_qos_remove_request(req)
#define pm_qos_request_active(req)	cpu_latency_qos_request_active(req)

/* 5.6 removed devm_ioremap_nocache(); devm_ioremap() is uncached */
#define devm_ioremap_nocache(dev, offset, size)	devm_ioremap(dev, offset, size)

/*
 * msm-5.4 coresight-stm: firmware coverage packets go to the STM trace
 * sink. No such sink here (and CoreSight stays disabled on this phone).
 */
static inline int stm_log_inv_ts(unsigned int entity_id,
				 unsigned int proto_id, const void *data,
				 unsigned int size)
{
	return 0;
}

#endif /* _MSM_VIDC_COMPAT_H */
