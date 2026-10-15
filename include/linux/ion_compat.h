/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * In-kernel API of drivers/dma-buf/ion-compat for drivers ported from
 * msm-5.4 that allocate ION buffers themselves.
 */
#ifndef _LINUX_ION_COMPAT_H
#define _LINUX_ION_COMPAT_H

#include <linux/dma-buf.h>
#include <linux/err.h>
#include <linux/types.h>

#if IS_ENABLED(CONFIG_DMABUF_ION_COMPAT)
struct dma_buf *ion_compat_kernel_alloc(size_t len, unsigned int heap_id_mask,
					unsigned int flags);
bool ion_compat_dma_buf_cached(struct dma_buf *dmabuf);
#else
static inline struct dma_buf *ion_compat_kernel_alloc(size_t len,
		unsigned int heap_id_mask, unsigned int flags)
{
	return ERR_PTR(-ENODEV);
}
static inline bool ion_compat_dma_buf_cached(struct dma_buf *dmabuf)
{
	return false;
}
#endif

#endif /* _LINUX_ION_COMPAT_H */
