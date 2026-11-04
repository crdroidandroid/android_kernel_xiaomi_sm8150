// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2021, The Linux Foundation. All rights reserved.
 *
 * 10nm DSI PLL (DSI PHY v3.0: SDM845, SM6150/SM7150), ported from the msm-5.4
 * display techpack to this driver's PLL framework. The register programming
 * is the 5.4 driver's; the framework glue (configure/toggle/clock provider)
 * follows dsi_pll_5nm.c. The 5.4 clock tree (vco -> pll_out_div -> bitclk_src
 * -> byteclk / pclk mux -> pclk_src) is replaced by explicit divider
 * selection, made the way the 5.4 clock framework made it: the smallest
 * bitclk (PHY) divider, then the smallest power-of-two PLL output divider,
 * that puts the VCO in 1.0-3.5 GHz.
 */

#include <linux/kernel.h>
#include <linux/err.h>
#include <linux/iopoll.h>
#include <linux/delay.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include "dsi_pll.h"
#include "dsi_catalog.h"

#define VCO_DELAY_USEC		1
#define VCO_MIN_RATE		1000000000ULL
#define VCO_MAX_RATE		3500000000ULL

#define MHZ_1100	1100000000UL
#define MHZ_1900	1900000000UL
#define MHZ_3000	3000000000UL

/* Register Offsets from PLL base address */
#define PLL_ANALOG_CONTROLS_ONE			0x000
#define PLL_ANALOG_CONTROLS_TWO			0x004
#define PLL_INT_LOOP_SETTINGS			0x008
#define PLL_INT_LOOP_SETTINGS_TWO		0x00c
#define PLL_ANALOG_CONTROLS_THREE		0x010
#define PLL_ANALOG_CONTROLS_FOUR		0x014
#define PLL_INT_LOOP_CONTROLS			0x018
#define PLL_DSM_DIVIDER				0x01c
#define PLL_FEEDBACK_DIVIDER			0x020
#define PLL_SYSTEM_MUXES			0x024
#define PLL_FREQ_UPDATE_CONTROL_OVERRIDES	0x028
#define PLL_CMODE				0x02c
#define PLL_CALIBRATION_SETTINGS		0x030
#define PLL_BAND_SEL_CAL_TIMER_LOW		0x034
#define PLL_BAND_SEL_CAL_TIMER_HIGH		0x038
#define PLL_BAND_SEL_CAL_SETTINGS		0x03c
#define PLL_BAND_SEL_MIN			0x040
#define PLL_BAND_SEL_MAX			0x044
#define PLL_BAND_SEL_PFILT			0x048
#define PLL_BAND_SEL_IFILT			0x04c
#define PLL_BAND_SEL_CAL_SETTINGS_TWO		0x050
#define PLL_BAND_SEL_CAL_SETTINGS_THREE		0x054
#define PLL_BAND_SEL_CAL_SETTINGS_FOUR		0x058
#define PLL_BAND_SEL_ICODE_HIGH			0x05c
#define PLL_BAND_SEL_ICODE_LOW			0x060
#define PLL_FREQ_DETECT_SETTINGS_ONE		0x064
#define PLL_PFILT				0x07c
#define PLL_IFILT				0x080
#define PLL_GAIN				0x084
#define PLL_ICODE_LOW				0x088
#define PLL_ICODE_HIGH				0x08c
#define PLL_LOCKDET				0x090
#define PLL_OUTDIV				0x094
#define PLL_FASTLOCK_CONTROL			0x098
#define PLL_PASS_OUT_OVERRIDE_ONE		0x09c
#define PLL_PASS_OUT_OVERRIDE_TWO		0x0a0
#define PLL_CORE_OVERRIDE			0x0a4
#define PLL_CORE_INPUT_OVERRIDE			0x0a8
#define PLL_RATE_CHANGE				0x0ac
#define PLL_PLL_DIGITAL_TIMERS			0x0b0
#define PLL_PLL_DIGITAL_TIMERS_TWO		0x0b4
#define PLL_DEC_FRAC_MUXES			0x0c8
#define PLL_DECIMAL_DIV_START_1			0x0cc
#define PLL_FRAC_DIV_START_LOW_1		0x0d0
#define PLL_FRAC_DIV_START_MID_1		0x0d4
#define PLL_FRAC_DIV_START_HIGH_1		0x0d8
#define PLL_MASH_CONTROL			0x0ec
#define PLL_SSC_MUX_CONTROL			0x108
#define PLL_SSC_STEPSIZE_LOW_1			0x10c
#define PLL_SSC_STEPSIZE_HIGH_1			0x110
#define PLL_SSC_DIV_PER_LOW_1			0x114
#define PLL_SSC_DIV_PER_HIGH_1			0x118
#define PLL_SSC_DIV_ADJPER_LOW_1		0x11c
#define PLL_SSC_DIV_ADJPER_HIGH_1		0x120
#define PLL_SSC_CONTROL				0x13c
#define PLL_PLL_OUTDIV_RATE			0x140
#define PLL_PLL_LOCKDET_RATE_1			0x144
#define PLL_PLL_PROP_GAIN_RATE_1		0x14c
#define PLL_PLL_BAND_SET_RATE_1			0x154
#define PLL_PLL_INT_GAIN_IFILT_BAND_1		0x15c
#define PLL_PLL_FL_INT_GAIN_PFILT_BAND_1	0x164
#define PLL_FASTLOCK_EN_BAND			0x16c
#define PLL_FREQ_TUNE_ACCUM_INIT_LOW		0x170
#define PLL_FREQ_TUNE_ACCUM_INIT_MID		0x174
#define PLL_FREQ_TUNE_ACCUM_INIT_HIGH		0x178
#define PLL_FREQ_TUNE_ACCUM_INIT_MUX		0x17c
#define PLL_PLL_LOCK_OVERRIDE			0x180
#define PLL_PLL_LOCK_DELAY			0x184
#define PLL_PLL_LOCK_MIN_DELAY			0x188
#define PLL_CLOCK_INVERTERS			0x18c
#define PLL_SPARE_AND_JPC_OVERRIDES		0x190
#define PLL_BIAS_CONTROL_1			0x194
#define PLL_BIAS_CONTROL_2			0x198
#define PLL_ALOG_OBSV_BUS_CTRL_1		0x19c
#define PLL_COMMON_STATUS_ONE			0x1a0

/* Register Offsets from PHY base address */
#define PHY_CMN_CLK_CFG0	0x010
#define PHY_CMN_CLK_CFG1	0x014
#define PHY_CMN_RBUF_CTRL	0x01c
#define PHY_CMN_CTRL_0		0x024
#define PHY_CMN_CTRL_2		0x02c
#define PHY_CMN_PLL_CNTRL	0x038

/* Bit definition of SSC control registers */
#define SSC_CENTER		BIT(0)
#define SSC_EN			BIT(1)

/* Dynamic Refresh Control Registers */
#define DSI_DYNAMIC_REFRESH_PLL_CTRL0		(0x014)
#define DSI_DYNAMIC_REFRESH_PLL_CTRL1		(0x018)
#define DSI_DYNAMIC_REFRESH_PLL_CTRL2		(0x01C)
#define DSI_DYNAMIC_REFRESH_PLL_CTRL3		(0x020)
#define DSI_DYNAMIC_REFRESH_PLL_CTRL4		(0x024)
#define DSI_DYNAMIC_REFRESH_PLL_CTRL5		(0x028)
#define DSI_DYNAMIC_REFRESH_PLL_CTRL6		(0x02C)
#define DSI_DYNAMIC_REFRESH_PLL_CTRL7		(0x030)
#define DSI_DYNAMIC_REFRESH_PLL_CTRL8		(0x034)
#define DSI_DYNAMIC_REFRESH_PLL_CTRL10		(0x03C)
#define DSI_DYNAMIC_REFRESH_PLL_CTRL17		(0x058)
#define DSI_DYNAMIC_REFRESH_PLL_CTRL18		(0x05C)
#define DSI_DYNAMIC_REFRESH_PLL_CTRL30		(0x08C)
#define DSI_DYNAMIC_REFRESH_PLL_CTRL31		(0x090)
#define DSI_DYNAMIC_REFRESH_PLL_UPPER_ADDR	(0x094)
#define DSI_DYNAMIC_REFRESH_PLL_UPPER_ADDR2	(0x098)

#define DSI_PHY_TO_PLL_OFFSET	(0x600)

enum {
	DSI_PLL_0,
	DSI_PLL_1,
	DSI_PLL_MAX
};

enum {
	MDSS_0_DSI0_PLL_BYTECLK,
	MDSS_0_DSI0_PLL_DSICLK,
	MDSS_0_DSI1_PLL_BYTECLK,
	MDSS_0_DSI1_PLL_DSICLK,
};

struct dsi_pll_regs {
	u32 pll_prop_gain_rate;
	u32 pll_lockdet_rate;
	u32 decimal_div_start;
	u32 frac_div_start_low;
	u32 frac_div_start_mid;
	u32 frac_div_start_high;
	u32 pll_clock_inverters;
	u32 ssc_stepsize_low;
	u32 ssc_stepsize_high;
	u32 ssc_div_per_low;
	u32 ssc_div_per_high;
	u32 ssc_adjper_low;
	u32 ssc_adjper_high;
	u32 ssc_control;
};

struct dsi_pll_config {
	u32 ref_freq;
	bool div_override;
	u32 output_div;
	bool ignore_frac;
	bool disable_prescaler;
	bool enable_ssc;
	bool ssc_center;
	u32 dec_bits;
	u32 frac_bits;
	u32 lock_timer;
	u32 ssc_freq;
	u32 ssc_offset;
	u32 ssc_adj_per;
	u32 thresh_cycles;
	u32 refclk_cycles;
};

struct dsi_pll_10nm {
	struct dsi_pll_resource *rsc;
	struct dsi_pll_config pll_configuration;
	struct dsi_pll_regs reg_setup;
};

static struct dsi_pll_resource *pll_rsc_db[DSI_PLL_MAX];
static struct dsi_pll_10nm plls[DSI_PLL_MAX];

/* Divider accessors (PLL output divider, PHY bitclk/pclk dividers, mux) */

static void dsi_pll_set_pll_post_div(struct dsi_pll_resource *pll,
				     u32 pll_post_div)
{
	u32 val = ilog2(pll_post_div);
	int i;

	DSI_PLL_REG_W(pll->pll_base, PLL_PLL_OUTDIV_RATE, val);
	for (i = 0; i < MAX_DSI_PLL_SLAVE_NUM; i++) {
		if (!pll->slave[i])
			continue;
		DSI_PLL_REG_W(pll->slave[i]->pll_base, PLL_PLL_OUTDIV_RATE, val);
	}
}

static int dsi_pll_get_pll_post_div(struct dsi_pll_resource *pll)
{
	return 1 << (DSI_PLL_REG_R(pll->pll_base, PLL_PLL_OUTDIV_RATE) & 0x3);
}

static void dsi_pll_cfg0_update(struct dsi_pll_resource *pll, u32 mask,
				u32 val)
{
	u32 reg = DSI_PLL_REG_R(pll->phy_base, PHY_CMN_CLK_CFG0);

	reg = (reg & ~mask) | (val & mask);
	DSI_PLL_REG_W(pll->phy_base, PHY_CMN_CLK_CFG0, reg);
}

static void dsi_pll_set_phy_post_div(struct dsi_pll_resource *pll,
				     u32 phy_post_div)
{
	int i;

	dsi_pll_cfg0_update(pll, 0x0f, phy_post_div);
	/* For slave PLL, this divider always should be set to 1 */
	for (i = 0; i < MAX_DSI_PLL_SLAVE_NUM; i++) {
		if (!pll->slave[i])
			continue;
		dsi_pll_cfg0_update(pll->slave[i], 0x0f, 1);
	}
}

static int dsi_pll_get_phy_post_div(struct dsi_pll_resource *pll)
{
	return DSI_PLL_REG_R(pll->phy_base, PHY_CMN_CLK_CFG0) & 0xf;
}

static void dsi_pll_set_pclk_div(struct dsi_pll_resource *pll, u32 pclk_div)
{
	int i;

	dsi_pll_cfg0_update(pll, 0xf0, pclk_div << 4);
	for (i = 0; i < MAX_DSI_PLL_SLAVE_NUM; i++) {
		if (!pll->slave[i])
			continue;
		dsi_pll_cfg0_update(pll->slave[i], 0xf0, pclk_div << 4);
	}
}

static int dsi_pll_get_pclk_div(struct dsi_pll_resource *pll)
{
	return (DSI_PLL_REG_R(pll->phy_base, PHY_CMN_CLK_CFG0) & 0xf0) >> 4;
}

static void dsi_pll_set_dsiclk_sel(struct dsi_pll_resource *pll,
				   u32 dsiclk_sel)
{
	u32 reg;
	int i;

	reg = DSI_PLL_REG_R(pll->phy_base, PHY_CMN_CLK_CFG1);
	DSI_PLL_REG_W(pll->phy_base, PHY_CMN_CLK_CFG1,
		      (reg & ~0x3) | dsiclk_sel);
	for (i = 0; i < MAX_DSI_PLL_SLAVE_NUM; i++) {
		if (!pll->slave[i])
			continue;
		reg = DSI_PLL_REG_R(pll->slave[i]->phy_base, PHY_CMN_CLK_CFG1);
		DSI_PLL_REG_W(pll->slave[i]->phy_base, PHY_CMN_CLK_CFG1,
			      (reg & ~0x3) | dsiclk_sel);
	}
}

static int dsi_pll_get_dsiclk_sel(struct dsi_pll_resource *pll)
{
	return DSI_PLL_REG_R(pll->phy_base, PHY_CMN_CLK_CFG1) & 0x3;
}

static void dsi_pll_config_slave(struct dsi_pll_resource *rsc)
{
	u32 reg;
	struct dsi_pll_resource *orsc = pll_rsc_db[DSI_PLL_1];

	if (!rsc)
		return;

	/* Only DSI PLL0 can act as a master */
	if (rsc->index != DSI_PLL_0)
		return;

	/* default configuration: source is either internal or ref clock */
	rsc->slave[0] = NULL;

	if (!orsc) {
		DSI_PLL_DBG(rsc,
			"slave PLL unavailable, assuming standalone config\n");
		return;
	}

	/* check to see if the source of DSI1 PLL bitclk is set to external */
	reg = DSI_PLL_REG_R(orsc->phy_base, PHY_CMN_CLK_CFG1);
	reg &= (BIT(2) | BIT(3));
	if (reg == 0x04)
		rsc->slave[0] = orsc; /* external source */

	DSI_PLL_DBG(rsc, "Slave PLL %s\n",
			rsc->slave[0] ? "configured" : "absent");
}

static void dsi_pll_setup_config(struct dsi_pll_10nm *pll,
				 struct dsi_pll_resource *rsc)
{
	struct dsi_pll_config *config = &pll->pll_configuration;

	config->ref_freq = 19200000;
	config->output_div = 1;
	config->dec_bits = 8;
	config->frac_bits = 18;
	config->lock_timer = 64;
	config->ssc_freq = 31500;
	config->ssc_offset = 5000;
	config->ssc_adj_per = 2;
	config->thresh_cycles = 32;
	config->refclk_cycles = 256;

	config->div_override = false;
	config->ignore_frac = false;
	config->disable_prescaler = false;
	config->enable_ssc = rsc->ssc_en;
	config->ssc_center = rsc->ssc_center;

	if (config->enable_ssc) {
		if (rsc->ssc_freq)
			config->ssc_freq = rsc->ssc_freq;
		if (rsc->ssc_ppm)
			config->ssc_offset = rsc->ssc_ppm;
	}
}

static void dsi_pll_calc_dec_frac(struct dsi_pll_10nm *pll,
				  struct dsi_pll_resource *rsc)
{
	struct dsi_pll_config *config = &pll->pll_configuration;
	struct dsi_pll_regs *regs = &pll->reg_setup;
	u64 fref = rsc->vco_ref_clk_rate;
	u64 pll_freq;
	u64 divider;
	u64 dec, dec_multiple;
	u32 frac;
	u64 multiplier;

	pll_freq = rsc->vco_current_rate;

	if (config->disable_prescaler)
		divider = fref;
	else
		divider = fref * 2;

	multiplier = 1 << config->frac_bits;
	dec_multiple = div_u64(pll_freq * multiplier, divider);
	div_u64_rem(dec_multiple, multiplier, &frac);

	dec = div_u64(dec_multiple, multiplier);

	if (pll_freq <= MHZ_1900)
		regs->pll_prop_gain_rate = 8;
	else if (pll_freq <= MHZ_3000)
		regs->pll_prop_gain_rate = 10;
	else
		regs->pll_prop_gain_rate = 12;
	if (pll_freq < MHZ_1100)
		regs->pll_clock_inverters = 8;
	else
		regs->pll_clock_inverters = 0;

	regs->pll_lockdet_rate = config->lock_timer;
	regs->decimal_div_start = dec;
	regs->frac_div_start_low = (frac & 0xff);
	regs->frac_div_start_mid = (frac & 0xff00) >> 8;
	regs->frac_div_start_high = (frac & 0x30000) >> 16;
}

static void dsi_pll_calc_ssc(struct dsi_pll_10nm *pll,
			     struct dsi_pll_resource *rsc)
{
	struct dsi_pll_config *config = &pll->pll_configuration;
	struct dsi_pll_regs *regs = &pll->reg_setup;
	u32 ssc_per;
	u32 ssc_mod;
	u64 ssc_step_size;
	u64 frac;

	if (!config->enable_ssc) {
		DSI_PLL_DBG(rsc, "SSC not enabled\n");
		return;
	}

	ssc_per = DIV_ROUND_CLOSEST(config->ref_freq, config->ssc_freq) / 2 - 1;
	ssc_mod = (ssc_per + 1) % (config->ssc_adj_per + 1);
	ssc_per -= ssc_mod;

	frac = regs->frac_div_start_low |
			(regs->frac_div_start_mid << 8) |
			(regs->frac_div_start_high << 16);
	ssc_step_size = regs->decimal_div_start;
	ssc_step_size *= (1 << config->frac_bits);
	ssc_step_size += frac;
	ssc_step_size *= config->ssc_offset;
	ssc_step_size *= (config->ssc_adj_per + 1);
	ssc_step_size = div_u64(ssc_step_size, (ssc_per + 1));
	ssc_step_size = DIV_ROUND_CLOSEST_ULL(ssc_step_size, 1000000);

	regs->ssc_div_per_low = ssc_per & 0xFF;
	regs->ssc_div_per_high = (ssc_per & 0xFF00) >> 8;
	regs->ssc_stepsize_low = (u32)(ssc_step_size & 0xFF);
	regs->ssc_stepsize_high = (u32)((ssc_step_size & 0xFF00) >> 8);
	regs->ssc_adjper_low = config->ssc_adj_per & 0xFF;
	regs->ssc_adjper_high = (config->ssc_adj_per & 0xFF00) >> 8;

	regs->ssc_control = config->ssc_center ? SSC_CENTER : 0;

	DSI_PLL_DBG(rsc, "SSC: Dec:%d, frac:%llu, frac_bits:%d\n",
			regs->decimal_div_start, frac, config->frac_bits);
	DSI_PLL_DBG(rsc, "SSC: div_per:0x%X, stepsize:0x%X, adjper:0x%X\n",
			ssc_per, (u32)ssc_step_size, config->ssc_adj_per);
}

static void dsi_pll_ssc_commit(struct dsi_pll_10nm *pll,
			       struct dsi_pll_resource *rsc)
{
	void __iomem *pll_base = rsc->pll_base;
	struct dsi_pll_regs *regs = &pll->reg_setup;

	if (pll->pll_configuration.enable_ssc) {
		DSI_PLL_DBG(rsc, "SSC is enabled\n");

		DSI_PLL_REG_W(pll_base, PLL_SSC_STEPSIZE_LOW_1,
				regs->ssc_stepsize_low);
		DSI_PLL_REG_W(pll_base, PLL_SSC_STEPSIZE_HIGH_1,
				regs->ssc_stepsize_high);
		DSI_PLL_REG_W(pll_base, PLL_SSC_DIV_PER_LOW_1,
				regs->ssc_div_per_low);
		DSI_PLL_REG_W(pll_base, PLL_SSC_DIV_PER_HIGH_1,
				regs->ssc_div_per_high);
		DSI_PLL_REG_W(pll_base, PLL_SSC_DIV_ADJPER_LOW_1,
				regs->ssc_adjper_low);
		DSI_PLL_REG_W(pll_base, PLL_SSC_DIV_ADJPER_HIGH_1,
				regs->ssc_adjper_high);
		DSI_PLL_REG_W(pll_base, PLL_SSC_CONTROL,
				SSC_EN | regs->ssc_control);
	}
}

static void dsi_pll_config_hzindep_reg(struct dsi_pll_10nm *pll,
				       struct dsi_pll_resource *rsc)
{
	void __iomem *pll_base = rsc->pll_base;

	DSI_PLL_REG_W(pll_base, PLL_ANALOG_CONTROLS_ONE, 0x80);
	DSI_PLL_REG_W(pll_base, PLL_ANALOG_CONTROLS_TWO, 0x03);
	DSI_PLL_REG_W(pll_base, PLL_ANALOG_CONTROLS_THREE, 0x00);
	DSI_PLL_REG_W(pll_base, PLL_DSM_DIVIDER, 0x00);
	DSI_PLL_REG_W(pll_base, PLL_FEEDBACK_DIVIDER, 0x4e);
	DSI_PLL_REG_W(pll_base, PLL_CALIBRATION_SETTINGS, 0x40);
	DSI_PLL_REG_W(pll_base, PLL_BAND_SEL_CAL_SETTINGS_THREE, 0xba);
	DSI_PLL_REG_W(pll_base, PLL_FREQ_DETECT_SETTINGS_ONE, 0x0c);
	DSI_PLL_REG_W(pll_base, PLL_OUTDIV, 0x00);
	DSI_PLL_REG_W(pll_base, PLL_CORE_OVERRIDE, 0x00);
	DSI_PLL_REG_W(pll_base, PLL_PLL_DIGITAL_TIMERS_TWO, 0x08);
	DSI_PLL_REG_W(pll_base, PLL_PLL_PROP_GAIN_RATE_1, 0x08);
	DSI_PLL_REG_W(pll_base, PLL_PLL_BAND_SET_RATE_1, 0xc0);
	DSI_PLL_REG_W(pll_base, PLL_PLL_INT_GAIN_IFILT_BAND_1, 0xfa);
	DSI_PLL_REG_W(pll_base, PLL_PLL_FL_INT_GAIN_PFILT_BAND_1, 0x4c);
	DSI_PLL_REG_W(pll_base, PLL_PLL_LOCK_OVERRIDE, 0x80);
	DSI_PLL_REG_W(pll_base, PLL_PFILT, 0x29);
	DSI_PLL_REG_W(pll_base, PLL_IFILT, 0x3f);
}

static void dsi_pll_init_val(struct dsi_pll_resource *rsc)
{
	void __iomem *pll_base = rsc->pll_base;

	DSI_PLL_REG_W(pll_base, PLL_CORE_INPUT_OVERRIDE, 0x10);
	DSI_PLL_REG_W(pll_base, PLL_INT_LOOP_SETTINGS, 0x3f);
	DSI_PLL_REG_W(pll_base, PLL_INT_LOOP_SETTINGS_TWO, 0x0);
	DSI_PLL_REG_W(pll_base, PLL_ANALOG_CONTROLS_FOUR, 0x0);
	DSI_PLL_REG_W(pll_base, PLL_INT_LOOP_CONTROLS, 0x80);
	DSI_PLL_REG_W(pll_base, PLL_FREQ_UPDATE_CONTROL_OVERRIDES, 0x0);
	DSI_PLL_REG_W(pll_base, PLL_BAND_SEL_CAL_TIMER_LOW, 0x0);
	DSI_PLL_REG_W(pll_base, PLL_BAND_SEL_CAL_TIMER_HIGH, 0x02);
	DSI_PLL_REG_W(pll_base, PLL_BAND_SEL_CAL_SETTINGS, 0x82);
	DSI_PLL_REG_W(pll_base, PLL_BAND_SEL_MIN, 0x00);
	DSI_PLL_REG_W(pll_base, PLL_BAND_SEL_MAX, 0xff);
	DSI_PLL_REG_W(pll_base, PLL_BAND_SEL_PFILT, 0x00);
	DSI_PLL_REG_W(pll_base, PLL_BAND_SEL_IFILT, 0x00);
	DSI_PLL_REG_W(pll_base, PLL_BAND_SEL_CAL_SETTINGS_TWO, 0x25);
	DSI_PLL_REG_W(pll_base, PLL_BAND_SEL_CAL_SETTINGS_FOUR, 0x4f);
	DSI_PLL_REG_W(pll_base, PLL_BAND_SEL_ICODE_HIGH, 0x0a);
	DSI_PLL_REG_W(pll_base, PLL_BAND_SEL_ICODE_LOW, 0x0);
	DSI_PLL_REG_W(pll_base, PLL_GAIN, 0x42);
	DSI_PLL_REG_W(pll_base, PLL_ICODE_LOW, 0x00);
	DSI_PLL_REG_W(pll_base, PLL_ICODE_HIGH, 0x00);
	DSI_PLL_REG_W(pll_base, PLL_LOCKDET, 0x30);
	DSI_PLL_REG_W(pll_base, PLL_FASTLOCK_CONTROL, 0x04);
	DSI_PLL_REG_W(pll_base, PLL_PASS_OUT_OVERRIDE_ONE, 0x00);
	DSI_PLL_REG_W(pll_base, PLL_PASS_OUT_OVERRIDE_TWO, 0x00);
	DSI_PLL_REG_W(pll_base, PLL_RATE_CHANGE, 0x01);
	DSI_PLL_REG_W(pll_base, PLL_PLL_DIGITAL_TIMERS, 0x08);
	DSI_PLL_REG_W(pll_base, PLL_DEC_FRAC_MUXES, 0x00);
	DSI_PLL_REG_W(pll_base, PLL_MASH_CONTROL, 0x03);
	DSI_PLL_REG_W(pll_base, PLL_SSC_MUX_CONTROL, 0x0);
	DSI_PLL_REG_W(pll_base, PLL_SSC_CONTROL, 0x0);
	DSI_PLL_REG_W(pll_base, PLL_FASTLOCK_EN_BAND, 0x03);
	DSI_PLL_REG_W(pll_base, PLL_FREQ_TUNE_ACCUM_INIT_MUX, 0x0);
	DSI_PLL_REG_W(pll_base, PLL_PLL_LOCK_MIN_DELAY, 0x19);
	DSI_PLL_REG_W(pll_base, PLL_SPARE_AND_JPC_OVERRIDES, 0x0);
	DSI_PLL_REG_W(pll_base, PLL_BIAS_CONTROL_1, 0x40);
	DSI_PLL_REG_W(pll_base, PLL_BIAS_CONTROL_2, 0x20);
	DSI_PLL_REG_W(pll_base, PLL_ALOG_OBSV_BUS_CTRL_1, 0x0);
}

static void dsi_pll_commit(struct dsi_pll_10nm *pll,
			   struct dsi_pll_resource *rsc)
{
	void __iomem *pll_base = rsc->pll_base;
	struct dsi_pll_regs *reg = &pll->reg_setup;

	DSI_PLL_REG_W(pll_base, PLL_CORE_INPUT_OVERRIDE, 0x12);
	DSI_PLL_REG_W(pll_base, PLL_DECIMAL_DIV_START_1,
		       reg->decimal_div_start);
	DSI_PLL_REG_W(pll_base, PLL_FRAC_DIV_START_LOW_1,
		       reg->frac_div_start_low);
	DSI_PLL_REG_W(pll_base, PLL_FRAC_DIV_START_MID_1,
		       reg->frac_div_start_mid);
	DSI_PLL_REG_W(pll_base, PLL_FRAC_DIV_START_HIGH_1,
		       reg->frac_div_start_high);
	DSI_PLL_REG_W(pll_base, PLL_PLL_LOCKDET_RATE_1, 0x40);
	DSI_PLL_REG_W(pll_base, PLL_PLL_LOCK_DELAY, 0x06);
	DSI_PLL_REG_W(pll_base, PLL_CMODE, 0x10);
	DSI_PLL_REG_W(pll_base, PLL_CLOCK_INVERTERS, reg->pll_clock_inverters);
}

static int dsi_pll_10nm_lock_status(struct dsi_pll_resource *pll)
{
	int rc;
	u32 status;
	u32 const delay_us = 100;
	u32 const timeout_us = 5000;

	rc = DSI_READ_POLL_TIMEOUT_ATOMIC_GEN(pll->pll_base, pll->index,
				       PLL_COMMON_STATUS_ONE, status,
				       ((status & BIT(0)) > 0),
				       delay_us, timeout_us);
	if (rc)
		DSI_PLL_ERR(pll, "lock failed, status=0x%08x\n", status);

	return rc;
}

static void dsi_pll_disable_pll_bias(struct dsi_pll_resource *rsc)
{
	u32 data = DSI_PLL_REG_R(rsc->phy_base, PHY_CMN_CTRL_0);

	DSI_PLL_REG_W(rsc->pll_base, PLL_SYSTEM_MUXES, 0);
	DSI_PLL_REG_W(rsc->phy_base, PHY_CMN_CTRL_0, data & ~BIT(5));
	ndelay(250);
}

static void dsi_pll_enable_pll_bias(struct dsi_pll_resource *rsc)
{
	u32 data = DSI_PLL_REG_R(rsc->phy_base, PHY_CMN_CTRL_0);

	DSI_PLL_REG_W(rsc->phy_base, PHY_CMN_CTRL_0, data | BIT(5));
	DSI_PLL_REG_W(rsc->pll_base, PLL_SYSTEM_MUXES, 0xc0);
	ndelay(250);
}

static void dsi_pll_disable_global_clk(struct dsi_pll_resource *rsc)
{
	u32 data = DSI_PLL_REG_R(rsc->phy_base, PHY_CMN_CLK_CFG1);

	DSI_PLL_REG_W(rsc->phy_base, PHY_CMN_CLK_CFG1, (data & ~BIT(5)));
}

static void dsi_pll_enable_global_clk(struct dsi_pll_resource *rsc)
{
	u32 data = DSI_PLL_REG_R(rsc->phy_base, PHY_CMN_CLK_CFG1);

	DSI_PLL_REG_W(rsc->phy_base, PHY_CMN_CLK_CFG1, (data | BIT(5)));
}

static void dsi_pll_disable_sub(struct dsi_pll_resource *rsc)
{
	DSI_PLL_REG_W(rsc->phy_base, PHY_CMN_RBUF_CTRL, 0);
	dsi_pll_disable_pll_bias(rsc);
}

/* Clock provider: byte and pixel clocks for the DISP_CC RCGs */

static void dsi_pll_unprepare_stub(struct clk_hw *hw)
{
}

static int dsi_pll_prepare_stub(struct clk_hw *hw)
{
	return 0;
}

static int dsi_pll_set_rate_stub(struct clk_hw *hw, unsigned long rate,
				 unsigned long parent_rate)
{
	return 0;
}

static long dsi_pll_byteclk_round_rate(struct clk_hw *hw, unsigned long rate,
				       unsigned long *parent_rate)
{
	struct dsi_pll_clk *pll = to_pll_clk_hw(hw);
	struct dsi_pll_resource *pll_res = pll->priv;

	return pll_res->byteclk_rate;
}

static long dsi_pll_pclk_round_rate(struct clk_hw *hw, unsigned long rate,
				    unsigned long *parent_rate)
{
	struct dsi_pll_clk *pll = to_pll_clk_hw(hw);
	struct dsi_pll_resource *pll_res = pll->priv;

	return pll_res->pclk_rate;
}

static unsigned long dsi_pll_vco_recalc_rate(struct dsi_pll_resource *pll)
{
	u64 ref_clk = pll->vco_ref_clk_rate;
	struct dsi_pll_10nm *pll_10nm = pll->priv;
	u64 multiplier, pll_freq, tmp64;
	u32 frac, dec;

	if (!pll_10nm) {
		DSI_PLL_ERR(pll, "pll configuration not found\n");
		return 0;
	}

	dec = DSI_PLL_REG_R(pll->pll_base, PLL_DECIMAL_DIV_START_1) & 0xFF;
	frac = DSI_PLL_REG_R(pll->pll_base, PLL_FRAC_DIV_START_LOW_1);
	frac |= ((DSI_PLL_REG_R(pll->pll_base, PLL_FRAC_DIV_START_MID_1) &
		  0xFF) << 8);
	frac |= ((DSI_PLL_REG_R(pll->pll_base, PLL_FRAC_DIV_START_HIGH_1) &
		  0x3) << 16);

	multiplier = 1 << pll_10nm->pll_configuration.frac_bits;
	pll_freq = dec * (ref_clk * 2);
	tmp64 = (ref_clk * 2 * frac);
	pll_freq += div_u64(tmp64, multiplier);

	return div_u64(pll_freq, dsi_pll_get_pll_post_div(pll));
}

static unsigned long dsi_pll_byteclk_recalc_rate(struct clk_hw *hw,
						 unsigned long parent_rate)
{
	struct dsi_pll_clk *byte_pll = to_pll_clk_hw(hw);
	struct dsi_pll_resource *pll = byte_pll->priv;
	u64 byte_rate;
	u32 phy_post_div;

	if (!pll)
		return 0;

	/* Rate set by the driver, or reverse calculated from the bootloader's */
	if (pll->byteclk_rate != 0)
		return pll->byteclk_rate;

	phy_post_div = dsi_pll_get_phy_post_div(pll);
	if (!phy_post_div)
		return 0;

	byte_rate = div_u64(dsi_pll_vco_recalc_rate(pll), phy_post_div);

	return div_u64(byte_rate, 8);
}

static unsigned long dsi_pll_pclk_recalc_rate(struct clk_hw *hw,
					      unsigned long parent_rate)
{
	struct dsi_pll_clk *pix_pll = to_pll_clk_hw(hw);
	struct dsi_pll_resource *pll = pix_pll->priv;
	u64 pclk_rate = 0;
	u32 phy_post_div, pclk_div, dsiclk_sel;

	if (!pll)
		return 0;

	if (pll->pclk_rate != 0)
		return pll->pclk_rate;

	phy_post_div = dsi_pll_get_phy_post_div(pll);
	pclk_div = dsi_pll_get_pclk_div(pll);
	if (!phy_post_div || !pclk_div)
		return 0;

	pclk_rate = div_u64(dsi_pll_vco_recalc_rate(pll), phy_post_div);
	dsiclk_sel = dsi_pll_get_dsiclk_sel(pll);
	if (dsiclk_sel == 1)
		pclk_rate = div_u64(pclk_rate, 2);

	return div_u64(pclk_rate, pclk_div);
}

static const struct clk_ops pll_byteclk_ops = {
	.recalc_rate = dsi_pll_byteclk_recalc_rate,
	.set_rate = dsi_pll_set_rate_stub,
	.round_rate = dsi_pll_byteclk_round_rate,
	.prepare = dsi_pll_prepare_stub,
	.unprepare = dsi_pll_unprepare_stub,
};

static const struct clk_ops pll_pclk_ops = {
	.recalc_rate = dsi_pll_pclk_recalc_rate,
	.set_rate = dsi_pll_set_rate_stub,
	.round_rate = dsi_pll_pclk_round_rate,
	.prepare = dsi_pll_prepare_stub,
	.unprepare = dsi_pll_unprepare_stub,
};

static struct dsi_pll_clk dsi0_phy_pll_out_byteclk = {
	.hw.init = &(struct clk_init_data){
			.name = "dsi0_phy_pll_out_byteclk",
			.ops = &pll_byteclk_ops,
	},
};

static struct dsi_pll_clk dsi1_phy_pll_out_byteclk = {
	.hw.init = &(struct clk_init_data){
			.name = "dsi1_phy_pll_out_byteclk",
			.ops = &pll_byteclk_ops,
	},
};

static struct dsi_pll_clk dsi0_phy_pll_out_dsiclk = {
	.hw.init = &(struct clk_init_data){
			.name = "dsi0_phy_pll_out_dsiclk",
			.ops = &pll_pclk_ops,
	},
};

static struct dsi_pll_clk dsi1_phy_pll_out_dsiclk = {
	.hw.init = &(struct clk_init_data){
			.name = "dsi1_phy_pll_out_dsiclk",
			.ops = &pll_pclk_ops,
	},
};

static struct dsi_pll_clk *dsi_pllcc_10nm[] = {
	[MDSS_0_DSI0_PLL_BYTECLK] = &dsi0_phy_pll_out_byteclk,
	[MDSS_0_DSI0_PLL_DSICLK] = &dsi0_phy_pll_out_dsiclk,
	[MDSS_0_DSI1_PLL_BYTECLK] = &dsi1_phy_pll_out_byteclk,
	[MDSS_0_DSI1_PLL_DSICLK] = &dsi1_phy_pll_out_dsiclk,
};

int dsi_pll_clock_register_10nm(struct platform_device *pdev,
				struct dsi_pll_resource *pll_res)
{
	int rc, ndx;
	struct clk *clk;
	struct clk_onecell_data *clk_data;
	int byteclk_idx, dsiclk_idx;

	if (!pdev || !pdev->dev.of_node ||
	    !pll_res || !pll_res->pll_base || !pll_res->phy_base) {
		DSI_PLL_ERR(pll_res, "Invalid params\n");
		return -EINVAL;
	}

	ndx = pll_res->index;
	if (ndx >= DSI_PLL_MAX) {
		DSI_PLL_ERR(pll_res, "not supported\n");
		return -EINVAL;
	}

	pll_rsc_db[ndx] = pll_res;
	plls[ndx].rsc = pll_res;
	pll_res->priv = &plls[ndx];
	pll_res->vco_delay = VCO_DELAY_USEC;
	pll_res->vco_min_rate = VCO_MIN_RATE;
	pll_res->vco_ref_clk_rate = 19200000UL;

	dsi_pll_setup_config(pll_res->priv, pll_res);

	clk_data = devm_kzalloc(&pdev->dev, sizeof(*clk_data), GFP_KERNEL);
	if (!clk_data)
		return -ENOMEM;

	clk_data->clks = devm_kcalloc(&pdev->dev, 2, sizeof(struct clk *),
				      GFP_KERNEL);
	if (!clk_data->clks)
		return -ENOMEM;
	clk_data->clk_num = 2;

	byteclk_idx = 2 * ndx;
	dsiclk_idx = 2 * ndx + 1;
	dsi_pllcc_10nm[byteclk_idx]->priv = pll_res;
	dsi_pllcc_10nm[dsiclk_idx]->priv = pll_res;

	clk = devm_clk_register(&pdev->dev, &dsi_pllcc_10nm[byteclk_idx]->hw);
	if (IS_ERR(clk)) {
		DSI_PLL_ERR(pll_res, "byte clk registration failed\n");
		return -EINVAL;
	}
	clk_data->clks[0] = clk;

	clk = devm_clk_register(&pdev->dev, &dsi_pllcc_10nm[dsiclk_idx]->hw);
	if (IS_ERR(clk)) {
		DSI_PLL_ERR(pll_res, "dsi clk registration failed\n");
		return -EINVAL;
	}
	clk_data->clks[1] = clk;

	rc = of_clk_add_provider(pdev->dev.of_node, of_clk_src_onecell_get,
				 clk_data);
	if (!rc)
		DSI_PLL_INFO(pll_res, "Registered clocks successfully\n");

	return rc;
}

/* Divider selection and rate programming */

static int dsi_pll_10nm_set_byteclk_div(struct dsi_pll_resource *pll,
					bool commit)
{
	u64 bitclk_rate = pll->byteclk_rate * 8;
	u32 pll_post_div = 0, phy_post_div = 0;
	u32 phy, pdiv;

	/*
	 * As the 5.4 clock tree did: bitclk_src (PHY divider 1..15) asks its
	 * parent pll_out_div (1, 2, 4, 8) for bitclk * div, and the first
	 * combination the VCO can generate wins.
	 */
	for (phy = 1; phy <= 15 && !phy_post_div; phy++) {
		for (pdiv = 1; pdiv <= 8; pdiv <<= 1) {
			u64 vco = bitclk_rate * phy * pdiv;

			if (vco >= VCO_MIN_RATE && vco <= VCO_MAX_RATE) {
				pll_post_div = pdiv;
				phy_post_div = phy;
				break;
			}
		}
	}

	if (!phy_post_div) {
		DSI_PLL_ERR(pll, "no divider for bit clk rate %llu\n",
			    bitclk_rate);
		return -EINVAL;
	}

	DSI_PLL_DBG(pll, "bit clk rate: %llu, pll_post_div: %d, phy_post_div: %d\n",
			bitclk_rate, pll_post_div, phy_post_div);

	if (commit) {
		dsi_pll_set_pll_post_div(pll, pll_post_div);
		dsi_pll_set_phy_post_div(pll, phy_post_div);
	}

	pll->vco_rate = bitclk_rate * pll_post_div * phy_post_div;

	return 0;
}

static int dsi_pll_calc_dsiclk_sel(struct dsi_pll_resource *pll)
{
	if (pll->bpp == 30 && (pll->lanes == 2 || pll->lanes == 4))
		return 0;
	else if (pll->bpp == 3 && pll->lanes >= 3)
		return 0;

	return 1;
}

static int dsi_pll_calc_pclk_div(struct dsi_pll_resource *pll, u32 dsiclk_sel)
{
	u32 m_val, n_val; /* M and N values of MND trio */
	u32 pclk_div;

	if (pll->bpp == 30 && pll->lanes == 4) {
		/* RGB101010 */
		m_val = 2;
		n_val = 3;
	} else if (pll->bpp == 18 && pll->lanes == 2) {
		/* RGB666_packed */
		m_val = 2;
		n_val = 9;
	} else if (pll->bpp == 18 && pll->lanes == 4) {
		/* RGB666_packed */
		m_val = 4;
		n_val = 9;
	} else if (pll->bpp == 16 && pll->lanes == 3) {
		/* RGB565 */
		m_val = 3;
		n_val = 8;
	} else {
		m_val = 1;
		n_val = 1;
	}

	pclk_div = mult_frac(pll->bpp, m_val, n_val);
	if (dsiclk_sel == 1)
		pclk_div /= 2;
	pclk_div /= pll->lanes;

	return pclk_div;
}

static int dsi_pll_10nm_set_pclk_div(struct dsi_pll_resource *pll, bool commit)
{
	u32 pll_post_div = dsi_pll_get_pll_post_div(pll);
	u32 phy_post_div = dsi_pll_get_phy_post_div(pll);
	u32 dsiclk_sel = dsi_pll_calc_dsiclk_sel(pll);
	u64 pclk_src_rate;
	u32 pclk_div;

	if (!phy_post_div) {
		DSI_PLL_ERR(pll, "phy post divider not set\n");
		return -EINVAL;
	}

	pclk_src_rate = div_u64(pll->vco_rate, pll_post_div);
	pclk_src_rate = div_u64(pclk_src_rate, phy_post_div);
	if (dsiclk_sel == 1)
		pclk_src_rate = div_u64(pclk_src_rate, 2);

	pclk_div = dsi_pll_calc_pclk_div(pll, dsiclk_sel);
	if (!pclk_div) {
		DSI_PLL_ERR(pll, "invalid pclk divider (bpp %d, lanes %d)\n",
			    pll->bpp, pll->lanes);
		return -EINVAL;
	}

	pll->pclk_rate = div_u64(pclk_src_rate, pclk_div);

	DSI_PLL_DBG(pll, "pclk rate: %llu, dsiclk_sel: %d, pclk_div: %d\n",
			pll->pclk_rate, dsiclk_sel, pclk_div);

	if (commit) {
		dsi_pll_set_dsiclk_sel(pll, dsiclk_sel);
		dsi_pll_set_pclk_div(pll, pclk_div);
	}

	return 0;
}

static int dsi_pll_10nm_vco_set_rate(struct dsi_pll_resource *pll_res)
{
	struct dsi_pll_10nm *pll = pll_res->priv;

	if (!pll) {
		DSI_PLL_ERR(pll_res, "pll configuration not found\n");
		return -EINVAL;
	}

	DSI_PLL_DBG(pll_res, "rate=%llu\n", pll_res->vco_rate);

	pll_res->vco_current_rate = pll_res->vco_rate;

	dsi_pll_setup_config(pll, pll_res);
	dsi_pll_calc_dec_frac(pll, pll_res);
	dsi_pll_calc_ssc(pll, pll_res);
	dsi_pll_commit(pll, pll_res);
	dsi_pll_config_hzindep_reg(pll, pll_res);
	dsi_pll_ssc_commit(pll, pll_res);

	/* flush, ensure all register writes are done*/
	wmb();

	return 0;
}

static int dsi_pll_read_stored_trim_codes(struct dsi_pll_resource *pll_res,
					  unsigned long vco_clk_rate)
{
	int i;

	if (!pll_res->dfps)
		return -EINVAL;

	for (i = 0; i < pll_res->dfps->vco_rate_cnt; i++) {
		struct dfps_codes_info *codes_info =
			&pll_res->dfps->codes_dfps[i];

		if (vco_clk_rate != codes_info->clk_rate &&
				codes_info->is_valid)
			continue;

		pll_res->cache_pll_trim_codes[0] =
			codes_info->pll_codes.pll_codes_1;
		pll_res->cache_pll_trim_codes[1] =
			codes_info->pll_codes.pll_codes_2;
		pll_res->cache_pll_trim_codes[2] =
			codes_info->pll_codes.pll_codes_3;
		return 0;
	}

	return -EINVAL;
}

static void dsi_pll_10nm_dynamic_refresh(struct dsi_pll_10nm *pll,
					 struct dsi_pll_resource *rsc)
{
	u32 data;
	u32 offset = DSI_PHY_TO_PLL_OFFSET;
	u32 upper_addr = 0;
	struct dsi_pll_regs *reg = &pll->reg_setup;
	struct dsi_pll_resource *slave = rsc->slave[0];
	u32 ctrl;

	data = DSI_PLL_REG_R(rsc->phy_base, PHY_CMN_CLK_CFG1);
	data &= ~BIT(5);
	DSI_DYN_PLL_REG_W(rsc->dyn_pll_base, DSI_DYNAMIC_REFRESH_PLL_CTRL0,
			   PHY_CMN_CLK_CFG1, PHY_CMN_PLL_CNTRL, data, 0);
	upper_addr |= (upper_8_bit(PHY_CMN_CLK_CFG1) << 0);
	upper_addr |= (upper_8_bit(PHY_CMN_PLL_CNTRL) << 1);

	DSI_DYN_PLL_REG_W(rsc->dyn_pll_base, DSI_DYNAMIC_REFRESH_PLL_CTRL1,
			   PHY_CMN_RBUF_CTRL,
			   (PLL_DECIMAL_DIV_START_1 + offset),
			   0, reg->decimal_div_start);
	upper_addr |= (upper_8_bit(PHY_CMN_RBUF_CTRL) << 2);
	upper_addr |= (upper_8_bit(PLL_DECIMAL_DIV_START_1 + offset) << 3);

	DSI_DYN_PLL_REG_W(rsc->dyn_pll_base, DSI_DYNAMIC_REFRESH_PLL_CTRL2,
			   (PLL_FRAC_DIV_START_LOW_1 + offset),
			   (PLL_FRAC_DIV_START_MID_1 + offset),
			   reg->frac_div_start_low, reg->frac_div_start_mid);
	upper_addr |= (upper_8_bit(PLL_FRAC_DIV_START_LOW_1 + offset) << 4);
	upper_addr |= (upper_8_bit(PLL_FRAC_DIV_START_MID_1 + offset) << 5);

	DSI_DYN_PLL_REG_W(rsc->dyn_pll_base, DSI_DYNAMIC_REFRESH_PLL_CTRL3,
			   (PLL_FRAC_DIV_START_HIGH_1 + offset),
			   (PLL_PLL_PROP_GAIN_RATE_1 + offset),
			   reg->frac_div_start_high, reg->pll_prop_gain_rate);
	upper_addr |= (upper_8_bit(PLL_FRAC_DIV_START_HIGH_1 + offset) << 6);
	upper_addr |= (upper_8_bit(PLL_PLL_PROP_GAIN_RATE_1 + offset) << 7);

	data = DSI_PLL_REG_R(rsc->pll_base, PLL_PLL_OUTDIV_RATE) & 0x03;
	DSI_DYN_PLL_REG_W(rsc->dyn_pll_base, DSI_DYNAMIC_REFRESH_PLL_CTRL4,
			   (PLL_PLL_OUTDIV_RATE + offset),
			   (PLL_FREQ_TUNE_ACCUM_INIT_LOW + offset),
			   data, 0);
	upper_addr |= (upper_8_bit(PLL_PLL_OUTDIV_RATE + offset) << 8);
	upper_addr |= (upper_8_bit(PLL_FREQ_TUNE_ACCUM_INIT_LOW + offset) << 9);

	DSI_DYN_PLL_REG_W(rsc->dyn_pll_base, DSI_DYNAMIC_REFRESH_PLL_CTRL5,
			   (PLL_FREQ_TUNE_ACCUM_INIT_MID + offset),
			   (PLL_FREQ_TUNE_ACCUM_INIT_HIGH + offset),
			   rsc->cache_pll_trim_codes[1],
			   rsc->cache_pll_trim_codes[0]);
	upper_addr |= (upper_8_bit(PLL_FREQ_TUNE_ACCUM_INIT_MID + offset) << 10);
	upper_addr |= (upper_8_bit(PLL_FREQ_TUNE_ACCUM_INIT_HIGH + offset) << 11);

	DSI_DYN_PLL_REG_W(rsc->dyn_pll_base, DSI_DYNAMIC_REFRESH_PLL_CTRL6,
			   (PLL_FREQ_TUNE_ACCUM_INIT_MUX + offset),
			   (PLL_PLL_BAND_SET_RATE_1 + offset),
			   0x07, rsc->cache_pll_trim_codes[2]);
	upper_addr |= (upper_8_bit(PLL_FREQ_TUNE_ACCUM_INIT_MUX + offset) << 12);
	upper_addr |= (upper_8_bit(PLL_PLL_BAND_SET_RATE_1 + offset) << 13);

	DSI_DYN_PLL_REG_W(rsc->dyn_pll_base, DSI_DYNAMIC_REFRESH_PLL_CTRL7,
			   (PLL_CALIBRATION_SETTINGS + offset),
			   (PLL_BAND_SEL_CAL_SETTINGS + offset), 0x44, 0x3a);
	upper_addr |= (upper_8_bit(PLL_CALIBRATION_SETTINGS + offset) << 14);
	upper_addr |= (upper_8_bit(PLL_BAND_SEL_CAL_SETTINGS + offset) << 15);

	DSI_DYN_PLL_REG_W(rsc->dyn_pll_base, DSI_DYNAMIC_REFRESH_PLL_CTRL8,
			   (PLL_PLL_LOCKDET_RATE_1 + offset),
			   (PLL_PLL_LOCK_DELAY + offset), 0x10, 0x06);
	upper_addr |= (upper_8_bit(PLL_PLL_LOCKDET_RATE_1 + offset) << 16);
	upper_addr |= (upper_8_bit(PLL_PLL_LOCK_DELAY + offset) << 17);

	data = DSI_PLL_REG_R(rsc->phy_base, PHY_CMN_CLK_CFG0);
	DSI_DYN_PLL_REG_W(rsc->dyn_pll_base, DSI_DYNAMIC_REFRESH_PLL_CTRL17,
			   PHY_CMN_CTRL_2, PHY_CMN_CLK_CFG0, 0x40, data);
	if (slave)
		DSI_DYN_PLL_REG_W(slave->dyn_pll_base,
				   DSI_DYNAMIC_REFRESH_PLL_CTRL10,
				   PHY_CMN_CLK_CFG0, PHY_CMN_CTRL_0,
				   data, 0x7f);

	/* PLL start, then dummy writes (CTRL18..CTRL29) as the PLL settles */
	for (ctrl = DSI_DYNAMIC_REFRESH_PLL_CTRL18;
	     ctrl < DSI_DYNAMIC_REFRESH_PLL_CTRL30; ctrl += 4)
		DSI_DYN_PLL_REG_W(rsc->dyn_pll_base, ctrl,
				   PHY_CMN_PLL_CNTRL, PHY_CMN_PLL_CNTRL,
				   0x01, 0x01);

	/* Registers to configure after PLL enable delay */
	data = DSI_PLL_REG_R(rsc->phy_base, PHY_CMN_CLK_CFG1) | BIT(5);
	DSI_DYN_PLL_REG_W(rsc->dyn_pll_base, DSI_DYNAMIC_REFRESH_PLL_CTRL30,
			   PHY_CMN_CLK_CFG1, PHY_CMN_RBUF_CTRL, data, 0x01);
	DSI_DYN_PLL_REG_W(rsc->dyn_pll_base, DSI_DYNAMIC_REFRESH_PLL_CTRL31,
			   PHY_CMN_CLK_CFG1, PHY_CMN_CLK_CFG1, data, data);
	if (slave) {
		data = DSI_PLL_REG_R(slave->phy_base, PHY_CMN_CLK_CFG1) | BIT(5);
		DSI_DYN_PLL_REG_W(slave->dyn_pll_base,
				   DSI_DYNAMIC_REFRESH_PLL_CTRL30,
				   PHY_CMN_CLK_CFG1, PHY_CMN_RBUF_CTRL,
				   data, 0x01);
		DSI_DYN_PLL_REG_W(slave->dyn_pll_base,
				   DSI_DYNAMIC_REFRESH_PLL_CTRL31,
				   PHY_CMN_CLK_CFG1, PHY_CMN_CLK_CFG1,
				   data, data);
	}

	DSI_PLL_REG_W(rsc->dyn_pll_base,
		DSI_DYNAMIC_REFRESH_PLL_UPPER_ADDR, upper_addr);
	DSI_PLL_REG_W(rsc->dyn_pll_base,
		DSI_DYNAMIC_REFRESH_PLL_UPPER_ADDR2, 0);
	wmb(); /* commit register writes */
}

static int dsi_pll_10nm_dynamic_clk_vco_set_rate(struct dsi_pll_resource *rsc)
{
	struct dsi_pll_10nm *pll = rsc->priv;
	u32 rate = rsc->vco_rate;

	if (!pll) {
		DSI_PLL_ERR(rsc, "pll configuration not found\n");
		return -EINVAL;
	}

	if (dsi_pll_read_stored_trim_codes(rsc, rate)) {
		DSI_PLL_ERR(rsc, "cannot find pll codes rate=%u\n", rate);
		return -EINVAL;
	}

	rsc->vco_current_rate = rate;
	dsi_pll_calc_dec_frac(pll, rsc);
	dsi_pll_10nm_dynamic_refresh(pll, rsc);

	return 0;
}

static int dsi_pll_10nm_enable(struct dsi_pll_resource *rsc)
{
	int rc, i;

	/* Start PLL */
	DSI_PLL_REG_W(rsc->phy_base, PHY_CMN_PLL_CNTRL, 0x01);

	/*
	 * ensure all PLL configurations are written prior to checking
	 * for PLL lock.
	 */
	wmb();

	rc = dsi_pll_10nm_lock_status(rsc);
	if (rc) {
		DSI_PLL_ERR(rsc, "lock failed\n");
		return rc;
	}

	dsi_pll_enable_global_clk(rsc);
	DSI_PLL_REG_W(rsc->phy_base, PHY_CMN_RBUF_CTRL, 0x01);
	for (i = 0; i < MAX_DSI_PLL_SLAVE_NUM; i++) {
		if (!rsc->slave[i])
			continue;
		dsi_pll_enable_global_clk(rsc->slave[i]);
		DSI_PLL_REG_W(rsc->slave[i]->phy_base, PHY_CMN_RBUF_CTRL, 0x01);
	}

	/* flush, ensure all register writes are done*/
	wmb();

	return 0;
}

static int dsi_pll_10nm_disable(struct dsi_pll_resource *rsc)
{
	int i;

	DSI_PLL_DBG(rsc, "stop PLL\n");

	/*
	 * To avoid any stray glitches while abruptly powering down the PLL
	 * make sure to gate the clock using the clock enable bit before
	 * powering down the PLL
	 */
	dsi_pll_disable_global_clk(rsc);
	DSI_PLL_REG_W(rsc->phy_base, PHY_CMN_PLL_CNTRL, 0);
	dsi_pll_disable_sub(rsc);
	for (i = 0; i < MAX_DSI_PLL_SLAVE_NUM; i++) {
		if (!rsc->slave[i])
			continue;
		dsi_pll_disable_global_clk(rsc->slave[i]);
		dsi_pll_disable_sub(rsc->slave[i]);
	}

	/* flush, ensure all register writes are done*/
	wmb();

	return 0;
}

int dsi_pll_10nm_configure(void *pll, bool commit)
{
	struct dsi_pll_resource *rsc = (struct dsi_pll_resource *)pll;
	int rc, i;

	dsi_pll_config_slave(rsc);

	/* PLL power needs to be enabled before accessing PLL registers */
	dsi_pll_enable_pll_bias(rsc);
	for (i = 0; i < MAX_DSI_PLL_SLAVE_NUM; i++) {
		if (!rsc->slave[i])
			continue;
		dsi_pll_enable_pll_bias(rsc->slave[i]);
	}

	if (commit)
		dsi_pll_init_val(rsc);

	rc = dsi_pll_10nm_set_byteclk_div(rsc, commit);
	if (rc)
		return rc;

	rc = dsi_pll_10nm_set_pclk_div(rsc, commit);
	if (rc)
		return rc;

	if (commit)
		return dsi_pll_10nm_vco_set_rate(rsc);

	return dsi_pll_10nm_dynamic_clk_vco_set_rate(rsc);
}

int dsi_pll_10nm_toggle(void *pll, bool prepare)
{
	struct dsi_pll_resource *pll_res = (struct dsi_pll_resource *)pll;
	int rc;

	if (!pll_res) {
		DSI_PLL_ERR(pll_res, "dsi pll resources are not available\n");
		return -EINVAL;
	}

	if (prepare) {
		rc = dsi_pll_10nm_enable(pll_res);
		if (rc)
			DSI_PLL_ERR(pll_res, "enable failed: %d\n", rc);
	} else {
		rc = dsi_pll_10nm_disable(pll_res);
		if (rc)
			DSI_PLL_ERR(pll_res, "disable failed: %d\n", rc);
	}

	return rc;
}

int dsi_pll_10nm_program_slave(struct dsi_pll_resource *pll, bool skip_op)
{
	struct dsi_pll_resource *m_pll = pll_rsc_db[DSI_PLL_0];

	if (!m_pll || pll->index == DSI_PLL_0) {
		pr_err("invalid pll index\n");
		return 0;
	}

	m_pll->slave[0] = pll;

	if (skip_op)
		return 0;

	dsi_pll_enable_pll_bias(pll);

	/* copy the master's dividers, the PHY divider of a slave is 1 */
	DSI_PLL_REG_W(pll->pll_base, PLL_PLL_OUTDIV_RATE,
		      DSI_PLL_REG_R(m_pll->pll_base, PLL_PLL_OUTDIV_RATE));
	dsi_pll_cfg0_update(pll, 0xff,
			    (dsi_pll_get_pclk_div(m_pll) << 4) | 0x1);
	DSI_PLL_REG_W(pll->phy_base, PHY_CMN_CLK_CFG1,
		      (DSI_PLL_REG_R(pll->phy_base, PHY_CMN_CLK_CFG1) & ~0x3) |
		      dsi_pll_get_dsiclk_sel(m_pll));

	/* flush, ensure all register writes are done */
	wmb();

	dsi_pll_enable_global_clk(pll);

	return 0;
}
