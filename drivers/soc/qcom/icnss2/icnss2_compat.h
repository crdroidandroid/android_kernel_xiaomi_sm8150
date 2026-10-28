/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Stand-ins for the msm vendor APIs icnss2 uses that the 6.12 tree does not
 * have. None of them is on the WLAN start-up path: crash dumps, the SoC
 * serial number for the firmware and the DDR type for the BDF/cal.
 */
#ifndef _ICNSS2_COMPAT_H
#define _ICNSS2_COMPAT_H

#include <linux/device.h>
#include <linux/list.h>
#include <linux/types.h>
#include <linux/err.h>
#include <linux/notifier.h>

struct qcom_dump_segment {
	struct list_head node;
	dma_addr_t da;
	void *va;
	size_t size;
};

/* shortcut: no remote ramdump collection on 6.12; add devcoredump if needed */
static inline int qcom_dump(struct list_head *segs, struct device *dev)
{
	return 0;
}

static inline int qcom_elf_dump(struct list_head *segs, struct device *dev,
				unsigned char class)
{
	return 0;
}

static inline uint32_t socinfo_get_serial_number(void)
{
	return 0;
}

static inline int of_fdt_get_ddrtype(void)
{
	return -ENOENT;
}

/* ramdump collection is off (see qcom_dump above) */
static inline bool dump_enabled(void)
{
	return false;
}

/* early SSR notifications exist only for WPSS (not on SM8150) */
static inline void *qcom_register_early_ssr_notifier(const char *name,
						      struct notifier_block *nb)
{
	return ERR_PTR(-ENODEV);
}

static inline int qcom_unregister_early_ssr_notifier(void *handle,
						     struct notifier_block *nb)
{
	return 0;
}

/* the msm-5.4 cnss_prealloc pool is set up at init, not per device */
static inline void cnss_initialize_prealloc_pool(unsigned long device_id) { }
static inline void cnss_deinitialize_prealloc_pool(void) { }

#ifndef CONFIG_ANDROID_VENDOR_HOOKS
#define register_trace_android_vh_rproc_recovery_set(fn, data)	((void)(fn), 0)
#define unregister_trace_android_vh_rproc_recovery_set(fn, data)	((void)(fn), 0)
#endif

#endif
