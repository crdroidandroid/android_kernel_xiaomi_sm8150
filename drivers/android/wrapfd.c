/* SPDX-License-Identifier: GPL-2.0-only */
/* wrapfd.c
 *
 * Wrapfd
 *
 * Copyright (C) 2025 Google, Inc.
 */

#include <linux/anon_inodes.h>
#include <linux/bvec.h>
#include <linux/compat.h>
#include <linux/dma-buf.h>
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/iosys-map.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/pagemap.h>
#include <linux/personality.h>
#include <linux/poll.h>
#include <linux/scatterlist.h>
#include <linux/sched/mm.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/uio.h>
#include <linux/wait.h>
#include <linux/wrapfd.h>
#include <uapi/linux/wrapfd.h>

/* 1 buffer for the start, and at most 2 at the end. */
#define MAX_NR_BOUNCE_BUFS 3

/* 1 per bounce page (3), and 1 for content read directly into the buffer. */
#define MAX_NR_KVECS (MAX_NR_BOUNCE_BUFS + 1)

struct wrap_ctx;
struct wrap_content;
static const struct file_operations wrap_fops;

struct content_attribs {
	bool writable;
	loff_t size;
};

struct wrap_content_operations {
	void (*get_content_attribs)(struct wrap_content *content,
				    struct content_attribs *attrs);
	int (*clear_prepare)(struct wrap_content *content);
	void (*clear)(struct wrap_content *content);
	void (*clear_complete)(struct wrap_content *content);
	int (*load)(struct wrap_content *content, struct file *file,
		    loff_t file_offs, loff_t buf_offs, loff_t len);
	loff_t (*llseek)(struct wrap_content *content, loff_t offs, int whence);
	int (*mmap_prepare)(struct wrap_content *content,
			    struct vm_area_struct *vma);
	int (*mmap)(struct wrap_content *content, struct vm_area_struct *vma);
	void (*free)(struct wrap_content *content);
	struct wrap_content *(*make_writable)(struct wrap_content *content,
			      bool writable);
	bool (*is_writable)(struct wrap_content *content);
	void (*show_fdinfo)(struct wrap_content *content, struct seq_file *m);
	int (*get_mappable)(struct wrap_content *content, struct device *dev,
			    union wrapfd_mappable *mappable);
	void (*put_mappable)(struct wrap_content *content,
			    union wrapfd_mappable *mappable);
	int (*ioctl)(struct wrap_content *content,
		     unsigned int cmd, unsigned long arg);
};

/* Abstract wrap content to be embedded in a concrete content object. */
struct wrap_content {
	struct wrap_content_operations *ops;
	bool close_on_exec;
	/*
	 * One reference is held by the wrap context and one by each listener
	 * which was neither notified nor deleted yet.
	 */
	refcount_t refcnt;
	spinlock_t lock; /* protects listeners */
	struct list_head listeners;
};

/* dmabuf content */
struct wrap_content_dmabuf {
	struct wrap_content content;
	struct dma_buf *dmabuf;
	/*
	 * This map is used for clearing. No explicit synchronization is required, since the buffer
	 * is only cleared during the rewrap and empty operations, at which point the content is not
	 * visible to other threads.
	 */
	struct iosys_map map;
	bool writable;
};

struct data_segment {
	loff_t offs;
	size_t len;
};

struct wrap_io_ctx {
	u8 *bounce_bufs[MAX_NR_BOUNCE_BUFS];
	u8 *dst_buf;
	size_t start_bounce_len;
	size_t end_bounce_len;
	struct file *file;
	loff_t buf_offs;
	struct data_segment file_seg;
	/* The portion of the buffer that we read the file contents into without bouncing. */
	struct data_segment dio_buf_seg;
	long ret;
	size_t bytes_read;
	struct wrap_io_req *reqs;
	unsigned int nr_reqs;
	spinlock_t lock;
	struct completion io_done;
};

struct wrap_io_req {
	struct kiocb kiocb;
	struct iov_iter iter;
	struct kvec iov[MAX_NR_KVECS];
	struct data_segment file_seg;
	struct wrap_io_ctx *io_ctx;
};

struct dmabuf_load_param {
	struct dma_buf *dmabuf;
	struct iosys_map map;
	struct wrap_io_ctx io_ctx;
};

static int nonzero_ulong_param_set(const char *val, const struct kernel_param *kp)
{
	unsigned long res;
	int ret = kstrtoul(val, 0, &res);

	if (ret)
		return ret;
	if (!res)
		return -EINVAL;
	*((unsigned long *)kp->arg) = res;
	return 0;
}

static const struct kernel_param_ops nonzero_param_ops = {
	.set = nonzero_ulong_param_set,
	.get = param_get_ulong,
};

static unsigned long max_nr_load_reqs = 32;
module_param_cb(max_nr_load_reqs, &nonzero_param_ops, &max_nr_load_reqs, 0644);

static unsigned long min_bytes_per_req = SZ_1M;
module_param_cb(min_bytes_per_req, &nonzero_param_ops, &min_bytes_per_req, 0644);

static void dmabuf_get_content_attribs(struct wrap_content *content,
				       struct content_attribs *attrs)
{
	struct wrap_content_dmabuf *dmabuf_content;

	dmabuf_content = container_of(content, struct wrap_content_dmabuf,
				      content);
	attrs->writable = dmabuf_content->writable;
	attrs->size = dmabuf_content->dmabuf->size;
}

static int dmabuf_content_clear_prepare(struct wrap_content *content)
{
	struct wrap_content_dmabuf *dmabuf_content;
	struct dma_buf *dmabuf;
	struct iosys_map map;
	int ret;

	dmabuf_content = container_of(content, struct wrap_content_dmabuf, content);
	dmabuf = dmabuf_content->dmabuf;
	ret = dma_buf_begin_cpu_access(dmabuf, DMA_BIDIRECTIONAL);
	if (ret)
		return ret;

	ret = dma_buf_vmap_unlocked(dmabuf, &map);
	if (ret)
		goto err_end_cpu;

	if (map.is_iomem)
		ret = -EINVAL;
	else
		dmabuf_content->map = map;

	if (ret)
		dma_buf_vunmap_unlocked(dmabuf, &map);
err_end_cpu:
	if (ret)
		dma_buf_end_cpu_access(dmabuf, DMA_BIDIRECTIONAL);
	return ret;
}

static void dmabuf_content_clear(struct wrap_content *content)
{
	struct wrap_content_dmabuf *dmabuf_content;
	struct dma_buf *dmabuf;

	dmabuf_content = container_of(content, struct wrap_content_dmabuf, content);
	dmabuf = dmabuf_content->dmabuf;
	iosys_map_memset(&dmabuf_content->map, 0, 0, dmabuf->size);
}

static void dmabuf_content_clear_complete(struct wrap_content *content)
{
	struct wrap_content_dmabuf *dmabuf_content;
	struct dma_buf *dmabuf;

	dmabuf_content = container_of(content, struct wrap_content_dmabuf, content);
	dmabuf = dmabuf_content->dmabuf;

	dma_buf_vunmap_unlocked(dmabuf, &dmabuf_content->map);
	iosys_map_clear(&dmabuf_content->map);
	dma_buf_end_cpu_access(dmabuf, DMA_BIDIRECTIONAL);
}

static size_t dio_aligned_len(loff_t file_offs, size_t len)
{
	/*
	 * File offset and read length must be page aligned for direct I/O requests, so page align
	 * the start and end of the read to figure out how much we'll actually be reading from the
	 * file.
	 */
	return PAGE_ALIGN(file_offs + len) - PAGE_ALIGN_DOWN(file_offs);
}

static void async_io_complete(struct kiocb *kiocb, long ret)
{
	struct wrap_io_req *req = container_of(kiocb, struct wrap_io_req, kiocb);
	struct wrap_io_ctx *io_ctx = req->io_ctx;
	unsigned long flags;

	spin_lock_irqsave(&io_ctx->lock, flags);
	if (ret < 0 && !io_ctx->ret)
		io_ctx->ret = ret;
	else if (ret > 0)
		io_ctx->bytes_read += ret;

	io_ctx->nr_reqs--;

	if (!io_ctx->nr_reqs)
		complete(&io_ctx->io_done);
	spin_unlock_irqrestore(&io_ctx->lock, flags);
}

static void init_io_req(struct wrap_io_ctx *io_ctx, struct wrap_io_req *req, loff_t req_file_offs,
			size_t req_len)
{
	unsigned int nr_segs = 0;
	loff_t global_file_offset;
	loff_t global_dio_file_offset;

	/*
	 * These are global in the context of the overall I/O request. The first represents the
	 * offset into the file at which we start reading from for the overall request. The second
	 * is the offset at which we read from the file directly into the destination buffer.
	 */
	global_file_offset = PAGE_ALIGN_DOWN(io_ctx->file_seg.offs);
	global_dio_file_offset = global_file_offset + io_ctx->start_bounce_len;

	init_sync_kiocb(&req->kiocb, io_ctx->file);
	req->kiocb.ki_pos = req_file_offs;
	req->kiocb.ki_flags |= IOCB_DIRECT;
	req->kiocb.ki_complete = async_io_complete;
	req->file_seg.offs = req_file_offs;
	req->file_seg.len = req_len;
	req->io_ctx = io_ctx;

	/*
	 * If there's a start bounce buffer, it's always for the first page in the overall read
	 * request.
	 */
	if (io_ctx->start_bounce_len && (req_file_offs == global_file_offset)) {
		req->iov[nr_segs].iov_base = io_ctx->bounce_bufs[0];
		req->iov[nr_segs].iov_len = io_ctx->start_bounce_len;
		req_len -= io_ctx->start_bounce_len;
		req_file_offs += io_ctx->start_bounce_len;
		nr_segs++;
	}

	/*
	 * Handle the case where the sub-request pertains to data copied directly from the file to
	 * the destination buffer.
	 */
	if (req_len && io_ctx->dio_buf_seg.len && global_dio_file_offset <= req_file_offs &&
	    req_file_offs < global_dio_file_offset + io_ctx->dio_buf_seg.len) {
		size_t dio_len;

		/*
		 * The offset into the buffer for this request should be the base of where we start
		 * reading directly into it, plus how much we've already read into the region in
		 * previous requests.
		 */
		req->iov[nr_segs].iov_base = io_ctx->dst_buf + io_ctx->dio_buf_seg.offs +
					     (req_file_offs - global_dio_file_offset);
		/*
		 * The amount of data to read is the smaller of the two terms:
		 *
		 * 1. How much data is left for this request.
		 * 2. How much data there is left in the file region that gets loaded directly
		 * into the buffer, which is taken as the difference between the current position
		 * in the file and the end of that region.
		 */
		dio_len = min_t(size_t, req_len, global_dio_file_offset + io_ctx->dio_buf_seg.len -
				req_file_offs);
		req->iov[nr_segs].iov_len = dio_len;
		req_len -= dio_len;
		req_file_offs += dio_len;
		nr_segs++;
	}

	if (req_len && io_ctx->end_bounce_len) {
		/*
		 * The offset into the file that is copied into the end bounce buffer(s) for the
		 * overall request.
		 */
		loff_t global_end_bounce_file_offs = global_file_offset +
						dio_aligned_len(io_ctx->file_seg.offs,
								io_ctx->file_seg.len) -
						io_ctx->end_bounce_len;
		int start_bounce_idx;

		/*
		 * The last two pages in the overall read request can be bounce pages, so we
		 * calculate which pages to use here. If there's a bounce page at the beginning,
		 * then start at index 1.
		 *
		 * Since we know the file offset that corresponds to the start of the file data
		 * that will be copied into the end pages and the length, we use that and our
		 * current position to track which one of the end pages to use.
		 */
		start_bounce_idx = (io_ctx->start_bounce_len ? 1 : 0) +
				   ((req_file_offs - global_end_bounce_file_offs) / PAGE_SIZE);

		WARN_ON(req_len > PAGE_SIZE * 2);

		while (req_len) {
			req->iov[nr_segs].iov_base = io_ctx->bounce_bufs[start_bounce_idx];
			req->iov[nr_segs].iov_len = PAGE_SIZE;
			req_len -= PAGE_SIZE;
			nr_segs++;
			start_bounce_idx++;
		}
	}

	WARN_ON(req_len);

	iov_iter_kvec(&req->iter, ITER_DEST, req->iov, nr_segs, req->file_seg.len);
}

static int prepare_read_reqs(struct wrap_io_ctx *io_ctx)
{
	struct wrap_io_req *reqs;
	unsigned int nr_reqs, i;
	loff_t cur_file_offs;
	size_t remaining_len = dio_aligned_len(io_ctx->file_seg.offs, io_ctx->file_seg.len);
	size_t len_per_req;

	/*
	 * Try to split the I/O request evenly into MAX_NR_LOAD_REQS pieces, as long as each piece
	 * is at least MIN_BYTES_PER_REQ in size, but no larger than MAX_RW_COUNT, since the VFS
	 * layer cannot handle anything larger than that in one invocation.
	 *
	 * PAGE_ALIGN the length to ensure direct I/O requirements are upheld.
	 */
	len_per_req = PAGE_ALIGN(clamp_t(size_t, remaining_len / max_nr_load_reqs,
					 min_bytes_per_req, MAX_RW_COUNT));

	nr_reqs = DIV_ROUND_UP(remaining_len, len_per_req);

	/* nr_reqs could be large, so use kvcalloc() just in case. */
	reqs = kvzalloc_objs(*reqs, nr_reqs);
	if (!reqs)
		return -ENOMEM;

	cur_file_offs = PAGE_ALIGN_DOWN(io_ctx->file_seg.offs);

	for (i = 0; i < nr_reqs; i++) {
		size_t req_len = min(len_per_req, remaining_len);

		init_io_req(io_ctx, &reqs[i], cur_file_offs, req_len);
		cur_file_offs += req_len;
		remaining_len -= req_len;
	}

	io_ctx->reqs = reqs;
	io_ctx->nr_reqs = nr_reqs;
	return 0;
}

/*
 * Splits an I/O request into at most 4 segments: a start bounce page for when the file or
 * buffer offsets are unaligned to avoid overwriting any of the existing data in the first page,
 * a middle segment that writes directly into the buffer, and a final segment that covers the
 * remainder with at most 2 bounce pages.
 *
 * When using bounce pages, a full page is copied from the file as part of the I/O request, and only
 * the parts that are needed are copied into the buffer later. Since the first page of the I/O
 * request may also need to be bounced, the middle segment of the I/O request, which is read
 * directly into the buffer if there is enough space, may need to be moved back to its final
 * destination, which also happens later.
 *
 * All of the logic to shuttle the buffer contents to their final destination is in
 * wrap_io_complete().
 */
static int wrap_io_prepare(struct file *file, loff_t file_offs, u8 *dst_buf, loff_t buf_offs,
			   loff_t len, struct wrap_io_ctx *io_ctx)
{
	u8 *bounce_bufs[MAX_NR_BOUNCE_BUFS] = {};
	size_t start_bounce_len = 0;
	loff_t dio_buf_offs = buf_offs;
	size_t dio_buf_len = 0;
	loff_t dio_buf_limit;
	size_t end_bounce_len;
	size_t nr_bounce_pages;
	size_t file_read_len = dio_aligned_len(file_offs, len);
	loff_t buf_end = buf_offs + len;
	int i, ret = 0;

	/*
	 * If either the file or buffer offset are unaligned, then using direct I/O into the first
	 * page of the buffer will overwrite some of the data that is already there. Allocate a
	 * bounce page for that scenario, and later only copy the amount of data that belongs in the
	 * first page.
	 */
	if (!PAGE_ALIGNED(file_offs | buf_offs)) {
		/*
		 * The contents of interest in this bounce page will be copied to the buffer
		 * starting at buf_offs after the direct I/O request completes. The amount of data
		 * copied will be everything in the bounce page after file_offset bytes.
		 *
		 * Therefore, the next address where data needs to be read into is buf_offs +
		 * (PAGE_SIZE - offset_in_page(file_offs)). However, this address may not be
		 * page aligned, and therefore not suitable for direct I/O, so page align it.
		 *
		 * This means that the data will need to be shifted backwards if it is read into
		 * the buffer directly.
		 */
		dio_buf_offs = PAGE_ALIGN(buf_offs + PAGE_SIZE - offset_in_page(file_offs));
		start_bounce_len = PAGE_SIZE;
	}

	/*
	 * Read as much as possible directly into the buffer without causing any overwrites beyond
	 * the range we're reading into, and since direct I/O is done in units of pages,
	 * ensure that there is at least a page to read.
	 */
	if (!check_sub_overflow(buf_end, PAGE_SIZE, &dio_buf_limit) &&
	    dio_buf_offs <= dio_buf_limit)
		dio_buf_len = PAGE_ALIGN_DOWN(buf_end) - dio_buf_offs;

	/*
	 * Bounce the remainder, which is capped at 2 pages, since we may have shifted the data
	 * earlier, because of the buffer offset by at most one page, and then any other data
	 * at the tail which may cross into another page.
	 */
	end_bounce_len = file_read_len - start_bounce_len - dio_buf_len;
	WARN_ON(end_bounce_len > PAGE_SIZE * 2);

	nr_bounce_pages = (start_bounce_len + end_bounce_len) / PAGE_SIZE;
	for (i = 0; i < nr_bounce_pages; i++) {
		bounce_bufs[i] = (u8 *)get_zeroed_page(GFP_KERNEL);
		if (!bounce_bufs[i]) {
			ret = -ENOMEM;
			goto err_free_bounce_pages;
		}
	}

	memset(io_ctx, 0, sizeof(*io_ctx));
	memcpy(io_ctx->bounce_bufs, bounce_bufs, sizeof(io_ctx->bounce_bufs));
	io_ctx->dst_buf = dst_buf;
	io_ctx->start_bounce_len = start_bounce_len;
	io_ctx->end_bounce_len = end_bounce_len;
	io_ctx->file = file;
	io_ctx->buf_offs = buf_offs;
	io_ctx->file_seg.offs = file_offs;
	io_ctx->file_seg.len = len;
	io_ctx->dio_buf_seg.offs = dio_buf_offs;
	io_ctx->dio_buf_seg.len = dio_buf_len;
	spin_lock_init(&io_ctx->lock);
	init_completion(&io_ctx->io_done);

	ret = prepare_read_reqs(io_ctx);
	if (ret)
		goto err_free_bounce_pages;

	return 0;

err_free_bounce_pages:
	/* free_page() checks that the provided address is not NULL. */
	for (i = 0; i < nr_bounce_pages; i++)
		free_page((unsigned long)bounce_bufs[i]);
	return ret;

}

static int wrap_io_read(struct wrap_io_ctx *io_ctx)
{
	ssize_t ret;
	unsigned int i, nr_reqs;

	/*
	 * io_ctx->nr_reqs is manipulated from async_io_complete(), to determine when the I/O is
	 * complete, so cache it before it can be manipulated. No lock is required here since we
	 * haven't started reading anything yet.
	 */
	nr_reqs = io_ctx->nr_reqs;

	for (i = 0; i < nr_reqs; i++) {
		struct wrap_io_req *req = &io_ctx->reqs[i];

		/*
		 * ret == -EIOCBQUEUED => I/O request was queued successfully.
		 * ret >= 0 => I/O request was satisfied synchronously.
		 * ret < 0 => error.
		 *
		 * If an error is encountered, record the first one. We have to call
		 * async_io_complete() if the request is not being processed asynchronously to
		 * ensure that the nr_reqs context field is decremented properly so that we don't
		 * block indefinitely in the wait_for_completion() call later.
		 */
		ret = vfs_iocb_iter_read(io_ctx->file, &req->kiocb, &req->iter);
		if (ret != -EIOCBQUEUED)
			async_io_complete(&req->kiocb, ret);
	}

	wait_for_completion(&io_ctx->io_done);

	if (io_ctx->ret)
		return io_ctx->ret;

	/* File was too short / early EOF. */
	return io_ctx->bytes_read < offset_in_page(io_ctx->file_seg.offs) + io_ctx->file_seg.len ?
	       -EINVAL : 0;
}

static void wrap_io_complete(struct wrap_io_ctx *io_ctx)
{
	u8 *dst, *src, *dio_start;
	size_t tot_len, len;
	unsigned int cur_bounce_page = 0;
	loff_t file_offs = io_ctx->file_seg.offs;
	int i;

	if (io_ctx->ret ||
	    (io_ctx->bytes_read < (offset_in_page(file_offs) + io_ctx->file_seg.len)))
		goto out;

	tot_len = io_ctx->file_seg.len;
	dst = io_ctx->dst_buf + io_ctx->buf_offs;

	if (io_ctx->start_bounce_len) {
		src = io_ctx->bounce_bufs[cur_bounce_page] + offset_in_page(file_offs);
		/* Handle the case where all of the requested data is in the first bounce page. */
		len = min(tot_len, PAGE_SIZE - offset_in_page(file_offs));
		memcpy(dst, src, len);
		dst += len;
		tot_len -= len;
		cur_bounce_page++;
	}

	if (io_ctx->dio_buf_seg.len) {
		dio_start = io_ctx->dst_buf + io_ctx->dio_buf_seg.offs;
		len = min(tot_len, io_ctx->dio_buf_seg.len);

		/*
		 * If there's anything that was copied directly into the dmabuf, check to make sure
		 * it's in the right place. Shift it back if it's not.
		 */
		if (dio_start != dst)
			memmove(dst, dio_start, len);

		dst += len;
		tot_len -= len;
	}

	for (i = 0; i < io_ctx->end_bounce_len / PAGE_SIZE; i++) {
		src = io_ctx->bounce_bufs[cur_bounce_page];
		len = min_t(size_t, tot_len, PAGE_SIZE);
		memcpy(dst, src, len);
		dst += len;
		tot_len -= len;
		cur_bounce_page++;
	}

	WARN_ON(tot_len);

out:
	kvfree(io_ctx->reqs);
	for (i = 0; i < ((io_ctx->start_bounce_len + io_ctx->end_bounce_len) / PAGE_SIZE); i++)
		free_page((unsigned long)io_ctx->bounce_bufs[i]);

}

static int dmabuf_content_load_prepare(struct file *file, struct dma_buf *dmabuf, loff_t file_offs,
				       loff_t buf_offs, loff_t len, struct dmabuf_load_param *param)
{
	struct iosys_map map;
	loff_t buf_end;
	int ret;

	/* We will only write into buf_offs + len, so no need to page-align the length here. */
	if (check_add_overflow(buf_offs, len, &buf_end))
		return -EINVAL;

	if (buf_end > dmabuf->size)
		return -EINVAL;

	ret = dma_buf_begin_cpu_access(dmabuf, DMA_BIDIRECTIONAL);
	if (ret)
		return ret;

	ret = dma_buf_vmap_unlocked(dmabuf, &map);
	if (ret)
		goto err_end_access;

	if (map.is_iomem) {
		ret = -EINVAL;
		goto err_unmap;
	}

	ret = wrap_io_prepare(file, file_offs, map.vaddr, buf_offs, len, &param->io_ctx);
	if (ret < 0)
		goto err_unmap;

	param->dmabuf = dmabuf;
	param->map = map;
	return 0;

err_unmap:
	dma_buf_vunmap_unlocked(dmabuf, &map);
err_end_access:
	dma_buf_end_cpu_access(dmabuf, DMA_BIDIRECTIONAL);
	return ret;
}

static void dmabuf_content_load_complete(struct dmabuf_load_param *param)
{
	wrap_io_complete(&param->io_ctx);
	dma_buf_vunmap_unlocked(param->dmabuf, &param->map);
	dma_buf_end_cpu_access(param->dmabuf, DMA_BIDIRECTIONAL);
}

static int dmabuf_content_load(struct wrap_content *content, struct file *file,
			       loff_t file_offs, loff_t buf_offs, loff_t len)
{
	struct wrap_content_dmabuf *dmabuf_content;
	struct dmabuf_load_param param;
	int ret;

	dmabuf_content = container_of(content, struct wrap_content_dmabuf,
				      content);
	ret = dmabuf_content_load_prepare(file, dmabuf_content->dmabuf, file_offs, buf_offs, len,
					  &param);
	if (ret < 0)
		return ret;

	ret = wrap_io_read(&param.io_ctx);
	dmabuf_content_load_complete(&param);
	return ret;
}

static struct wrap_content *
dmabuf_content_make_writable(struct wrap_content *content, bool writable)
{
	struct wrap_content_dmabuf *dmabuf_content;

	dmabuf_content = container_of(content, struct wrap_content_dmabuf,
				      content);
	if (writable && !(dmabuf_content->dmabuf->file->f_mode & FMODE_WRITE))
		return ERR_PTR(-EACCES);

	dmabuf_content->writable = writable;

	return content;
}

static bool dmabuf_content_is_writable(struct wrap_content *content)
{
	struct wrap_content_dmabuf *dmabuf_content;

	dmabuf_content = container_of(content, struct wrap_content_dmabuf,
				      content);

	return dmabuf_content->writable && !!(dmabuf_content->dmabuf->file->f_mode & FMODE_WRITE);
}

static loff_t dmabuf_content_llseek(struct wrap_content *content, loff_t offs, int whence)
{
	struct wrap_content_dmabuf *dmabuf_content;
	struct file *file;

	dmabuf_content = container_of(content, struct wrap_content_dmabuf,
				      content);
	file = dmabuf_content->dmabuf->file;

	return file->f_op->llseek(file, offs, whence);
}

static int dmabuf_content_mmap(struct wrap_content *content,
			       struct vm_area_struct *vma)
{
	struct wrap_content_dmabuf *dmabuf_content;
	int ret;

	dmabuf_content = container_of(content, struct wrap_content_dmabuf,
				      content);

	ret = dma_buf_mmap(dmabuf_content->dmabuf, vma, vma->vm_pgoff);
	if (ret)
		return ret;

	return 0;
}

static void dmabuf_content_free(struct wrap_content *content)
{
	struct wrap_content_dmabuf *dmabuf_content;

	dmabuf_content = container_of(content, struct wrap_content_dmabuf,
				      content);
	if (dmabuf_content->dmabuf)
		dma_buf_put(dmabuf_content->dmabuf);
	kfree(dmabuf_content);
}

static void dmabuf_content_show_fdinfo(struct wrap_content *content,
				       struct seq_file *m)
{
	struct wrap_content_dmabuf *dmabuf_content;
	struct dma_buf *dmabuf;

	dmabuf_content = container_of(content, struct wrap_content_dmabuf,
				      content);
	seq_printf(m, "type:\tdmabuf\n");

	dmabuf = dmabuf_content->dmabuf;
	seq_printf(m, "size:\t%zu\n", dmabuf->size);
	/* Don't count the temporary reference taken inside procfs seq_show */
	seq_printf(m, "count:\t%ld\n", file_count(dmabuf->file) - 1);
	seq_printf(m, "exp_name:\t%s\n", dmabuf->exp_name);
	spin_lock(&dmabuf->name_lock);
	if (dmabuf->name)
		seq_printf(m, "name:\t%s\n", dmabuf->name);
	spin_unlock(&dmabuf->name_lock);
}

static int
dmabuf_content_get_mappable(struct wrap_content *content, struct device *dev,
			    union wrapfd_mappable *mappable)
{
	struct wrap_content_dmabuf *dmabuf_content;

	dmabuf_content = container_of(content, struct wrap_content_dmabuf,
				      content);
	mappable->dmabuf = dmabuf_content->dmabuf;

	return 0;
}

static int dmabuf_content_ioctl(struct wrap_content *content,
				unsigned int cmd, unsigned long arg)
{
	struct wrap_content_dmabuf *dmabuf_content;
	struct file *file;

	dmabuf_content = container_of(content, struct wrap_content_dmabuf,
				      content);
	file = dmabuf_content->dmabuf->file;

	if (in_compat_syscall())
		return file->f_op->compat_ioctl(file, cmd, arg);

	return file->f_op->unlocked_ioctl(file, cmd, arg);

}

static struct wrap_content_operations dmabuf_content_ops = {
	.get_content_attribs	= dmabuf_get_content_attribs,
	.clear_prepare		= dmabuf_content_clear_prepare,
	.clear			= dmabuf_content_clear,
	.clear_complete		= dmabuf_content_clear_complete,
	.load			= dmabuf_content_load,
	.llseek			= dmabuf_content_llseek,
	.mmap			= dmabuf_content_mmap,
	.make_writable		= dmabuf_content_make_writable,
	.is_writable		= dmabuf_content_is_writable,
	.free			= dmabuf_content_free,
	.show_fdinfo		= dmabuf_content_show_fdinfo,
	.get_mappable		= dmabuf_content_get_mappable,
	.ioctl			= dmabuf_content_ioctl,
};

static struct wrap_content *alloc_dmabuf_content(struct dma_buf *dmabuf,
						 bool writable)
{
	struct wrap_content_dmabuf *dmabuf_content;

	dmabuf_content = kmalloc_obj(*dmabuf_content);
	if (!dmabuf_content)
		return ERR_PTR(-ENOMEM);

	get_dma_buf(dmabuf);
	dmabuf_content->dmabuf = dmabuf;
	dmabuf_content->writable = writable;
	dmabuf_content->content.ops = &dmabuf_content_ops;
	iosys_map_clear(&dmabuf_content->map);

	return &dmabuf_content->content;
}

/* Generic wrapfd */
struct wrap_owner {
	struct mm_struct *mm;
	pid_t pid;
	struct device *dev;
	struct mm_struct *dropped_mm;
	struct device *dropped_dev;
};

struct wrap_ctx_mapping {
	refcount_t refcnt;
	struct file *file;
	struct wrap_ctx *ctx;
	const struct vm_operations_struct *content_vm_ops;
	struct vm_operations_struct vm_ops;
};

struct wrap_ctx {
	struct wrap_content *content;
	spinlock_t lock; /* protects all fields below */
	struct wrap_owner owner;
	bool allow_guests;
	unsigned long map_count;
	unsigned long use_count;
	bool unusable;
	struct list_head event_list;
	bool make_inode;
};

/*
 * One reference is held by the creator of the listener until it calls
 * wrapfd_del_listener() and one by notify_content_release() while it is
 * notifying the listener. This keeps the handle valid until it is deleted,
 * whether or not the listener was notified, and keeps the listener around
 * if it is deleted while being notified.
 */
struct wrapfd_content_listener {
	const struct wrapfd_listener_operations *ops;
	void *param;
	refcount_t refcnt;
	/*
	 * Points back to the content while holding a content->refcnt. Reset
	 * with xchg() by notify_content_release() when it picks the listener
	 * for notification and by wrapfd_del_listener(). The one which finds
	 * it set owns the listener: it is the only one allowed to touch the
	 * list node and it has to drop the content reference.
	 */
	struct wrap_content *content;
	/* Node in content->listeners, protected by content->lock */
	struct list_head list;
	/*
	 * The task which picked the listener for notification, set from the
	 * moment the listener is picked until all listeners of the content
	 * have been notified.
	 */
	struct task_struct *notifier;
	/* Set while on_content_release of this listener is running. */
	bool in_callback;
	/* Completed once on_content_release has returned. */
	struct completion comp;
};

struct file_monitor {
	struct wait_queue_head wait_queue;
	atomic_t events_pending;
	struct list_head event_list;
	spinlock_t event_lock; /* protects event_list and ID counter */
	__u64 next_id;
};

struct wrap_event_info {
	/* Links to file and wrap_ctx */
	struct file_monitor *file_mon;
	struct wrap_ctx *ctx;
	/* Nodes in wrap_ctx.event_list and file_monitor.event_list */
	struct list_head file_list;
	struct list_head ctx_list;
	/* Event attributes and states */
	unsigned int monitored;
	unsigned int triggered;
	__u64 timestamp;
	__u64 id;
};

static struct wrap_event_info *
find_wrap_event_info_by_ctx(struct file_monitor *file_mon, struct wrap_ctx *ctx)
{
	struct wrap_event_info *event_info;

	assert_spin_locked(&ctx->lock);
	assert_spin_locked(&file_mon->event_lock);
	list_for_each_entry(event_info, &ctx->event_list, ctx_list) {
		if (file_mon == event_info->file_mon)
			return event_info;
	}

	return NULL;
}

static void
init_wrap_event_info(struct wrap_event_info *event_info, struct file_monitor *file_mon,
		     struct wrap_ctx *ctx)
{
	assert_spin_locked(&ctx->lock);
	assert_spin_locked(&file_mon->event_lock);
	event_info->file_mon = file_mon;
	event_info->ctx = ctx;
	event_info->id = file_mon->next_id++;
	list_add(&event_info->file_list, &file_mon->event_list);
	list_add(&event_info->ctx_list, &ctx->event_list);
}

static void free_wrap_event_info(struct wrap_event_info *event_info)
{
	assert_spin_locked(&event_info->ctx->lock);
	assert_spin_locked(&event_info->file_mon->event_lock);

	list_del(&event_info->file_list);
	list_del(&event_info->ctx_list);
	kfree(event_info);
}

static void generate_event(struct wrap_ctx *ctx, unsigned long event)
{
	struct wrap_event_info *event_info;

	assert_spin_locked(&ctx->lock);
	list_for_each_entry(event_info, &ctx->event_list, ctx_list) {
		struct file_monitor *file_mon = event_info->file_mon;

		if (!(event_info->monitored & event))
			continue;

		/* Generate the event */
		spin_lock(&file_mon->event_lock);
		event_info->triggered |= event;
		event_info->timestamp = ktime_get_ns();
		if (atomic_cmpxchg(&file_mon->events_pending, 0, 1) == 0)
			wake_up_interruptible(&file_mon->wait_queue);
		spin_unlock(&file_mon->event_lock);
	}
}

static struct wrap_ctx *create_wrap_ctx(void)
{
	struct wrap_ctx *ctx;

	ctx = kzalloc_obj(*ctx);
	if (!ctx)
		return NULL;

	spin_lock_init(&ctx->lock);
	INIT_LIST_HEAD(&ctx->event_list);

	return ctx;
}

static inline void wrap_ctx_lock(struct wrap_ctx *ctx)
	__acquires(&ctx->lock)
{
	spin_lock(&ctx->lock);
}

static inline void wrap_ctx_unlock(struct wrap_ctx *ctx)
	__releases(&ctx->lock)
{
	struct mm_struct *mm = ctx->owner.dropped_mm;
	struct device *dev = ctx->owner.dropped_dev;

	if (mm)
		ctx->owner.dropped_mm = NULL;
	else if (dev)
		ctx->owner.dropped_dev = NULL;
	spin_unlock(&ctx->lock);

	/* Neither of these should be invoked with a spinlock held. */
	if (mm)
		mmdrop(mm);
	else if (dev)
		put_device(dev);
}

static inline void __reset_owner(struct wrap_ctx *ctx)
{
	assert_spin_locked(&ctx->lock);
	if (ctx->owner.mm) {
		/*
		 * Defer mmdrop() until wrap_ctx_unlock() so it is not invoked
		 * while holding ctx->lock.
		 */
		WARN_ON_ONCE(ctx->owner.dropped_mm);
		ctx->owner.dropped_mm = ctx->owner.mm;
		ctx->owner.mm = NULL;
	} else if (ctx->owner.dev) {
		/*
		 * put_device() cannot be called with a spinlock held, so store it here, and free it
		 * later in wrap_ctx_unlock(), after dropping the lock.
		 */
		WARN_ON_ONCE(ctx->owner.dropped_dev);
		ctx->owner.dropped_dev = ctx->owner.dev;
		ctx->owner.dev = NULL;
	}
}

static inline void reset_owner(struct wrap_ctx *ctx)
{
	assert_spin_locked(&ctx->lock);
	__reset_owner(ctx);
	ctx->allow_guests = false;
	generate_event(ctx, WRAPFD_EVENT_UNOWN);
}

static inline struct mm_struct *get_valid_owner_mm(struct wrap_ctx *ctx)
{
	assert_spin_locked(&ctx->lock);

	if (!ctx->owner.mm)
		return NULL;

	/* If all threads in the owning process exited (passed exit_mm), reset the owner. */
	if (!atomic_read(&ctx->owner.mm->mm_users))
		reset_owner(ctx);

	return ctx->owner.mm;
}

static inline bool has_owner(struct wrap_ctx *ctx)
{
	return get_valid_owner_mm(ctx) || ctx->owner.dev;
}

static inline bool is_owner_task(struct wrap_ctx *ctx,
				 struct task_struct *task)
{
	struct mm_struct *owner_mm = get_valid_owner_mm(ctx);

	return owner_mm && task && task->mm == owner_mm;
}

static inline bool is_owner_dev(struct wrap_ctx *ctx,
				struct device *dev)
{
	assert_spin_locked(&ctx->lock);
	return dev && ctx->owner.dev == dev;
}

static void put_content(struct wrap_content *content)
{
	if (refcount_dec_and_test(&content->refcnt))
		content->ops->free(content);
}

static void put_listener(struct wrapfd_content_listener *listener)
{
	if (refcount_dec_and_test(&listener->refcnt))
		kfree(listener);
}

/*
 * Notify the listeners of the content. The caller should hold a reference to
 * the content and should have removed it from its context, so that no new
 * listeners can be added while the current ones are being notified.
 */
static void notify_content_release(struct wrap_content *content)
{
	struct wrapfd_content_listener *listener;
	struct wrapfd_content_listener *tmp;
	LIST_HEAD(notify_list);

	/*
	 * Move the listeners into a local list, so that they can be notified
	 * without holding the lock. Listeners in content->listeners can't be
	 * freed while the lock is held, because they are unlinked under the
	 * lock before the reference of their creator is dropped.
	 */
	spin_lock(&content->lock);
	list_for_each_entry_safe(listener, tmp, &content->listeners, list) {
		refcount_inc(&listener->refcnt);
		if (!xchg(&listener->content, NULL)) {
			/*
			 * Lost the race with wrapfd_del_listener(), which is
			 * waiting for the lock to unlink the listener.
			 */
			put_listener(listener);
			continue;
		}
		WRITE_ONCE(listener->notifier, current);
		list_move_tail(&listener->list, &notify_list);
	}
	spin_unlock(&content->lock);

	/* Nobody else touches the claimed listeners and their list nodes. */
	list_for_each_entry(listener, &notify_list, list) {
		listener->in_callback = true;
		listener->ops->on_content_release(listener->param);
		listener->in_callback = false;
		/* Let wrapfd_del_listener() called from another task proceed. */
		complete(&listener->comp);
		/*
		 * Drop the content reference of the listener, so that a
		 * listener which is not deleted yet does not keep the content
		 * around. The caller still holds its reference.
		 */
		put_content(content);
	}

	list_for_each_entry_safe(listener, tmp, &notify_list, list) {
		list_del_init(&listener->list);
		WRITE_ONCE(listener->notifier, NULL);
		put_listener(listener);
	}
}

static void destroy_wrap_ctx(struct wrap_ctx *ctx)
{
	struct wrap_event_info *event_info, *tmp;
	struct wrap_content *content = NULL;

	wrap_ctx_lock(ctx);
	if (ctx->content) {
		content = ctx->content;
		ctx->content = NULL;
	}

	list_for_each_entry_safe(event_info, tmp, &ctx->event_list, ctx_list) {
		struct file_monitor *file_mon = event_info->file_mon;

		spin_lock(&file_mon->event_lock);
		free_wrap_event_info(event_info);
		spin_unlock(&file_mon->event_lock);
	}

	__reset_owner(ctx);
	wrap_ctx_unlock(ctx);

	if (content) {
		notify_content_release(content);
		put_content(content);
	}

	kfree(ctx);

}

static inline int publish_wrap(struct wrap_ctx *ctx,
			       struct wrap_content *old_content,
			       struct wrap_content *content)
{
	struct content_attribs attrs;
	struct file *file;
	int err;
	int fd, flags;

	content->ops->get_content_attribs(content, &attrs);
	fd = get_unused_fd_flags(0);
	if (fd < 0)
		return fd;

	flags = attrs.writable ? O_RDWR : O_RDONLY;

	if (ctx->make_inode)
		file = anon_inode_create_getfile("[wrapfd]", &wrap_fops, ctx, flags, NULL);
	else
		file = anon_inode_getfile("[wrapfd]", &wrap_fops, ctx, flags);
	if (IS_ERR(file)) {
		err = PTR_ERR(file);
		goto put_fd;
	}

	if (old_content == content) {
		err = old_content->ops->clear_prepare(old_content);
		if (err)
			goto put_file;

		notify_content_release(old_content);
		old_content->ops->clear(old_content);
		old_content->ops->clear_complete(old_content);
	}

	/*
	 * Anonymous inodes are created with size == 0. To ensure that calls
	 * like fstat() work as expected, copy the size from the buffer we are
	 * wrapping. However, this can only be done safely on inodes that
	 * are not the singleton anonymous inode.
	 */
	if (ctx->make_inode)
		i_size_write(file_inode(file), attrs.size);
	ctx->content = content;
	/* Set FD_CLOEXEC flag for wrapfd the same as its content */
	set_close_on_exec(fd, content->close_on_exec ? 1 : 0);
	fd_install(fd, file);

	return fd;
put_file:
	/*
	 * wrap_release() is going to be invoked on this file when fput() is invoked, since there's
	 * only one reference to it. If wrap_release() frees the content and ctx structures, it
	 * leaves the caller with dangling pointers. So, clear the private_data field to NULL so
	 * that resource cleanup is deferred to the caller to avoid potential
	 * use-after/double-frees.
	 */
	file->private_data = NULL;
	fput(file);
put_fd:
	put_unused_fd(fd);
	return err;
}

static bool context_use(struct wrap_ctx *ctx)
{
	assert_spin_locked(&ctx->lock);
	if (ctx->unusable)
		return false;
	ctx->use_count++;
	return true;
}

static void context_unuse(struct wrap_ctx *ctx)
{
	assert_spin_locked(&ctx->lock);
	if (WARN_ON(ctx->unusable))
		return;
	ctx->use_count--;
}

static int can_modify(struct wrap_ctx *ctx, struct task_struct *task,
		      struct device *dev, bool check_content)
{
	assert_spin_locked(&ctx->lock);
	if (!is_owner_task(ctx, task) && !is_owner_dev(ctx, dev))
		return -EBUSY;

	if (ctx->map_count > 0 || ctx->use_count > 0)
		return -EINVAL;

	if (check_content && !ctx->content)
		return -ENOENT;

	return 0;
}

static int block_usage(struct wrap_ctx *ctx, struct device *dev)
{
	int ret;

	assert_spin_locked(&ctx->lock);
	ret = can_modify(ctx, current, dev, true);
	if (ret)
		return ret;

	/*
	 * The task is the owner, the content can't be modified by other
	 * processes but racing threads of the owner process can still
	 * modify it. Use unusable to prevent that.
	 */
	if (ctx->unusable)
		return -EAGAIN;

	ctx->unusable = true;

	return 0;
}

static void unblock_usage(struct wrap_ctx *ctx)
{
	assert_spin_locked(&ctx->lock);
	if (WARN_ON(!ctx->unusable))
		return;

	ctx->unusable = false;
}

static void wrap_vm_open(struct vm_area_struct *vma)
{
	struct wrap_ctx_mapping *mapping;

	mapping = container_of(vma->vm_ops, struct wrap_ctx_mapping, vm_ops);
	if (mapping->content_vm_ops && mapping->content_vm_ops->open)
		mapping->content_vm_ops->open(vma);

	wrap_ctx_lock(mapping->ctx);
	mapping->ctx->map_count++;
	refcount_inc(&mapping->refcnt);
	generate_event(mapping->ctx, WRAPFD_EVENT_MAP);
	wrap_ctx_unlock(mapping->ctx);
}

static void wrap_vm_close(struct vm_area_struct *vma)
{
	struct wrap_ctx_mapping *mapping;
	struct file *file = NULL;
	struct wrap_ctx *ctx;

	mapping = container_of(vma->vm_ops, struct wrap_ctx_mapping, vm_ops);
	if (mapping->content_vm_ops && mapping->content_vm_ops->close)
		mapping->content_vm_ops->close(vma);

	ctx = mapping->ctx;
	wrap_ctx_lock(ctx);
	if (ctx->map_count > 0)
		ctx->map_count--;
	else
		pr_warn("wrapfd map count underflow\n");
	if (refcount_dec_and_test(&mapping->refcnt)) {
		if (mapping->file)
			file = mapping->file;
		kfree(mapping);
	}
	generate_event(ctx, WRAPFD_EVENT_UNMAP);
	wrap_ctx_unlock(ctx);
	if (file)
		fput(file);
}

static int wrap_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct wrap_ctx *ctx = file->private_data;
	struct wrap_ctx_mapping *mapping;
	struct wrap_content *content;
	bool make_rdonly = false;
	int ret = 0;

	wrap_ctx_lock(ctx);
	if (!ctx->allow_guests && has_owner(ctx) &&
	    !is_owner_task(ctx, current)) {
		ret = -EBUSY;
		goto unlock;
	}

	/*
	 * If usage is blocked, the content is being rewrapped or emptied.
	 * Treat this as if the wrap is already empty.
	 */
	if (!context_use(ctx)) {
		ret = -ENOENT;
		goto unlock;
	}

	content = ctx->content;
	if (!content) {
		ret = -ENOENT;
		goto put_ctx;
	}

	/* Handle read-only content */
	if (content->ops->is_writable &&
	    !content->ops->is_writable(content)) {
		if (vma->vm_flags & VM_WRITE) {
			ret = -EACCES;
			goto put_ctx;
		}
		make_rdonly = !!(vma->vm_flags & VM_MAYWRITE);
	}

	/*
	 * COW-capable mappings can be used to extract the pfn of the different pages that can back
	 * a buffer. In this context, COW-capable mappings do not make much sense, as a COW
	 * allocated page would not be part of the DMABUF's constituent pages anyway, so just forbid
	 * those types of mappings.
	 */
	if (is_cow_mapping(vma->vm_flags)) {
		ret = -EINVAL;
		goto put_ctx;
	}

	/*
	 * wrapfds are not meant to be executable. PROT_EXEC can be set explicitly by the caller,
	 * implicitly in do_mmap() if the process' personality contains the READ_IMPLIES_EXEC flag,
	 * or both.
	 *
	 * On kernel versions 6.15+ SB_I_NOEXEC is set on the anonymous inode superblock via
	 * commit 1ed95281c0c7 ("anon_inode: raise SB_I_NODEV and SB_I_NOEXEC"). So, the
	 * READ_IMPLIES_EXEC flag does not set PROT_EXEC, and if the caller requests it, mmap()
	 * fails with errno set to EPERM. This is only necessary for kernels that do not set
	 * SB_I_NOEXEC on the anonymous inode superblock, so anything prior to 6.15.
	 *
	 * To emulate that as closely as possible, if the process' personality flags contains
	 * READ_IMPLIES_EXEC, and prot contains PROT_READ, then assume it contains PROT_EXEC because
	 * it was set implicitly--even if the caller set it themselves--and clear the corresponding
	 * VM_EXEC flag, as well as VM_MAYEXEC to prevent upgrades via mprotect().
	 *
	 * Otherwise, the caller set PROT_EXEC explicitly, and that is rejected with errno set to
	 * EPERM.
	 *
	 * The catch is that callers with the READ_IMPLIES_EXEC personality flag that explicitly
	 * request PROT_EXEC will succeed, but their mappings will not be executable.
	 */
	if ((current->personality & READ_IMPLIES_EXEC) && (vma->vm_flags & VM_READ)) {
		vm_flags_clear(vma, VM_EXEC);
		vma_set_page_prot(vma);
	}

	if (vma->vm_flags & VM_EXEC) {
		ret = -EPERM;
		goto put_ctx;
	}

	if (content->ops->mmap_prepare) {
		ret = content->ops->mmap_prepare(content, vma);
		if (ret) {
			ret = -EINVAL;
			goto put_ctx;
		}
	}
	/*
	 * Increased map_count prevents changes in the
	 * ownership, rewrapping or emptying the content.
	 * Content is stable.
	 */
	ctx->map_count++;
put_ctx:
	context_unuse(ctx);
unlock:
	wrap_ctx_unlock(ctx);

	if (ret)
		goto err;

	/* If we reached here then ctx->map_count has been incremented */
	mapping = kzalloc_obj(*mapping);
	if (!mapping) {
		ret = -ENOMEM;
		goto err_dec;
	}

	ret = content->ops->mmap(content, vma);
	if (ret)
		goto err_free_mapping;

	if (make_rdonly) {
		/*
		 * content->ops->mmap should not be mapping read-only content
		 * as writable. Either content->ops->is_writable reports
		 * incorrect value or content->ops->mmap is misbehaving.
		 */
		if (unlikely(vma->vm_flags & VM_WRITE)) {
			pr_warn("wrapfd read-only content was mapped as writable\n");
			ret = -EACCES;
			goto err_free_mapping;
		}
		vm_flags_clear(vma, VM_MAYWRITE);
	}
	vm_flags_set(vma, VM_DONTCOPY);

	if (vma->vm_flags & VM_EXEC) {
		pr_warn("wrapfd content cannot be mapped as executable\n");
		ret = -EPERM;
		goto err_free_mapping;
	}
	vm_flags_clear(vma, VM_MAYEXEC);

	wrap_ctx_lock(ctx);
	mapping->content_vm_ops = vma->vm_ops;
	if (vma->vm_ops)
		mapping->vm_ops = *vma->vm_ops;
	mapping->vm_ops.open = wrap_vm_open;
	mapping->vm_ops.close = wrap_vm_close;
	vma->vm_ops = &mapping->vm_ops;
	mapping->ctx = ctx;
	refcount_set(&mapping->refcnt, 1);
	/*
	 * content->ops->mmap might replace original vma->vm_file and vma will
	 * lose its association with the wrapfd file. In such cases we need to
	 * take a reference on the wrapfd file and store it to drop the
	 * refcount mapping is removed.
	 */
	if (vma->vm_file != file)
		mapping->file = get_file(file);
	generate_event(ctx, WRAPFD_EVENT_MAP);
	wrap_ctx_unlock(ctx);

	return 0;
err_free_mapping:
	kfree(mapping);
err_dec:
	wrap_ctx_lock(ctx);
	ctx->map_count--;
	wrap_ctx_unlock(ctx);
err:
	return ret;
}

static loff_t wrap_llseek(struct file *file, loff_t offs, int whence)
{
	struct wrap_ctx *ctx = file->private_data;
	struct wrap_content *content;
	loff_t ret = 0;

	wrap_ctx_lock(ctx);
	if (!ctx->allow_guests && has_owner(ctx) &&
	    !is_owner_task(ctx, current)) {
		ret = -EBUSY;
		goto unlock;
	}

	content = ctx->content;
	if (!content) {
		ret = -ENOENT;
		goto unlock;
	}

	if (!content->ops->llseek) {
		ret = -ESPIPE;
		goto unlock;
	}

	/*
	 * If usage is blocked, the content is being rewrapped or emptied.
	 * Treat this as if the wrap is already empty.
	 */
	if (!context_use(ctx))
		ret = -ENOENT;
unlock:
	wrap_ctx_unlock(ctx);

	if (ret)
		return ret;

	ret = content->ops->llseek(content, offs, whence);

	wrap_ctx_lock(ctx);
	context_unuse(ctx);
	wrap_ctx_unlock(ctx);

	return ret;
}

static int wrap_release(struct inode *ignored, struct file *file)
{
	struct wrap_ctx *ctx = file->private_data;

	if (ctx)
		destroy_wrap_ctx(ctx);

	return 0;
}

static int get_wrap_state(struct wrap_ctx *ctx,
			  struct wrapfd_get_state __user *user_wrapfd_get_state)
{
	struct wrapfd_get_state wrapfd_get_state;

	if (copy_from_user(&wrapfd_get_state, user_wrapfd_get_state,
			   sizeof(wrapfd_get_state)))
		return -EFAULT;

	if (wrapfd_get_state.reserved || wrapfd_get_state.pad)
		return -EINVAL;

	wrap_ctx_lock(ctx);
	/*
	 * If usage is blocked, the content is being rewrapped or emptied.
	 * Treat this as if the wrap is already empty.
	 */
	if (ctx->content && context_use(ctx)) {
		if (ctx->content->ops->is_writable(ctx->content))
			wrapfd_get_state.state = WRAPFD_CONTENT_RDWR;
		else
			wrapfd_get_state.state = WRAPFD_CONTENT_RDONLY;
		context_unuse(ctx);
	} else {
		wrapfd_get_state.state = WRAPFD_CONTENT_EMPTY;
	}
	wrap_ctx_unlock(ctx);

	if (copy_to_user(user_wrapfd_get_state, &wrapfd_get_state,
			 sizeof(wrapfd_get_state)))
		return -EFAULT;

	return 0;
}

static int wrap_file_acquire_ownership(struct wrap_ctx *ctx)
{
	int ret = 0;

	if (!current->mm)
		return -EINVAL;

	wrap_ctx_lock(ctx);

	if (is_owner_task(ctx, current))
		goto unlock;

	if (has_owner(ctx)) {
		ret = -EBUSY;
		goto unlock;
	}

	if (ctx->map_count > 0 || ctx->use_count > 0) {
		ret = -EINVAL;
		goto unlock;
	}

	if (!ctx->content) {
		ret = -ENOENT;
		goto unlock;
	}

	mmgrab(current->mm);
	ctx->owner.mm = current->mm;
	ctx->owner.pid = task_tgid_nr(current);
	generate_event(ctx, WRAPFD_EVENT_OWN);
unlock:
	wrap_ctx_unlock(ctx);

	return ret;
}

static int wrap_file_release_ownership(struct wrap_ctx *ctx)
{
	int ret = 0;

	wrap_ctx_lock(ctx);
	if (!is_owner_task(ctx, current)) {
		ret = -EBUSY;
		goto unlock;
	}
	reset_owner(ctx);
unlock:
	wrap_ctx_unlock(ctx);

	return ret;
}

static int wrap_file_load(struct wrap_ctx *ctx,
			  struct wrapfd_load __user *user_wrapfd_load)
{
	struct wrapfd_load wrapfd_load;
	struct wrap_content *content;
	struct file *file;
	loff_t file_offs;
	loff_t buf_offs;
	loff_t len;
	loff_t end;
	int ret = 0;

	if (copy_from_user(&wrapfd_load, user_wrapfd_load,
			   sizeof(wrapfd_load)))
		return -EFAULT;

	file_offs = wrapfd_load.file_offs;
	buf_offs = wrapfd_load.buf_offs;
	len = wrapfd_load.len;

	if (file_offs < 0 || buf_offs < 0 || len <= 0)
		return -EINVAL;

	if (wrapfd_load.reserved || wrapfd_load.pad)
		return -EINVAL;

	file = fget(wrapfd_load.fd);
	if (!file)
		return -EBADF;

	if (!(file->f_mode & FMODE_READ)) {
		ret = -EBADF;
		goto put_file;
	}

	if (!file->f_op->read_iter) {
		ret = -EINVAL;
		goto put_file;
	}

	if (!(file->f_mode & FMODE_CAN_READ)) {
		ret = -EINVAL;
		goto put_file;
	}

	if (!(file->f_mode & FMODE_CAN_ODIRECT)) {
		ret = -EINVAL;
		goto put_file;
	}

	if (check_add_overflow(file_offs, len, &end)) {
		ret = -EINVAL;
		goto put_file;
	}

	if (end > i_size_read(file_inode(file))) {
		ret = -EINVAL;
		goto put_file;
	}

	wrap_ctx_lock(ctx);
	if (!ctx->allow_guests && has_owner(ctx) &&
	    !is_owner_task(ctx, current))
		ret = -EBUSY;
	else
		ret = context_use(ctx) ? 0 : -ENOENT;
	if (!ret)
		generate_event(ctx, WRAPFD_EVENT_LOAD);
	wrap_ctx_unlock(ctx);

	if (ret)
		goto put_file;

	content = ctx->content;
	if (!content) {
		ret = -ENOENT;
		goto put_ctx;
	}

	if (content->ops->is_writable && !content->ops->is_writable(content)) {
		ret = -EACCES;
		goto put_ctx;
	}

	ret = content->ops->load(content, file, file_offs, buf_offs, len);
put_ctx:
	wrap_ctx_lock(ctx);
	context_unuse(ctx);
	generate_event(ctx, WRAPFD_EVENT_LOAD_DONE);
	wrap_ctx_unlock(ctx);
put_file:
	fput(file);

	return ret;
}

static int wrap_file_rewrap(struct wrap_ctx *ctx,
			    struct wrapfd_rewrap __user *user_wrapfd_rewrap)
{
	struct wrapfd_rewrap wrapfd_rewrap;
	struct wrap_content *new_content;
	struct wrap_content *content;
	struct wrap_ctx *new_ctx;
	bool make_inode, orig_writable;
	int ret = 0;

	if (copy_from_user(&wrapfd_rewrap, user_wrapfd_rewrap,
			   sizeof(wrapfd_rewrap)))
		return -EFAULT;

	if (wrapfd_rewrap.prot & ~(PROT_WRITE | PROT_READ))
		return -EINVAL;

	if (wrapfd_rewrap.reserved || wrapfd_rewrap.pad)
		return -EINVAL;

	wrap_ctx_lock(ctx);
	ret = block_usage(ctx, NULL);
	if (!ret) {
		content = ctx->content;
		ctx->content = NULL;
	}
	make_inode = ctx->make_inode;
	wrap_ctx_unlock(ctx);

	if (ret)
		goto out;

	orig_writable = content->ops->is_writable(content);
	new_content = content->ops->make_writable(content,
				(wrapfd_rewrap.prot & PROT_WRITE) != 0);
	if (IS_ERR(new_content)) {
		ret = PTR_ERR(new_content);
		goto restore_content;
	}
	new_content->close_on_exec = content->close_on_exec;

	new_ctx = create_wrap_ctx();
	if (!new_ctx) {
		ret = -ENOMEM;
		goto free_new_content;
	}
	new_ctx->make_inode = make_inode;

	ret = publish_wrap(new_ctx, content, new_content);
	if (ret < 0)
		goto free_new_ctx;

	if (new_content != content) {
		/* The content got replaced, let its listeners know. */
		notify_content_release(content);
		put_content(content);
	}

	wrap_ctx_lock(ctx);
	unblock_usage(ctx);
	wrap_ctx_unlock(ctx);

	return ret;

free_new_ctx:
	destroy_wrap_ctx(new_ctx);
free_new_content:
	if (new_content != content)
		put_content(new_content);
	else
		content->ops->make_writable(content, orig_writable);
restore_content:
	/*
	 * Restore original wrap. We are the owner and the wrap
	 * is empty, so it could not have changed from under us.
	 */
	wrap_ctx_lock(ctx);
	ctx->content = content;
	unblock_usage(ctx);
	wrap_ctx_unlock(ctx);
out:
	return ret;
}

static int wrap_file_empty(struct wrap_ctx *ctx, struct device *dev)
{
	struct wrap_content *content;
	int ret = 0;

	wrap_ctx_lock(ctx);

	ret = block_usage(ctx, dev);
	if (ret)
		goto unlock;

	content = ctx->content;
	ctx->content = NULL;
	unblock_usage(ctx);
unlock:
	wrap_ctx_unlock(ctx);

	if (!ret) {
		notify_content_release(content);
		put_content(content);
	}

	return ret;
}

static int wrap_file_allow_guests(struct wrap_ctx *ctx, bool allow, struct task_struct *task,
				  struct device *dev)
{
	int ret = 0;

	wrap_ctx_lock(ctx);

	if (allow) {
		if (!is_owner_task(ctx, task) && !is_owner_dev(ctx, dev)) {
			ret = -EBUSY;
			goto unlock;
		}

		if (!ctx->content) {
			ret = -ENOENT;
			goto unlock;
		}
	} else {
		ret = can_modify(ctx, task, dev, false);
		if (ret)
			goto unlock;
	}

	ctx->allow_guests = allow;
unlock:
	wrap_ctx_unlock(ctx);

	return ret;
}

static struct wrap_content *create_content_for(int fd, unsigned long prot)
{
	bool is_file_writable, writable;
	struct wrap_content *content;
	struct dma_buf *dmabuf;

	dmabuf = dma_buf_get(fd);
	if (IS_ERR(dmabuf))
		return ERR_PTR(PTR_ERR(dmabuf));

	writable = !!(prot & PROT_WRITE);
	is_file_writable = !!(dmabuf->file->f_mode & FMODE_WRITE);
	if (writable && !is_file_writable) {
		content = ERR_PTR(-EACCES);
	} else {
		content = alloc_dmabuf_content(dmabuf, writable);
		if (!IS_ERR(content)) {
			spin_lock_init(&content->lock);
			INIT_LIST_HEAD(&content->listeners);
			refcount_set(&content->refcnt, 1);
		}
	}
	dma_buf_put(dmabuf);

	return content;
}

static int wrap_file_repopulate(struct wrapfd_repopulate *wrapfd_repopulate)
{
	struct wrap_content *content;
	struct content_attribs attrs;
	struct wrap_ctx *ctx;
	struct file *file;
	struct fd f;
	__u32 prot = 0;
	int ret = 0;

	if (wrapfd_repopulate->wrapfd > INT_MAX)
		return -EBADF;

	f = fdget(wrapfd_repopulate->wrapfd);
	file = fd_file(f);
	if (!is_wrapfd_file(file)) {
		ret = -EBADF;
		goto put_file;
	}

	if (file->f_mode & FMODE_READ)
		prot |= PROT_READ;
	if (file->f_mode & FMODE_WRITE)
		prot |= PROT_WRITE;
	if (!prot) {
		ret = -EINVAL;
		goto put_file;
	}

	ctx = file->private_data;
	wrap_ctx_lock(ctx);

	if (has_owner(ctx) && !is_owner_task(ctx, current)) {
		ret = -EBUSY;
		goto unlock;
	}

	if (ctx->content || ctx->map_count > 0 || ctx->use_count > 0) {
		ret = -EINVAL;
		goto unlock;
	}

	/* Concurrent repopulate request should retry. */
	if (ctx->unusable) {
		ret = -EAGAIN;
		goto unlock;
	}

	ctx->unusable = true;
unlock:
	wrap_ctx_unlock(ctx);
	if (ret)
		goto put_file;

	content = create_content_for(wrapfd_repopulate->fd, prot);
	if (IS_ERR(content)) {
		ret = PTR_ERR(content);
		goto unblock;
	}

	content->close_on_exec = get_close_on_exec(wrapfd_repopulate->fd);
	content->ops->get_content_attribs(content, &attrs);
	set_close_on_exec(wrapfd_repopulate->wrapfd,
			  content->close_on_exec ? 1 : 0);
unblock:
	wrap_ctx_lock(ctx);
	if (!ret) {
		/*
		 * i_size_write() can only be invoked on inodes that are not the singleton anon
		 * inode.
		 */
		if (ctx->make_inode)
			i_size_write(file_inode(file), attrs.size);
		ctx->content = content;
	}
	unblock_usage(ctx);
	wrap_ctx_unlock(ctx);
put_file:
	fdput(f);

	return ret;
}

static int wrap_file_ioctl(struct wrap_ctx *ctx,
			   unsigned int cmd, unsigned long arg)
{
	int ret = 0;

	wrap_ctx_lock(ctx);
	if (!ctx->allow_guests && has_owner(ctx) &&
	    !is_owner_task(ctx, current)) {
		ret = -EBUSY;
		goto unlock;
	}

	/*
	 * If usage is blocked, the content is being rewrapped or emptied.
	 * Treat this as if the wrap is already empty.
	 */
	if (!context_use(ctx)) {
		ret = -ENOENT;
		goto unlock;
	}

	if (!ctx->content) {
		context_unuse(ctx);
		ret = -ENOENT;
		goto unlock;
	}

	if (!ctx->content->ops->ioctl) {
		context_unuse(ctx);
		ret = -ENOIOCTLCMD;
		goto unlock;
	}
unlock:
	wrap_ctx_unlock(ctx);

	if (ret)
		return ret;

	ret = ctx->content->ops->ioctl(ctx->content, cmd, arg);

	wrap_ctx_lock(ctx);
	context_unuse(ctx);
	wrap_ctx_unlock(ctx);

	return ret;
}

static long wrap_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct wrap_ctx *ctx = file->private_data;
	long ret;

	switch (cmd) {
	case WRAPFD_DEV_IOC_GET_STATE:
		ret = get_wrap_state(ctx,
				     (struct wrapfd_get_state __user *)arg);
		break;
	case WRAPFD_DEV_IOC_ACQUIRE_OWNERSHIP:
		ret = wrap_file_acquire_ownership(ctx);
		break;
	case WRAPFD_DEV_IOC_RELEASE_OWNERSHIP:
		ret = wrap_file_release_ownership(ctx);
		break;
	case WRAPFD_DEV_IOC_LOAD:
		ret = wrap_file_load(ctx, (struct wrapfd_load __user *)arg);
		break;
	case WRAPFD_DEV_IOC_REWRAP:
		ret = wrap_file_rewrap(ctx,
				       (struct wrapfd_rewrap __user *)arg);
		break;
	case WRAPFD_DEV_IOC_EMPTY:
		ret = wrap_file_empty(ctx, NULL);
		break;
	case WRAPFD_DEV_IOC_ALLOW_GUESTS:
		ret = wrap_file_allow_guests(ctx, true, current, NULL);
		break;
	case WRAPFD_DEV_IOC_PROHIBIT_GUESTS:
		ret = wrap_file_allow_guests(ctx, false, current, NULL);
		break;
	default:
		ret = wrap_file_ioctl(ctx, cmd, arg);
		break;
	}

	return ret;
}

static long wrap_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	/* These commands are associated with pointers as arguments, so use compat_ptr() on them. */
	switch (cmd) {
	case WRAPFD_DEV_IOC_GET_STATE:
	case WRAPFD_DEV_IOC_LOAD:
	case WRAPFD_DEV_IOC_REWRAP:
		arg = (unsigned long)compat_ptr(arg);
		break;
	}

	return wrap_ioctl(file, cmd, arg);
}

#ifdef CONFIG_PROC_FS
static void wrap_show_fdinfo(struct seq_file *m, struct file *file)
{
	struct wrap_ctx *ctx = file->private_data;

	wrap_ctx_lock(ctx);
	if (get_valid_owner_mm(ctx)) {
		seq_printf(m, "owner:\t%d\n", ctx->owner.pid);
	} else {
		if (ctx->owner.dev)
			seq_printf(m, "owner:\t<device>\n");
		else
			seq_printf(m, "owner:\t<none>\n");
	}
	seq_printf(m, "guests:\t%s\n", ctx->allow_guests ? "yes" : "no");
	seq_printf(m, "maps:\t%lu\n", ctx->map_count);
	seq_printf(m, "empty:\t%s\n", ctx->content ? "no" : "yes");
	if (ctx->content) {
		struct wrap_content *content = ctx->content;

		seq_printf(m, "rdonly:\t%s\n",
			   content->ops->is_writable(content) ? "no" : "yes");
		content->ops->show_fdinfo(content, m);
	}
	wrap_ctx_unlock(ctx);
}
#endif

bool is_wrapfd_vma(struct vm_area_struct *vma)
{
	return vma && vma->vm_ops && (vma->vm_ops->open == wrap_vm_open);
}

int wrapfd_get_mappable(struct file *file, struct device *dev,
			union wrapfd_mappable *mappable)
{
	struct wrap_ctx *ctx;
	int ret;

	if (!dev)
		return -ENODEV;

	if (!is_wrapfd_file(file))
		return -EBADF;

	if (!mappable)
		return -EINVAL;

	ctx = file->private_data;

	wrap_ctx_lock(ctx);

	if (has_owner(ctx) && !is_owner_dev(ctx, dev) &&
	    !is_owner_task(ctx, current)) {
		ret = -EBUSY;
		goto unlock;
	}

	if (!ctx->content) {
		ret = -ENOENT;
		goto unlock;
	}

	/*
	 * If usage is blocked, the content is being rewrapped or emptied.
	 * Treat this as if the wrap is already empty.
	 */
	if (!context_use(ctx)) {
		ret = -ENOENT;
		goto unlock;
	}

	ret = ctx->content->ops->get_mappable(ctx->content, dev, mappable);
	if (!ret) {
		ctx->map_count++;
		generate_event(ctx, WRAPFD_EVENT_MAP);
	}

	context_unuse(ctx);
unlock:
	wrap_ctx_unlock(ctx);

	return ret;
}
EXPORT_SYMBOL_GPL(wrapfd_get_mappable);

int wrapfd_put_mappable(struct file *file, struct device *dev,
			union wrapfd_mappable *mappable)
{
	struct wrap_ctx *ctx;
	int ret = 0;

	if (!dev)
		return -ENODEV;

	if (!is_wrapfd_file(file))
		return -EBADF;

	if (!mappable)
		return -EINVAL;

	ctx = file->private_data;

	wrap_ctx_lock(ctx);

	if (!ctx->content) {
		ret = -EINVAL;
		goto unlock;
	}

	if (ctx->content->ops->put_mappable)
		ctx->content->ops->put_mappable(ctx->content, mappable);

	if (!WARN_ON(ctx->map_count <= 0))
		ctx->map_count--;
	generate_event(ctx, WRAPFD_EVENT_UNMAP);
unlock:
	wrap_ctx_unlock(ctx);

	return ret;
}
EXPORT_SYMBOL_GPL(wrapfd_put_mappable);

int wrapfd_acquire_ownership(struct file *file, struct device *dev)
{
	struct wrap_ctx *ctx;
	int ret;

	if (!dev)
		return -ENODEV;

	if (!is_wrapfd_file(file))
		return -EBADF;

	ctx = file->private_data;

	wrap_ctx_lock(ctx);

	if (has_owner(ctx)) {
		if (is_owner_dev(ctx, dev))
			goto already_owned;
		ret = -EBUSY;
		goto unlock;
	}

	if (ctx->map_count > 0 || ctx->use_count > 0) {
		ret = -EINVAL;
		goto unlock;
	}

	if (!ctx->content) {
		ret = -ENOENT;
		goto unlock;
	}

	ctx->owner.dev = get_device(dev);
	generate_event(ctx, WRAPFD_EVENT_OWN);
already_owned:
	ret = 0;
unlock:
	wrap_ctx_unlock(ctx);

	return ret;
}
EXPORT_SYMBOL_GPL(wrapfd_acquire_ownership);

int wrapfd_release_ownership(struct file *file, struct device *dev)
{
	struct wrap_ctx *ctx;
	int ret;

	if (!dev)
		return -ENODEV;

	if (!is_wrapfd_file(file))
		return -EBADF;

	ctx = file->private_data;

	wrap_ctx_lock(ctx);

	if (!is_owner_dev(ctx, dev)) {
		ret = -EBUSY;
		goto unlock;
	}

	if (ctx->map_count > 0 || ctx->use_count > 0) {
		ret = -EINVAL;
		goto unlock;
	}

	reset_owner(ctx);
	ret = 0;
unlock:
	wrap_ctx_unlock(ctx);

	return ret;
}
EXPORT_SYMBOL_GPL(wrapfd_release_ownership);

int wrapfd_add_listener(struct file *file, struct device *dev,
			const struct wrapfd_listener_operations *ops,
			void *param, void **handlep)
{
	struct wrapfd_content_listener *listener;
	struct wrap_ctx *ctx;
	int ret;

	if (!dev)
		return -ENODEV;

	if (!is_wrapfd_file(file))
		return -EBADF;

	if (!ops || !ops->on_content_release || !handlep)
		return -EINVAL;

	ctx = file->private_data;

	listener = kzalloc_obj(*listener);
	if (!listener)
		return -ENOMEM;

	listener->ops = ops;
	listener->param = param;
	init_completion(&listener->comp);
	refcount_set(&listener->refcnt, 1);

	wrap_ctx_lock(ctx);

	if (has_owner(ctx) && !is_owner_dev(ctx, dev) &&
	    !is_owner_task(ctx, current)) {
		ret = -EBUSY;
		goto unlock;
	}

	if (!ctx->content) {
		ret = -ENOENT;
		goto unlock;
	}

	ret = 0;
unlock:
	if (!ret) {
		spin_lock(&ctx->content->lock);
		refcount_inc(&ctx->content->refcnt);
		listener->content = ctx->content;
		list_add(&listener->list, &ctx->content->listeners);
		spin_unlock(&ctx->content->lock);
		*handlep = listener;
	} else {
		kfree(listener);
	}
	wrap_ctx_unlock(ctx);

	return ret;
}
EXPORT_SYMBOL_GPL(wrapfd_add_listener);

int wrapfd_del_listener(void *handle)
{
	struct wrapfd_content_listener *listener = handle;
	struct wrap_content *content;

	if (!listener)
		return -EINVAL;

	content = xchg(&listener->content, NULL);
	if (content) {
		/*
		 * The listener was not picked for notification and after this
		 * point it can't be, so the callback is never invoked. We own
		 * its content reference, which keeps the content and its lock
		 * valid until the listener is unlinked.
		 */
		spin_lock(&content->lock);
		list_del_init(&listener->list);
		spin_unlock(&content->lock);
		put_content(content);
		goto drop_ref;
	}

	/* Racing with notify_content_release() which owns the listener. */
	if (READ_ONCE(listener->notifier) == current) {
		/*
		 * We are called from an on_content_release callback.
		 * Deleting a listener from on_content_release is allowed only
		 * for the listener that on_content_release was invoked for.
		 * Complain and leave the listener and its handle intact.
		 */
		if (WARN_ON_ONCE(!listener->in_callback))
			return -EINVAL;
		/*
		 * Called from the callback of this listener. It is invoked
		 * only once, so just drop the reference of the creator.
		 */
		goto drop_ref;
	}

	/*
	 * on_content_release() was invoked, is running or is about to be
	 * invoked by another task. Wait for it to finish to guarantee that
	 * after wrapfd_del_listener() no more events will come from this
	 * listener. This does not block if the callback has finished already.
	 */
	wait_for_completion(&listener->comp);

drop_ref:
	/* Drop the reference of the creator, the handle is invalid now. */
	put_listener(listener);

	return 0;
}
EXPORT_SYMBOL_GPL(wrapfd_del_listener);

bool is_wrapfd_file(struct file *file)
{
	return file && file->f_op == &wrap_fops;
}
EXPORT_SYMBOL_GPL(is_wrapfd_file);

static int __wrapfd_allow_guests(struct file *file, struct device *dev, bool allow)
{
	if (!is_wrapfd_file(file))
		return -EBADF;

	if (!dev)
		return -ENODEV;

	return wrap_file_allow_guests(file->private_data, allow, NULL, dev);
}

int wrapfd_allow_guests(struct file *file, struct device *dev)
{
	return __wrapfd_allow_guests(file, dev, true);
}
EXPORT_SYMBOL_GPL(wrapfd_allow_guests);

int wrapfd_prohibit_guests(struct file *file, struct device *dev)
{
	return __wrapfd_allow_guests(file, dev, false);
}
EXPORT_SYMBOL_GPL(wrapfd_prohibit_guests);

static const struct file_operations wrap_fops = {
	.owner		= THIS_MODULE,
	.llseek		= wrap_llseek,
	.mmap		= wrap_mmap,
	.release	= wrap_release,
	.unlocked_ioctl	= wrap_ioctl,
	.compat_ioctl	= wrap_compat_ioctl,
#ifdef CONFIG_PROC_FS
	.show_fdinfo	= wrap_show_fdinfo,
#endif
};

static int wrap_file(struct wrap_ctx *ctx, __u32 fd, __u32 prot)
{
	struct wrap_content *content;
	int wrapfd;

	if (prot & ~(PROT_WRITE | PROT_READ))
		return -EINVAL;

	content = create_content_for(fd, prot);
	if (IS_ERR(content))
		return PTR_ERR(content);

	content->close_on_exec = get_close_on_exec(fd);
	wrapfd = publish_wrap(ctx, NULL, content);
	if (wrapfd < 0) {
		ctx->content = NULL;
		put_content(content);
	}

	return wrapfd;
}

static int __create_wrapfd(int fd, int prot, bool make_inode)
{
	struct wrap_ctx *ctx;
	int ret;

	ctx = create_wrap_ctx();
	if (!ctx)
		return -ENOMEM;

	ctx->make_inode = make_inode;
	ret = wrap_file(ctx, fd, prot);
	if (ret < 0)
		destroy_wrap_ctx(ctx);

	return ret;
}

static bool events_valid(unsigned int events)
{
	return ((events & ~WRAPFD_EVENTS_MASK) == 0) && ((events & WRAPFD_EVENTS_MASK) != 0);
}

static __s64 add_monitor(struct file_monitor *file_mon, struct wrapfd_add_monitor *monitor)
{
	struct wrap_event_info *tmp;
	__s64 ret;
	struct wrap_event_info *event_info;
	struct wrap_ctx *ctx;
	struct file *file;
	struct fd f;

	if (!events_valid(monitor->events) || monitor->pad)
		return -EINVAL;

	f = fdget(monitor->fd);
	file = fd_file(f);
	if (!is_wrapfd_file(file)) {
		fdput(f);
		return -EBADF;
	}

	ctx = file->private_data;
	tmp = kzalloc_obj(*tmp);

	wrap_ctx_lock(ctx);
	spin_lock(&file_mon->event_lock);
	event_info = find_wrap_event_info_by_ctx(file_mon, ctx);
	if (!event_info && tmp) {
		event_info = tmp;
		tmp = NULL;
		init_wrap_event_info(event_info, file_mon, ctx);
	}

	if (event_info) {
		event_info->monitored |= monitor->events;
		ret = event_info->id;
	} else {
		ret = -ENOMEM;
	}
	spin_unlock(&file_mon->event_lock);
	wrap_ctx_unlock(ctx);
	fdput(f);
	kfree(tmp);

	return ret;
}

static long wrapfd_dev_add_monitor(struct file *file, unsigned long arg)
{
	struct wrapfd_add_monitors params;
	struct wrapfd_monitors *monitors;
	struct wrapfd_add_monitor *arr;
	long ret = 0;
	__s64 *results;
	__u64 i;

	if (copy_from_user(&params, (struct wrapfd_add_monitors __user *)arg,
			   sizeof(params)))
		return -EFAULT;

	if (params.reserved)
		return -EINVAL;

	monitors = &params.monitors;
	if (!monitors->len || monitors->len > WRAPFD_MAX_NR_MONITORS)
		return -EINVAL;

	if (!monitors->arr || !monitors->results)
		return -EFAULT;

	arr = memdup_array_user(u64_to_user_ptr(monitors->arr), monitors->len, sizeof(*arr));
	if (IS_ERR(arr))
		return PTR_ERR(arr);

	results = kzalloc_objs(*results, monitors->len);
	if (!results) {
		ret = -ENOMEM;
		goto free_arr;
	}

	for (i = 0; i < monitors->len; i++)
		results[i] = add_monitor(file->private_data, &arr[i]);

	if (copy_to_user(u64_to_user_ptr(monitors->results), results,
			 monitors->len * sizeof(*results)))
		ret = -EFAULT;

	kfree(results);
free_arr:
	kfree(arr);
	return ret;

}

static struct wrap_event_info *find_wrap_event_info_by_id(struct file_monitor *file_mon, __u64 id)
{
	struct wrap_event_info *event_info;

	assert_spin_locked(&file_mon->event_lock);
	list_for_each_entry(event_info, &file_mon->event_list, file_list) {
		if (event_info->id == id)
			return event_info;
	}
	return NULL;
}

static long del_monitor(struct file_monitor *file_mon, struct wrapfd_del_monitor *monitor)
{
	const unsigned int max_retries = 5;
	struct wrap_event_info *event_info;
	unsigned int retries;
	struct wrap_ctx *ctx;
	long ret = 0;

	if (!events_valid(monitor->events) || monitor->pad)
		return -EINVAL;

	/*
	 * Monitors are deleted by ID so we don't have a reference to the wrap file to safely
	 * acquire ctx->lock. Instead, file_mon->event_lock must be acquired first to look up
	 * event_info and ensure that it and ctx aren't freed.
	 *
	 * Blocking on ctx->lock while holding file_mon->event_lock would violate the general
	 * lock ordering we have in the rest of the driver, and risk a deadlock. Dropping
	 * file_mon->event_lock to acquire ctx->lock could result in a use-after-free if ctx is
	 * destroyed in the meantime. Therefore, try to acquire ctx->lock, and if that fails,
	 * drop file_mon->event_lock so that the holder of ctx->lock can make progress. After
	 * reacquiring the file_mon->event_lock look up event_info again in case it was freed after
	 * we dropped the lock.
	 */
	spin_lock(&file_mon->event_lock);
	for (retries = 0; ; retries++) {
		event_info = find_wrap_event_info_by_id(file_mon, monitor->id);
		if (!event_info) {
			ret = -EINVAL;
			break;
		}

		ctx = event_info->ctx;
		if (spin_trylock(&ctx->lock)) {
			event_info->monitored &= ~monitor->events;
			if (!event_info->monitored)
				free_wrap_event_info(event_info);
			else
				event_info->triggered &= ~monitor->events;
			spin_unlock(&ctx->lock);
			break;
		}

		if (retries >= max_retries) {
			ret = -EAGAIN;
			break;
		}

		spin_unlock(&file_mon->event_lock);
		cpu_relax();
		spin_lock(&file_mon->event_lock);
	}
	spin_unlock(&file_mon->event_lock);

	return ret;
}

static long wrapfd_dev_del_monitor(struct file *file, unsigned long arg)
{
	struct wrapfd_del_monitors params;
	struct wrapfd_monitors *monitors;
	struct wrapfd_del_monitor *arr;
	long ret = 0;
	__s64 *results;
	__u64 i;

	if (copy_from_user(&params, (struct wrapfd_del_monitors __user *)arg,
			   sizeof(params)))
		return -EFAULT;

	if (params.reserved)
		return -EINVAL;

	monitors = &params.monitors;
	if (!monitors->len || monitors->len > WRAPFD_MAX_NR_MONITORS)
		return -EINVAL;

	if (!monitors->arr || !monitors->results)
		return -EFAULT;

	arr = memdup_array_user(u64_to_user_ptr(monitors->arr), monitors->len, sizeof(*arr));
	if (IS_ERR(arr))
		return PTR_ERR(arr);

	results = kzalloc_objs(*results, monitors->len);
	if (!results) {
		ret = -ENOMEM;
		goto free_arr;
	}

	for (i = 0; i < monitors->len; i++)
		results[i] = del_monitor(file->private_data, &arr[i]);

	if (copy_to_user(u64_to_user_ptr(monitors->results), results,
			 monitors->len * sizeof(*results)))
		ret = -EFAULT;

	kfree(results);
free_arr:
	kfree(arr);
	return ret;
}

static void restore_events(struct file_monitor *file_mon, struct wrapfd_event *arr, __u64 count)
{
	struct wrap_event_info *event_info;
	bool restored = false;
	unsigned int events;
	__u64 i;

	spin_lock(&file_mon->event_lock);
	for (i = 0; i < count; i++) {
		event_info = find_wrap_event_info_by_id(file_mon, arr[i].id);
		if (!event_info)
			continue;

		/*
		 * Only events that are still monitored are restored, so that monitors and events
		 * that were deleted in the meantime stay deleted.
		 */
		events = arr[i].events & event_info->monitored;
		if (events) {
			event_info->triggered |= events;
			restored = true;
		}
	}

	if (restored && atomic_cmpxchg(&file_mon->events_pending, 0, 1) == 0)
		wake_up_interruptible(&file_mon->wait_queue);
	spin_unlock(&file_mon->event_lock);
}

static long wrapfd_dev_query_events(struct file *file, unsigned long arg)
{
	struct file_monitor *file_mon = file->private_data;
	struct wrap_event_info *event_info;
	struct wrapfd_events events;
	struct wrapfd_event *arr;
	bool has_more = false;
	__u64 i = 0;
	int ret = 0;

	if (copy_from_user(&events, (struct wrapfd_events __user *)arg,
			   sizeof(events)))
		return -EFAULT;

	if (!events.arr || !events.len || events.len > WRAPFD_MAX_NR_EVENTS)
		return -EINVAL;

	arr = kzalloc_objs(*arr, events.len);
	if (!arr)
		return -ENOMEM;

	spin_lock(&file_mon->event_lock);
	list_for_each_entry(event_info, &file_mon->event_list, file_list) {
		if (!event_info->triggered)
			continue;

		if (i >= events.len) {
			has_more = true;
			break;
		}

		arr[i].id = event_info->id;
		arr[i].events = event_info->triggered;
		arr[i].timestamp = event_info->timestamp;
		event_info->triggered = 0;
		i++;
	}
	if (!has_more)
		atomic_set(&file_mon->events_pending, 0);
	spin_unlock(&file_mon->event_lock);

	if (copy_to_user(u64_to_user_ptr(events.arr), arr, i * sizeof(struct wrapfd_event)) ||
	    put_user(i, &((struct wrapfd_events __user *)arg)->count)) {
		/* Re-trigger events that a query drained, but could not report to userspace. */
		restore_events(file_mon, arr, i);
		ret = -EFAULT;
		goto free_arr;
	}
free_arr:
	kfree(arr);

	return ret;
}

static int wrapfd_dev_open(struct inode *ignored, struct file *file)
{
	struct file_monitor *file_mon;

	file_mon = kmalloc_obj(*file_mon);
	if (!file_mon)
		return -ENOMEM;

	init_waitqueue_head(&file_mon->wait_queue);
	atomic_set(&file_mon->events_pending, 0);
	INIT_LIST_HEAD(&file_mon->event_list);
	spin_lock_init(&file_mon->event_lock);
	file_mon->next_id = 0;
	file->private_data = file_mon;

	return 0;
}

static int wrapfd_dev_release(struct inode *ignored, struct file *file)
{
	struct file_monitor *file_mon = file->private_data;

	spin_lock(&file_mon->event_lock);
	while (!list_empty(&file_mon->event_list)) {
		struct wrap_event_info *event_info;
		struct wrap_ctx *ctx;

		event_info = list_first_entry(&file_mon->event_list,
					      struct wrap_event_info,
					      file_list);
		ctx = event_info->ctx;
		if (!spin_trylock(&ctx->lock)) {
			spin_unlock(&file_mon->event_lock);
			cpu_relax();
			spin_lock(&file_mon->event_lock);
			continue;
		}
		free_wrap_event_info(event_info);
		spin_unlock(&ctx->lock);
	}
	spin_unlock(&file_mon->event_lock);
	kfree(file_mon);

	return 0;
}

static long wrapfd_dev_ioctl(struct file *file, unsigned int cmd,
			     unsigned long arg)
{
	struct wrapfd_repopulate wrapfd_repopulate;
	struct wrapfd_wrap wrapfd_wrap;
	int ret;

	VM_WARN_ON_ONCE(!current->mm);

	switch (cmd) {
	case WRAPFD_DEV_IOC_WRAP:
		if (copy_from_user(&wrapfd_wrap, (struct wrapfd_wrap __user *)arg,
				   sizeof(wrapfd_wrap)))
			return -EFAULT;

		if (wrapfd_wrap.reserved)
			return -EINVAL;

		ret = __create_wrapfd(wrapfd_wrap.fd, wrapfd_wrap.prot, true);
		break;
	case WRAPFD_DEV_IOC_ADD_MONITOR:
		ret = wrapfd_dev_add_monitor(file, arg);
		break;
	case WRAPFD_DEV_IOC_DEL_MONITOR:
		ret = wrapfd_dev_del_monitor(file, arg);
		break;
	case WRAPFD_DEV_IOC_QUERY_EVENTS:
		ret = wrapfd_dev_query_events(file, arg);
		break;
	case WRAPFD_DEV_IOC_REPOPULATE:
		if (copy_from_user(&wrapfd_repopulate, (struct wrapfd_repopulate __user *)arg,
				   sizeof(wrapfd_repopulate)))
			return -EFAULT;

		if (wrapfd_repopulate.reserved)
			return -EINVAL;

		ret = wrap_file_repopulate(&wrapfd_repopulate);
		break;
	default:
		return -ENOIOCTLCMD;
	}

	return ret;
}

static __poll_t wrapfd_dev_poll(struct file *file, struct poll_table_struct *wait)
{
	struct file_monitor *file_mon = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &file_mon->wait_queue, wait);

	if (atomic_read(&file_mon->events_pending))
		mask |= (EPOLLIN | EPOLLRDNORM);

	return mask;
}

#if IS_ENABLED(CONFIG_KUNIT)
int create_wrapfd(int fd, int prot)
{
	return __create_wrapfd(fd, prot, false);
}
EXPORT_SYMBOL_NS_GPL(create_wrapfd, EXPORTED_FOR_KUNIT_TESTING);

int empty_wrapfd(struct file *file, struct device *dev)
{
	return wrap_file_empty(file->private_data, dev);
}
EXPORT_SYMBOL_NS_GPL(empty_wrapfd, EXPORTED_FOR_KUNIT_TESTING);
#endif

static const struct file_operations wrapfd_dev_fops = {
	.owner = THIS_MODULE,
	.open = wrapfd_dev_open,
	.release = wrapfd_dev_release,
	.unlocked_ioctl = wrapfd_dev_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.llseek = noop_llseek,
	.poll = wrapfd_dev_poll,
};

static struct miscdevice wrapfd_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "wrapfd",
	.fops = &wrapfd_dev_fops,
};

static int __init wrapfd_init(void)
{
	int ret;

	ret = misc_register(&wrapfd_misc);
	if (ret) {
		pr_err("failed to register misc device!\n");
		return ret;
	}

	return 0;
}
device_initcall(wrapfd_init);
