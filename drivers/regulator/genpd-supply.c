// SPDX-License-Identifier: GPL-2.0-only
/*
 * A regulator that is a generic power domain: enabling it runtime-resumes
 * a device in that domain (and so applies its required-opps performance
 * state), disabling it lets the domain go again.
 *
 * msm-5.4 drivers (msm_vidc, camera) were written against GDSCs and rail
 * votes exposed as regulators ("vcodec-supply", ...), including
 * regulator_set_mode(REGULATOR_MODE_FAST) to hand a GDSC to hardware
 * control. Upstream exposes those as power domains; this lets such a driver
 * run unchanged. REGULATOR_MODE_FAST hands the domain to hardware control
 * and REGULATOR_MODE_NORMAL takes it back (dev_pm_genpd_set_hwmode(), for
 * GDSCs flagged HW_CTRL_TRIGGER); other domains only record the mode.
 */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/regulator/of_regulator.h>

struct genpd_supply {
	struct regulator_desc desc;
	struct device *dev;
	unsigned int mode;
	bool enabled;
};

static int genpd_supply_enable(struct regulator_dev *rdev)
{
	struct genpd_supply *gs = rdev_get_drvdata(rdev);
	int ret;

	ret = pm_runtime_resume_and_get(gs->dev);
	if (ret)
		return ret;
	/* A domain powers up under software control */
	gs->mode = REGULATOR_MODE_NORMAL;
	gs->enabled = true;
	return 0;
}

static int genpd_supply_disable(struct regulator_dev *rdev)
{
	struct genpd_supply *gs = rdev_get_drvdata(rdev);

	gs->enabled = false;
	return pm_runtime_put_sync(gs->dev) < 0 ? -EIO : 0;
}

static int genpd_supply_is_enabled(struct regulator_dev *rdev)
{
	struct genpd_supply *gs = rdev_get_drvdata(rdev);

	return gs->enabled;
}

static int genpd_supply_set_mode(struct regulator_dev *rdev, unsigned int mode)
{
	struct genpd_supply *gs = rdev_get_drvdata(rdev);
	int ret;

	if (mode != REGULATOR_MODE_FAST && mode != REGULATOR_MODE_NORMAL)
		return -EINVAL;

	/* A GDSC switches control mode only while it is on */
	if (gs->enabled) {
		ret = dev_pm_genpd_set_hwmode(gs->dev,
					      mode == REGULATOR_MODE_FAST);
		if (ret && ret != -EOPNOTSUPP)
			return ret;
	}

	gs->mode = mode;
	return 0;
}

static unsigned int genpd_supply_get_mode(struct regulator_dev *rdev)
{
	struct genpd_supply *gs = rdev_get_drvdata(rdev);

	return gs->mode;
}

static const struct regulator_ops genpd_supply_ops = {
	.enable = genpd_supply_enable,
	.disable = genpd_supply_disable,
	.is_enabled = genpd_supply_is_enabled,
	.set_mode = genpd_supply_set_mode,
	.get_mode = genpd_supply_get_mode,
};

static int genpd_supply_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct regulator_config cfg = { };
	struct regulator_init_data *init;
	struct regulator_dev *rdev;
	struct genpd_supply *gs;
	int ret;

	if (!dev->pm_domain)
		return dev_err_probe(dev, -EPROBE_DEFER, "no power domain yet\n");

	gs = devm_kzalloc(dev, sizeof(*gs), GFP_KERNEL);
	if (!gs)
		return -ENOMEM;
	gs->dev = dev;
	gs->mode = REGULATOR_MODE_NORMAL;

	gs->desc.name = devm_kstrdup(dev, dev->of_node->name, GFP_KERNEL);
	gs->desc.type = REGULATOR_VOLTAGE;
	gs->desc.owner = THIS_MODULE;
	gs->desc.ops = &genpd_supply_ops;

	init = of_get_regulator_init_data(dev, dev->of_node, &gs->desc);
	if (!init)
		return -ENOMEM;
	init->constraints.valid_ops_mask |= REGULATOR_CHANGE_STATUS |
					    REGULATOR_CHANGE_MODE;
	init->constraints.valid_modes_mask |= REGULATOR_MODE_NORMAL |
					      REGULATOR_MODE_FAST;

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	cfg.dev = dev;
	cfg.init_data = init;
	cfg.driver_data = gs;
	cfg.of_node = dev->of_node;
	rdev = devm_regulator_register(dev, &gs->desc, &cfg);
	if (IS_ERR(rdev))
		return dev_err_probe(dev, PTR_ERR(rdev), "register failed\n");

	return 0;
}

static const struct of_device_id genpd_supply_of_match[] = {
	{ .compatible = "raphael,genpd-supply" },
	{ }
};
MODULE_DEVICE_TABLE(of, genpd_supply_of_match);

static struct platform_driver genpd_supply_driver = {
	.probe = genpd_supply_probe,
	.driver = {
		.name = "genpd-supply",
		.of_match_table = genpd_supply_of_match,
	},
};
module_platform_driver(genpd_supply_driver);

MODULE_DESCRIPTION("Power domain exposed as a regulator");
MODULE_LICENSE("GPL");
