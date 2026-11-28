// SPDX-License-Identifier: GPL-2.0-only
/*
 * The few Qualcomm IOMMU helpers KGSL calls, on top of the upstream ARM SMMU
 * and io-pgtable code (the CLO kernel has its own qcom_iommu_util and
 * qcom io-pgtable for them).
 */

#include <linux/io-pgtable.h>
#include <linux/iommu.h>
#include <linux/scatterlist.h>
#include <linux/qcom-iommu-util.h>
#include <linux/qcom-io-pgtable.h>

int arm_smmu_domain_get_cbndx(struct iommu_domain *domain);
int arm_smmu_domain_get_asid(struct iommu_domain *domain);

int qcom_iommu_get_context_bank_nr(struct iommu_domain *domain)
{
	return arm_smmu_domain_get_cbndx(domain);
}

int qcom_iommu_get_asid_nr(struct iommu_domain *domain)
{
	return arm_smmu_domain_get_asid(domain);
}

/* Upstream arm-smmu always stalls and reports faults; nothing to change */
int qcom_iommu_set_fault_model(struct iommu_domain *domain, int fault_model)
{
	return 0;
}

/*
 * Upstream arm-smmu has no secure VMID for a context bank, nor the secure
 * page table pools the downstream driver keeps. Accept the request so KGSL
 * can create secure contexts, but do not program anything: the secure
 * context bank then translates like a normal one and its page tables stay
 * HLOS-owned. See kgsl_secure_hyp_assign in kgsl_sharedmem.c.
 */
int qcom_iommu_set_secure_vmid(struct iommu_domain *domain, enum vmid vmid)
{
	return 0;
}

struct io_pgtable_ops *qcom_alloc_io_pgtable_ops(enum io_pgtable_fmt fmt,
						 struct qcom_io_pgtable_info *pgtbl_info,
						 void *cookie)
{
	/* KGSL only asks for stage-1 LPAE tables (QCOM_ARM_64_LPAE_S1) */
	if (fmt == QCOM_ARM_64_LPAE_S1)
		fmt = ARM_64_LPAE_S1;

	return alloc_io_pgtable_ops(fmt, &pgtbl_info->cfg, cookie);
}

void qcom_free_io_pgtable_ops(struct io_pgtable_ops *ops)
{
	free_io_pgtable_ops(ops);
}

/*
 * CLO's io-pgtable maps a whole scatterlist in one call; with the upstream
 * one, walk it and map each segment in 4K pages (KGSL buffers are page
 * aligned). *mapped counts the bytes mapped so the caller can undo them.
 */
int qcom_arm_lpae_map_sg(struct io_pgtable_ops *ops, unsigned long iova,
			 struct scatterlist *sg, unsigned int nents, int prot,
			 gfp_t gfp, size_t *mapped)
{
	struct scatterlist *s;
	unsigned int i;

	*mapped = 0;

	for_each_sg(sg, s, nents, i) {
		phys_addr_t phys = sg_phys(s);
		size_t len = s->length, done = 0;
		int ret;

		if (!IS_ALIGNED(phys | len | iova, PAGE_SIZE))
			return -EINVAL;

		/*
		 * map_pages() stops at the end of the current last-level
		 * table (e.g. every 2M with 4K pages) and reports what it
		 * mapped: carry on from there, as iommu_map() does.
		 */
		while (done < len) {
			size_t now = 0;

			ret = ops->map_pages(ops, iova + done, phys + done,
					     PAGE_SIZE, (len - done) >> PAGE_SHIFT,
					     prot, gfp, &now);
			done += now;
			*mapped += now;
			if (ret)
				return ret;
			if (!now)
				return -ENOMEM;
		}

		iova += len;
	}

	return 0;
}

size_t qcom_arm_lpae_unmap_pages(struct io_pgtable_ops *ops, unsigned long iova,
				 size_t pgsize, size_t pgcount,
				 struct iommu_iotlb_gather *gather)
{
	return ops->unmap_pages(ops, iova, pgsize, pgcount, gather);
}

/*
 * The upstream SMMU driver keeps doing its own TLB maintenance for the GPU
 * context banks: costs a little power in slumber, never stale entries.
 */
int qcom_skip_tlb_management(struct device *dev, bool skip)
{
	return 0;
}
