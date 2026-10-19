// SPDX-License-Identifier: GPL-2.0-only
/*
 * Keep the SM8150 MMCX rail voted from early boot, as msm-5.4 and the
 * Xiaomi 4.14 kernel did through their mmcx.lvl RPMh regulator.
 *
 * The bootloader leaves MMCX up for the splash screen. On 6.12 the first
 * Linux votes come from the multimedia clock controllers (camcc, videocc,
 * dispcc): each votes its required-opps level while it probes and drops to
 * nothing once it runtime-suspends. That replaces the bootloader's vote,
 * so MMCX falls and the display and MMSS NoC lose their rail (the camera
 * merge hung the SoC before USB came up; the video merge blanked the
 * display after it).
 *
 * msm-5.4 held mmcx.lvl at TURBO through a proxy consumer until late boot
 * (sm8150-regulator.dtsi, qcom,proxy-consumer-voltage), and neither 4.14
 * nor 5.4 let the rail go below its LOW_SVS minimum while in use. Do the
 * same: hold TURBO from subsys_initcall, before any clock controller
 * probes, until late_initcall_sync, then keep a permanent floor (NOM by
 * default, the level the display port votes through dispcc).
 */

#include <linux/clk.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <dt-bindings/power/qcom,rpmhpd.h>

/* One entry per hold node: MMCX, and the floors on other rails */
#define RAPHAEL_HOLD_MAX 4
static struct device *mmcx_hold_dev[RAPHAEL_HOLD_MAX];
static u32 mmcx_hold_floor[RAPHAEL_HOLD_MAX];
static int mmcx_hold_count;

static int raphael_mmcx_hold_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct clk *clk;
	u32 boot_level, floor;
	int ret;

	if (mmcx_hold_count == RAPHAEL_HOLD_MAX)
		return dev_err_probe(dev, -ENOSPC, "too many hold nodes\n");

	if (!dev->pm_domain)
		return dev_err_probe(dev, -EPROBE_DEFER, "no MMCX power domain yet\n");

	if (of_property_read_u32(dev->of_node, "xiaomi,boot-level", &boot_level))
		boot_level = RPMH_REGULATOR_LEVEL_TURBO;
	if (of_property_read_u32(dev->of_node, "xiaomi,floor-level", &floor))
		floor = RPMH_REGULATOR_LEVEL_NOM;

	/* Optional clocks held for good, e.g. the AOSS QDSS vote */
	clk = devm_clk_get_optional_enabled(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "failed to enable clock\n");

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to power MMCX\n");

	ret = dev_pm_genpd_set_performance_state(dev, boot_level);
	if (ret) {
		pm_runtime_put(dev);
		return dev_err_probe(dev, ret, "failed to vote MMCX level %u\n",
				     boot_level);
	}

	mmcx_hold_dev[mmcx_hold_count] = dev;
	mmcx_hold_floor[mmcx_hold_count++] = floor;
	dev_info(dev, "holding the rail at level %u until late boot, then %u\n",
		 boot_level, floor);
	return 0;
}

static const struct of_device_id raphael_mmcx_hold_match[] = {
	{ .compatible = "xiaomi,raphael-mmcx-hold" },
	{ }
};

static struct platform_driver raphael_mmcx_hold_driver = {
	.probe = raphael_mmcx_hold_probe,
	.driver = {
		.name = "raphael-mmcx-hold",
		.of_match_table = raphael_mmcx_hold_match,
		.suppress_bind_attrs = true,
	},
};

static int __init raphael_mmcx_hold_init(void)
{
	return platform_driver_register(&raphael_mmcx_hold_driver);
}
subsys_initcall(raphael_mmcx_hold_init);

/* Built-in drivers have probed: lower the boot hold to the floor */
static int __init raphael_mmcx_hold_late(void)
{
	int i, ret;

	for (i = 0; i < mmcx_hold_count; i++) {
		ret = dev_pm_genpd_set_performance_state(mmcx_hold_dev[i],
							 mmcx_hold_floor[i]);
		if (ret)
			dev_warn(mmcx_hold_dev[i], "keeping the boot level: %d\n", ret);
		else
			dev_info(mmcx_hold_dev[i], "rail floor now level %u\n",
				 mmcx_hold_floor[i]);
	}
	return 0;
}
late_initcall_sync(raphael_mmcx_hold_late);
