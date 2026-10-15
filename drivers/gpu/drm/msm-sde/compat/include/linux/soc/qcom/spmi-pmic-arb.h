/* SPDX-License-Identifier: GPL-2.0-only */
/* SDE compat: the upstream SPMI arbiter has no address-mapping helper. */
#ifndef _SPMI_PMIC_ARB_H
#define _SPMI_PMIC_ARB_H

#include <linux/device.h>
#include <linux/errno.h>
#include <linux/ioport.h>
#include <linux/types.h>

static inline int spmi_pmic_arb_map_address(const struct device *dev,
					    u32 spmi_address,
					    struct resource *res_out)
{
	return -ENODEV;
}

#endif
