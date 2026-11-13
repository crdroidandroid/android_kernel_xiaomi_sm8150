/* SPDX-License-Identifier: GPL-2.0-only */
/* SDE compat: downstream TLMM helpers, not in the upstream pinctrl driver. */
#ifndef __LINUX_PINCTRL_MSM_H__
#define __LINUX_PINCTRL_MSM_H__

#include <linux/errno.h>
#include <linux/ioport.h>
#include <linux/types.h>

static inline int msm_qup_write(u32 mode, u32 val) { return -ENODEV; }
static inline int msm_qup_read(u32 mode) { return -ENODEV; }
static inline int msm_gpio_mpm_wake_set(unsigned int gpio, bool enable)
{
	return -ENODEV;
}
/* sde_tlmm.c: SM8150 only, false elsewhere */
bool msm_gpio_get_pin_address(unsigned int gpio, struct resource *res);
static inline int msm_spare_write(int spare_reg, u32 val) { return -ENODEV; }
static inline int msm_spare_read(int spare_reg) { return -ENODEV; }
static inline int msm_gpio_get_dir_conn_irq(int gpio_irq) { return -ENODEV; }

#endif
