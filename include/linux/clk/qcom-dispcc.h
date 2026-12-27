/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_CLK_QCOM_DISPCC_H
#define _LINUX_CLK_QCOM_DISPCC_H

#include <linux/errno.h>
#include <linux/types.h>

struct clk;

#if IS_REACHABLE(CONFIG_SM_DISPCC_8250)
int qcom_dispcc_set_lut_retention(struct clk *clk, bool retain);
#else
static inline int qcom_dispcc_set_lut_retention(struct clk *clk, bool retain)
{
	return -EOPNOTSUPP;
}
#endif

#endif
