// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2014-2019, The Linux Foundation. All rights reserved.
 *
 * Tells a remote processor (the SLPI's sensors framework on SM8150) over
 * SMP2P whether the application processor is suspended, so it can batch
 * instead of interrupting, and takes its "wake up" interrupt back. Based
 * on msm-5.4's drivers/soc/qcom/smp2p_sleepstate.c.
 */
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeirq.h>
#include <linux/pm_wakeup.h>
#include <linux/soc/qcom/smem_state.h>
#include <linux/suspend.h>

#define AWAKE_BIT	BIT(12)

struct smp2p_sleepstate {
	struct device *dev;
	struct qcom_smem_state *state;
	struct notifier_block pm_nb;
};

static int smp2p_sleepstate_pm_notifier(struct notifier_block *nb,
					unsigned long event, void *unused)
{
	struct smp2p_sleepstate *ss = container_of(nb, struct smp2p_sleepstate,
						   pm_nb);

	switch (event) {
	case PM_SUSPEND_PREPARE:
		qcom_smem_state_update_bits(ss->state, AWAKE_BIT, 0);
		break;
	case PM_POST_SUSPEND:
		qcom_smem_state_update_bits(ss->state, AWAKE_BIT, AWAKE_BIT);
		break;
	}

	return NOTIFY_DONE;
}

static irqreturn_t smp2p_sleepstate_handler(int irq, void *data)
{
	struct smp2p_sleepstate *ss = data;

	/* Give the remote's client time to read what it woke us up for */
	pm_wakeup_dev_event(ss->dev, 200, true);

	return IRQ_HANDLED;
}

static int smp2p_sleepstate_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct smp2p_sleepstate *ss;
	unsigned int bit;
	int irq, ret;

	ss = devm_kzalloc(dev, sizeof(*ss), GFP_KERNEL);
	if (!ss)
		return -ENOMEM;

	ss->dev = dev;
	/*
	 * The lookup always stores the reference's bit cell; like msm-5.4 the
	 * driver ignores it, the remote expects the awake bit at 12.
	 */
	ss->state = devm_qcom_smem_state_get(dev, NULL, &bit);
	if (IS_ERR(ss->state))
		return dev_err_probe(dev, PTR_ERR(ss->state),
				     "failed to get the sleepstate entry\n");

	irq = platform_get_irq_byname(pdev, "smp2p-sleepstate-in");
	if (irq < 0)
		return irq;

	ret = devm_request_threaded_irq(dev, irq, NULL,
					smp2p_sleepstate_handler, IRQF_ONESHOT,
					"smp2p_sleepstate", ss);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request the interrupt\n");

	device_init_wakeup(dev, true);
	ret = dev_pm_set_wake_irq(dev, irq);
	if (ret)
		goto err_wakeup;

	qcom_smem_state_update_bits(ss->state, AWAKE_BIT, AWAKE_BIT);

	ss->pm_nb.notifier_call = smp2p_sleepstate_pm_notifier;
	ss->pm_nb.priority = INT_MAX;
	ret = register_pm_notifier(&ss->pm_nb);
	if (ret)
		goto err_wake_irq;

	platform_set_drvdata(pdev, ss);

	return 0;

err_wake_irq:
	dev_pm_clear_wake_irq(dev);
err_wakeup:
	device_init_wakeup(dev, false);
	return ret;
}

static void smp2p_sleepstate_remove(struct platform_device *pdev)
{
	struct smp2p_sleepstate *ss = platform_get_drvdata(pdev);

	unregister_pm_notifier(&ss->pm_nb);
	dev_pm_clear_wake_irq(&pdev->dev);
	device_init_wakeup(&pdev->dev, false);
	/* Without the driver nobody clears the bit on suspend: report awake */
	qcom_smem_state_update_bits(ss->state, AWAKE_BIT, AWAKE_BIT);
}

static const struct of_device_id smp2p_sleepstate_match[] = {
	{ .compatible = "qcom,smp2p-sleepstate" },
	{}
};
MODULE_DEVICE_TABLE(of, smp2p_sleepstate_match);

static struct platform_driver smp2p_sleepstate_driver = {
	.probe = smp2p_sleepstate_probe,
	.remove = smp2p_sleepstate_remove,
	.driver = {
		.name = "smp2p_sleepstate",
		.of_match_table = smp2p_sleepstate_match,
	},
};
module_platform_driver(smp2p_sleepstate_driver);

MODULE_DESCRIPTION("Qualcomm SMP2P sleep state");
MODULE_LICENSE("GPL");
