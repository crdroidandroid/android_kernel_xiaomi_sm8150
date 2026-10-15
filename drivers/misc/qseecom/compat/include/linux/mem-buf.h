/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The three mem-buf calls qseecom makes, for a kernel without Qualcomm's
 * mem-buf (Gunyah) driver. qseecom only reaches them when an SHM bridge is
 * enabled, which SM8150's TZ doesn't support.
 */
#ifndef __QSEECOM_COMPAT_MEM_BUF_H
#define __QSEECOM_COMPAT_MEM_BUF_H

#include <linux/dma-buf.h>
#include <linux/errno.h>
#include <linux/types.h>

static inline bool mem_buf_dma_buf_exclusive_owner(struct dma_buf *dmabuf)
{
	return true;
}

static inline int mem_buf_dma_buf_copy_vmperm(struct dma_buf *dmabuf,
					      int **vmids, int **perms,
					      int *nr_acl_entries)
{
	return -EOPNOTSUPP;
}

static inline int mem_buf_dma_buf_set_destructor(struct dma_buf *dmabuf,
						 int (*dtor)(void *dtor_data),
						 void *dtor_data)
{
	return -EOPNOTSUPP;
}

#endif
