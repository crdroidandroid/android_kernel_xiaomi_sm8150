/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Kernel APIs the msm-5.4 camera driver used that 6.12 no longer has.
 * Force-included into every camera object.
 */
#ifndef _CAM_COMPAT_612_H
#define _CAM_COMPAT_612_H

#include <linux/gpio.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pwm.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/vmalloc.h>

/* Internal debug timestamps only (boottime, see cam_common_util.c) */
struct timeval {
	long tv_sec;
	long tv_usec;
};

/* strlcpy() was removed in 6.8; keep its "length of src" return value */
static inline size_t cam_strlcpy(char *dst, const char *src, size_t size)
{
	size_t ret = strlen(src);

	if (size) {
		size_t len = ret >= size ? size - 1 : ret;

		memcpy(dst, src, len);
		dst[len] = '\0';
	}
	return ret;
}
#define strlcpy cam_strlcpy

#define kzfree kfree_sensitive

/* msm-5.4 register writes that skipped the RTB log */
#define writel_relaxed_no_log writel_relaxed

/* legacy "gpios" helpers removed from <linux/of_gpio.h> / <linux/gpio.h> */
static inline int of_gpio_count(const struct device_node *np)
{
	return of_count_phandle_with_args(np, "gpios", "#gpio-cells");
}

static inline int of_get_gpio(const struct device_node *np, int index)
{
	return of_get_named_gpio(np, "gpios", index);
}

static inline void gpio_free_array(const struct gpio *array, size_t num)
{
	while (num--)
		gpio_free((array++)->gpio);
}

/* of_pwm_get() was folded into pwm_get(); callers pass the device's node */
#define of_pwm_get(dev, np, con_id) pwm_get(dev, con_id)

#endif
