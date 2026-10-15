/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * SDE compat for CLO's mem-buf.h. No buffer is ever shared with another VM
 * here, so every dma-buf reports an empty VM/permission list (plain HLOS
 * memory, not secure).
 */
#ifndef _MEM_BUF_H
#define _MEM_BUF_H

#include <linux/dma-buf.h>
#include <linux/errno.h>

static inline int mem_buf_dma_buf_copy_vmperm(struct dma_buf *dmabuf,
					      int **vmids, int **perms,
					      int *nr_acl_entries)
{
	*vmids = NULL;
	*perms = NULL;
	*nr_acl_entries = 0;
	return 0;
}

#endif
