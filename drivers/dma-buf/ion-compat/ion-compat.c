// SPDX-License-Identifier: GPL-2.0-only
/*
 * /dev/ion for vendor userspace built against the msm-5.4 ION driver.
 *
 * Only the ioctls of the modern (4.12+) ION ABI are implemented, which is
 * all Android's libion and the msm-5.4 kernel offer: NEW_ALLOC,
 * HEAP_QUERY and ABI_VERSION. Everything else fails with -ENOTTY, which is
 * how libion tells this ABI apart from the pre-4.12 one.
 *
 * Heap ids are the msm-5.4 ones (include/uapi/linux/msm_ion_ids.h there).
 * The system heap is handed to the "system"/"system-uncached" DMA-BUF
 * heaps. The contiguous msm heaps are backed by CMA regions named in the
 * "android,ion-compat" node; their dma-buf exporter follows
 * drivers/dma-buf/heaps/cma_heap.c (John Stultz, Benjamin Gaignard,
 * Andrew F. Davis). Secure and content-protection heaps are not provided.
 */

#include <linux/cma.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/dma-map-ops.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/highmem.h>
#include <linux/ion_compat.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/msm_ion.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/sched/signal.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

/* ABI, from the ION uapi header that libion ships as ion_4.19.h */
#define ION_MAX_HEAP_NAME	32

struct ion_new_allocation_data {
	__u64 len;
	__u32 heap_id_mask;
	__u32 flags;
	__u32 fd;
	__u32 unused;
};

struct ion_heap_data {
	char name[ION_MAX_HEAP_NAME];
	__u32 type;
	__u32 heap_id;
	__u32 reserved0;
	__u32 reserved1;
	__u32 reserved2;
};

struct ion_heap_query {
	__u32 cnt;
	__u32 reserved0;
	__u64 heaps;
	__u32 reserved1;
	__u32 reserved2;
};

#define ION_IOC_MAGIC		'I'
#define ION_IOC_NEW_ALLOC	_IOWR(ION_IOC_MAGIC, 0, struct ion_new_allocation_data)
#define ION_IOC_HEAP_QUERY	_IOWR(ION_IOC_MAGIC, 8, struct ion_heap_query)
#define ION_IOC_ABI_VERSION	_IOR(ION_IOC_MAGIC, 9, __u32)

/* msm-5.4 reports 2: heaps are modular and ids are fixed */
#define ION_COMPAT_ABI_VERSION	2

/* ION_FLAG_CACHED, ION_FLAG_SECURE: <linux/msm_ion.h>; all ION_FLAG_CP_* bits */
#define ION_FLAGS_CP_MASK	0x6ffe8000

/* msm-5.4 heap types, as ION_IOC_HEAP_QUERY reported them */
#define ION_HEAP_TYPE_DMA	2
#define ION_HEAP_TYPE_MSM_SYSTEM 21

/* msm-5.4 heap ids (bit numbers) */
#define ION_GENERIC_SYSTEM_HEAP	0
#define ION_QSECOM_TA_HEAP	1
#define ION_ADSP_HEAP		4
#define ION_USER_CONTIG_HEAP	6
#define ION_QSECOM_HEAP		7
#define ION_SYSTEM_HEAP		25
/* QSEECOM's id in older ION headers; msm-5.4 aliases it to bit 7 */
#define ION_LEGACY_QSECOM_HEAP	27

struct ion_compat_heap {
	const char *name;	/* heap and memory-region name */
	unsigned int id;
	struct cma *cma;	/* NULL for the system heap */
};

/* Highest id first: msm-5.4 tries the requested heaps in that order */
static struct ion_compat_heap ion_heaps[] = {
	{ .name = "system",	 .id = ION_SYSTEM_HEAP },
	{ .name = "qsecom",	 .id = ION_QSECOM_HEAP },
	{ .name = "user_contig", .id = ION_USER_CONTIG_HEAP },
	{ .name = "adsp",	 .id = ION_ADSP_HEAP },
	{ .name = "qsecom_ta",	 .id = ION_QSECOM_TA_HEAP },
};

struct ion_compat_buffer {
	struct ion_compat_heap *heap;
	struct list_head attachments;
	struct mutex lock;
	unsigned long len;
	struct page *cma_pages;
	struct page **pages;
	pgoff_t pagecount;
	bool cached;
	int vmap_cnt;
	void *vaddr;
};

struct ion_compat_attachment {
	struct device *dev;
	struct sg_table table;
	struct list_head list;
	bool mapped;
};

static struct device *ion_compat_dev;
static DEFINE_MUTEX(ion_compat_heap_lock);
static struct dma_heap *ion_system_heap, *ion_system_uncached_heap;

static bool ion_heap_present(const struct ion_compat_heap *heap)
{
	return heap->id == ION_SYSTEM_HEAP || heap->cma;
}

static int ion_compat_attach(struct dma_buf *dmabuf,
			     struct dma_buf_attachment *attachment)
{
	struct ion_compat_buffer *buffer = dmabuf->priv;
	struct ion_compat_attachment *a;
	int ret;

	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;

	ret = sg_alloc_table_from_pages(&a->table, buffer->pages,
					buffer->pagecount, 0,
					buffer->pagecount << PAGE_SHIFT,
					GFP_KERNEL);
	if (ret) {
		kfree(a);
		return ret;
	}

	a->dev = attachment->dev;
	INIT_LIST_HEAD(&a->list);
	a->mapped = false;

	attachment->priv = a;

	mutex_lock(&buffer->lock);
	list_add(&a->list, &buffer->attachments);
	mutex_unlock(&buffer->lock);

	return 0;
}

static void ion_compat_detach(struct dma_buf *dmabuf,
			      struct dma_buf_attachment *attachment)
{
	struct ion_compat_buffer *buffer = dmabuf->priv;
	struct ion_compat_attachment *a = attachment->priv;

	mutex_lock(&buffer->lock);
	list_del(&a->list);
	mutex_unlock(&buffer->lock);

	sg_free_table(&a->table);
	kfree(a);
}

static struct sg_table *ion_compat_map_dma_buf(struct dma_buf_attachment *attachment,
					       enum dma_data_direction direction)
{
	struct ion_compat_attachment *a = attachment->priv;
	struct ion_compat_buffer *buffer = attachment->dmabuf->priv;
	unsigned long attrs = attachment->dma_map_attrs;
	int ret;

	/* the CPU never holds dirty lines of an uncached buffer */
	if (!buffer->cached)
		attrs |= DMA_ATTR_SKIP_CPU_SYNC;

	ret = dma_map_sgtable(attachment->dev, &a->table, direction, attrs);
	if (ret)
		return ERR_PTR(-ENOMEM);
	a->mapped = true;
	return &a->table;
}

static void ion_compat_unmap_dma_buf(struct dma_buf_attachment *attachment,
				     struct sg_table *table,
				     enum dma_data_direction direction)
{
	struct ion_compat_attachment *a = attachment->priv;
	struct ion_compat_buffer *buffer = attachment->dmabuf->priv;
	unsigned long attrs = attachment->dma_map_attrs;

	if (!buffer->cached)
		attrs |= DMA_ATTR_SKIP_CPU_SYNC;

	a->mapped = false;
	dma_unmap_sgtable(attachment->dev, table, direction, attrs);
}

static int ion_compat_begin_cpu_access(struct dma_buf *dmabuf,
				       enum dma_data_direction direction)
{
	struct ion_compat_buffer *buffer = dmabuf->priv;
	struct ion_compat_attachment *a;

	if (!buffer->cached)
		return 0;

	mutex_lock(&buffer->lock);

	if (buffer->vmap_cnt)
		invalidate_kernel_vmap_range(buffer->vaddr, buffer->len);

	list_for_each_entry(a, &buffer->attachments, list) {
		if (!a->mapped)
			continue;
		dma_sync_sgtable_for_cpu(a->dev, &a->table, direction);
	}
	mutex_unlock(&buffer->lock);

	return 0;
}

static int ion_compat_end_cpu_access(struct dma_buf *dmabuf,
				     enum dma_data_direction direction)
{
	struct ion_compat_buffer *buffer = dmabuf->priv;
	struct ion_compat_attachment *a;

	if (!buffer->cached)
		return 0;

	mutex_lock(&buffer->lock);

	if (buffer->vmap_cnt)
		flush_kernel_vmap_range(buffer->vaddr, buffer->len);

	list_for_each_entry(a, &buffer->attachments, list) {
		if (!a->mapped)
			continue;
		dma_sync_sgtable_for_device(a->dev, &a->table, direction);
	}
	mutex_unlock(&buffer->lock);

	return 0;
}

static vm_fault_t ion_compat_vm_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct ion_compat_buffer *buffer = vma->vm_private_data;

	if (vmf->pgoff >= buffer->pagecount)
		return VM_FAULT_SIGBUS;

	return vmf_insert_pfn(vma, vmf->address,
			      page_to_pfn(buffer->pages[vmf->pgoff]));
}

static const struct vm_operations_struct ion_compat_vm_ops = {
	.fault = ion_compat_vm_fault,
};

static int ion_compat_mmap(struct dma_buf *dmabuf, struct vm_area_struct *vma)
{
	struct ion_compat_buffer *buffer = dmabuf->priv;

	if ((vma->vm_flags & (VM_SHARED | VM_MAYSHARE)) == 0)
		return -EINVAL;

	if (!buffer->cached)
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);

	vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);

	vma->vm_ops = &ion_compat_vm_ops;
	vma->vm_private_data = buffer;

	return 0;
}

static int ion_compat_vmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct ion_compat_buffer *buffer = dmabuf->priv;
	pgprot_t prot = PAGE_KERNEL;
	void *vaddr;
	int ret = 0;

	mutex_lock(&buffer->lock);
	if (buffer->vmap_cnt) {
		buffer->vmap_cnt++;
		iosys_map_set_vaddr(map, buffer->vaddr);
		goto out;
	}

	if (!buffer->cached)
		prot = pgprot_writecombine(prot);

	vaddr = vmap(buffer->pages, buffer->pagecount, VM_MAP, prot);
	if (!vaddr) {
		ret = -ENOMEM;
		goto out;
	}

	buffer->vaddr = vaddr;
	buffer->vmap_cnt++;
	iosys_map_set_vaddr(map, buffer->vaddr);
out:
	mutex_unlock(&buffer->lock);

	return ret;
}

static void ion_compat_vunmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct ion_compat_buffer *buffer = dmabuf->priv;

	mutex_lock(&buffer->lock);
	if (!--buffer->vmap_cnt) {
		vunmap(buffer->vaddr);
		buffer->vaddr = NULL;
	}
	mutex_unlock(&buffer->lock);
	iosys_map_clear(map);
}

static void ion_compat_release(struct dma_buf *dmabuf)
{
	struct ion_compat_buffer *buffer = dmabuf->priv;

	if (buffer->vmap_cnt > 0) {
		WARN(1, "%s: buffer still mapped in the kernel\n", __func__);
		vunmap(buffer->vaddr);
		buffer->vaddr = NULL;
	}

	kfree(buffer->pages);
	cma_release(buffer->heap->cma, buffer->cma_pages, buffer->pagecount);
	kfree(buffer);
}

/* dma_buf_get_flags() for msm-5.4 clients: report ION_FLAG_CACHED */
static int ion_compat_get_flags(struct dma_buf *dmabuf, unsigned long *flags)
{
	struct ion_compat_buffer *buffer = dmabuf->priv;

	*flags = buffer->cached ? ION_FLAG_CACHED : 0;
	return 0;
}

static const struct dma_buf_ops ion_compat_buf_ops = {
	.attach = ion_compat_attach,
	.detach = ion_compat_detach,
	.map_dma_buf = ion_compat_map_dma_buf,
	.unmap_dma_buf = ion_compat_unmap_dma_buf,
	.begin_cpu_access = ion_compat_begin_cpu_access,
	.end_cpu_access = ion_compat_end_cpu_access,
	.mmap = ion_compat_mmap,
	.vmap = ion_compat_vmap,
	.vunmap = ion_compat_vunmap,
	.release = ion_compat_release,
	.get_flags = ion_compat_get_flags,
};

/* Write the zeroed pages back so uncached mappings never see stale data */
static int ion_compat_clean_pages(struct page *page, size_t size)
{
	dma_addr_t addr;

	addr = dma_map_page(ion_compat_dev, page, 0, size, DMA_TO_DEVICE);
	if (dma_mapping_error(ion_compat_dev, addr))
		return -ENOMEM;
	dma_unmap_page_attrs(ion_compat_dev, addr, size, DMA_TO_DEVICE,
			     DMA_ATTR_SKIP_CPU_SYNC);
	return 0;
}

static struct dma_buf *ion_compat_cma_alloc(struct ion_compat_heap *heap,
					    size_t size, bool cached)
{
	struct ion_compat_buffer *buffer;
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);
	pgoff_t pagecount = size >> PAGE_SHIFT;
	unsigned long align = get_order(size);
	struct page *cma_pages;
	struct dma_buf *dmabuf;
	int ret = -ENOMEM;
	pgoff_t pg;

	buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
	if (!buffer)
		return ERR_PTR(-ENOMEM);

	INIT_LIST_HEAD(&buffer->attachments);
	mutex_init(&buffer->lock);
	buffer->len = size;
	buffer->cached = cached;

	if (align > CONFIG_CMA_ALIGNMENT)
		align = CONFIG_CMA_ALIGNMENT;

	cma_pages = cma_alloc(heap->cma, pagecount, align, false);
	if (!cma_pages)
		goto free_buffer;

	if (PageHighMem(cma_pages)) {
		unsigned long nr_clear_pages = pagecount;
		struct page *page = cma_pages;

		while (nr_clear_pages > 0) {
			void *vaddr = kmap_local_page(page);

			memset(vaddr, 0, PAGE_SIZE);
			kunmap_local(vaddr);
			if (fatal_signal_pending(current))
				goto free_cma;
			page++;
			nr_clear_pages--;
		}
	} else {
		memset(page_address(cma_pages), 0, size);
	}

	if (!cached) {
		ret = ion_compat_clean_pages(cma_pages, size);
		if (ret)
			goto free_cma;
		ret = -ENOMEM;
	}

	buffer->pages = kmalloc_array(pagecount, sizeof(*buffer->pages), GFP_KERNEL);
	if (!buffer->pages)
		goto free_cma;

	for (pg = 0; pg < pagecount; pg++)
		buffer->pages[pg] = &cma_pages[pg];

	buffer->cma_pages = cma_pages;
	buffer->heap = heap;
	buffer->pagecount = pagecount;

	exp_info.exp_name = heap->name;
	exp_info.ops = &ion_compat_buf_ops;
	exp_info.size = buffer->len;
	exp_info.flags = O_RDWR;
	exp_info.priv = buffer;
	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		ret = PTR_ERR(dmabuf);
		goto free_pages;
	}
	return dmabuf;

free_pages:
	kfree(buffer->pages);
free_cma:
	cma_release(heap->cma, cma_pages, pagecount);
free_buffer:
	kfree(buffer);

	return ERR_PTR(ret);
}

static struct dma_buf *ion_compat_system_alloc(size_t size, bool cached)
{
	struct dma_heap **slot = cached ? &ion_system_heap : &ion_system_uncached_heap;
	struct dma_heap *heap;

	/* the DMA-BUF heaps register at device_initcall too; look them up late */
	mutex_lock(&ion_compat_heap_lock);
	if (!*slot)
		*slot = dma_heap_find(cached ? "system" : "system-uncached");
	heap = *slot;
	mutex_unlock(&ion_compat_heap_lock);

	if (!heap)
		return ERR_PTR(-ENODEV);

	return dma_heap_buffer_alloc(heap, size, O_RDWR | O_CLOEXEC, 0);
}

static struct dma_buf *ion_compat_heap_alloc(struct ion_compat_heap *heap,
					     size_t size, bool cached)
{
	if (heap->id == ION_SYSTEM_HEAP)
		return ion_compat_system_alloc(size, cached);
	return ion_compat_cma_alloc(heap, size, cached);
}

static struct dma_buf *ion_compat_alloc(size_t len, u32 heap_id_mask, u32 flags)
{
	struct dma_buf *dmabuf = ERR_PTR(-ENODEV);
	bool cached = flags & ION_FLAG_CACHED;
	bool matched = false;
	int i;

	len = PAGE_ALIGN(len);
	if (!len)
		return ERR_PTR(-EINVAL);

	if (flags & (ION_FLAG_SECURE | ION_FLAGS_CP_MASK)) {
		pr_warn_ratelimited("ion-compat: %s: secure allocation (heaps %#x flags %#x) not supported\n",
				    current->comm, heap_id_mask, flags);
		return ERR_PTR(-EOPNOTSUPP);
	}

	/* the generic ION system heap; msm-5.4 has no heap there, pick ours */
	if (heap_id_mask & BIT(ION_GENERIC_SYSTEM_HEAP))
		heap_id_mask |= BIT(ION_SYSTEM_HEAP);

	for (i = 0; i < ARRAY_SIZE(ion_heaps); i++) {
		struct ion_compat_heap *heap = &ion_heaps[i];

		if (!(heap_id_mask & BIT(heap->id)) || !ion_heap_present(heap))
			continue;
		matched = true;
		dmabuf = ion_compat_heap_alloc(heap, len, cached);
		if (!IS_ERR(dmabuf))
			return dmabuf;
	}

	/* as msm-5.4: only when nothing matched, retry bit 27 as QSEECOM */
	if (!matched && (heap_id_mask & BIT(ION_LEGACY_QSECOM_HEAP)))
		return ion_compat_alloc(len, BIT(ION_QSECOM_HEAP), flags);

	if (!matched)
		pr_warn_ratelimited("ion-compat: %s: no heap in mask %#x\n",
				    current->comm, heap_id_mask);

	return dmabuf;
}

/*
 * msm-5.4 kernel ion_alloc() for in-kernel users that still allocate by
 * heap mask (the msm-5.4 camera driver's cam_mem_mgr, msm_vidc's internal
 * buffers): same heaps, ids, flags and secure-allocation refusal as
 * ION_IOC_ALLOC.
 */
struct dma_buf *ion_alloc(size_t len, unsigned int heap_id_mask,
			  unsigned int flags)
{
	if (!ion_compat_dev)
		return ERR_PTR(-EPROBE_DEFER);
	return ion_compat_alloc(len, heap_id_mask, flags);
}
EXPORT_SYMBOL_GPL(ion_alloc);

/**
 * ion_compat_kernel_alloc - allocate a DMA-BUF from the msm-5.4 ION heaps
 * @len: size in bytes
 * @heap_id_mask: msm-5.4 heap id bits (ION_HEAP(id))
 * @flags: msm-5.4 ION flags (ION_FLAG_CACHED)
 *
 * In-kernel counterpart of ION_IOC_ALLOC for drivers ported from msm-5.4
 * (the audio-kernel's msm_audio_ion), so they get the same buffers libion
 * users get from /dev/ion.
 */
struct dma_buf *ion_compat_kernel_alloc(size_t len, unsigned int heap_id_mask,
					unsigned int flags)
{
	return ion_compat_alloc(len, heap_id_mask, flags);
}
EXPORT_SYMBOL_GPL(ion_compat_kernel_alloc);

/**
 * ion_compat_dma_buf_cached - whether a buffer is CPU cached
 * @dmabuf: a buffer from ion_compat_kernel_alloc() or /dev/ion
 *
 * Return: true for cached ION or "system" heap buffers.
 */
bool ion_compat_dma_buf_cached(struct dma_buf *dmabuf)
{
	if (dmabuf->ops == &ion_compat_buf_ops)
		return ((struct ion_compat_buffer *)dmabuf->priv)->cached;

	return dmabuf->exp_name && !strcmp(dmabuf->exp_name, "system");
}
EXPORT_SYMBOL_GPL(ion_compat_dma_buf_cached);

static int ion_compat_query_heaps(struct ion_heap_query *query)
{
	struct ion_heap_data __user *buffer = u64_to_user_ptr(query->heaps);
	struct ion_heap_data hdata;
	u32 cnt = 0, total = 0;
	int i;

	for (i = 0; i < ARRAY_SIZE(ion_heaps); i++)
		total += ion_heap_present(&ion_heaps[i]);

	if (!buffer) {
		query->cnt = total;
		return 0;
	}

	if (!query->cnt)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(ion_heaps) && cnt < query->cnt; i++) {
		struct ion_compat_heap *heap = &ion_heaps[i];

		if (!ion_heap_present(heap))
			continue;

		memset(&hdata, 0, sizeof(hdata));
		strscpy(hdata.name, heap->name, sizeof(hdata.name));
		hdata.type = heap->cma ? ION_HEAP_TYPE_DMA : ION_HEAP_TYPE_MSM_SYSTEM;
		hdata.heap_id = heap->id;

		if (copy_to_user(&buffer[cnt], &hdata, sizeof(hdata)))
			return -EFAULT;
		cnt++;
	}

	query->cnt = cnt;
	return 0;
}

union ion_compat_ioctl_arg {
	struct ion_new_allocation_data allocation;
	struct ion_heap_query query;
	u32 abi_version;
};

static long ion_compat_ioctl_impl(struct file *filp, unsigned int cmd,
			     unsigned long arg)
{
	union ion_compat_ioctl_arg data;
	struct dma_buf *dmabuf;
	int fd, ret = 0;

	switch (cmd) {
	case ION_IOC_NEW_ALLOC:
	case ION_IOC_HEAP_QUERY:
	case ION_IOC_ABI_VERSION:
		break;
	default:
		return -ENOTTY;
	}

	memset(&data, 0, sizeof(data));
	if ((_IOC_DIR(cmd) & _IOC_WRITE) &&
	    copy_from_user(&data, (void __user *)arg, _IOC_SIZE(cmd)))
		return -EFAULT;

	switch (cmd) {
	case ION_IOC_NEW_ALLOC:
		dmabuf = ion_compat_alloc(data.allocation.len,
					  data.allocation.heap_id_mask,
					  data.allocation.flags);
		if (IS_ERR(dmabuf))
			return PTR_ERR(dmabuf);
		fd = dma_buf_fd(dmabuf, O_CLOEXEC);
		if (fd < 0) {
			dma_buf_put(dmabuf);
			return fd;
		}
		data.allocation.fd = fd;
		break;
	case ION_IOC_HEAP_QUERY:
		if (data.query.reserved0 || data.query.reserved1 ||
		    data.query.reserved2)
			return -EINVAL;
		ret = ion_compat_query_heaps(&data.query);
		break;
	case ION_IOC_ABI_VERSION:
		data.abi_version = ION_COMPAT_ABI_VERSION;
		break;
	}

	if (ret)
		return ret;

	if (copy_to_user((void __user *)arg, &data, _IOC_SIZE(cmd))) {
		/* the fd is already installed; userspace owns it either way */
		return -EFAULT;
	}

	return 0;
}

/* raphael bring-up: trace every /dev/ion ioctl (temporary) */
static long ion_compat_ioctl(struct file *filp, unsigned int cmd,
			     unsigned long arg)
{
	long ret = ion_compat_ioctl_impl(filp, cmd, arg);

	pr_info("ion-compat: %s[%d] ioctl nr %u (0x%x) -> %ld\n", current->comm,
		task_pid_nr(current), _IOC_NR(cmd), cmd, ret);
	return ret;
}

static const struct file_operations ion_compat_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = ion_compat_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice ion_compat_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ion",
	.fops = &ion_compat_fops,
};

static int ion_compat_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	int i, idx, ret;

	ret = dma_coerce_mask_and_coherent(dev, DMA_BIT_MASK(64));
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(ion_heaps); i++) {
		struct ion_compat_heap *heap = &ion_heaps[i];

		if (heap->id == ION_SYSTEM_HEAP)
			continue;

		idx = of_property_match_string(np, "memory-region-names", heap->name);
		if (idx < 0)
			continue;

		ret = of_reserved_mem_device_init_by_idx(dev, np, idx);
		/* reusable shared-dma-pool regions give the device a CMA area */
		if (ret || !dev->cma_area) {
			dev_warn(dev, "%s: no CMA region (%d), heap disabled\n",
				 heap->name, ret);
			continue;
		}
		heap->cma = dev->cma_area;
		dev->cma_area = NULL;
		dev_info(dev, "%s heap (id %u): %s\n", heap->name, heap->id,
			 cma_get_name(heap->cma));
	}

	ion_compat_dev = dev;

	ret = misc_register(&ion_compat_misc);
	if (ret) {
		ion_compat_dev = NULL;
		return ret;
	}

	return 0;
}

static const struct of_device_id ion_compat_of_match[] = {
	{ .compatible = "android,ion-compat" },
	{ }
};

static struct platform_driver ion_compat_driver = {
	.probe = ion_compat_probe,
	.driver = {
		.name = "ion-compat",
		.of_match_table = ion_compat_of_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(ion_compat_driver);

MODULE_DESCRIPTION("Legacy /dev/ion on DMA-BUF heaps and CMA");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS(DMA_BUF);
