/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 <soc/qcom/cx_ipeak.h> for msm_vidc. CX iPeak (current-limit
 * voting between CX clients) has no 6.12 driver; registration reports
 * "not present" (NULL), which msm_vidc treats as the feature being absent.
 */
#ifndef _MSM_VIDC_COMPAT_CX_IPEAK_H
#define _MSM_VIDC_COMPAT_CX_IPEAK_H

struct device_node;
struct cx_ipeak_client;

static inline struct cx_ipeak_client *cx_ipeak_register(struct device_node *dev_node,
							const char *client_name)
{
	return NULL;
}

static inline void cx_ipeak_unregister(struct cx_ipeak_client *client)
{
}

static inline int cx_ipeak_update(struct cx_ipeak_client *ipeak_client,
				  bool vote)
{
	return 0;
}

#endif
