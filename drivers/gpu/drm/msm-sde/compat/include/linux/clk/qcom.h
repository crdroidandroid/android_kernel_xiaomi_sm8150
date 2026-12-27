/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * SDE compat: the downstream Qualcomm clock extensions don't exist in the
 * upstream clock drivers. Retention flags and CRM are no-ops; the dump
 * helpers do nothing.
 */
#ifndef __LINUX_CLK_QCOM_H_
#define __LINUX_CLK_QCOM_H_

#include <linux/clk.h>
#include <linux/errno.h>
#include <linux/regulator/consumer.h>
#include <soc/qcom/crm.h>

enum branch_mem_flags {
	CLKFLAG_RETAIN_PERIPH,
	CLKFLAG_NORETAIN_PERIPH,
	CLKFLAG_RETAIN_MEM,
	CLKFLAG_NORETAIN_MEM,
	CLKFLAG_PERIPH_OFF_SET,
	CLKFLAG_PERIPH_OFF_CLEAR,
};

#if IS_REACHABLE(CONFIG_SM_DISPCC_8250)
int qcom_dispcc_set_lut_retention(struct clk *clk, bool retain);
#else
static inline int qcom_dispcc_set_lut_retention(struct clk *clk, bool retain)
{
	return -EOPNOTSUPP;
}
#endif

static inline int qcom_clk_get_voltage(struct clk *clk, unsigned long rate)
{
	return -EOPNOTSUPP;
}

static inline int qcom_clk_set_flags(struct clk *clk, unsigned long flags)
{
	return 0;
}

static inline void qcom_clk_dump(struct clk *clk, struct regulator *regulator,
				 bool calltrace)
{
}

static inline void qcom_clk_bulk_dump(int num_clks, struct clk_bulk_data *clks,
				      struct regulator *regulator,
				      bool calltrace)
{
}

static inline int qcom_clk_crm_set_rate(struct clk *clk,
					enum crm_drv_type client_type,
					u32 client_idx, u32 pwr_st,
					unsigned long rate)
{
	return -EOPNOTSUPP;
}

static inline int qcom_clk_crmb_set_rate(struct clk *clk,
					 enum crm_drv_type client_type,
					 u32 client_idx, u32 nd_idx, u32 pwr_st,
					 u32 ab_rate, u32 ib_rate)
{
	return -EOPNOTSUPP;
}

#endif
