// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2018-2021, The Linux Foundation. All rights reserved.
 */

#define pr_fmt(fmt) "%s:%s " fmt, KBUILD_MODNAME, __func__

#include <linux/module.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/regmap.h>
#include <linux/err.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/mutex.h>
#include <linux/thermal.h>
#include <linux/slab.h>
#include <linux/nvmem-consumer.h>

#define BCL_DRIVER_NAME       "bcl_pmic5"
#define BCL_MONITOR_EN        0x46
#define BCL_IRQ_STATUS        0x08

#define BCL_IBAT_HIGH             0x4B
#define BCL_IBAT_TOO_HIGH         0x4C
#define BCL_IBAT_READ             0x86
#define BCL_IBAT_SCALING_UA       78127
#define BCL_IBAT_CCM_SCALING_UA   15625

#define BCL_VBAT_READ         0x76
#define BCL_VBAT_ADC_LOW      0x48
#define BCL_VBAT_COMP_LOW     0x49
#define BCL_VBAT_COMP_TLOW    0x4A
#define BCL_VBAT_CONV_REQ     0x72

#define BCL_IRQ_L0       0x1
#define BCL_IRQ_L1       0x2
#define BCL_IRQ_L2       0x4

/*
 * 49827 = 64.879uV (one bit value) * 3 (voltage divider)
 *		* 256 (8 bit shift for MSB)
 */
#define BCL_VBAT_SCALING_UV   49827
#define BCL_VBAT_NO_READING   127
#define BCL_VBAT_MAX_MV       3600
#define BCL_VBAT_THRESH_BASE  2250

#define BCL_IBAT_CCM_OFFSET   800
#define BCL_IBAT_CCM_LSB      100
#define BCL_IBAT_CCM_MAX_VAL  14

#define MAX_PERPH_COUNT       2

enum bcl_dev_type {
	BCL_IBAT_LVL0,
	BCL_IBAT_LVL1,
	BCL_VBAT_LVL0,
	BCL_VBAT_LVL1,
	BCL_VBAT_LVL2,
	BCL_LVL0,
	BCL_LVL1,
	BCL_LVL2,
	BCL_TYPE_MAX,
};

static const char * const bcl_int_names[BCL_TYPE_MAX] = {
	"bcl-ibat-lvl0",
	"bcl-ibat-lvl1",
	"bcl-vbat-lvl0",
	"bcl-vbat-lvl1",
	"bcl-vbat-lvl2",
	"bcl-lvl0",
	"bcl-lvl1",
	"bcl-lvl2",
};

enum bcl_ibat_ext_range_type {
	BCL_IBAT_RANGE_LVL0,
	BCL_IBAT_RANGE_LVL1,
	BCL_IBAT_RANGE_LVL2,
	BCL_IBAT_RANGE_MAX,
};

static const uint32_t bcl_ibat_ext_ranges[BCL_IBAT_RANGE_MAX] = {
	10,		/* default range factor */
	20,
	25
};

struct bcl_device;

struct bcl_peripheral_data {
	int			irq_num;
	int			status_bit_idx;
	long			trip_thresh;
	int			last_val;
	struct mutex		state_trans_lock;
	bool			irq_enabled;
	enum bcl_dev_type	type;
	struct thermal_zone_device *tz_dev;
	struct bcl_device	*dev;
};

struct bcl_device {
	struct device			*dev;
	struct regmap			*regmap;
	uint16_t			fg_bcl_addr;
	bool				ibat_use_qg_adc;
	bool				no_bit_shift;
	bool				ibat_ccm_enabled;
	uint32_t			ibat_ext_range_factor;
	struct bcl_peripheral_data	param[BCL_TYPE_MAX];
};

static int bcl_read_register(struct bcl_device *bcl_perph, int16_t reg_offset,
				unsigned int *data)
{
	int ret;

	ret = regmap_read(bcl_perph->regmap,
			  bcl_perph->fg_bcl_addr + reg_offset, data);
	if (ret < 0)
		pr_err("Error reading register 0x%04x err:%d\n",
				bcl_perph->fg_bcl_addr + reg_offset, ret);
	else
		pr_debug("Read register:0x%04x value:0x%02x\n",
				bcl_perph->fg_bcl_addr + reg_offset, *data);

	return ret;
}

static int bcl_write_register(struct bcl_device *bcl_perph,
				int16_t reg_offset, uint8_t data)
{
	int ret;
	uint16_t base = bcl_perph->fg_bcl_addr;

	ret = regmap_write(bcl_perph->regmap, base + reg_offset, data);
	if (ret < 0) {
		pr_err("Error writing register:0x%04x val:0x%02x err:%d\n",
				base + reg_offset, data, ret);
		return ret;
	}
	pr_debug("wrote 0x%02x to 0x%04x\n", data, base + reg_offset);

	return ret;
}

static void convert_adc_to_vbat_thresh_val(struct bcl_device *bcl, int *val)
{
	/*
	 * Threshold register can be bit shifted from ADC MSB.
	 * So the scaling factor is half in those cases.
	 */
	if (bcl->no_bit_shift)
		*val = (*val * BCL_VBAT_SCALING_UV) / 1000;
	else
		*val = (*val * BCL_VBAT_SCALING_UV) / 2000;
}

static void convert_adc_to_vbat_val(int *val)
{
	*val = (*val * BCL_VBAT_SCALING_UV) / 1000;
}

static void convert_ibat_to_adc_val(struct bcl_device *bcl, int *val,
		int scaling_factor)
{
	/*
	 * Threshold register can be bit shifted from ADC MSB.
	 * So the scaling factor is half in those cases.
	 */
	if (bcl->ibat_use_qg_adc)
		*val = (int)div_s64((s64)*val * 2000 * 2, scaling_factor);
	else if (bcl->no_bit_shift)
		*val = (int)div_s64((s64)*val * 1000 *
				bcl_ibat_ext_ranges[BCL_IBAT_RANGE_LVL0],
				scaling_factor);
	else
		*val = (int)div_s64((s64)*val * 2000 *
				bcl_ibat_ext_ranges[BCL_IBAT_RANGE_LVL0],
				scaling_factor);
}

static void convert_adc_to_ibat_val(struct bcl_device *bcl, int *val,
		int scaling_factor)
{
	/* Scaling factor will be half if ibat_use_qg_adc is true */
	if (bcl->ibat_use_qg_adc)
		*val = (int)div_s64((s64)*val * scaling_factor, 2 * 1000);
	else
		*val = (int)div_s64((s64)*val * scaling_factor,
				1000 * bcl_ibat_ext_ranges[BCL_IBAT_RANGE_LVL0]);
}

static int8_t convert_ibat_to_ccm_val(int ibat)
{
	int8_t val;

	val = (int8_t)((ibat - BCL_IBAT_CCM_OFFSET) / BCL_IBAT_CCM_LSB);

	if (val > BCL_IBAT_CCM_MAX_VAL) {
		pr_err("CCM thresh:%d is invalid, use MAX supported threshold\n",
			ibat);
		val = BCL_IBAT_CCM_MAX_VAL;
	}

	return val;
}

static int bcl_set_ibat(struct thermal_zone_device *tz, int low, int high)
{
	int ret = 0, ibat_ua, thresh_value;
	int8_t val = 0;
	int16_t addr;
	struct bcl_peripheral_data *bat_data = thermal_zone_device_priv(tz);
	struct bcl_device *bcl = bat_data->dev;

	mutex_lock(&bat_data->state_trans_lock);
	thresh_value = high;
	if (bat_data->trip_thresh == thresh_value)
		goto set_trip_exit;

	if (bat_data->irq_num && bat_data->irq_enabled) {
		disable_irq_nosync(bat_data->irq_num);
		bat_data->irq_enabled = false;
	}
	if (thresh_value == INT_MAX) {
		bat_data->trip_thresh = thresh_value;
		goto set_trip_exit;
	}

	ibat_ua = thresh_value;
	if (bcl->ibat_ccm_enabled)
		convert_ibat_to_adc_val(bcl, &thresh_value,
			BCL_IBAT_CCM_SCALING_UA * bcl->ibat_ext_range_factor);
	else
		convert_ibat_to_adc_val(bcl, &thresh_value,
			BCL_IBAT_SCALING_UA * bcl->ibat_ext_range_factor);
	val = (int8_t)thresh_value;
	switch (bat_data->type) {
	case BCL_IBAT_LVL0:
		addr = BCL_IBAT_HIGH;
		pr_debug("ibat high threshold:%d mA ADC:0x%02x\n",
				ibat_ua, val);
		break;
	case BCL_IBAT_LVL1:
		addr = BCL_IBAT_TOO_HIGH;
		if (bcl->ibat_ccm_enabled)
			val = convert_ibat_to_ccm_val(ibat_ua);
		pr_debug("ibat too high threshold:%d mA ADC:0x%02x\n",
				ibat_ua, val);
		break;
	default:
		goto set_trip_exit;
	}
	ret = bcl_write_register(bcl, addr, val);
	if (ret)
		goto set_trip_exit;
	bat_data->trip_thresh = ibat_ua;

	if (bat_data->irq_num && !bat_data->irq_enabled) {
		enable_irq(bat_data->irq_num);
		bat_data->irq_enabled = true;
	}

set_trip_exit:
	mutex_unlock(&bat_data->state_trans_lock);

	return ret;
}

static int bcl_read_ibat(struct bcl_peripheral_data *bat_data, int *adc_value)
{
	int ret;
	unsigned int val = 0;
	struct bcl_device *bcl = bat_data->dev;

	*adc_value = 0;
	ret = bcl_read_register(bcl, BCL_IBAT_READ, &val);
	if (ret)
		return ret;
	/* IBat ADC reading is in 2's compliment form */
	*adc_value = sign_extend32(val, 7);
	if (val == 0) {
		/*
		 * The sensor sometime can read a value 0 if there is
		 * consequtive reads
		 */
		*adc_value = bat_data->last_val;
	} else {
		if (bcl->ibat_ccm_enabled)
			convert_adc_to_ibat_val(bcl, adc_value,
				BCL_IBAT_CCM_SCALING_UA * bcl->ibat_ext_range_factor);
		else
			convert_adc_to_ibat_val(bcl, adc_value,
				BCL_IBAT_SCALING_UA * bcl->ibat_ext_range_factor);
		bat_data->last_val = *adc_value;
	}
	pr_debug("ibat:%d mA ADC:0x%02x\n", bat_data->last_val, val);

	return 0;
}

static int bcl_read_ibat_tz(struct thermal_zone_device *tz, int *temp)
{
	return bcl_read_ibat(thermal_zone_device_priv(tz), temp);
}

static int bcl_get_vbat_trip(struct bcl_device *bcl, int type, int *trip)
{
	int ret;
	unsigned int val = 0;
	int16_t addr;

	*trip = 0;
	switch (type + BCL_VBAT_LVL0) {
	case BCL_VBAT_LVL0:
		addr = BCL_VBAT_ADC_LOW;
		break;
	case BCL_VBAT_LVL1:
		addr = BCL_VBAT_COMP_LOW;
		break;
	case BCL_VBAT_LVL2:
		addr = BCL_VBAT_COMP_TLOW;
		break;
	default:
		return -ENODEV;
	}

	ret = bcl_read_register(bcl, addr, &val);
	if (ret)
		return ret;

	if (addr == BCL_VBAT_ADC_LOW) {
		*trip = val;
		convert_adc_to_vbat_thresh_val(bcl, trip);
	} else {
		*trip = BCL_VBAT_THRESH_BASE + val * 25;
		if (*trip > BCL_VBAT_MAX_MV)
			*trip = BCL_VBAT_MAX_MV;
	}

	return 0;
}

static int bcl_read_vbat(struct bcl_peripheral_data *bat_data, int *adc_value)
{
	int ret;
	unsigned int val = 0;

	*adc_value = 0;
	ret = bcl_read_register(bat_data->dev, BCL_VBAT_READ, &val);
	if (ret)
		return ret;
	*adc_value = val;
	if (*adc_value == BCL_VBAT_NO_READING) {
		*adc_value = bat_data->last_val;
	} else {
		convert_adc_to_vbat_val(adc_value);
		bat_data->last_val = *adc_value;
	}
	pr_debug("vbat:%d mv\n", bat_data->last_val);

	return 0;
}

static int bcl_read_vbat_tz(struct thermal_zone_device *tz, int *temp)
{
	return bcl_read_vbat(thermal_zone_device_priv(tz), temp);
}

static const struct thermal_zone_device_ops vbat_tzd_ops = {
	.get_temp = bcl_read_vbat_tz,
};

static int bcl_set_lbat(struct thermal_zone_device *tz, int low, int high)
{
	struct bcl_peripheral_data *bat_data = thermal_zone_device_priv(tz);

	mutex_lock(&bat_data->state_trans_lock);

	if (high == INT_MAX &&
		bat_data->irq_num && bat_data->irq_enabled) {
		disable_irq_nosync(bat_data->irq_num);
		bat_data->irq_enabled = false;
		pr_debug("lbat[%d]: disable irq:%d\n",
				bat_data->type, bat_data->irq_num);
	} else if (high != INT_MAX &&
		bat_data->irq_num && !bat_data->irq_enabled) {
		enable_irq(bat_data->irq_num);
		bat_data->irq_enabled = true;
		pr_debug("lbat[%d]: enable irq:%d\n",
				bat_data->type, bat_data->irq_num);
	}

	mutex_unlock(&bat_data->state_trans_lock);

	return 0;
}

static int bcl_read_lbat(struct thermal_zone_device *tz, int *adc_value)
{
	int ret;
	unsigned int val = 0;
	struct bcl_peripheral_data *bat_data = thermal_zone_device_priv(tz);
	struct bcl_device *bcl_perph = bat_data->dev;

	*adc_value = 0;
	ret = bcl_read_register(bcl_perph, BCL_IRQ_STATUS, &val);
	if (ret)
		return ret;
	switch (bat_data->type) {
	case BCL_LVL0:
		*adc_value = val & BCL_IRQ_L0;
		break;
	case BCL_LVL1:
		*adc_value = val & BCL_IRQ_L1;
		break;
	case BCL_LVL2:
		*adc_value = val & BCL_IRQ_L2;
		break;
	default:
		pr_err("Invalid sensor type:%d\n", bat_data->type);
		return -ENODEV;
	}
	bat_data->last_val = *adc_value;
	pr_debug("lbat:%d val:%d\n", bat_data->type, bat_data->last_val);

	return 0;
}

static irqreturn_t bcl_handle_irq(int irq, void *data)
{
	struct bcl_peripheral_data *perph_data = data;
	struct bcl_device *bcl_perph = perph_data->dev;
	unsigned int irq_status = 0;
	int ibat = 0, vbat = 0;

	bcl_read_register(bcl_perph, BCL_IRQ_STATUS, &irq_status);
	if (bcl_perph->param[BCL_IBAT_LVL0].tz_dev)
		bcl_read_ibat(&bcl_perph->param[BCL_IBAT_LVL0], &ibat);
	if (bcl_perph->param[BCL_VBAT_LVL0].tz_dev)
		bcl_read_vbat(&bcl_perph->param[BCL_VBAT_LVL0], &vbat);

	if (irq_status & perph_data->status_bit_idx) {
		dev_dbg(bcl_perph->dev,
			"irq:%d triggered for %s status:%u ibat=%d vbat=%d\n",
			irq, bcl_int_names[perph_data->type],
			irq_status, ibat, vbat);
		if (perph_data->tz_dev)
			thermal_zone_device_update(perph_data->tz_dev,
					THERMAL_EVENT_UNSPECIFIED);
	}

	return IRQ_HANDLED;
}

static int bcl_get_ibat_ext_range_factor(struct platform_device *pdev,
		uint32_t *ibat_range_factor)
{
	int ret;
	const char *name;
	struct nvmem_cell *cell;
	size_t len;
	char *buf;
	uint32_t ext_range_index = 0;

	ret = of_property_read_string(pdev->dev.of_node, "nvmem-cell-names",
				      &name);
	if (ret) {
		*ibat_range_factor = bcl_ibat_ext_ranges[BCL_IBAT_RANGE_LVL0];
		return 0;
	}

	cell = nvmem_cell_get(&pdev->dev, name);
	if (IS_ERR(cell))
		return dev_err_probe(&pdev->dev, PTR_ERR(cell),
				     "failed to get nvmem cell %s\n", name);

	buf = nvmem_cell_read(cell, &len);
	nvmem_cell_put(cell);
	if (IS_ERR(buf)) {
		dev_err(&pdev->dev, "failed to read nvmem cell %s\n", name);
		return PTR_ERR(buf);
	}

	if (len == 0 || len > sizeof(uint32_t)) {
		dev_err(&pdev->dev, "nvmem cell length out of range %zu\n",
			len);
		kfree(buf);
		return -EINVAL;
	}
	memcpy(&ext_range_index, buf, len);
	kfree(buf);

	if (ext_range_index >= BCL_IBAT_RANGE_MAX) {
		dev_err(&pdev->dev, "invalid BCL ibat scaling factor %u\n",
			ext_range_index);
		return -EINVAL;
	}

	*ibat_range_factor = bcl_ibat_ext_ranges[ext_range_index];

	return 0;
}

static int bcl_get_devicetree_data(struct platform_device *pdev,
					struct bcl_device *bcl_perph)
{
	struct device_node *dev_node = pdev->dev.of_node;
	u32 reg;

	if (of_property_read_u32(dev_node, "reg", &reg)) {
		dev_err(&pdev->dev, "No fg_bcl registers found\n");
		return -ENODEV;
	}
	bcl_perph->fg_bcl_addr = reg;

	bcl_perph->ibat_use_qg_adc = of_property_read_bool(dev_node,
				"qcom,ibat-use-qg-adc-5a");
	bcl_perph->no_bit_shift = of_property_read_bool(dev_node,
				"qcom,pmic7-threshold");
	bcl_perph->ibat_ccm_enabled = of_property_read_bool(dev_node,
				"qcom,ibat-ccm-hw-support");

	return bcl_get_ibat_ext_range_factor(pdev,
					&bcl_perph->ibat_ext_range_factor);
}

static int bcl_fetch_trip(struct platform_device *pdev,
		enum bcl_dev_type type, struct bcl_peripheral_data *data)
{
	int ret, irq_num;
	const char *int_name = bcl_int_names[type];

	data->irq_num = 0;
	data->irq_enabled = false;
	irq_num = platform_get_irq_byname_optional(pdev, int_name);
	if (irq_num == -EPROBE_DEFER)
		return irq_num;
	if (irq_num <= 0)
		return 0;

	/* Keep it masked until the thermal core arms the trip. */
	irq_set_status_flags(irq_num, IRQ_NOAUTOEN);
	ret = devm_request_threaded_irq(&pdev->dev, irq_num, NULL,
			bcl_handle_irq, IRQF_TRIGGER_RISING | IRQF_ONESHOT,
			int_name, data);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "Error requesting %s irq\n", int_name);
	data->irq_num = irq_num;

	return 0;
}

static void bcl_vbat_init(struct platform_device *pdev,
		enum bcl_dev_type type, struct bcl_device *bcl_perph)
{
	struct bcl_peripheral_data *vbat = &bcl_perph->param[type];
	unsigned int val = 0;
	int ret, i, trip[3] = { 0 };

	mutex_init(&vbat->state_trans_lock);
	vbat->type = type;
	vbat->dev = bcl_perph;
	ret = bcl_read_register(bcl_perph, BCL_VBAT_CONV_REQ, &val);
	if (ret || !val)
		return;

	/*
	 * msm-5.4 exposed the three hardware low-voltage thresholds as trips
	 * of a non-OF "vbat" zone; 6.12 trips are a static table and nothing
	 * was ever bound to them, so register a tripless zone for the reading
	 * and log the thresholds once.
	 */
	for (i = 0; i < 3; i++)
		bcl_get_vbat_trip(bcl_perph, i, &trip[i]);
	dev_info(&pdev->dev, "vbat thresholds: adc-low %d mV, low %d mV, too-low %d mV\n",
		 trip[0], trip[1], trip[2]);

	vbat->tz_dev = thermal_tripless_zone_device_register("vbat", vbat,
							     &vbat_tzd_ops, NULL);
	if (IS_ERR(vbat->tz_dev)) {
		dev_warn(&pdev->dev, "vbat zone register failed: %ld\n",
			 PTR_ERR(vbat->tz_dev));
		vbat->tz_dev = NULL;
		return;
	}
	ret = thermal_zone_device_enable(vbat->tz_dev);
	if (ret) {
		thermal_zone_device_unregister(vbat->tz_dev);
		vbat->tz_dev = NULL;
	}
}

static const struct thermal_zone_device_ops ibat_tzd_ops = {
	.get_temp = bcl_read_ibat_tz,
	.set_trips = bcl_set_ibat,
};

static void bcl_ibat_init(struct platform_device *pdev,
			enum bcl_dev_type type, struct bcl_device *bcl_perph)
{
	struct bcl_peripheral_data *ibat = &bcl_perph->param[type];

	mutex_init(&ibat->state_trans_lock);
	ibat->type = type;
	ibat->dev = bcl_perph;
	ibat->tz_dev = devm_thermal_of_zone_register(&pdev->dev, type, ibat,
						     &ibat_tzd_ops);
	if (IS_ERR(ibat->tz_dev)) {
		dev_dbg(&pdev->dev, "%s zone not registered: %ld\n",
			bcl_int_names[type], PTR_ERR(ibat->tz_dev));
		ibat->tz_dev = NULL;
	}
}

static const struct thermal_zone_device_ops lbat_tzd_ops = {
	.get_temp = bcl_read_lbat,
	.set_trips = bcl_set_lbat,
};

static int bcl_lvl_init(struct platform_device *pdev,
	enum bcl_dev_type type, int sts_bit_idx, struct bcl_device *bcl_perph)
{
	struct bcl_peripheral_data *lbat = &bcl_perph->param[type];
	int ret;

	mutex_init(&lbat->state_trans_lock);
	lbat->type = type;
	lbat->dev = bcl_perph;
	lbat->status_bit_idx = sts_bit_idx;
	ret = bcl_fetch_trip(pdev, type, lbat);
	if (ret)
		return ret;
	if (lbat->irq_num <= 0)
		return 0;

	lbat->tz_dev = devm_thermal_of_zone_register(&pdev->dev, type, lbat,
						     &lbat_tzd_ops);
	if (IS_ERR(lbat->tz_dev)) {
		dev_dbg(&pdev->dev, "%s zone not registered: %ld\n",
			bcl_int_names[type], PTR_ERR(lbat->tz_dev));
		lbat->tz_dev = NULL;
	}

	return 0;
}

static void bcl_remove(struct platform_device *pdev)
{
	struct bcl_device *bcl_perph = platform_get_drvdata(pdev);
	struct thermal_zone_device *tz = bcl_perph->param[BCL_VBAT_LVL0].tz_dev;

	if (tz)
		thermal_zone_device_unregister(tz);
}

static int bcl_probe(struct platform_device *pdev)
{
	struct bcl_device *bcl_perph;
	int err;

	bcl_perph = devm_kzalloc(&pdev->dev, sizeof(*bcl_perph), GFP_KERNEL);
	if (!bcl_perph)
		return -ENOMEM;
	bcl_perph->dev = &pdev->dev;

	bcl_perph->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!bcl_perph->regmap) {
		dev_err(&pdev->dev, "Couldn't get parent's regmap\n");
		return -EINVAL;
	}

	err = bcl_get_devicetree_data(pdev, bcl_perph);
	if (err)
		return err;

	/* Request the level IRQs first: they are the only deferrable part. */
	err = bcl_lvl_init(pdev, BCL_LVL0, BCL_IRQ_L0, bcl_perph);
	if (!err)
		err = bcl_lvl_init(pdev, BCL_LVL1, BCL_IRQ_L1, bcl_perph);
	if (!err)
		err = bcl_lvl_init(pdev, BCL_LVL2, BCL_IRQ_L2, bcl_perph);
	if (err)
		return err;

	bcl_ibat_init(pdev, BCL_IBAT_LVL0, bcl_perph);
	bcl_ibat_init(pdev, BCL_IBAT_LVL1, bcl_perph);
	bcl_vbat_init(pdev, BCL_VBAT_LVL0, bcl_perph);
	platform_set_drvdata(pdev, bcl_perph);

	bcl_write_register(bcl_perph, BCL_MONITOR_EN, BIT(7));

	dev_info(&pdev->dev, "bcl@%04x: ibat %d/%d lvl %d/%d/%d vbat %d\n",
		 bcl_perph->fg_bcl_addr,
		 !!bcl_perph->param[BCL_IBAT_LVL0].tz_dev,
		 !!bcl_perph->param[BCL_IBAT_LVL1].tz_dev,
		 !!bcl_perph->param[BCL_LVL0].tz_dev,
		 !!bcl_perph->param[BCL_LVL1].tz_dev,
		 !!bcl_perph->param[BCL_LVL2].tz_dev,
		 !!bcl_perph->param[BCL_VBAT_LVL0].tz_dev);

	return 0;
}

static const struct of_device_id bcl_match[] = {
	{ .compatible = "qcom,bcl-v5", },
	{},
};
MODULE_DEVICE_TABLE(of, bcl_match);

static struct platform_driver bcl_driver = {
	.probe  = bcl_probe,
	.remove = bcl_remove,
	.driver = {
		.name           = BCL_DRIVER_NAME,
		.of_match_table = bcl_match,
	},
};

module_platform_driver(bcl_driver);
MODULE_DESCRIPTION("QTI PMIC5 battery current limit (BCL) driver");
MODULE_LICENSE("GPL v2");
