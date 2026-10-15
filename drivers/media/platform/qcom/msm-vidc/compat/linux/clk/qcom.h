/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm-5.4 <linux/clk/qcom.h> for msm_vidc: branch-clock memory/periph
 * retention flags. Upstream qcom clk drivers do not export a way to
 * toggle them per clock; the 6.12 defaults keep retention on, which
 * matches what msm_vidc sets while the core is powered.
 */
#ifndef _MSM_VIDC_COMPAT_CLK_QCOM_H
#define _MSM_VIDC_COMPAT_CLK_QCOM_H

struct clk;

enum branch_mem_flags {
	CLKFLAG_RETAIN_PERIPH,
	CLKFLAG_NORETAIN_PERIPH,
	CLKFLAG_RETAIN_MEM,
	CLKFLAG_NORETAIN_MEM,
	CLKFLAG_PERIPH_OFF_SET,
	CLKFLAG_PERIPH_OFF_CLEAR,
};

static inline int qcom_clk_set_flags(struct clk *clk, unsigned long flags)
{
	return 0;
}

#endif
