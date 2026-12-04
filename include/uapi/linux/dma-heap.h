/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * DMABUF Heaps Userspace API
 *
 * Copyright (C) 2011 Google, Inc.
 * Copyright (C) 2019 Linaro Ltd.
 */
#ifndef _UAPI_LINUX_DMABUF_POOL_H
#define _UAPI_LINUX_DMABUF_POOL_H

#include <linux/ioctl.h>
#include <linux/types.h>

/**
 * DOC: DMABUF Heaps Userspace API
 */

/* Valid FD_FLAGS are O_CLOEXEC, O_RDONLY, O_WRONLY, O_RDWR */
#define DMA_HEAP_VALID_FD_FLAGS (O_CLOEXEC | O_ACCMODE)

/* Currently no heap flags */
#define DMA_HEAP_VALID_HEAP_FLAGS (0ULL)

/**
 * struct dma_heap_allocation_data - metadata passed from userspace for
 *                                      allocations
 * @len:		size of the allocation
 * @fd:			will be populated with a fd which provides the
 *			handle to the allocated dma-buf
 * @fd_flags:		file descriptor flags used when allocating
 * @heap_flags:		flags passed to heap
 *
 * Provided by userspace as an argument to the ioctl
 */
struct dma_heap_allocation_data {
	__u64 len;
	__u32 fd;
	__u32 fd_flags;
	__u64 heap_flags;
};

#define DMA_HEAP_IOC_MAGIC		'H'

/**
 * DOC: DMA_HEAP_IOCTL_ALLOC - allocate memory from pool
 *
 * Takes a dma_heap_allocation_data struct and returns it with the fd field
 * populated with the dmabuf handle of the allocation.
 */
#define DMA_HEAP_IOCTL_ALLOC	_IOWR(DMA_HEAP_IOC_MAGIC, 0x0,\
				      struct dma_heap_allocation_data)

/* Maximum number of input or output buffers for DMA_HEAP_IOCTL_RECYCLE. */
#define DMA_HEAP_MAX_RECYCLE_BUFS 255

/**
 * struct dma_heap_recycle_data - metadata passed from userspace for recycling buffers
 * @fd_flags:		file descriptor flags used when allocating output fds
 * @in_count:		number of input fds in @in_fds_ptr (1 to DMA_HEAP_MAX_RECYCLE_BUFS)
 * @out_count:		number of output fds/lengths in @out_fds_ptr and @out_lens_ptr
 *			(1 to DMA_HEAP_MAX_RECYCLE_BUFS)
 * @flags:		ioctl-level flags, must be 0.
 * @heap_flags:		flags passed to heap
 * @in_fds_ptr:		user pointer to array of @in_count __u32 input fds
 * @out_lens_ptr:	user pointer to array of @out_count __u64 requested lengths
 * @out_fds_ptr:	user pointer to array of @out_count __u32 where kernel writes new fds
 *
 * Provided by userspace as an argument to the ioctl
 */
struct dma_heap_recycle_data {
	__u32 fd_flags;
	__u32 in_count;
	__u32 out_count;
	__u32 flags;
	__u64 heap_flags;
	__u64 in_fds_ptr;
	__u64 out_lens_ptr;
	__u64 out_fds_ptr;
};

/**
 * DOC: DMA_HEAP_IOCTL_RECYCLE - recycle memory from existing dmabufs
 *
 * Takes a dma_heap_recycle_data struct, closes the input dmabuf fds, and populates @out_fds_ptr
 * with newly exported dmabufs whose memory is reused from the inputs where possible. Memory reused
 * from the inputs keeps its previous contents. If the inputs can't provide all of the memory
 * requested in @out_lens_ptr, for example because the outputs are larger than the inputs, the rest
 * is newly allocated and zero-filled.
 *
 * The ioctl either fully succeeds or leaves the input fds untouched. On success, every input fd
 * has been closed and every output fd is valid. On failure, every input fd is still open and refers
 * to the same buffer, no output buffer or fd was created, and the contents of @out_fds_ptr are
 * undefined.
 *
 * Fails with EINVAL if @in_count or @out_count is 0 or exceeds DMA_HEAP_MAX_RECYCLE_BUFS, or if an
 * input buffer is listed more than once, even through different fds.
 *
 * Fails with EBUSY if an input buffer has another user: another fd referring to it (in any
 * process), an mmap() of it, an importing device, a kernel mapping, or concurrent use of an input
 * fd by another thread. Such failures can be retried once the other user is gone.
 */
#define DMA_HEAP_IOCTL_RECYCLE	_IOW(DMA_HEAP_IOC_MAGIC, 0x80, struct dma_heap_recycle_data)

#endif /* _UAPI_LINUX_DMABUF_POOL_H */
