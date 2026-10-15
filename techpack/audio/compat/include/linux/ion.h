/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The msm-5.4 in-kernel ION API the audio-kernel uses, on top of
 * drivers/dma-buf/ion-compat (same heaps as /dev/ion).
 */
#ifndef __AUDIO_COMPAT_ION_H
#define __AUDIO_COMPAT_ION_H

#include <linux/dma-buf.h>
#include <linux/ion_compat.h>

#define ION_HEAP(bit)			BIT(bit)
#define ION_FLAG_CACHED			BIT(0)

/* msm-5.4 msm_ion.h heap ids */
#define ION_SYSTEM_HEAP_ID		25
#define ION_ADSP_HEAP_ID		4
#define ION_AUDIO_HEAP_ID		28

static inline struct dma_buf *ion_alloc(size_t len, unsigned int heap_id_mask,
					unsigned int flags)
{
	return ion_compat_kernel_alloc(len, heap_id_mask, flags);
}

/*
 * msm-5.4's dma_buf_get_flags() reported ION_FLAG_CACHED. ACK's version
 * asks the exporter's get_flags op, which ion-compat and the DMA-BUF
 * heaps don't have, so ask ion-compat directly.
 */
static inline int audio_ion_get_flags(struct dma_buf *dmabuf,
				      unsigned long *flags)
{
	*flags = ion_compat_dma_buf_cached(dmabuf) ? ION_FLAG_CACHED : 0;
	return 0;
}

#endif
