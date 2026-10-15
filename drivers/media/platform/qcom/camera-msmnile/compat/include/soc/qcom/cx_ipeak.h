/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 CX iPeak limiter client. There is no cx_ipeak driver on 6.12 and
 * raphael's camera DT has no qcom,cam-cx-ipeak, so registration reports no
 * limiter (NULL) and votes are no-ops.
 */
#ifndef _CAM_COMPAT_SOC_QCOM_CX_IPEAK_H
#define _CAM_COMPAT_SOC_QCOM_CX_IPEAK_H

#include <linux/of.h>

struct cx_ipeak_client;

static inline struct cx_ipeak_client *cx_ipeak_register(struct device_node *dev_node,
							 const char *client_name)
{
	return NULL;
}

static inline int cx_ipeak_update(struct cx_ipeak_client *client, bool vote)
{
	return 0;
}

#endif
