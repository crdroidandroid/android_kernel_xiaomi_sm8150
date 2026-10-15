/* SPDX-License-Identifier: GPL-2.0-only */
/* msm-5.4 <linux/dma-iommu.h> for msm_vidc */
#ifndef _MSM_VIDC_COMPAT_DMA_IOMMU_H
#define _MSM_VIDC_COMPAT_DMA_IOMMU_H

struct device;

/* msm-5.4 IOVA allocator tuning: upstream iommu-dma has no such knob */
static inline int iommu_dma_enable_best_fit_algo(struct device *dev)
{
	return 0;
}

#endif
