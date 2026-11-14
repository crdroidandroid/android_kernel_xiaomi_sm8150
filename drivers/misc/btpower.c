// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2021, The Linux Foundation. All rights reserved.
 *
 * Bluetooth power switch for the Qualcomm WCN399x Bluetooth HAL.
 *
 * The Qualcomm Bluetooth HAL (android.hardware.bluetooth@1.0-impl-qti)
 * talks HCI to the chip itself over a raw UART (/dev/ttyHS0) and only needs
 * the kernel to switch the chip's supplies: through the "bt_power" rfkill
 * device and the /dev/btpower ioctls. This is the WCN399x subset of the
 * msm-5.4 driver (drivers/bluetooth/btpower.c, Umesh Vats and others at
 * The Linux Foundation), ported to 6.12 with the same DT binding, supply
 * table, "-config" overrides, rfkill name and ioctl ABI.
 */

#include <linux/btpower.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/rfkill.h>
#include <linux/uaccess.h>

#define MAX_PROP_SIZE		32
#define PWR_SRC_NOT_AVAILABLE	-2
#define DEFAULT_INVALID_VALUE	-1

/* Layout of the BT_CMD_GETVAL_POWER_SRCS array, as in msm-5.4 */
enum power_src_pos {
	BT_RESET_GPIO = 0,
	BT_SW_CTRL_GPIO,
	BT_VDD_AON_LDO,
	BT_VDD_DIG_LDO,
	BT_VDD_RFA1_LDO,
	BT_VDD_RFA2_LDO,
	BT_VDD_ASD_LDO,
	BT_VDD_XTAL_LDO,
	BT_VDD_PA_LDO,
	BT_VDD_CORE_LDO,
	BT_VDD_IO_LDO,
	BT_VDD_LDO,
	BT_VDD_RFA_0p8,
	BT_VDD_RFACMN,
	BT_RESET_GPIO_CURRENT,
	BT_SW_CTRL_GPIO_CURRENT,
	BT_VDD_AON_LDO_CURRENT,
	BT_VDD_DIG_LDO_CURRENT,
	BT_VDD_RFA1_LDO_CURRENT,
	BT_VDD_RFA2_LDO_CURRENT,
	BT_VDD_ASD_LDO_CURRENT,
	BT_VDD_XTAL_LDO_CURRENT,
	BT_VDD_PA_LDO_CURRENT,
	BT_VDD_CORE_LDO_CURRENT,
	BT_VDD_IO_LDO_CURRENT,
	BT_VDD_LDO_CURRENT,
	BT_VDD_RFA_0p8_CURRENT,
	BT_VDD_RFACMN_CURRENT,
	BT_VDD_IPA_2p2,
	BT_VDD_IPA_2p2_CURRENT,
	BT_VDD_SMPS,
	BT_VDD_SMPS_CURRENT,
	BT_POWER_SRC_SIZE,
};

struct bt_power_vreg {
	struct regulator *reg;
	const char *name;
	u32 min_uv;
	u32 max_uv;
	u32 load_ua;
	bool enabled;
	int idx_init;
	int idx_crash;
};

/*
 * WCN399x supplies and their msm-5.4 defaults. A board overrides the
 * voltages and load with "<name>-config = <min max load retention>" and
 * leaves out the supplies it does not have.
 */
static struct bt_power_vreg wcn399x_vregs[] = {
	{ NULL, "qcom,bt-vdd-smps", 984000,  984000,  0, false,
	  BT_VDD_SMPS, BT_VDD_SMPS_CURRENT },
	{ NULL, "qcom,bt-vdd-io",   1700000, 1900000, 0, false,
	  BT_VDD_IO_LDO, BT_VDD_IO_LDO_CURRENT },
	{ NULL, "qcom,bt-vdd-core", 1304000, 1304000, 0, false,
	  BT_VDD_CORE_LDO, BT_VDD_CORE_LDO_CURRENT },
	{ NULL, "qcom,bt-vdd-pa",   3000000, 3312000, 0, false,
	  BT_VDD_PA_LDO, BT_VDD_PA_LDO_CURRENT },
	{ NULL, "qcom,bt-vdd-xtal", 1700000, 1900000, 0, false,
	  BT_VDD_XTAL_LDO, BT_VDD_XTAL_LDO_CURRENT },
};

struct bt_power {
	struct device *dev;
	struct rfkill *rfkill;
	struct mutex lock;
	char compatible[MAX_PROP_SIZE];
	bool blocked;
	int pwr_state;
	int soc_id;
	int src_status[BT_POWER_SRC_SIZE];
};

static struct bt_power *btp;
static int bt_major;
static struct class *bt_class;

/*
 * The SLIMbus slave driver (btfm_slim, a module in the audio techpack)
 * registers its device and hardware-init hook here, as msm-5.4's btfm
 * did through btpower_register_slimdev(). BT_CMD_SLIM_TEST runs the hook.
 */
static struct device *bt_slim_dev;
static int (*bt_slim_hw_init)(void *priv);
static int bt_soc_id;

int btpower_register_slimdev(struct device *dev)
{
	if (!dev)
		return -EINVAL;
	bt_slim_dev = dev;
	return 0;
}
EXPORT_SYMBOL_GPL(btpower_register_slimdev);

void btpower_register_slim_hw_init(int (*hw_init)(void *priv))
{
	bt_slim_hw_init = hw_init;
}
EXPORT_SYMBOL_GPL(btpower_register_slim_hw_init);

int btpower_get_chipset_version(void)
{
	return bt_soc_id;
}
EXPORT_SYMBOL_GPL(btpower_get_chipset_version);

static void bt_src_set(int idx, int val)
{
	if (idx >= 0 && idx < BT_POWER_SRC_SIZE)
		btp->src_status[idx] = val;
}

static int bt_vreg_enable(struct bt_power_vreg *v)
{
	int ret;

	if (v->enabled)
		return 0;

	if (v->min_uv && v->max_uv) {
		ret = regulator_set_voltage(v->reg, v->min_uv, v->max_uv);
		if (ret) {
			dev_err(btp->dev, "%s: set_voltage: %d\n", v->name, ret);
			return ret;
		}
	}

	ret = regulator_set_load(v->reg, v->load_ua);
	if (ret < 0) {
		dev_err(btp->dev, "%s: set_load: %d\n", v->name, ret);
		return ret;
	}

	ret = regulator_enable(v->reg);
	if (ret) {
		dev_err(btp->dev, "%s: enable: %d\n", v->name, ret);
		return ret;
	}

	v->enabled = true;
	bt_src_set(v->idx_init, regulator_get_voltage(v->reg));
	return 0;
}

static void bt_vreg_disable(struct bt_power_vreg *v)
{
	if (!v->enabled)
		return;

	regulator_disable(v->reg);
	v->enabled = false;
	if (v->min_uv && v->max_uv)
		regulator_set_voltage(v->reg, 0, v->max_uv);
	regulator_set_load(v->reg, 0);
}

static int bluetooth_power(int on)
{
	int i, ret = 0;

	dev_info(btp->dev, "power %s\n", on ? "on" : "off");

	if (on) {
		for (i = 0; i < ARRAY_SIZE(wcn399x_vregs); i++) {
			if (!wcn399x_vregs[i].reg)
				continue;
			bt_src_set(wcn399x_vregs[i].idx_init,
				   DEFAULT_INVALID_VALUE);
			ret = bt_vreg_enable(&wcn399x_vregs[i]);
			if (ret)
				break;
		}
		if (!ret)
			return 0;
	}

	for (i = ARRAY_SIZE(wcn399x_vregs) - 1; i >= 0; i--)
		if (wcn399x_vregs[i].reg)
			bt_vreg_disable(&wcn399x_vregs[i]);

	return ret;
}

static int bt_set_power(int on)
{
	int ret = 0;

	mutex_lock(&btp->lock);
	if (btp->pwr_state != on) {
		ret = bluetooth_power(on);
		if (!ret)
			btp->pwr_state = on;
	}
	mutex_unlock(&btp->lock);

	return ret;
}

static int bt_rfkill_set_block(void *data, bool blocked)
{
	int ret = 0;

	if (btp->blocked != blocked)
		ret = bt_set_power(!blocked);
	if (!ret)
		btp->blocked = blocked;

	return ret;
}

static const struct rfkill_ops bt_rfkill_ops = {
	.set_block = bt_rfkill_set_block,
};

/* The HAL reads rfkillN/device/extldo; WCN399x has no external LDO */
static ssize_t extldo_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	return sysfs_emit(buf, "false\n");
}
static DEVICE_ATTR_RO(extldo);

static long bt_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	int i;

	if (!btp)
		return -ENODEV;

	switch (cmd) {
	case BT_CMD_SLIM_TEST:
		if (!bt_slim_dev || !bt_slim_hw_init)
			return -EINVAL;
		return bt_slim_hw_init(bt_slim_dev->platform_data);
	case BT_CMD_PWR_CTRL:
		dev_info(btp->dev, "BT_CMD_PWR_CTRL %d\n", (int)arg);
		return bt_set_power((int)arg ? 1 : 0);
	case BT_CMD_CHIPSET_VERS:
		btp->soc_id = (int)arg;
		bt_soc_id = btp->soc_id;
		dev_info(btp->dev, "SoC version %#x\n", btp->soc_id);
		return 0;
	case BT_CMD_GET_CHIPSET_ID:
		if (copy_to_user((void __user *)arg, btp->compatible,
				 MAX_PROP_SIZE))
			return -EFAULT;
		return 0;
	case BT_CMD_CHECK_SW_CTRL:
		/* No SW_CTRL GPIO on raphael, as in msm-5.4 */
		return -EINVAL;
	case BT_CMD_GETVAL_POWER_SRCS:
		for (i = 0; i < ARRAY_SIZE(wcn399x_vregs); i++) {
			struct bt_power_vreg *v = &wcn399x_vregs[i];

			if (!v->reg)
				continue;
			bt_src_set(v->idx_crash, DEFAULT_INVALID_VALUE);
			if (v->enabled && regulator_is_enabled(v->reg))
				bt_src_set(v->idx_crash,
					   regulator_get_voltage(v->reg));
		}
		/*
		 * Copy only what the QTI HAL's buffer holds: its
		 * PowerManager::GetAndLogPwrRsrcStates passes 28 ints on the
		 * stack (14 sources at init, then the same 14 at crash, up to
		 * BT_VDD_RFACMN_CURRENT). The whole 32-entry array wrote 16
		 * bytes over its stack protector, so the HAL aborted at the
		 * start of every SoC crash recovery and left the chip stuck.
		 */
		if (copy_to_user((void __user *)arg, btp->src_status,
				 BT_VDD_IPA_2p2 * sizeof(btp->src_status[0])))
			return -EFAULT;
		return 0;
	case BT_CMD_SET_IPA_TCS_INFO:
		return 0;
	default:
		return -ENOIOCTLCMD;
	}
}

static const struct file_operations bt_dev_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = bt_ioctl,
	.compat_ioctl = bt_ioctl,
};

static int bt_parse_vregs(struct device *dev)
{
	struct device_node *np = dev->of_node;
	char prop[MAX_PROP_SIZE + 8];
	int i;

	for (i = 0; i < ARRAY_SIZE(wcn399x_vregs); i++) {
		struct bt_power_vreg *v = &wcn399x_vregs[i];
		u32 cfg[4];

		snprintf(prop, sizeof(prop), "%s-supply", v->name);
		if (!of_property_present(np, prop))
			continue;

		v->reg = devm_regulator_get(dev, v->name);
		if (IS_ERR(v->reg))
			return dev_err_probe(dev, PTR_ERR(v->reg),
					     "%s\n", v->name);

		snprintf(prop, sizeof(prop), "%s-config", v->name);
		if (!of_property_read_u32_array(np, prop, cfg, 4)) {
			v->min_uv = cfg[0];
			v->max_uv = cfg[1];
			v->load_ua = cfg[2];
		}
		dev_info(dev, "%s: %u-%u uV, %u uA\n", v->name, v->min_uv,
			 v->max_uv, v->load_ua);
	}

	return 0;
}

static int bt_power_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	int i, ret;

	btp = devm_kzalloc(dev, sizeof(*btp), GFP_KERNEL);
	if (!btp)
		return -ENOMEM;

	btp->dev = dev;
	mutex_init(&btp->lock);
	strscpy(btp->compatible, "qcom,wcn3990", sizeof(btp->compatible));
	for (i = 0; i < BT_POWER_SRC_SIZE; i++)
		btp->src_status[i] = PWR_SRC_NOT_AVAILABLE;

	ret = bt_parse_vregs(dev);
	if (ret) {
		btp = NULL;
		return ret;
	}

	btp->rfkill = rfkill_alloc("bt_power", dev, RFKILL_TYPE_BLUETOOTH,
				   &bt_rfkill_ops, NULL);
	if (!btp->rfkill) {
		btp = NULL;
		return -ENOMEM;
	}

	ret = device_create_file(dev, &dev_attr_extldo);
	if (ret)
		dev_warn(dev, "extldo attribute: %d\n", ret);

	/* Off until userspace asks: the HAL owns the power sequence */
	rfkill_init_sw_state(btp->rfkill, true);
	btp->blocked = true;

	ret = rfkill_register(btp->rfkill);
	if (ret) {
		rfkill_destroy(btp->rfkill);
		btp = NULL;
		return ret;
	}

	platform_set_drvdata(pdev, btp);
	return 0;
}

static void bt_power_remove(struct platform_device *pdev)
{
	struct bt_power *p = platform_get_drvdata(pdev);

	device_remove_file(&pdev->dev, &dev_attr_extldo);
	rfkill_unregister(p->rfkill);
	rfkill_destroy(p->rfkill);
	bluetooth_power(0);
	btp = NULL;
}

static const struct of_device_id bt_power_match_table[] = {
	{ .compatible = "qcom,wcn3990" },
	{ }
};
MODULE_DEVICE_TABLE(of, bt_power_match_table);

static struct platform_driver bt_power_driver = {
	.probe = bt_power_probe,
	.remove = bt_power_remove,
	.driver = {
		.name = "bt_power",
		.of_match_table = bt_power_match_table,
	},
};

static int __init bluetooth_power_init(void)
{
	struct device *d;
	int ret;

	ret = platform_driver_register(&bt_power_driver);
	if (ret)
		return ret;

	bt_major = register_chrdev(0, "bt", &bt_dev_fops);
	if (bt_major < 0) {
		ret = bt_major;
		goto err_driver;
	}

	bt_class = class_create("bt-dev");
	if (IS_ERR(bt_class)) {
		ret = PTR_ERR(bt_class);
		goto err_chrdev;
	}

	d = device_create(bt_class, NULL, MKDEV(bt_major, 0), NULL, "btpower");
	if (IS_ERR(d)) {
		ret = PTR_ERR(d);
		goto err_class;
	}

	return 0;

err_class:
	class_destroy(bt_class);
err_chrdev:
	unregister_chrdev(bt_major, "bt");
err_driver:
	platform_driver_unregister(&bt_power_driver);
	return ret;
}

static void __exit bluetooth_power_exit(void)
{
	device_destroy(bt_class, MKDEV(bt_major, 0));
	class_destroy(bt_class);
	unregister_chrdev(bt_major, "bt");
	platform_driver_unregister(&bt_power_driver);
}

module_init(bluetooth_power_init);
module_exit(bluetooth_power_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Bluetooth power switch for the Qualcomm WCN399x HAL");
