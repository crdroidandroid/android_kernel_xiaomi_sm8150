/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 <linux/ion.h> as the camera driver uses it: kernel allocations go
 * through the legacy ION compat driver (drivers/dma-buf/ion-compat), which
 * keeps msm-5.4's heap ids and flags.
 */
#ifndef _CAM_COMPAT_LINUX_ION_H
#define _CAM_COMPAT_LINUX_ION_H

#include <linux/dma-buf.h>
#include <linux/err.h>
#include <linux/types.h>

#define ION_FLAG_CACHED		1

#if IS_ENABLED(CONFIG_DMABUF_ION_COMPAT)
struct dma_buf *ion_alloc(size_t len, unsigned int heap_id_mask,
			  unsigned int flags);
#else
static inline struct dma_buf *ion_alloc(size_t len, unsigned int heap_id_mask,
					unsigned int flags)
{
	return ERR_PTR(-ENODEV);
}
#endif

#endif
