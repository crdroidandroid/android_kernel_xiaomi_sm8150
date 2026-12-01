// SPDX-License-Identifier: GPL-2.0
/*
 * Framework for userspace DMA-BUF allocations
 *
 * Copyright (C) 2011 Google, Inc.
 * Copyright (C) 2019 Linaro Ltd.
 */

#include <linux/android_kabi.h>
#include <linux/bug.h>
#include <linux/cdev.h>
#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/err.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/list.h>
#include <linux/nospec.h>
#include <linux/overflow.h>
#include <linux/page_size_compat.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <linux/xarray.h>
#include <uapi/linux/dma-heap.h>
#include <trace/hooks/dmabuf.h>

ANDROID_KABI_DECLONLY(files_struct);

#define DEVNAME "dma_heap"

#define NUM_HEAP_MINORS 128

/**
 * struct dma_heap - represents a dmabuf heap in the system
 * @name:		used for debugging/device-node name
 * @ops:		ops struct for this heap
 * @priv:		private data for this heap
 * @heap_devt		heap device node
 * @list		list head connecting to list of heaps
 * @heap_cdev		heap char device
 * @heap_dev		heap device struct
 *
 * Represents a heap of memory from which buffers can be made.
 */
struct dma_heap {
	const char *name;
	const struct dma_heap_ops *ops;
	void *priv;
	dev_t heap_devt;
	struct list_head list;
	struct cdev heap_cdev;
	struct kref refcount;
	ANDROID_KABI_IGNORE(1, bool has_ext_ops);
	struct device *heap_dev;
};

static const struct dma_heap_ops_ext *dma_heap_get_ops_ext(struct dma_heap *heap)
{
	if (!heap->has_ext_ops)
		return NULL;
	return container_of(heap->ops, struct dma_heap_ops_ext, ops);
}

static LIST_HEAD(heap_list);
static DEFINE_MUTEX(heap_list_lock);
static dev_t dma_heap_devt;
static struct class *dma_heap_class;
static DEFINE_XARRAY_ALLOC(dma_heap_minors);

struct dma_heap *dma_heap_find(const char *name)
{
	struct dma_heap *h;

	mutex_lock(&heap_list_lock);
	list_for_each_entry(h, &heap_list, list) {
		if (!strcmp(h->name, name)) {
			kref_get(&h->refcount);
			mutex_unlock(&heap_list_lock);
			return h;
		}
	}
	mutex_unlock(&heap_list_lock);
	return NULL;
}
EXPORT_SYMBOL_GPL(dma_heap_find);


void dma_heap_buffer_free(struct dma_buf *dmabuf)
{
	dma_buf_put(dmabuf);
}
EXPORT_SYMBOL_GPL(dma_heap_buffer_free);

struct dma_buf *dma_heap_buffer_alloc(struct dma_heap *heap, size_t len,
				      u32 fd_flags,
				      u64 heap_flags)
{
	struct dma_buf *dma_buf;
	u64 stime = 0;

	if (fd_flags & ~DMA_HEAP_VALID_FD_FLAGS)
		return ERR_PTR(-EINVAL);

	if (heap_flags & ~DMA_HEAP_VALID_HEAP_FLAGS)
		return ERR_PTR(-EINVAL);
	/*
	 * Allocations from all heaps have to begin
	 * and end on page boundaries.
	 */
	len = __PAGE_ALIGN(len);
	if (!len)
		return ERR_PTR(-EINVAL);

	trace_android_vh_dma_heap_buffer_alloc_start(heap->name, len,
			fd_flags, heap_flags);
	trace_android_vh_dma_heap_buffer_alloc_lat_start(&stime);
	dma_buf = heap->ops->allocate(heap, len, fd_flags, heap_flags);
	trace_android_vh_dma_heap_buffer_alloc_end(heap->name, len);
	trace_android_vh_dma_heap_buffer_alloc_lat_end(stime, len, dma_buf);

	return dma_buf;
}
EXPORT_SYMBOL_GPL(dma_heap_buffer_alloc);

int dma_heap_bufferfd_alloc(struct dma_heap *heap, size_t len,
			    u32 fd_flags,
			    u64 heap_flags)
{
	struct dma_buf *dmabuf;
	int fd;

	dmabuf = dma_heap_buffer_alloc(heap, len, fd_flags, heap_flags);

	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	fd = dma_buf_fd(dmabuf, fd_flags);
	if (fd < 0) {
		dma_buf_put(dmabuf);
		/* just return, as put will call release and that will free */
	}
	return fd;

}
EXPORT_SYMBOL_GPL(dma_heap_bufferfd_alloc);

static int dma_heap_open(struct inode *inode, struct file *file)
{
	struct dma_heap *heap;

	heap = xa_load(&dma_heap_minors, iminor(inode));
	if (!heap) {
		pr_err("dma_heap: minor %d unknown.\n", iminor(inode));
		return -ENODEV;
	}

	/* instance data as context */
	file->private_data = heap;
	nonseekable_open(inode, file);

	return 0;
}

static struct dma_buf *dma_heap_ioctl_allocate(struct file *file, void *data)
{
	struct dma_heap_allocation_data *heap_allocation = data;
	struct dma_heap *heap = file->private_data;
	struct dma_buf *dmabuf;
	int fd;

	if (heap_allocation->fd)
		return ERR_PTR(-EINVAL);

	dmabuf = dma_heap_buffer_alloc(heap, heap_allocation->len,
				       heap_allocation->fd_flags,
				       heap_allocation->heap_flags);
	if (IS_ERR(dmabuf))
		return dmabuf;

	fd = get_unused_fd_flags(heap_allocation->fd_flags);
	if (fd < 0) {
		dma_buf_put(dmabuf);
		return ERR_PTR(fd);
	}

	heap_allocation->fd = fd;

	return dmabuf;
}

static bool ranges_overlap(u64 a, size_t a_len, u64 b, size_t b_len, u64 c, size_t c_len)
{
	u64 a_end, b_end, c_end;

	if (check_add_overflow(a, (u64)a_len, &a_end) ||
	    check_add_overflow(b, (u64)b_len, &b_end) ||
	    check_add_overflow(c, (u64)c_len, &c_end))
		return true;

	return (a < b_end && b < a_end) || (a < c_end && c < a_end) || (b < c_end && c < b_end);
}

static int dma_heap_recycle_check_args(const struct dma_heap_recycle_data *data)
{
	u32 in_count = data->in_count;
	u32 out_count = data->out_count;
	size_t in_fds_bytes, out_lens_bytes, out_fds_bytes;

	if (data->flags)
		return -EINVAL;

	if (data->fd_flags & ~DMA_HEAP_VALID_FD_FLAGS)
		return -EINVAL;

	if (data->heap_flags & ~DMA_HEAP_VALID_HEAP_FLAGS)
		return -EINVAL;

	if (!in_count || in_count > DMA_HEAP_MAX_RECYCLE_BUFS ||
	    !out_count || out_count > DMA_HEAP_MAX_RECYCLE_BUFS)
		return -EINVAL;

	in_fds_bytes = array_size(in_count, sizeof(u32));
	out_lens_bytes = array_size(out_count, sizeof(u64));
	out_fds_bytes = array_size(out_count, sizeof(u32));
	if (ranges_overlap(data->in_fds_ptr, in_fds_bytes, data->out_lens_ptr,
			   out_lens_bytes, data->out_fds_ptr, out_fds_bytes))
		return -EINVAL;

	return 0;
}

static u64 *dma_heap_recycle_get_out_lens(u32 out_count, u64 out_lens_ptr)
{
	u64 total_out = 0;
	u64 *out_lens;

	out_lens = memdup_array_user(u64_to_user_ptr(out_lens_ptr), out_count, sizeof(*out_lens));
	if (IS_ERR(out_lens))
		return out_lens;

	for (u32 i = 0; i < out_count; i++) {
		size_t aligned_len;

		if (out_lens[i] > SIZE_MAX)
			goto err_free;
		aligned_len = __PAGE_ALIGN((size_t)out_lens[i]);
		if (!aligned_len)
			goto err_free;
		if (check_add_overflow(total_out, (u64)aligned_len, &total_out) ||
		    total_out > SIZE_MAX)
			goto err_free;
		out_lens[i] = aligned_len;
	}

	return out_lens;

err_free:
	kfree(out_lens);
	return ERR_PTR(-EINVAL);
}

static u32 *dma_heap_recycle_prep_out_fds(u32 out_count, u32 fd_flags, u64 out_fds_ptr)
{
	u32 *out_fds;
	u32 i;
	int ret;

	out_fds = kmalloc_array(out_count, sizeof(*out_fds), GFP_KERNEL);
	if (!out_fds)
		return ERR_PTR(-ENOMEM);

	for (i = 0; i < out_count; i++) {
		int fd = get_unused_fd_flags(fd_flags);

		if (fd < 0) {
			ret = fd;
			goto err_put_fds;
		}
		out_fds[i] = fd;
	}

	if (copy_to_user(u64_to_user_ptr(out_fds_ptr), out_fds,
			 array_size(out_count, sizeof(*out_fds)))) {
		ret = -EFAULT;
		goto err_put_fds;
	}

	return out_fds;

err_put_fds:
	while (i--)
		put_unused_fd(out_fds[i]);
	kfree(out_fds);
	return ERR_PTR(ret);
}

/*
 * Each donor's references should be its FD table entry (or uninstalled FD reservation) and our
 * dma_buf_get(). Reject donors with any other reference.
 */
static bool is_donor_busy(u32 in_count, struct dma_buf **in_bufs)
{
	for (u32 i = 0; i < in_count; i++) {
		if (file_count(in_bufs[i]->file) != 2)
			return true;
	}

	return false;
}

static struct dma_buf **dma_heap_recycle_get_donors(u32 in_count, const u32 *in_fds)
{
	struct dma_buf **in_bufs;
	u32 i;
	int ret;

	in_bufs = kmalloc_array(in_count, sizeof(*in_bufs), GFP_KERNEL);
	if (!in_bufs)
		return ERR_PTR(-ENOMEM);

	for (i = 0; i < in_count; i++) {
		in_bufs[i] = dma_buf_get(in_fds[i]);
		if (IS_ERR(in_bufs[i])) {
			ret = PTR_ERR(in_bufs[i]);
			goto err_put;
		}
	}

	/* Each donor may be listed only once, whether through the same FD or different ones. */
	for (i = 1; i < in_count; i++) {
		for (u32 j = 0; j < i; j++) {
			if (in_bufs[i] == in_bufs[j]) {
				ret = -EINVAL;
				goto err_put_all;
			}
		}
	}

	/* Reject busy donors before preparing any outputs; Pass 2 repeats this check. */
	if (is_donor_busy(in_count, in_bufs)) {
		ret = -EBUSY;
		goto err_put_all;
	}

	return in_bufs;

err_put_all:
	i = in_count;
err_put:
	while (i--)
		dma_buf_put(in_bufs[i]);
	kfree(in_bufs);
	return ERR_PTR(ret);
}

static long dma_heap_ioctl_recycle(struct file *file, void *data)
{
	struct dma_heap_recycle_data *recycle_data = data;
	struct dma_heap *heap = file->private_data;
	const struct dma_heap_ops_ext *ops_ext;
	u32 in_count = recycle_data->in_count;
	u32 out_count = recycle_data->out_count;
	struct dma_buf **in_bufs, **out_bufs;
	u32 *in_fds, *out_fds;
	u64 *out_lens;
	void *recycle_priv;
	bool need_abort = false;
	u32 i;
	int ret;

	ret = dma_heap_recycle_check_args(recycle_data);
	if (ret)
		return ret;

	ops_ext = dma_heap_get_ops_ext(heap);
	if (!ops_ext || !ops_ext->prepare_recycle || !ops_ext->abort_recycle || !ops_ext->recycle)
		return -EOPNOTSUPP;

	in_fds = memdup_array_user(u64_to_user_ptr(recycle_data->in_fds_ptr),
				   in_count, sizeof(*in_fds));
	if (IS_ERR(in_fds))
		return PTR_ERR(in_fds);

	out_lens = dma_heap_recycle_get_out_lens(out_count, recycle_data->out_lens_ptr);
	if (IS_ERR(out_lens)) {
		ret = PTR_ERR(out_lens);
		goto err_free_in_fds;
	}

	/*
	 * Pass 1: Reserve output FDs and copy their numbers to userspace, resolve all donor
	 * dmabufs, and let the exporter validate the donors and perform every fallible step of
	 * creating the outputs. No user FD is touched yet.
	 */
	out_bufs = kcalloc(out_count, sizeof(*out_bufs), GFP_KERNEL);
	if (!out_bufs) {
		ret = -ENOMEM;
		goto err_free_out_lens;
	}

	out_fds = dma_heap_recycle_prep_out_fds(out_count, recycle_data->fd_flags,
						recycle_data->out_fds_ptr);
	if (IS_ERR(out_fds)) {
		ret = PTR_ERR(out_fds);
		goto err_free_out_bufs;
	}

	in_bufs = dma_heap_recycle_get_donors(in_count, in_fds);
	if (IS_ERR(in_bufs)) {
		ret = PTR_ERR(in_bufs);
		goto err_put_unused_fds;
	}

	recycle_priv = ops_ext->prepare_recycle(heap, in_count, in_bufs, out_count, out_lens,
						recycle_data->fd_flags, recycle_data->heap_flags);
	if (IS_ERR(recycle_priv)) {
		ret = PTR_ERR(recycle_priv);
		goto err_put_donors;
	}
	need_abort = true;

	/*
	 * Pass 2: Uninstall the donor FDs so that no new donor reference can be obtained through a
	 * FD table, keeping their numbers reserved so they can be restored exactly. Then check that
	 * the uninstalled entry and our dma_buf_get() still hold each donor's only references.
	 */
	for (i = 0; i < in_count; i++) {
		if (!fd_uninstall(in_fds[i], in_bufs[i]->file)) {
			ret = -EBADF;
			goto err_reinstall_donor_fds;
		}
	}

	/*
	 * Pairs with the fully ordered refcount increment in __fget_files_rcu(): a FD lookup
	 * racing with fd_uninstall() either has its reference counted below, or sees the
	 * uninstalled entry and drops its reference again.
	 */
	smp_mb();

	if (is_donor_busy(in_count, in_bufs)) {
		ret = -EBUSY;
		goto err_reinstall_all_donor_fds;
	}

	/*
	 * Pass 3: Populate the outputs, which take their own references to the donor memory they
	 * reuse. Once the exporter fills every slot in out_bufs, nothing below can fail: close the
	 * donor FDs and drop the donors, then publish the outputs. The donors are unaccounted from
	 * the task before the outputs are accounted to it.
	 */
	need_abort = false;
	ops_ext->recycle(heap, recycle_priv, out_bufs);

	for (i = 0; i < out_count; i++) {
		if (WARN_ON_ONCE(IS_ERR_OR_NULL(out_bufs[i]))) {
			ret = -EIO;
			goto err_put_out_bufs;
		}
	}

	for (i = 0; i < in_count; i++) {
		struct file *donor_file = in_bufs[i]->file;

		put_uninstalled_fd(in_fds[i], donor_file);
		filp_close(donor_file, current->files);
		dma_buf_put(in_bufs[i]);
	}
	kfree(in_bufs);

	for (i = 0; i < out_count; i++)
		fd_install(out_fds[i], out_bufs[i]->file);

	ret = 0;
	goto out_free;

err_put_out_bufs:
	i = out_count;
	while (i--) {
		if (!IS_ERR_OR_NULL(out_bufs[i]))
			dma_buf_put(out_bufs[i]);
	}
err_reinstall_all_donor_fds:
	i = in_count;
err_reinstall_donor_fds:
	while (i--)
		fd_reinstall(in_fds[i], in_bufs[i]->file);
	if (need_abort)
		ops_ext->abort_recycle(heap, recycle_priv);
err_put_donors:
	i = in_count;
	while (i--)
		dma_buf_put(in_bufs[i]);
	kfree(in_bufs);
err_put_unused_fds:
	i = out_count;
	while (i--)
		put_unused_fd(out_fds[i]);
out_free:
	kfree(out_fds);
err_free_out_bufs:
	kfree(out_bufs);
err_free_out_lens:
	kfree(out_lens);
err_free_in_fds:
	kfree(in_fds);
	return ret;
}
static unsigned int dma_heap_ioctl_cmds[] = {
	DMA_HEAP_IOCTL_ALLOC,
	[_IOC_NR(DMA_HEAP_IOCTL_RECYCLE)] = DMA_HEAP_IOCTL_RECYCLE,
};

static long dma_heap_ioctl(struct file *file, unsigned int ucmd,
			   unsigned long arg)
{
	char stack_kdata[128];
	char *kdata = stack_kdata;
	unsigned int kcmd;
	unsigned int in_size, out_size, drv_size, ksize;
	int nr = _IOC_NR(ucmd);
	int ret = 0;
	int fd;
	struct dma_buf *dmabuf;

	if (nr >= ARRAY_SIZE(dma_heap_ioctl_cmds))
		return -EINVAL;

	nr = array_index_nospec(nr, ARRAY_SIZE(dma_heap_ioctl_cmds));
	/* Get the kernel ioctl cmd that matches */
	kcmd = dma_heap_ioctl_cmds[nr];

	/* Figure out the delta between user cmd size and kernel cmd size */
	drv_size = _IOC_SIZE(kcmd);
	out_size = _IOC_SIZE(ucmd);
	in_size = out_size;
	if ((ucmd & kcmd & IOC_IN) == 0)
		in_size = 0;
	if ((ucmd & kcmd & IOC_OUT) == 0)
		out_size = 0;
	ksize = max(max(in_size, out_size), drv_size);

	/* If necessary, allocate buffer for ioctl argument */
	if (ksize > sizeof(stack_kdata)) {
		kdata = kmalloc(ksize, GFP_KERNEL);
		if (!kdata)
			return -ENOMEM;
	}

	if (copy_from_user(kdata, (void __user *)arg, in_size) != 0) {
		ret = -EFAULT;
		goto err;
	}

	/* zero out any difference between the kernel/user structure size */
	if (ksize > in_size)
		memset(kdata + in_size, 0, ksize - in_size);

	switch (kcmd) {
	case DMA_HEAP_IOCTL_ALLOC:
		dmabuf = dma_heap_ioctl_allocate(file, kdata);

		if (IS_ERR(dmabuf)) {
			ret = PTR_ERR(dmabuf);
			break;
		}

		fd = ((struct dma_heap_allocation_data *)kdata)->fd;
		if (copy_to_user((void __user *)arg, kdata, out_size) != 0) {
			put_unused_fd(fd);
			dma_buf_put(dmabuf);
			ret = -EFAULT;
		} else {
			fd_install(fd, dmabuf->file);
		}

		break;
	case DMA_HEAP_IOCTL_RECYCLE:
		ret = dma_heap_ioctl_recycle(file, kdata);
		break;
	default:
		ret = -ENOTTY;
		goto err;
	}

err:
	if (kdata != stack_kdata)
		kfree(kdata);
	return ret;
}

static const struct file_operations dma_heap_fops = {
	.owner          = THIS_MODULE,
	.open		= dma_heap_open,
	.unlocked_ioctl = dma_heap_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= dma_heap_ioctl,
#endif
};

/**
 * dma_heap_get_drvdata - get per-heap driver data
 * @heap: DMA-Heap to retrieve private data for
 *
 * Returns:
 * The per-heap data for the heap.
 */
void *dma_heap_get_drvdata(struct dma_heap *heap)
{
	return heap->priv;
}
EXPORT_SYMBOL_GPL(dma_heap_get_drvdata);

static void dma_heap_release(struct kref *ref)
{
	struct dma_heap *heap = container_of(ref, struct dma_heap, refcount);
	int minor = MINOR(heap->heap_devt);

	/* Note, we already holding the heap_list_lock here */
	list_del(&heap->list);

	device_destroy(dma_heap_class, heap->heap_devt);
	cdev_del(&heap->heap_cdev);
	xa_erase(&dma_heap_minors, minor);

	kfree(heap);
}

void dma_heap_put(struct dma_heap *h)
{
	/*
	 * Take the heap_list_lock now to avoid racing with code
	 * scanning the list and then taking a kref.
	 */
	mutex_lock(&heap_list_lock);
	kref_put(&h->refcount, dma_heap_release);
	mutex_unlock(&heap_list_lock);
}
EXPORT_SYMBOL_GPL(dma_heap_put);

/**
 * dma_heap_get_dev() - get device struct for the heap
 * @heap: DMA-Heap to retrieve device struct from
 *
 * Returns:
 * The device struct for the heap.
 */
struct device *dma_heap_get_dev(struct dma_heap *heap)
{
	return heap->heap_dev;
}
EXPORT_SYMBOL_GPL(dma_heap_get_dev);

/**
 * dma_heap_get_name - get heap name
 * @heap: DMA-Heap to retrieve the name of
 *
 * Returns:
 * The char* for the heap name.
 */
const char *dma_heap_get_name(struct dma_heap *heap)
{
	return heap->name;
}
EXPORT_SYMBOL_GPL(dma_heap_get_name);

/**
 * dma_heap_add - adds a heap to dmabuf heaps
 * @exp_info: information needed to register this heap
 */
struct dma_heap *dma_heap_add(const struct dma_heap_export_info *exp_info)
{
	struct dma_heap *heap, *h, *err_ret;
	const struct dma_heap_ops *ops;
	bool has_ext_ops;
	unsigned int minor;
	int ret;

	if (!exp_info->name || !strcmp(exp_info->name, "")) {
		pr_err("dma_heap: Cannot add heap without a name\n");
		return ERR_PTR(-EINVAL);
	}

	has_ext_ops = (unsigned long)exp_info->ops & DMA_HEAP_OPS_EXT_FLAG;
	ops = (const struct dma_heap_ops *)((unsigned long)exp_info->ops & ~DMA_HEAP_OPS_EXT_FLAG);

	if (!ops || !ops->allocate) {
		pr_err("dma_heap: Cannot add heap with invalid ops struct\n");
		return ERR_PTR(-EINVAL);
	}

	if (has_ext_ops) {
		const struct dma_heap_ops_ext *ops_ext =
			container_of(ops, struct dma_heap_ops_ext, ops);

		/* Recycling is optional, but a heap supporting it must provide all of its ops. */
		if ((ops_ext->prepare_recycle || ops_ext->abort_recycle || ops_ext->recycle) &&
		    !(ops_ext->prepare_recycle && ops_ext->abort_recycle && ops_ext->recycle)) {
			pr_err("dma_heap: Cannot add heap with invalid ops struct\n");
			return ERR_PTR(-EINVAL);
		}
	}

	heap = kzalloc(sizeof(*heap), GFP_KERNEL);
	if (!heap)
		return ERR_PTR(-ENOMEM);

	kref_init(&heap->refcount);
	heap->name = exp_info->name;
	heap->ops = ops;
	heap->has_ext_ops = has_ext_ops;
	heap->priv = exp_info->priv;

	/* Find unused minor number */
	ret = xa_alloc(&dma_heap_minors, &minor, heap,
		       XA_LIMIT(0, NUM_HEAP_MINORS - 1), GFP_KERNEL);
	if (ret < 0) {
		pr_err("dma_heap: Unable to get minor number for heap\n");
		err_ret = ERR_PTR(ret);
		goto err0;
	}

	/* Create device */
	heap->heap_devt = MKDEV(MAJOR(dma_heap_devt), minor);

	cdev_init(&heap->heap_cdev, &dma_heap_fops);
	ret = cdev_add(&heap->heap_cdev, heap->heap_devt, 1);
	if (ret < 0) {
		pr_err("dma_heap: Unable to add char device\n");
		err_ret = ERR_PTR(ret);
		goto err1;
	}

	heap->heap_dev = device_create(dma_heap_class,
				       NULL,
				       heap->heap_devt,
				       NULL,
				       heap->name);
	if (IS_ERR(heap->heap_dev)) {
		pr_err("dma_heap: Unable to create device\n");
		err_ret = ERR_CAST(heap->heap_dev);
		goto err2;
	}

	/* Make sure it doesn't disappear on us */
	heap->heap_dev = get_device(heap->heap_dev);

	mutex_lock(&heap_list_lock);
	/* check the name is unique */
	list_for_each_entry(h, &heap_list, list) {
		if (!strcmp(h->name, exp_info->name)) {
			mutex_unlock(&heap_list_lock);
			pr_err("dma_heap: Already registered heap named %s\n",
			       exp_info->name);
			err_ret = ERR_PTR(-EINVAL);
			put_device(heap->heap_dev);
			goto err3;
		}
	}

	/* Add heap to the list */
	list_add(&heap->list, &heap_list);
	mutex_unlock(&heap_list_lock);

	return heap;

err3:
	device_destroy(dma_heap_class, heap->heap_devt);
err2:
	cdev_del(&heap->heap_cdev);
err1:
	xa_erase(&dma_heap_minors, minor);
err0:
	kfree(heap);
	return err_ret;
}
EXPORT_SYMBOL_GPL(dma_heap_add);

static char *dma_heap_devnode(const struct device *dev, umode_t *mode)
{
	return kasprintf(GFP_KERNEL, "dma_heap/%s", dev_name(dev));
}

long dma_heap_try_get_pool_size_kb(void)
{
	struct dma_heap *heap;
	u64 total_pool_size = 0;

	if (!mutex_trylock(&heap_list_lock))
		return -1;

	list_for_each_entry(heap, &heap_list, list) {
		if (heap->ops->get_pool_size)
			total_pool_size += heap->ops->get_pool_size(heap);
	}
	mutex_unlock(&heap_list_lock);

	return (long)(total_pool_size / 1024);
}
EXPORT_SYMBOL_GPL(dma_heap_try_get_pool_size_kb);

static ssize_t total_pools_kb_show(struct kobject *kobj,
				   struct kobj_attribute *attr, char *buf)
{
	struct dma_heap *heap;
	u64 total_pool_size = 0;

	mutex_lock(&heap_list_lock);
	list_for_each_entry(heap, &heap_list, list) {
		if (heap->ops->get_pool_size)
			total_pool_size += heap->ops->get_pool_size(heap);
	}
	mutex_unlock(&heap_list_lock);

	return sysfs_emit(buf, "%llu\n", total_pool_size / 1024);
}

static struct kobj_attribute total_pools_kb_attr =
	__ATTR_RO(total_pools_kb);

static struct attribute *dma_heap_sysfs_attrs[] = {
	&total_pools_kb_attr.attr,
	NULL,
};

ATTRIBUTE_GROUPS(dma_heap_sysfs);

static struct kobject *dma_heap_kobject;

static int dma_heap_sysfs_setup(void)
{
	int ret;

	dma_heap_kobject = kobject_create_and_add("dma_heap", kernel_kobj);
	if (!dma_heap_kobject)
		return -ENOMEM;

	ret = sysfs_create_groups(dma_heap_kobject, dma_heap_sysfs_groups);
	if (ret) {
		kobject_put(dma_heap_kobject);
		return ret;
	}

	return 0;
}

static void dma_heap_sysfs_teardown(void)
{
	kobject_put(dma_heap_kobject);
}

static int dma_heap_init(void)
{
	int ret;

	ret = dma_heap_sysfs_setup();
	if (ret)
		return ret;

	ret = alloc_chrdev_region(&dma_heap_devt, 0, NUM_HEAP_MINORS, DEVNAME);
	if (ret)
		goto err_chrdev;

	dma_heap_class = class_create(DEVNAME);
	if (IS_ERR(dma_heap_class)) {
		unregister_chrdev_region(dma_heap_devt, NUM_HEAP_MINORS);
		ret = PTR_ERR(dma_heap_class);
		goto err_class;
	}
	dma_heap_class->devnode = dma_heap_devnode;

	return 0;

err_class:
	unregister_chrdev_region(dma_heap_devt, NUM_HEAP_MINORS);
err_chrdev:
	dma_heap_sysfs_teardown();
	return ret;
}
subsys_initcall(dma_heap_init);
