// SPDX-License-Identifier: GPL-2.0-only
/*
 * qtee_shmbridge_* for QSEECOM on top of upstream qcom_tzmem.
 *
 * SM8150's TZ has no SHM bridge ("qcom_scm: SHM Bridge not supported"), so,
 * as the 5.4 driver did in that case, bridges are reported disabled,
 * register/deregister/query succeed without doing anything and shared
 * buffers come from a physically contiguous, uncached tzmem pool.
 */

#include <linux/err.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/qtee_shmbridge.h>
#include <linux/sizes.h>
#include <linux/string.h>

static struct qcom_tzmem_pool *qseecom_tzmem_pool;
static DEFINE_MUTEX(qseecom_tzmem_lock);

static struct qcom_tzmem_pool *qseecom_get_pool(void)
{
	struct qcom_tzmem_pool_config config = {
		.initial_size = SZ_256K,
		.policy = QCOM_TZMEM_POLICY_ON_DEMAND,
		.max_size = SZ_8M,
	};
	struct qcom_tzmem_pool *pool;

	mutex_lock(&qseecom_tzmem_lock);
	if (!qseecom_tzmem_pool) {
		pool = qcom_tzmem_pool_new(&config);
		if (IS_ERR(pool))
			pr_err("qseecom: no tzmem pool: %ld\n", PTR_ERR(pool));
		else
			qseecom_tzmem_pool = pool;
	}
	pool = qseecom_tzmem_pool;
	mutex_unlock(&qseecom_tzmem_lock);

	return pool;
}

bool qtee_shmbridge_is_enabled(void)
{
	return false;
}
EXPORT_SYMBOL_GPL(qtee_shmbridge_is_enabled);

int32_t qtee_shmbridge_query(phys_addr_t paddr)
{
	return 0;
}
EXPORT_SYMBOL_GPL(qtee_shmbridge_query);

int32_t qtee_shmbridge_register(phys_addr_t paddr, size_t size,
				uint32_t *ns_vmid_list,
				uint32_t *ns_vm_perm_list,
				uint32_t ns_vmid_num, uint32_t tz_perm,
				uint64_t *handle)
{
	return 0;
}
EXPORT_SYMBOL_GPL(qtee_shmbridge_register);

int32_t qtee_shmbridge_deregister(uint64_t handle)
{
	return 0;
}
EXPORT_SYMBOL_GPL(qtee_shmbridge_deregister);

int32_t qtee_shmbridge_allocate_shm(size_t size, struct qtee_shm *shm)
{
	struct qcom_tzmem_pool *pool = qseecom_get_pool();

	if (!pool)
		return -ENOMEM;

	shm->size = PAGE_ALIGN(size);
	shm->vaddr = qcom_tzmem_alloc(pool, shm->size, GFP_KERNEL);
	if (!shm->vaddr)
		return -ENOMEM;

	shm->paddr = qcom_tzmem_to_phys(shm->vaddr);
	/* as the 5.4 driver did: callers parse what they don't write */
	memset(shm->vaddr, 0, shm->size);

	return 0;
}
EXPORT_SYMBOL_GPL(qtee_shmbridge_allocate_shm);

void qtee_shmbridge_free_shm(struct qtee_shm *shm)
{
	if (IS_ERR_OR_NULL(shm) || !shm->vaddr)
		return;

	qcom_tzmem_free(shm->vaddr);
	shm->vaddr = NULL;
}
EXPORT_SYMBOL_GPL(qtee_shmbridge_free_shm);

/* tzmem memory is uncached: nothing to flush or invalidate */
void qtee_shmbridge_flush_shm_buf(struct qtee_shm *shm)
{
}
EXPORT_SYMBOL_GPL(qtee_shmbridge_flush_shm_buf);

void qtee_shmbridge_inv_shm_buf(struct qtee_shm *shm)
{
}
EXPORT_SYMBOL_GPL(qtee_shmbridge_inv_shm_buf);
