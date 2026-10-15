/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 ION heap ids and flags (uapi/linux/msm_ion.h, msm_ion_ids.h,
 * Copyright (c) 2018-2020, The Linux Foundation) for kernel clients that
 * were written against them, plus the in-kernel ION calls that
 * drivers/dma-buf/ion-compat provides.
 */
#ifndef _LINUX_MSM_ION_H
#define _LINUX_MSM_ION_H

#include <linux/dma-buf.h>
#include <linux/types.h>

#define ION_BIT(nr)			(1U << (nr))

#define ION_QSECOM_TA_HEAP_ID		ION_BIT(1)
#define ION_CAMERA_HEAP_ID		ION_BIT(2)
#define ION_DISPLAY_HEAP_ID		ION_BIT(3)
#define ION_ADSP_HEAP_ID		ION_BIT(4)
#define ION_AUDIO_ML_HEAP_ID		ION_BIT(5)
#define ION_USER_CONTIG_HEAP_ID		ION_BIT(6)
#define ION_QSECOM_HEAP_ID		ION_BIT(7)
#define ION_AUDIO_HEAP_ID		ION_BIT(8)
#define ION_CP_MM_HEAP_ID		ION_BIT(9)
#define ION_SECURE_HEAP_ID		ION_BIT(10)
#define ION_SECURE_DISPLAY_HEAP_ID	ION_BIT(11)
#define ION_SPSS_HEAP_ID		ION_BIT(14)
#define ION_SECURE_CARVEOUT_HEAP_ID	ION_BIT(15)
#define ION_TUI_CARVEOUT_HEAP_ID	ION_BIT(16)
#define ION_AUDIO_CARVEOUT_HEAP_ID	ION_BIT(17)
#define ION_SYSTEM_HEAP_ID		ION_BIT(25)

#define ION_HEAP(bit)			(bit)

#define ION_FLAG_CACHED			1
#define ION_FLAG_CP_TRUSTED_VM		ION_BIT(15)
#define ION_FLAG_POOL_FORCE_ALLOC	ION_BIT(16)
#define ION_FLAG_CP_TOUCH		ION_BIT(17)
#define ION_FLAG_CP_BITSTREAM		ION_BIT(18)
#define ION_FLAG_CP_PIXEL		ION_BIT(19)
#define ION_FLAG_CP_NON_PIXEL		ION_BIT(20)
#define ION_FLAG_CP_CAMERA		ION_BIT(21)
#define ION_FLAG_CP_HLOS		ION_BIT(22)
#define ION_FLAG_CP_SPSS_SP		ION_BIT(23)
#define ION_FLAG_CP_SPSS_SP_SHARED	ION_BIT(24)
#define ION_FLAG_CP_SEC_DISPLAY		ION_BIT(25)
#define ION_FLAG_CP_APP			ION_BIT(26)
#define ION_FLAG_CP_CAMERA_PREVIEW	ION_BIT(27)
#define ION_FLAG_CP_CDSP		ION_BIT(29)
#define ION_FLAG_CP_SPSS_HLOS_SHARED	ION_BIT(30)
#define ION_FLAG_SECURE			ION_BIT(31)

#if IS_ENABLED(CONFIG_DMABUF_ION_COMPAT)
/* Allocate from the msm-5.4 heap(s) in @heap_id_mask, as ION_IOC_ALLOC did */
struct dma_buf *ion_alloc(size_t len, unsigned int heap_id_mask,
			  unsigned int flags);
/* msm-5.4 dma_buf_get_flags(): the ION flags a buffer was allocated with */
int dma_buf_get_flags(struct dma_buf *dmabuf, unsigned long *flags);
#else
static inline struct dma_buf *ion_alloc(size_t len, unsigned int heap_id_mask,
					unsigned int flags)
{
	return ERR_PTR(-ENODEV);
}

static inline int dma_buf_get_flags(struct dma_buf *dmabuf,
				    unsigned long *flags)
{
	*flags = 0;
	return 0;
}
#endif

#endif /* _LINUX_MSM_ION_H */
