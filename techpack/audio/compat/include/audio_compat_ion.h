/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm_audio_ion on 6.12: the msm-5.4 ION client API (ion_alloc(), heap
 * ids as bit masks, ION_HEAP(x) == x) comes from the kernel's
 * <linux/ion.h> / <linux/msm_ion.h>, backed by drivers/dma-buf/ion-compat.
 */
#ifndef __AUDIO_COMPAT_ION_H
#define __AUDIO_COMPAT_ION_H

#include <linux/dma-buf.h>
#include <linux/ion.h>
#include <linux/ion_compat.h>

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
