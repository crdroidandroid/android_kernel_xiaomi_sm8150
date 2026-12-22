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
 * Andrew F. Davis).
 *
 * The msm-5.4 "spss" HYP_CMA heap (id 14) is
 * provided, for ION_FLAG_CP_CDSP buffers: the Goodix fingerprint HAL
 * (libgf_hal.so, IonMemory::carveoutIonMemalloc) allocates heap mask
 * 0x4000 with that flag. As msm-5.4's ion_secure_cma_allocate() does, each
 * buffer is taken from the heap's CMA region and hyp-assigned from HLOS to
 * VMID_CP_CDSP, and handed back to HLOS before it is freed. The CPU cannot
 * map such a buffer.
 *
 * The secure system heap supplies CP_BITSTREAM, CP_PIXEL and CP_NON_PIXEL
 * buffers for the video codecs, with ownership transferred through SCM and
 * no CPU mappings.
 */

#include <linux/cma.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/dma-map-ops.h>
#include <linux/dma-mapping.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/fs.h>
#include <linux/highmem.h>
#include <linux/ion_compat.h>
#include <linux/log2.h>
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
#define ION_HEAP_TYPE_HYP_CMA	18
#define ION_HEAP_TYPE_MSM_SYSTEM 21
#define ION_HEAP_TYPE_SYSTEM_SECURE 17

/* msm-5.4 heap ids (bit numbers) */
#define ION_GENERIC_SYSTEM_HEAP	0
#define ION_QSECOM_TA_HEAP	1
#define ION_ADSP_HEAP		4
#define ION_USER_CONTIG_HEAP	6
#define ION_QSECOM_HEAP		7
#define ION_SECURE_HEAP		10
#define ION_SPSS_HEAP		14
#define ION_SYSTEM_HEAP		25
/* QSEECOM's id in older ION headers; msm-5.4 aliases it to bit 7 */
#define ION_LEGACY_QSECOM_HEAP	27
#define ION_LEGACY_QSECOM_TA_HEAP	19

struct ion_compat_heap {
	const char *name;	/* heap and memory-region name */
	unsigned int id;
	struct cma *cma;	/* NULL for the system heap */
	/*
	 * Secure (msm-5.4 HYP_CMA) heaps: the one ION_FLAG_CP_* flag they
	 * take and the VMID a buffer is assigned to (msm-5.4 get_secure_vmid())
	 */
	u32 cp_flag;
	int vmid;
};

/* Highest id first: msm-5.4 tries the requested heaps in that order */
static struct ion_compat_heap ion_heaps[] = {
	{ .name = "system",	 .id = ION_SYSTEM_HEAP },
	{ .name = "spss",	 .id = ION_SPSS_HEAP,
	  .cp_flag = ION_FLAG_CP_CDSP, .vmid = QCOM_SCM_VMID_CP_CDSP },
	{ .name = "secure", .id = ION_SECURE_HEAP,
	  .cp_flag = ION_FLAG_CP_NON_PIXEL, .vmid = QCOM_SCM_VMID_CP_NON_PIXEL },
	{ .name = "qsecom",	 .id = ION_QSECOM_HEAP },
	{ .name = "user_contig", .id = ION_USER_CONTIG_HEAP },
	{ .name = "adsp",	 .id = ION_ADSP_HEAP },
	{ .name = "qsecom_ta",	 .id = ION_QSECOM_TA_HEAP },
};

/*
 * Secure system heap buffers are made of 1 MiB (or smaller power-of-two)
 * chunks: alloc_pages_exact() stops at MAX_PAGE_ORDER, and the video decoder
 * wants scratch buffers of several MiB. Each chunk is assigned to the VMID
 * on its own, as qcom_scm_assign_mem() takes one contiguous range.
 */
#define ION_COMPAT_CP_CHUNK_ORDER	8

struct ion_compat_cp_chunk {
	struct page *page;
	unsigned int order;
	unsigned long nr;	/* pages of an exact contiguous run; 0: 1 << order */
};

static size_t ion_compat_chunk_size(const struct ion_compat_cp_chunk *c)
{
	return c->nr ? c->nr << PAGE_SHIFT : PAGE_SIZE << c->order;
}

struct ion_compat_buffer {
	struct ion_compat_heap *heap;
	struct list_head attachments;
	struct mutex lock;
	unsigned long len;
	struct page *cma_pages;
	struct page **pages;
	pgoff_t pagecount;
	bool cached;
	bool secure;		/* assigned to heap->vmid, no CPU access */
	int cp_vmid;		/* ION_SECURE_HEAP: the VMID it is assigned to */
	struct ion_compat_cp_chunk *chunks;	/* ION_SECURE_HEAP */
	unsigned int nchunks;
	u32 flags;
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

/*
 * Secure HYP_CMA buffers that TZ would not take back. Handing a buffer of
 * the fingerprint pipeline back from VMID_CP_CDSP fails with -EINVAL for as
 * long as the CDSP side keeps it mapped, which it does past the HAL's death
 * (msm-5.4 fails the same way, "batched_hyp_assign ... ret = -22", and leaks
 * the pages). Rather than leak them, keep them assigned and give them to the
 * next allocation of the same size from the same heap: they never leave the
 * secure domain, and a restarted HAL gets its buffer back instead of running
 * the pool dry.
 */
struct ion_compat_parked {
	struct list_head node;
	struct ion_compat_heap *heap;
	struct page *cma_pages;
	pgoff_t pagecount;
};

static LIST_HEAD(ion_compat_parked_list);
static DEFINE_MUTEX(ion_compat_park_lock);

static void ion_compat_park_pages(struct ion_compat_heap *heap,
				  struct page *cma_pages, pgoff_t pagecount)
{
	struct ion_compat_parked *parked = kmalloc(sizeof(*parked), GFP_KERNEL);

	if (!parked) {
		WARN(1, "ion-compat: %s: leaking %lu pages still assigned to VMID %#x\n",
		     heap->name, pagecount, heap->vmid);
		return;
	}

	parked->heap = heap;
	parked->cma_pages = cma_pages;
	parked->pagecount = pagecount;
	mutex_lock(&ion_compat_park_lock);
	list_add_tail(&parked->node, &ion_compat_parked_list);
	mutex_unlock(&ion_compat_park_lock);
}

static void ion_compat_park(struct ion_compat_buffer *buffer)
{
	pr_info("ion-compat: %s: %lu pages kept assigned to VMID %#x for reuse\n",
		buffer->heap->name, buffer->pagecount, buffer->heap->vmid);
	ion_compat_park_pages(buffer->heap, buffer->cma_pages, buffer->pagecount);
}

/* A parked buffer of exactly @pagecount pages from @heap, or NULL */
static struct page *ion_compat_unpark(struct ion_compat_heap *heap,
				      pgoff_t pagecount)
{
	struct ion_compat_parked *parked;
	struct page *cma_pages = NULL;

	mutex_lock(&ion_compat_park_lock);
	list_for_each_entry(parked, &ion_compat_parked_list, node) {
		if (parked->heap != heap || parked->pagecount != pagecount)
			continue;
		cma_pages = parked->cma_pages;
		list_del(&parked->node);
		kfree(parked);
		break;
	}
	mutex_unlock(&ion_compat_park_lock);

	return cma_pages;
}
static struct dma_heap *ion_system_heap, *ion_system_uncached_heap;

static bool ion_heap_present(const struct ion_compat_heap *heap)
{
	return heap->id == ION_SYSTEM_HEAP ||
		(heap->id == ION_SECURE_HEAP && IS_REACHABLE(CONFIG_QCOM_SCM)) ||
		heap->cma;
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

	/* msm-5.4 msm_ion_dma_buf_begin_cpu_access(): not on secure buffers */
	if (buffer->secure)
		return -EPERM;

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

	if (buffer->secure)
		return -EPERM;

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

	/* msm-5.4 msm_ion_mmap(): "this buffer cannot be mapped to userspace" */
	if (buffer->secure) {
		pr_err_ratelimited("ion-compat: %s: secure %s buffer cannot be mapped\n",
				   current->comm, buffer->heap->name);
		return -EINVAL;
	}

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

	/* msm-5.4 msm_ion_dma_buf_vmap(): no kernel mapping of secure buffers */
	if (buffer->secure)
		return -EINVAL;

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

/*
 * msm-5.4 ion_hyp_assign_sg() and ion_hyp_unassign_sg() on the one-entry
 * sg_table of a HYP_CMA buffer: HLOS (RWX) <-> heap->vmid with the
 * permissions msm_secure_get_vmid_perms() gives it (RWX for VMID_CP_CDSP).
 */
static int ion_compat_hyp_assign(struct ion_compat_buffer *buffer, bool to_secure)
{
	struct ion_compat_heap *heap = buffer->heap;
	phys_addr_t paddr = page_to_phys(buffer->cma_pages);
	struct qcom_scm_vmperm dst;
	u64 src;
	int ret;

	if (to_secure) {
		src = BIT_ULL(QCOM_SCM_VMID_HLOS);
		dst.vmid = heap->vmid;
	} else {
		src = BIT_ULL(heap->vmid);
		dst.vmid = QCOM_SCM_VMID_HLOS;
	}
	dst.perm = QCOM_SCM_PERM_RWX;

	ret = qcom_scm_assign_mem(paddr, buffer->len, &src, &dst, 1);
	if (ret)
		pr_err("ion-compat: %s: assign %pa+%#lx %s VMID %#x failed: %d\n",
		       heap->name, &paddr, buffer->len,
		       to_secure ? "to" : "back from", heap->vmid, ret);
	else
		pr_debug("ion-compat: %s: %pa+%#lx %s VMID %#x\n", heap->name,
			 &paddr, buffer->len,
			 to_secure ? "assigned to" : "returned from", heap->vmid);
	return ret > 0 ? -EIO : ret;
}

/* The VMID msm-5.4 get_secure_vmid() gives the one CP flag of a buffer */
static int ion_compat_cp_vmid(u32 flags)
{
	switch (flags & ION_FLAGS_CP_MASK) {
	case ION_FLAG_CP_BITSTREAM:
		return QCOM_SCM_VMID_CP_BITSTREAM;
	case ION_FLAG_CP_PIXEL:
		return QCOM_SCM_VMID_CP_PIXEL;
	case ION_FLAG_CP_NON_PIXEL:
		return QCOM_SCM_VMID_CP_NON_PIXEL;
	default:
		return -EOPNOTSUPP;
	}
}

static int ion_compat_unassign_cp(struct page *pages, size_t size, int vmid)
{
	struct qcom_scm_vmperm dest = {
		.vmid = QCOM_SCM_VMID_HLOS,
		.perm = QCOM_SCM_PERM_RWX,
	};
	u64 owner = BIT_ULL(vmid);
	int ret;

	if (!IS_REACHABLE(CONFIG_QCOM_SCM))
		return -EOPNOTSUPP;
	ret = qcom_scm_assign_mem(page_to_phys(pages), size, &owner, &dest, 1);
	if (ret)
		pr_err("ion-compat: reclaim from VMID %#x failed: %d\n", vmid, ret);
	return ret;
}

/*
 * Free the chunks of a secure heap buffer. The first @assigned chunks belong
 * to the buffer's VMID and are only freed once TZ gave them back; chunk @skip
 * is leaked (the assignment of that one failed and its owner is unknown).
 */
static void ion_compat_cp_free(struct ion_compat_buffer *buffer,
			       unsigned int assigned, unsigned int skip)
{
	unsigned int i;

	for (i = 0; i < buffer->nchunks; i++) {
		struct ion_compat_cp_chunk *c = &buffer->chunks[i];

		if (i == skip)
			continue;
		/* Never return pages to the allocator while TZ still owns them. */
		if (i < assigned &&
		    ion_compat_unassign_cp(c->page, ion_compat_chunk_size(c),
					   buffer->cp_vmid))
			continue;
		if (c->nr)
			free_contig_range(page_to_pfn(c->page), c->nr);
		else
			__free_pages(c->page, c->order);
	}
	kfree(buffer->chunks);
	buffer->chunks = NULL;
	buffer->nchunks = 0;
}

static void ion_compat_release(struct dma_buf *dmabuf)
{
	struct ion_compat_buffer *buffer = dmabuf->priv;

	if (buffer->vmap_cnt > 0) {
		WARN(1, "%s: buffer still mapped in the kernel\n", __func__);
		vunmap(buffer->vaddr);
		buffer->vaddr = NULL;
	}

	/*
	 * As msm-5.4 ion_secure_cma_free(): memory that cannot be handed back
	 * to HLOS is leaked rather than returned to CMA
	 */
	if (buffer->heap->id == ION_SECURE_HEAP) {
		ion_compat_cp_free(buffer, buffer->nchunks, buffer->nchunks);
	} else if (buffer->secure && ion_compat_hyp_assign(buffer, false)) {
		ion_compat_park(buffer);
	} else {
		cma_release(buffer->heap->cma, buffer->cma_pages, buffer->pagecount);
	}

	kfree(buffer->pages);
	kfree(buffer);
}

/* dma_buf_get_flags() for msm-5.4 clients: report ION_FLAG_CACHED */
static int ion_compat_get_flags(struct dma_buf *dmabuf, unsigned long *flags)
{
	struct ion_compat_buffer *buffer = dmabuf->priv;

	if (buffer->heap->id == ION_SECURE_HEAP) {
		*flags = buffer->flags;
		return 0;
	}

	*flags = buffer->cached ? ION_FLAG_CACHED : 0;
	/* msm-5.4 reports the allocation flags, CP flag included */
	if (buffer->secure)
		*flags |= buffer->heap->cp_flag;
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

	/* A secure buffer TZ kept: still assigned, no CPU access to clear it */
	if (heap->vmid) {
		cma_pages = ion_compat_unpark(heap, pagecount);
		if (cma_pages) {
			buffer->pages = kmalloc_array(pagecount, sizeof(*buffer->pages),
						      GFP_KERNEL);
			if (!buffer->pages) {
				ion_compat_park_pages(heap, cma_pages, pagecount);
				goto free_buffer;
			}
			for (pg = 0; pg < pagecount; pg++)
				buffer->pages[pg] = &cma_pages[pg];
			buffer->cma_pages = cma_pages;
			buffer->heap = heap;
			buffer->pagecount = pagecount;
			buffer->secure = true;
			goto export;
		}
	}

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

	/*
	 * Secure heaps: the pages are zeroed and cleaned to memory above
	 * (cached is false for them), so no dirty line is written back after
	 * HLOS loses access. msm-5.4 ion_secure_cma_allocate() assigns after
	 * the same CMA allocation and cache clean.
	 */
	if (heap->vmid) {
		ret = ion_compat_hyp_assign(buffer, true);
		if (ret) {
			/* Only a successful handback proves that HLOS owns the pages */
			if (!ion_compat_hyp_assign(buffer, false))
				goto free_page_array;
			pr_err("ion-compat: %s: retaining %lu pages of unknown ownership\n",
			       heap->name, pagecount);
			kfree(buffer->pages);
			kfree(buffer);
			return ERR_PTR(ret);
		}
		buffer->secure = true;
	}

export:
	exp_info.exp_name = heap->name;
	exp_info.ops = &ion_compat_buf_ops;
	exp_info.size = buffer->len;
	exp_info.flags = O_RDWR;
	exp_info.priv = buffer;
	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		ret = PTR_ERR(dmabuf);
		goto unassign;
	}
	return dmabuf;

unassign:
	if (buffer->secure && ion_compat_hyp_assign(buffer, false)) {
		ion_compat_park(buffer);
		kfree(buffer->pages);
		kfree(buffer);
		return ERR_PTR(ret);
	}
free_page_array:
	kfree(buffer->pages);
free_cma:
	cma_release(heap->cma, cma_pages, pagecount);
free_buffer:
	kfree(buffer);

	return ERR_PTR(ret);
}

static struct dma_buf *ion_compat_cp_alloc(struct ion_compat_heap *heap,
					   size_t size, u32 flags, int vmid)
{
	struct qcom_scm_vmperm dest = {
		.vmid = vmid,
		.perm = QCOM_SCM_PERM_RW,
	};
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);
	struct ion_compat_buffer *buffer;
	struct dma_buf *dmabuf;
	unsigned int i;
	pgoff_t n = 0;
	int ret;

	if (!IS_REACHABLE(CONFIG_QCOM_SCM))
		return ERR_PTR(-EOPNOTSUPP);
	if (!qcom_scm_is_available())
		return ERR_PTR(-EPROBE_DEFER);
	buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
	if (!buffer)
		return ERR_PTR(-ENOMEM);
	buffer->cp_vmid = vmid;
	buffer->pagecount = size >> PAGE_SHIFT;
	buffer->pages = kmalloc_array(buffer->pagecount, sizeof(*buffer->pages), GFP_KERNEL);
	/* whole chunks of 1 << ORDER pages, then the tail in power-of-two pieces */
	buffer->chunks = kmalloc_array(DIV_ROUND_UP(buffer->pagecount,
						    1UL << ION_COMPAT_CP_CHUNK_ORDER) +
				       ION_COMPAT_CP_CHUNK_ORDER,
				       sizeof(*buffer->chunks), GFP_KERNEL);
	if (!buffer->pages || !buffer->chunks) {
		ret = -ENOMEM;
		goto free_chunks;
	}
	while (n < buffer->pagecount) {
		unsigned int order = get_order(size);
		struct page *page = NULL;
		unsigned long nr = 0;
		pgoff_t j, cnt;

		/*
		 * TZ consumers (smcinvoke, qseecom) reject a split buffer, so what fits an
		 * order is one exact contiguous run; only larger requests are chunked.
		 */
		if (!n && order <= MAX_PAGE_ORDER) {
			nr = buffer->pagecount;
			page = alloc_contig_pages(nr, GFP_KERNEL | __GFP_NOWARN,
						  numa_node_id(), NULL);
			if (page)
				memset(page_address(page), 0, nr << PAGE_SHIFT);
			else
				pr_warn_ratelimited("ion-compat: %s: no contiguous run of %zu bytes\n",
						    current->comm, size);
		} else {
			order = min_t(unsigned int, ION_COMPAT_CP_CHUNK_ORDER,
				      ilog2(buffer->pagecount - n));
			page = alloc_pages(GFP_KERNEL | __GFP_ZERO | __GFP_NOWARN, order);
		}
		if (!page) {
			ret = -ENOMEM;
			goto free_chunks;
		}
		buffer->chunks[buffer->nchunks].page = page;
		buffer->chunks[buffer->nchunks].nr = nr;
		buffer->chunks[buffer->nchunks++].order = order;
		cnt = nr ?: min_t(pgoff_t, 1UL << order, buffer->pagecount - n);
		for (j = 0; j < cnt; j++)
			buffer->pages[n + j] = page + j;
		n += cnt;
		ret = ion_compat_clean_pages(page, nr ? nr << PAGE_SHIFT : PAGE_SIZE << order);
		if (ret)
			goto free_chunks;
	}
	buffer->cma_pages = buffer->chunks[0].page;
	for (i = 0; i < buffer->nchunks; i++) {
		struct ion_compat_cp_chunk *c = &buffer->chunks[i];
		u64 owner = BIT_ULL(QCOM_SCM_VMID_HLOS);

		ret = qcom_scm_assign_mem(page_to_phys(c->page), ion_compat_chunk_size(c),
					  &owner, &dest, 1);
		if (ret) {
			/* A failed assignment can leave the ownership indeterminate. */
			pr_err("ion-compat: assignment to VMID %#x failed: %d; retaining pages\n",
			       vmid, ret);
			if (ret > 0)
				ret = -EIO;
			ion_compat_cp_free(buffer, i, i);
			goto free_array;
		}
	}

	INIT_LIST_HEAD(&buffer->attachments);
	mutex_init(&buffer->lock);
	buffer->heap = heap;
	buffer->len = size;
	buffer->flags = flags & ~ION_FLAG_CACHED;
	buffer->secure = true;
	exp_info.exp_name = heap->name;
	exp_info.ops = &ion_compat_buf_ops;
	exp_info.size = size;
	exp_info.flags = O_RDWR;
	exp_info.priv = buffer;
	dmabuf = dma_buf_export(&exp_info);
	if (!IS_ERR(dmabuf))
		return dmabuf;
	ret = PTR_ERR(dmabuf);
	ion_compat_cp_free(buffer, buffer->nchunks, buffer->nchunks);
	goto free_array;
free_chunks:
	ion_compat_cp_free(buffer, 0, buffer->nchunks);
free_array:
	kfree(buffer->pages);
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

/*
 * msm-5.4 ion_secure_cma_allocate(): a HYP_CMA heap only takes allocations
 * with CP flags. Only the heap's own flag is accepted here; msm-5.4 would
 * also assign to several VMIDs at once, which nothing here asks for.
 */
static struct dma_buf *ion_compat_secure_alloc(struct ion_compat_heap *heap,
					       size_t size, u32 flags)
{
	struct dma_buf *dmabuf;

	if ((flags & ION_FLAGS_CP_MASK) != heap->cp_flag) {
		pr_warn_ratelimited("ion-compat: %s: %s heap: flags %#x, needs CP flag %#x\n",
				    current->comm, heap->name, flags, heap->cp_flag);
		return ERR_PTR(-EINVAL);
	}

	if (!qcom_scm_is_available())
		return ERR_PTR(-ENODEV);

	/* cache maintenance is not possible on secure memory */
	dmabuf = ion_compat_cma_alloc(heap, size, false);
	if (IS_ERR(dmabuf))
		pr_warn_ratelimited("ion-compat: %s: %s heap: %zu bytes failed: %ld\n",
				    current->comm, heap->name, size,
				    PTR_ERR(dmabuf));
	else
		pr_info_ratelimited("ion-compat: %s: %s heap: %zu bytes for VMID %#x\n",
				    current->comm, heap->name, size, heap->vmid);
	return dmabuf;
}

static struct dma_buf *ion_compat_heap_alloc(struct ion_compat_heap *heap,
					     size_t size, u32 flags)
{
	bool cached = flags & ION_FLAG_CACHED;

	if (heap->id == ION_SECURE_HEAP) {
		int vmid = ion_compat_cp_vmid(flags);

		if (vmid < 0)
			return ERR_PTR(vmid);
		return ion_compat_cp_alloc(heap, size, flags | ION_FLAG_SECURE, vmid);
	}

	if (heap->vmid)
		return ion_compat_secure_alloc(heap, size, flags);
	if (heap->id == ION_SYSTEM_HEAP)
		return ion_compat_system_alloc(size, cached);
	return ion_compat_cma_alloc(heap, size, cached);
}

static struct dma_buf *ion_compat_alloc(size_t len, u32 heap_id_mask, u32 flags)
{
	struct dma_buf *dmabuf = ERR_PTR(-ENODEV);
	bool secure = flags & (ION_FLAG_SECURE | ION_FLAGS_CP_MASK);
	bool matched = false;
	int i;

	len = PAGE_ALIGN(len);
	if (!len)
		return ERR_PTR(-EINVAL);

	/* secure allocations only come from the secure heaps */
	if (secure) {
		for (i = 0; i < ARRAY_SIZE(ion_heaps); i++)
			if (ion_heaps[i].vmid && ion_heap_present(&ion_heaps[i]) &&
			    (heap_id_mask & BIT(ion_heaps[i].id)))
				break;
		if (i == ARRAY_SIZE(ion_heaps)) {
			pr_warn_ratelimited("ion-compat: %s: secure allocation (heaps %#x flags %#x) not supported\n",
					    current->comm, heap_id_mask, flags);
			return ERR_PTR(-EOPNOTSUPP);
		}
	}

	/* msm-4.14 QSEEComAPI (davinci) loads trusted apps from heap 19.
	 * Reuse the same TA CMA pool as msm-5.4 heap 1.
	 */
	if (heap_id_mask & BIT(ION_LEGACY_QSECOM_TA_HEAP))
		heap_id_mask |= BIT(ION_QSECOM_TA_HEAP);

	/* the generic ION system heap; msm-5.4 has no heap there, pick ours */
	if (heap_id_mask & BIT(ION_GENERIC_SYSTEM_HEAP))
		heap_id_mask |= BIT(ION_SYSTEM_HEAP);

	for (i = 0; i < ARRAY_SIZE(ion_heaps); i++) {
		struct ion_compat_heap *heap = &ion_heaps[i];

		if (!(heap_id_mask & BIT(heap->id)) || !ion_heap_present(heap))
			continue;
		/* msm-5.4 refuses secure flags on DMA heaps, CP-less HYP_CMA */
		if (secure != !!heap->vmid)
			continue;
		matched = true;
		dmabuf = ion_compat_heap_alloc(heap, len, flags);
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
 * buffers): same heaps, ids and flags as ION_IOC_ALLOC.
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
		if (heap->id == ION_SECURE_HEAP)
			hdata.type = ION_HEAP_TYPE_SYSTEM_SECURE;
		else if (heap->vmid)
			hdata.type = ION_HEAP_TYPE_HYP_CMA;
		else if (heap->cma)
			hdata.type = ION_HEAP_TYPE_DMA;
		else
			hdata.type = ION_HEAP_TYPE_MSM_SYSTEM;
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

/*
 * Give every buffer a unique dma-buf name, so its /proc/<pid>/fd link reads
 * "/dmabuf:ion-<inode>" rather than a bare "/dmabuf:". The display HAL's GPU
 * tone-mapper (libgpu_tonemapper, EGLImageWrapper::wrap()) caches EGLImages
 * keyed by that link text; with identical links every buffer resolves to the
 * first cached image and the tone-mapped HDR layer comes out black. Userspace
 * can still rename a buffer with DMA_BUF_SET_NAME.
 */
static void ion_compat_name_dmabuf(struct dma_buf *dmabuf)
{
	const char *name = kasprintf(GFP_KERNEL, "ion-%lu",
				     file_inode(dmabuf->file)->i_ino);

	if (!name)
		return;

	spin_lock(&dmabuf->name_lock);
	if (!dmabuf->name) {
		dmabuf->name = name;
		name = NULL;
	}
	spin_unlock(&dmabuf->name_lock);
	kfree(name);
}

static long ion_compat_ioctl(struct file *filp, unsigned int cmd,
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
		ion_compat_name_dmabuf(dmabuf);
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

		if (heap->id == ION_SYSTEM_HEAP || heap->id == ION_SECURE_HEAP)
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
		if (heap->vmid)
			dev_info(dev, "%s heap (id %u): %s, secure, VMID %#x\n",
				 heap->name, heap->id, cma_get_name(heap->cma),
				 heap->vmid);
		else
			dev_info(dev, "%s heap (id %u): %s\n", heap->name,
				 heap->id, cma_get_name(heap->cma));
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
