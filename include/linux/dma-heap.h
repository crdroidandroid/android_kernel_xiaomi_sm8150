/* SPDX-License-Identifier: GPL-2.0 */
/*
 * DMABUF Heaps Allocation Infrastructure
 *
 * Copyright (C) 2011 Google, Inc.
 * Copyright (C) 2019 Linaro Ltd.
 */

#ifndef _DMA_HEAPS_H
#define _DMA_HEAPS_H

#include <linux/err.h>
#include <linux/types.h>

struct dma_buf;
struct dma_heap;

/**
 * struct dma_heap_ops - ops to operate on a given heap
 * @allocate:	allocate dmabuf and return struct dma_buf ptr
 * @get_pool_size:	if heap maintains memory pools, get pool size in bytes
 *
 * allocate returns dmabuf on success, ERR_PTR(-errno) on error.
 */
struct dma_heap_ops {
	struct dma_buf *(*allocate)(struct dma_heap *heap,
				    unsigned long len,
				    u32 fd_flags,
				    u64 heap_flags);
	long (*get_pool_size)(struct dma_heap *heap);
};

/**
 * struct dma_heap_ops_ext - extended ops to operate on a given heap
 * @ops:		base ops struct for this heap (encloses struct dma_heap_ops to preserve KMI
 *			compatibility)
 * @prepare_recycle:	validate donor dmabufs and perform every fallible step needed to create the
 *			output dmabufs (allocating and exporting them unpopulated); returns exporter
 *			private context or ERR_PTR(-errno)
 * @abort_recycle:	free everything allocated by @prepare_recycle, including @recycle_priv,
 *			without touching the donors
 * @recycle:		populate the output dmabufs, which take their own references to the donor
 *			memory they reuse, store them in @out_bufs and free @recycle_priv; called
 *			while the donors are still held, and cannot fail
 */
struct dma_heap_ops_ext {
	struct dma_heap_ops ops;
	void *(*prepare_recycle)(struct dma_heap *heap, u32 in_count, struct dma_buf **in_bufs,
				 u32 out_count, const u64 *out_lens, u32 fd_flags, u64 heap_flags);
	void (*abort_recycle)(struct dma_heap *heap, void *recycle_priv);
	void (*recycle)(struct dma_heap *heap, void *recycle_priv, struct dma_buf **out_bufs);
};

/**
 * struct dma_heap_export_info - information needed to export a new dmabuf heap
 * @name:	used for debugging/device-node name
 * @ops:	ops struct for this heap
 * @priv:	heap exporter private data
 *
 * Information needed to export a new dmabuf heap.
 */
struct dma_heap_export_info {
	const char *name;
	const struct dma_heap_ops *ops;
	void *priv;
};

/**
 * struct dma_heap_export_info_ext - information needed to export a dmabuf heap with extended ops
 * @name:	used for debugging/device-node name
 * @ops:	extended ops struct for this heap
 * @priv:	heap exporter private data
 */
struct dma_heap_export_info_ext {
	const char *name;
	const struct dma_heap_ops_ext *ops;
	void *priv;
};

void *dma_heap_get_drvdata(struct dma_heap *heap);

/**
 * dma_heap_get_dev() - get device struct for the heap
 * @heap: DMA-Heap to retrieve device struct from
 *
 * Returns:
 * The device struct for the heap.
 */
struct device *dma_heap_get_dev(struct dma_heap *heap);

/**
 * dma_heap_get_name() - get heap name
 * @heap: DMA-Heap to retrieve private data for
 *
 * Returns:
 * The char* for the heap name.
 */
const char *dma_heap_get_name(struct dma_heap *heap);

struct dma_heap *dma_heap_add(const struct dma_heap_export_info *exp_info);

/*
 * Least-significant bit of struct dma_heap_export_info::ops used internally by dma_heap_add_ext()
 * to signal that @ops is embedded inside a struct dma_heap_ops_ext, allowing updated exporters to
 * register extended ops through the existing KMI-frozen dma_heap_add() symbol.
 */
#define DMA_HEAP_OPS_EXT_FLAG 1UL

/**
 * dma_heap_add_ext() - adds a heap with extended ops to dmabuf heaps
 * @exp_info: extended export information needed to register this heap
 *
 * Return: pointer to struct dma_heap on success, ERR_PTR(-errno) on failure.
 */
static inline struct dma_heap *dma_heap_add_ext(const struct dma_heap_export_info_ext *exp_info)
{
	struct dma_heap_export_info base_info;

	_Static_assert(__alignof__(struct dma_heap_ops) >= 2,
		       "struct dma_heap_ops alignment must leave bit 0 free");

	if (!exp_info || !exp_info->ops)
		return ERR_PTR(-EINVAL);

	base_info.name = exp_info->name;
	base_info.ops = (const struct dma_heap_ops *)((unsigned long)&exp_info->ops->ops |
						      DMA_HEAP_OPS_EXT_FLAG);
	base_info.priv = exp_info->priv;

	return dma_heap_add(&base_info);
}

/**
 * dma_heap_put - drops a reference to a dmabuf heaps, potentially freeing it
 * @heap:		heap pointer
 */
void dma_heap_put(struct dma_heap *heap);

/**
 * dma_heap_find - Returns the registered dma_heap with the specified name
 * @name: Name of the heap to find
 *
 * NOTE: dma_heaps returned from this function MUST be released
 * using dma_heap_put() when the user is done.
 */
struct dma_heap *dma_heap_find(const char *name);

/**
 * dma_heap_buffer_alloc - Allocate dma-buf from a dma_heap
 * @heap:	dma_heap to allocate from
 * @len:	size to allocate
 * @fd_flags:	flags to set on returned dma-buf fd
 * @heap_flags:	flags to pass to the dma heap
 *
 * This is for internal dma-buf allocations only.
 */
struct dma_buf *dma_heap_buffer_alloc(struct dma_heap *heap, size_t len,
				      u32 fd_flags,
				      u64 heap_flags);

/** dma_heap_buffer_free - Free dma_buf allocated by dma_heap_buffer_alloc
 * @dma_buf:	dma_buf to free
 *
 * This is really only a simple wrapper to dma_buf_put()
 */
void dma_heap_buffer_free(struct dma_buf *);

/**
 * dma_heap_bufferfd_alloc - Allocate dma-buf fd from a dma_heap
 * @heap:	dma_heap to allocate from
 * @len:	size to allocate
 * @fd_flags:	flags to set on returned dma-buf fd
 * @heap_flags:	flags to pass to the dma heap
 */
int dma_heap_bufferfd_alloc(struct dma_heap *heap, size_t len,
			    u32 fd_flags,
			    u64 heap_flags);

/**
 * dma_heap_try_get_pool_size_kb - Returns total dma-heap pool size in kb
 * if there is no lock contention. The pool size will always be 0 if no heaps
 * use pools, or do not implement get_pool_size.
 **/
long dma_heap_try_get_pool_size_kb(void);
#endif /* _DMA_HEAPS_H */
