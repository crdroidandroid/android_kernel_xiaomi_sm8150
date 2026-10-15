/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * KGSL's view of the CLO <linux/qcom_scm.h> on top of the upstream SCM
 * driver. Calls upstream has are mapped; the rest report -EOPNOTSUPP.
 */
#ifndef __KGSL_COMPAT_QCOM_SCM_H
#define __KGSL_COMPAT_QCOM_SCM_H

#include <linux/errno.h>
#include <linux/types.h>
#include <linux/firmware/qcom/qcom_scm.h>

static inline int qcom_scm_kgsl_init_regs(u32 gpu_req)
{
	return qcom_scm_gpu_init_regs(gpu_req);
}

static inline int qcom_scm_pas_shutdown_retry(u32 peripheral)
{
	return qcom_scm_pas_shutdown(peripheral);
}

/* TODO raphael 6.12: needs the MP_CP_SMMU_APERTURE_ID call in qcom_scm */
static inline int qcom_scm_kgsl_set_smmu_aperture(unsigned int num_context_bank)
{
	return -EOPNOTSUPP;
}

static inline int qcom_scm_kgsl_set_smmu_lpac_aperture(unsigned int num_context_bank)
{
	return -EOPNOTSUPP;
}

static inline int qcom_scm_kgsl_dcvs_tuning(u32 mingap, u32 penalty, u32 numbusy)
{
	return -EOPNOTSUPP;
}

static inline int qcom_scm_io_reset(void)
{
	return -EOPNOTSUPP;
}

/* No TrustZone GPU DCVS: the msm-adreno-tz governor can't be used */
static inline bool qcom_scm_dcvs_core_available(void)
{
	return false;
}

static inline bool qcom_scm_dcvs_ca_available(void)
{
	return false;
}

static inline int qcom_scm_dcvs_reset(void)
{
	return -EOPNOTSUPP;
}

static inline int qcom_scm_dcvs_init_v2(phys_addr_t addr, size_t size, int *version)
{
	return -EOPNOTSUPP;
}

static inline int qcom_scm_dcvs_init_ca_v2(phys_addr_t addr, size_t size)
{
	return -EOPNOTSUPP;
}

static inline int qcom_scm_dcvs_update(int level, s64 total_time, s64 busy_time)
{
	return -EOPNOTSUPP;
}

static inline int qcom_scm_dcvs_update_v2(int level, s64 total_time, s64 busy_time)
{
	return -EOPNOTSUPP;
}

static inline int qcom_scm_dcvs_update_ca_v2(int level, s64 total_time,
					     s64 busy_time, int context_count)
{
	return -EOPNOTSUPP;
}

#endif
