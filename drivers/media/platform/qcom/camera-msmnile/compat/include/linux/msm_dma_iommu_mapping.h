/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 lazy-unmap attribute. Upstream maps dma-buf attachments eagerly,
 * so asking for a delayed unmap is a no-op.
 */
#ifndef _CAM_COMPAT_MSM_DMA_IOMMU_MAPPING_H
#define _CAM_COMPAT_MSM_DMA_IOMMU_MAPPING_H

#include <linux/dma-mapping.h>

#ifndef DMA_ATTR_DELAYED_UNMAP
#define DMA_ATTR_DELAYED_UNMAP	0
#endif

#endif
