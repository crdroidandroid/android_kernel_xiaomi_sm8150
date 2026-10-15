/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 hyp_assign_phys() for the audio-kernel on Linux 6.12, on top of
 * qcom_scm_assign_mem(). VMIDs and permission bits as in msm-5.4.
 */
#ifndef __AUDIO_COMPAT_SECURE_BUFFER_H
#define __AUDIO_COMPAT_SECURE_BUFFER_H

#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/slab.h>

#define VMID_HLOS		0x3
#define VMID_LPASS		0x16
#define VMID_ADSP_HEAP		0x25
#define VMID_INVAL		-1

#define PERM_READ		0x4
#define PERM_WRITE		0x2
#define PERM_EXEC		0x1

static inline int hyp_assign_phys(phys_addr_t addr, u64 size,
				  u32 *source_vmlist, int source_nelems,
				  int *dest_vmids, int *dest_perms,
				  int dest_nelems)
{
	struct qcom_scm_vmperm *newvm;
	u64 src = 0;
	int i, ret;

	newvm = kcalloc(dest_nelems, sizeof(*newvm), GFP_KERNEL);
	if (!newvm)
		return -ENOMEM;

	for (i = 0; i < source_nelems; i++)
		src |= BIT_ULL(source_vmlist[i]);
	for (i = 0; i < dest_nelems; i++) {
		newvm[i].vmid = dest_vmids[i];
		newvm[i].perm = dest_perms[i];
	}

	ret = qcom_scm_assign_mem(addr, size, &src, newvm, dest_nelems);
	kfree(newvm);
	return ret;
}

#endif
