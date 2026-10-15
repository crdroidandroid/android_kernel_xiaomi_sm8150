/* SPDX-License-Identifier: GPL-2.0-only */
/* SDE compat: no QTI SMMU proxy (trusted VM display) on this kernel. */
#ifndef __SMMU_PROXY_CALLBACKS_H_
#define __SMMU_PROXY_CALLBACKS_H_

#include <linux/device.h>
#include <linux/dma-buf.h>
#include <linux/scatterlist.h>

typedef int (*smmu_proxy_map_sgtable)(struct device *client_dev,
				      struct sg_table *table,
				      struct dma_buf *dmabuf);

typedef void (*smmu_proxy_unmap_sgtable)(struct device *client_dev,
					 struct sg_table *table,
					 struct dma_buf *dmabuf);

struct smmu_proxy_callbacks {
	smmu_proxy_map_sgtable map_sgtable;
	smmu_proxy_unmap_sgtable unmap_sgtable;
};

static inline int qti_smmu_proxy_register_callbacks(smmu_proxy_map_sgtable map,
						    smmu_proxy_unmap_sgtable unmap)
{
	return 0;
}

#endif
