/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Stand-in for Qualcomm's hardware-fence driver (mm-drivers), which SM8150
 * doesn't have: registering fails, so KGSL keeps hardware fences off.
 */
#ifndef __KGSL_COMPAT_MSM_HW_FENCE_H
#define __KGSL_COMPAT_MSM_HW_FENCE_H

#include <linux/dma-fence.h>
#include <linux/err.h>
#include <linux/types.h>

#define MSM_HW_FENCE_FLAG_ENABLED_BIT	31
#define MSM_HW_FENCE_FLAG_SIGNALED_BIT	30

enum hw_fence_client_id {
	HW_FENCE_CLIENT_ID_CTX0 = 0,
};

struct msm_hw_fence_mem_addr {
	void *virtual_addr;
	phys_addr_t device_addr;
	u64 size;
	u32 mem_data;
};

struct msm_hw_fence_create_params {
	u64 *handle;
	struct dma_fence *fence;
	u32 flags;
};

struct msm_hw_fence_hfi_queue_table_header {
	u32 version;
	u32 size;
	u32 qhdr0_offset;
	u32 qhdr_size;
	u32 num_q;
	u32 num_active_q;
};

struct msm_hw_fence_hfi_queue_header {
	u32 status;
	u32 start_addr;
	u32 type;
	u32 queue_size;
	u32 pkt_size;
	u32 pkt_drop_cnt;
	u32 rx_wm;
	u32 tx_wm;
	u32 rx_req;
	u32 tx_req;
	u32 rx_irq_status;
	u32 tx_irq_status;
	u32 read_index;
	u32 write_index;
};

static inline void *msm_hw_fence_register(enum hw_fence_client_id client_id,
					  struct msm_hw_fence_mem_addr *mem_descriptor)
{
	return ERR_PTR(-EOPNOTSUPP);
}

static inline int msm_hw_fence_deregister(void *client_handle)
{
	return 0;
}

static inline int msm_hw_fence_create(void *client_handle,
				      struct msm_hw_fence_create_params *params)
{
	return -EOPNOTSUPP;
}

static inline int msm_hw_fence_destroy(void *client_handle, struct dma_fence *fence)
{
	return -EOPNOTSUPP;
}

static inline int msm_hw_fence_wait_update_v2(void *client_handle,
					      struct dma_fence **fences, u64 *handles,
					      u64 *client_data_list, u32 num_fences,
					      bool create)
{
	return -EOPNOTSUPP;
}

static inline int msm_hw_fence_update_txq(void *client_handle, u64 handle,
					  u64 flags, u32 error)
{
	return -EOPNOTSUPP;
}

static inline int msm_hw_fence_trigger_signal(void *client_handle, u32 tx_client_id,
					      u32 rx_client_id, u32 signal_id)
{
	return -EOPNOTSUPP;
}

#endif
