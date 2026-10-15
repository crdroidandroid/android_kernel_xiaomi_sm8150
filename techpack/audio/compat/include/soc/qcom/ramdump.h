/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 ramdump API used by the WCD DSP manager: 6.12 has no msm ramdump
 * device. Ramdump collection is reported as unsupported, which is what
 * msm-5.4 did with CONFIG_MSM_SUBSYSTEM_RESTART off.
 */
#ifndef __AUDIO_COMPAT_RAMDUMP_H
#define __AUDIO_COMPAT_RAMDUMP_H

#include <linux/types.h>

struct device;

struct ramdump_segment {
	char *name;
	unsigned long address;
	void __iomem *v_address;
	unsigned long size;
};

static inline void *create_ramdump_device(const char *dev_name,
					  struct device *parent)
{
	return NULL;
}

static inline void destroy_ramdump_device(void *dev)
{
}

static inline int do_ramdump(void *handle, struct ramdump_segment *segments,
			     int nsegments)
{
	return -ENODEV;
}

#endif
