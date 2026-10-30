// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2018-2020, The Linux Foundation. All rights reserved.
 */

#define pr_fmt(fmt) "%s:%s " fmt, KBUILD_MODNAME, __func__

#include <linux/module.h>
#include <linux/workqueue.h>
#include <linux/kernel.h>
#include <linux/err.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/thermal.h>

#define BCL_DRIVER_NAME       "bcl_soc_peripheral"

struct bcl_device {
	struct device				*dev;
	struct notifier_block			psy_nb;
	struct work_struct			soc_eval_work;
	struct power_supply			*batt_psy;
	long					trip_temp;
	int					trip_val;
	struct mutex				state_trans_lock;
	bool					irq_enabled;
	struct thermal_zone_device		*tz_dev;
};

static int bcl_set_soc(struct thermal_zone_device *tz, int low, int high)
{
	struct bcl_device *bcl_perph = thermal_zone_device_priv(tz);

	if (high == bcl_perph->trip_temp)
		return 0;

	mutex_lock(&bcl_perph->state_trans_lock);
	pr_debug("socd threshold:%d\n", high);
	bcl_perph->trip_temp = high;
	if (high == INT_MAX) {
		bcl_perph->irq_enabled = false;
		goto unlock_and_exit;
	}
	bcl_perph->irq_enabled = true;
	schedule_work(&bcl_perph->soc_eval_work);

unlock_and_exit:
	mutex_unlock(&bcl_perph->state_trans_lock);
	return 0;
}

/* Battery depletion in percent (100 - state of charge). */
static int bcl_read_soc_depletion(struct bcl_device *bcl_perph, int *val)
{
	union power_supply_propval ret = {0,};
	int err;

	*val = 0;
	if (!bcl_perph->batt_psy)
		bcl_perph->batt_psy = power_supply_get_by_name("battery");
	if (!bcl_perph->batt_psy)
		return 0;

	err = power_supply_get_property(bcl_perph->batt_psy,
			POWER_SUPPLY_PROP_CAPACITY, &ret);
	if (err) {
		pr_err("battery percentage read error:%d\n", err);
		return err;
	}
	*val = 100 - ret.intval;
	pr_debug("soc:%d\n", *val);

	return 0;
}

static int bcl_read_soc(struct thermal_zone_device *tz, int *val)
{
	return bcl_read_soc_depletion(thermal_zone_device_priv(tz), val);
}

static void bcl_evaluate_soc(struct work_struct *work)
{
	struct bcl_device *bcl_perph = container_of(work, struct bcl_device,
						    soc_eval_work);
	int battery_depletion;

	if (!bcl_perph->tz_dev)
		return;

	if (bcl_read_soc_depletion(bcl_perph, &battery_depletion))
		return;

	mutex_lock(&bcl_perph->state_trans_lock);
	if (!bcl_perph->irq_enabled)
		goto eval_exit;
	if (battery_depletion < bcl_perph->trip_temp)
		goto eval_exit;

	bcl_perph->trip_val = battery_depletion;
	mutex_unlock(&bcl_perph->state_trans_lock);
	thermal_zone_device_update(bcl_perph->tz_dev,
				   THERMAL_EVENT_UNSPECIFIED);

	return;
eval_exit:
	mutex_unlock(&bcl_perph->state_trans_lock);
}

static int battery_supply_callback(struct notifier_block *nb,
			unsigned long event, void *data)
{
	struct bcl_device *bcl_perph = container_of(nb, struct bcl_device,
						    psy_nb);
	struct power_supply *psy = data;

	if (strcmp(psy->desc->name, "battery"))
		return NOTIFY_OK;
	schedule_work(&bcl_perph->soc_eval_work);

	return NOTIFY_OK;
}

static const struct thermal_zone_device_ops bcl_soc_ops = {
	.get_temp = bcl_read_soc,
	.set_trips = bcl_set_soc,
};

static void bcl_soc_remove(struct platform_device *pdev)
{
	struct bcl_device *bcl_perph = platform_get_drvdata(pdev);

	power_supply_unreg_notifier(&bcl_perph->psy_nb);
	flush_work(&bcl_perph->soc_eval_work);
	if (bcl_perph->batt_psy)
		power_supply_put(bcl_perph->batt_psy);
}

static int bcl_soc_probe(struct platform_device *pdev)
{
	struct bcl_device *bcl_perph;
	int ret;

	bcl_perph = devm_kzalloc(&pdev->dev, sizeof(*bcl_perph), GFP_KERNEL);
	if (!bcl_perph)
		return -ENOMEM;

	mutex_init(&bcl_perph->state_trans_lock);
	bcl_perph->dev = &pdev->dev;
	bcl_perph->trip_temp = INT_MAX;
	INIT_WORK(&bcl_perph->soc_eval_work, bcl_evaluate_soc);
	platform_set_drvdata(pdev, bcl_perph);

	bcl_perph->tz_dev = devm_thermal_of_zone_register(&pdev->dev, 0,
						bcl_perph, &bcl_soc_ops);
	if (IS_ERR(bcl_perph->tz_dev))
		return dev_err_probe(&pdev->dev, PTR_ERR(bcl_perph->tz_dev),
				     "soc TZ register failed\n");

	bcl_perph->psy_nb.notifier_call = battery_supply_callback;
	ret = power_supply_reg_notifier(&bcl_perph->psy_nb);
	if (ret < 0)
		return dev_err_probe(&pdev->dev, ret,
				     "soc notifier registration error\n");

	schedule_work(&bcl_perph->soc_eval_work);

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
