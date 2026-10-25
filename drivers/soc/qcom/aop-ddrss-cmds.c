// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2019, The Linux Foundation. All rights reserved.
 *
 * Send the AOP the DDR subsystem commands it expects from the HLOS once
 * at boot, as msm-4.14's aop_ddrss_cmds did over the QMP mailbox.
 */

#include <linux/err.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/soc/qcom/qcom_aoss.h>

static int aop_ddrss_cmds_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qmp *qmp;
	int ret;

	qmp = qmp_get(dev);
	if (IS_ERR(qmp))
		return dev_err_probe(dev, PTR_ERR(qmp), "failed to get the AOSS QMP\n");

	ret = qmp_send(qmp, "{class: ddr, perfmode: on}");
	qmp_put(qmp);
	if (ret)
		return dev_err_probe(dev, ret, "failed to send the AOP DDRSS command\n");

	dev_info(dev, "DDR perfmode enabled\n");
	return 0;
}

static const struct of_device_id aop_ddrss_cmds_match[] = {
	{ .compatible = "qcom,aop-ddrss-cmds" },
	{ }
};
MODULE_DEVICE_TABLE(of, aop_ddrss_cmds_match);

static struct platform_driver aop_ddrss_cmds_driver = {
	.probe = aop_ddrss_cmds_probe,
	.driver = {
		.name = "aop-ddrss-cmds",
		.of_match_table = aop_ddrss_cmds_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(aop_ddrss_cmds_driver);

MODULE_DESCRIPTION("Qualcomm AOP DDRSS commands driver");
MODULE_LICENSE("GPL");
