/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 <linux/msm_dma_iommu_mapping.h> for msm_vidc. The lazy-mapping
 * attributes have no upstream equivalent; dma_buf mapping is done with the
 * standard attachment API, so they are 0 here.
 */
#ifndef _MSM_VIDC_COMPAT_MSM_DMA_IOMMU_MAPPING_H
#define _MSM_VIDC_COMPAT_MSM_DMA_IOMMU_MAPPING_H

#include <linux/dma-mapping.h>

#define DMA_ATTR_DELAYED_UNMAP			0
#define DMA_ATTR_IOMMU_USE_UPSTREAM_HINT	0

#endif
