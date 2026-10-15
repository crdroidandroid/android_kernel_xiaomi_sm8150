/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * SDE compat for CLO's qcom-iommu-util.h: the types and flags SDE uses,
 * with the downstream SMMU extensions as no-op stubs (the upstream
 * arm-smmu driver has none of them).
 */
#ifndef __QCOM_IOMMU_UTIL_H
#define __QCOM_IOMMU_UTIL_H

#include <linux/dma-mapping.h>
#include <linux/errno.h>
#include <linux/iommu.h>
#include <soc/qcom/secure_buffer.h>

#define QCOM_IOMMU_FAULT_MODEL_NON_FATAL	BIT(0)
#define QCOM_IOMMU_FAULT_MODEL_NO_CFRE		BIT(1)
#define QCOM_IOMMU_FAULT_MODEL_NO_STALL		BIT(2)
#define QCOM_IOMMU_FAULT_MODEL_HUPCF		BIT(3)

#define QCOM_IOMMU_MAPPING_CONF_S1_BYPASS	BIT(0)
#define QCOM_IOMMU_MAPPING_CONF_ATOMIC		BIT(1)
#define QCOM_IOMMU_MAPPING_CONF_FAST		BIT(2)

#ifndef IOMMU_SYS_CACHE
#define IOMMU_SYS_CACHE		(0)
#define IOMMU_SYS_CACHE_NWA	(0)
#endif

#define IOMMU_FAULT_TRANSLATION		(1 << 2)
#define IOMMU_FAULT_PERMISSION		(1 << 3)
#define IOMMU_FAULT_EXTERNAL		(1 << 4)
#define IOMMU_FAULT_TRANSACTION_STALLED	(1 << 5)

typedef void (*fault_handler_irq_t)(struct iommu_domain *, void *);

enum sid_switch_direction {
	SID_ACQUIRE,
	SID_RELEASE,
};

struct qcom_iommu_fault_ids {
	u32 bid;
	u32 pid;
	u32 mid;
};

static inline int qcom_iommu_sid_switch(struct device *dev,
					enum sid_switch_direction dir)
{
	return 0;
}

static inline int qcom_iommu_get_fault_ids(struct iommu_domain *domain,
					   struct qcom_iommu_fault_ids *f_ids)
{
	return -EINVAL;
}

static inline int qcom_iommu_get_context_bank_nr(struct iommu_domain *domain)
{
	return -EINVAL;
}

static inline int qcom_iommu_get_asid_nr(struct iommu_domain *domain)
{
	return -EINVAL;
}

static inline int qcom_iommu_set_secure_vmid(struct iommu_domain *domain,
					     enum vmid vmid)
{
	return -EINVAL;
}

static inline int qcom_iommu_set_fault_model(struct iommu_domain *domain,
					     int fault_model)
{
	return 0;
}

static inline int qcom_iommu_enable_s1_translation(struct iommu_domain *domain)
{
	return 0;
}

static inline int qcom_iommu_get_mappings_configuration(struct iommu_domain *domain)
{
	return 0;
}

static inline int qcom_skip_tlb_management(struct device *dev, bool skip)
{
	return 0;
}

#endif
