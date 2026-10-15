/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 camera SCM calls (drivers/firmware/qcom_scm-smc.c), issued
 * through the upstream SCM driver's legacy pass-through.
 */
#ifndef _CAM_COMPAT_LINUX_QCOM_SCM_H
#define _CAM_COMPAT_LINUX_QCOM_SCM_H

#include <linux/firmware/qcom/qcom_scm.h>

#define CAM_SCM_SIP_ID(svc, cmd)	((2 << 24) | ((svc) << 8) | (cmd))
#define CAM_SCM_SVC_SMMU_PROGRAM	0x15
#define CAM_SCM_SMMU_SECURE_LUT		0x03
#define CAM_SCM_SVC_CAMERA		0x18
#define CAM_SCM_CAMERA_PROTECT_PHY_LANES 0x07

static inline int qcom_scm_smmu_notify_secure_lut(u64 dev_id, bool secure)
{
	u64 args[10] = { dev_id, secure }, ret[3];

	return qcom_scm_qseecom_legacy_call(
		CAM_SCM_SIP_ID(CAM_SCM_SVC_SMMU_PROGRAM, CAM_SCM_SMMU_SECURE_LUT),
		2, args, ret);
}

static inline int qcom_scm_camera_protect_phy_lanes(bool protect, u64 regmask)
{
	u64 args[10] = { protect, regmask }, ret[3];

	return qcom_scm_qseecom_legacy_call(
		CAM_SCM_SIP_ID(CAM_SCM_SVC_CAMERA, CAM_SCM_CAMERA_PROTECT_PHY_LANES),
		2, args, ret);
}

#endif
