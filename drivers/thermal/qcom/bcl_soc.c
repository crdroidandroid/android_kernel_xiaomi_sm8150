// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2018-2020, The Linux Foundation. All rights reserved.
 */

#define pr_fmt(fmt) "%s:%s " fmt, KBUILD_MODNAME, __func__

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/err.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/thermal.h>

#define BCL_DRIVER_NAME       "bcl_soc_peripheral"

struct bcl_device {
	struct notifier_block psy_nb;
	struct power_supply *battery;
	struct thermal_zone_device *tz;
};

static int bcl_read_soc(struct thermal_zone_device *tz, int *temp)
{
	struct bcl_device *bcl = thermal_zone_device_priv(tz);
	union power_supply_propval capacity;
	int ret;

	ret = power_supply_get_property(bcl->battery, POWER_SUPPLY_PROP_CAPACITY,
					&capacity);
	if (!ret)
		*temp = 100 - capacity.intval;

	return ret;
}

static const struct thermal_zone_device_ops bcl_soc_ops = {
	.get_temp = bcl_read_soc,
};

static int battery_supply_callback(struct notifier_block *nb,
				   unsigned long event, void *data)
{
	struct bcl_device *bcl = container_of(nb, struct bcl_device, psy_nb);

	if (event == PSY_EVENT_PROP_CHANGED && data == bcl->battery)
		thermal_zone_device_update(bcl->tz, THERMAL_EVENT_UNSPECIFIED);

	return NOTIFY_OK;
}

static void bcl_put_battery(void *data)
{
	power_supply_put(data);
}

static void bcl_soc_remove(struct platform_device *pdev)
{
	struct bcl_device *bcl = platform_get_drvdata(pdev);

	power_supply_unreg_notifier(&bcl->psy_nb);
}

static int bcl_soc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct bcl_device *bcl;
	int ret;

	bcl = devm_kzalloc(dev, sizeof(*bcl), GFP_KERNEL);
	if (!bcl)
		return -ENOMEM;

	bcl->battery = power_supply_get_by_name("battery");
	if (!bcl->battery)
		return -EPROBE_DEFER;

	ret = devm_add_action_or_reset(dev, bcl_put_battery, bcl->battery);
	if (ret)
		return ret;

	bcl->tz = devm_thermal_of_zone_register(dev, 0, bcl, &bcl_soc_ops);
	if (IS_ERR(bcl->tz))
		return dev_err_probe(dev, PTR_ERR(bcl->tz), "soc TZ register failed\n");

	platform_set_drvdata(pdev, bcl);
	bcl->psy_nb.notifier_call = battery_supply_callback;
	ret = power_supply_reg_notifier(&bcl->psy_nb);
	if (ret)
		return dev_err_probe(dev, ret, "soc notifier registration failed\n");

	thermal_zone_device_update(bcl->tz, THERMAL_EVENT_UNSPECIFIED);
	return 0;
}

static const struct of_device_id bcl_match[] = {
	{ .compatible = "qcom,msm-bcl-soc", },
	{},
};
MODULE_DEVICE_TABLE(of, bcl_match);

static struct platform_driver bcl_driver = {
	.probe  = bcl_soc_probe,
	.remove = bcl_soc_remove,
	.driver = {
		.name           = BCL_DRIVER_NAME,
		.of_match_table = bcl_match,
	},
};

module_platform_driver(bcl_driver);
MODULE_DESCRIPTION("QTI battery state-of-charge BCL sensor");
MODULE_LICENSE("GPL v2");
