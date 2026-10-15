/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * SDE compat, force-included: downstream calls with no upstream
 * counterpart whose names live in headers the kernel already has (so a
 * shadow header in compat/include would never be picked).
 */
#ifndef __SDE_COMPAT_H
#define __SDE_COMPAT_H

#include <linux/errno.h>
#include <linux/types.h>

/* Secure display (downstream SCM call): not supported on this kernel */
static inline int qcom_scm_mem_protect_sd_ctrl(u32 devid, phys_addr_t mem_addr,
					       u64 mem_size, u32 vmid)
{
	return -EOPNOTSUPP;
}

#endif
