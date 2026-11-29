// SPDX-License-Identifier: GPL-2.0-only
/*
 * UIO view of a Qualcomm shared memory region ("qcom,sharedmem-uio").
 *
 * Qualcomm's rmt_storage finds the rmtfs buffer it hands the modem through
 * /sys/class/uio/uioN/{name,version,maps/map0/{addr,size}} and mmaps
 * /dev/uioN, as msm-5.4's msm_sharedmem driver exposed it. Here the region
 * is a reserved-memory node (memory-region) that qcom_rmtfs_mem already
 * shares with the modem; this driver only publishes it, after an optional
 * 4 KiB guard page, sized by "reg" as on msm-5.4.
 *
 * Based on msm-5.4 drivers/uio/msm_sharedmem/msm_sharedmem.c,
 * Copyright (c) 2013-2020, The Linux Foundation. All rights reserved.
 */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/uio_driver.h>

static int uio_qcom_sharedmem_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct reserved_mem *rmem;
	struct device_node *np;
	struct uio_info *info;
	struct resource *res;
	phys_addr_t addr;
	resource_size_t size, want;

	np = of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!np)
		return dev_err_probe(dev, -EINVAL, "no memory-region\n");
	rmem = of_reserved_mem_lookup(np);
	of_node_put(np);
	if (!rmem)
		return dev_err_probe(dev, -EPROBE_DEFER, "region not reserved yet\n");

	addr = rmem->base;
	size = rmem->size;
	if (of_property_read_bool(dev->of_node, "qcom,guard-memory")) {
		if (size <= 2 * SZ_4K)
			return dev_err_probe(dev, -EINVAL,
					     "no memory between guard pages\n");
		addr += SZ_4K;
		size -= 2 * SZ_4K;
	}

	/* "reg" gives the client's buffer size, as on msm-5.4 */
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	want = res ? resource_size(res) : size;
	if (want > size)
		return dev_err_probe(dev, -EINVAL, "region too small\n");

	info = devm_kzalloc(dev, sizeof(*info), GFP_KERNEL);
	if (!info)
		return -ENOMEM;

	info->name = res && res->name ? res->name : dev_name(dev);
	info->version = "1.0";
	info->mem[0].name = info->name;
	info->mem[0].addr = addr;
	info->mem[0].size = want;
	info->mem[0].memtype = UIO_MEM_PHYS;

	dev_info(dev, "%s: %pa + %pa\n", info->name, &addr, &want);
	return devm_uio_register_device(dev, info);
}

static const struct of_device_id uio_qcom_sharedmem_of_match[] = {
	{ .compatible = "qcom,sharedmem-uio" },
	{ }
};
MODULE_DEVICE_TABLE(of, uio_qcom_sharedmem_of_match);

static struct platform_driver uio_qcom_sharedmem_driver = {
	.probe = uio_qcom_sharedmem_probe,
	.driver = {
		.name = "uio_qcom_sharedmem",
		.of_match_table = uio_qcom_sharedmem_of_match,
	},
};
module_platform_driver(uio_qcom_sharedmem_driver);

MODULE_DESCRIPTION("UIO view of Qualcomm shared memory regions");
MODULE_LICENSE("GPL");
