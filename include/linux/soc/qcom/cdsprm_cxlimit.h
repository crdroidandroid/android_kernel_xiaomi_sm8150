/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2022 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#ifndef __QCOM_CDSPRM_LIMITS_H__
#define __QCOM_CDSPRM_LIMITS_H__

enum cdsprm_npu_corner {
	CDSPRM_NPU_CLK_OFF = 0,
	CDSPRM_NPU_MIN_SVS,
	CDSPRM_NPU_LOW_SVS,
	CDSPRM_NPU_SVS,
	CDSPRM_NPU_SVS_L1,
	CDSPRM_NPU_NOM,
	CDSPRM_NPU_NOM_L1,
	CDSPRM_NPU_TURBO,
	CDSPRM_NPU_TURBO_L1,
};

/**
 * struct cdsprm_npu_limit_cbs - callbacks for NPU CX limit
 * @set_corner_limit: the CDSP caps the NPU at this corner; return 0 once
 *                    the NPU runs at or below it
 */
struct cdsprm_npu_limit_cbs {
	int (*set_corner_limit)(enum cdsprm_npu_corner);
};

#if IS_ENABLED(CONFIG_QCOM_CDSPRM)
int cdsprm_cxlimit_npu_limit_register(const struct cdsprm_npu_limit_cbs *arg);
int cdsprm_cxlimit_npu_limit_deregister(void);
int cdsprm_cxlimit_npu_activity_notify(unsigned int b_enabled);
enum cdsprm_npu_corner cdsprm_cxlimit_npu_corner_notify(
				enum cdsprm_npu_corner corner);
#else
/* no cdsprm: no limit, the NPU runs unrestricted */
static inline int cdsprm_cxlimit_npu_limit_register(
				const struct cdsprm_npu_limit_cbs *arg)
{
	return 0;
}

static inline int cdsprm_cxlimit_npu_limit_deregister(void)
{
	return 0;
}

static inline int cdsprm_cxlimit_npu_activity_notify(unsigned int b_enabled)
{
	return -ENODEV;
}

static inline enum cdsprm_npu_corner cdsprm_cxlimit_npu_corner_notify(
				enum cdsprm_npu_corner corner)
{
	return corner;
}
#endif

#endif
