// SPDX-License-Identifier: GPL-2.0-only
/*
 * A regulator backed by a power domain.
 *
 * The msm-5.4 camera driver (and its device tree) treat the camera GDSCs as
 * regulators: enable/disable switch the GDSC and REGULATOR_MODE_FAST hands
 * it to hardware control (the ICP firmware then power-collapses BPS/IPE).
 * Upstream the GDSCs are camcc power domains. This driver exposes one
 * power domain as a regulator: enable/disable are runtime PM on a device
 * attached to the domain, and the FAST/NORMAL mode switches the domain's
 * hardware mode where the GDSC supports it.
 */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/regulator/of_regulator.h>

struct pd_regulator {
	struct device *dev;
	struct regulator_desc desc;
	bool enabled;
	unsigned int mode;
};

static int pd_regulator_enable(struct regulator_dev *rdev)
{
	struct pd_regulator *pdr = rdev_get_drvdata(rdev);
	int ret;

	ret = pm_runtime_resume_and_get(pdr->dev);
	if (ret)
		return ret;

	pdr->enabled = true;
	return 0;
}

static int pd_regulator_disable(struct regulator_dev *rdev)
{
	struct pd_regulator *pdr = rdev_get_drvdata(rdev);

	/* leave hardware control before giving the domain back */
	if (pdr->mode == REGULATOR_MODE_FAST) {
		dev_pm_genpd_set_hwmode(pdr->dev, false);
		pdr->mode = REGULATOR_MODE_NORMAL;
	}

	pdr->enabled = false;
	return pm_runtime_put_sync(pdr->dev);
}

static int pd_regulator_is_enabled(struct regulator_dev *rdev)
{
	struct pd_regulator *pdr = rdev_get_drvdata(rdev);

	return pdr->enabled;
}

static int pd_regulator_set_mode(struct regulator_dev *rdev, unsigned int mode)
{
	struct pd_regulator *pdr = rdev_get_drvdata(rdev);
	int ret;

	if (mode != REGULATOR_MODE_FAST && mode != REGULATOR_MODE_NORMAL)
		return -EINVAL;

	ret = dev_pm_genpd_set_hwmode(pdr->dev, mode == REGULATOR_MODE_FAST);
	if (ret == -EOPNOTSUPP) {
		/* no hardware control: stay under software control (on) */
		dev_dbg(pdr->dev, "hardware mode not supported, keeping SW control\n");
		ret = 0;
	} else if (ret) {
		return ret;
	} else {
		pdr->mode = mode;
	}

	return ret;
}

static unsigned int pd_regulator_get_mode(struct regulator_dev *rdev)
{
	struct pd_regulator *pdr = rdev_get_drvdata(rdev);

	return pdr->mode;
}

static const struct regulator_ops pd_regulator_ops = {
	.enable = pd_regulator_enable,
	.disable = pd_regulator_disable,
	.is_enabled = pd_regulator_is_enabled,
	.set_mode = pd_regulator_set_mode,
	.get_mode = pd_regulator_get_mode,
};

static int pd_regulator_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct regulator_config cfg = { };
	struct regulator_init_data *init;
	struct regulator_dev *rdev;
	struct pd_regulator *pdr;
	int ret;

	if (!dev->pm_domain)
		return dev_err_probe(dev, -EPROBE_DEFER, "no power domain yet\n");

	pdr = devm_kzalloc(dev, sizeof(*pdr), GFP_KERNEL);
	if (!pdr)
		return -ENOMEM;

	pdr->dev = dev;
	pdr->mode = REGULATOR_MODE_NORMAL;
	pdr->desc.name = dev_name(dev);
	pdr->desc.type = REGULATOR_VOLTAGE;
	pdr->desc.owner = THIS_MODULE;
	pdr->desc.ops = &pd_regulator_ops;

	init = of_get_regulator_init_data(dev, dev->of_node, &pdr->desc);
	if (!init)
		return -ENOMEM;
	init->constraints.valid_ops_mask |= REGULATOR_CHANGE_STATUS |
					    REGULATOR_CHANGE_MODE;
	init->constraints.valid_modes_mask |= REGULATOR_MODE_FAST |
					      REGULATOR_MODE_NORMAL;

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	cfg.dev = dev;
	cfg.init_data = init;
	cfg.driver_data = pdr;
	cfg.of_node = dev->of_node;

	rdev = devm_regulator_register(dev, &pdr->desc, &cfg);
	if (IS_ERR(rdev))
		return dev_err_probe(dev, PTR_ERR(rdev), "register failed\n");

	return 0;
}

static const struct of_device_id pd_regulator_of_match[] = {
	{ .compatible = "raphael,power-domain-regulator" },
	{ }
};
MODULE_DEVICE_TABLE(of, pd_regulator_of_match);

static struct platform_driver pd_regulator_driver = {
	.probe = pd_regulator_probe,
	.driver = {
		.name = "raphael-pd-regulator",
		.of_match_table = pd_regulator_of_match,
	},
};
module_platform_driver(pd_regulator_driver);

MODULE_DESCRIPTION("Power-domain backed regulator for the msm-5.4 camera GDSC supplies");
MODULE_LICENSE("GPL");
