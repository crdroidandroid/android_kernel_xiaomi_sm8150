// SPDX-License-Identifier: GPL-2.0-only
/*
 * msm-5.4 style devfreq nodes for the raphael power HAL, as plain
 * interconnect floors.
 *
 * The DerpFest power HAL (libperfmgr, sm8150-common powerhint.json) boosts
 * the memory buses by writing min_freq of the msm-5.4 bus devfreq devices:
 * soc:qcom,cpu-cpu-llcc-bw (bw_hwmon, CPU -> LLCC), soc:qcom,cpu-llcc-ddr-bw
 * (bw_hwmon, LLCC -> DDR), the memlat devices for both clusters and
 * 18321110.qcom,cpuN-cpu-l3-lat (L3). 6.12 has none of them: the CPU OPPs
 * vote DDR and L3 themselves and icc-bwmon scales CPU -> LLCC, so every
 * boost write fails and the HAL logs an error per hint.
 *
 * Register one devfreq device per DT node with the same name, the same
 * frequency table as 5.4 and the powersave governor, so it always sits at
 * min_freq. Its target() turns the frequency into a peak vote on the
 * node's interconnect path: MB/s for the bus devices (scaled like 5.4's
 * devfreq_icc, MB/s * 1048576 / 1000 kBps), Hz * bus width for L3. The
 * lowest table entry votes nothing, so with the HAL idle the floors are
 * gone and 6.12 behaves as before. Votes never exceed the 5.4 table's top.
 *
 * The bw_hwmon tunables the HAL also writes (sample_ms, io_percent, ...)
 * only steer 5.4's traffic governor. 6.12 has no such governor here, so
 * they are accepted, clamped like 5.4 and stored, and do nothing.
 */

#include <linux/devfreq.h>
#include <linux/device.h>
#include <linux/interconnect.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/units.h>

/* 5.4 devfreq_icc: MB/s -> icc units (kBps), MBYTE / 1000 per MB/s */
#define FLOOR_MBPS_TO_KBPS(x)	div_u64((u64)(x) * SZ_1M, 1000)

enum floor_tunable {
	FLOOR_SAMPLE_MS,
	FLOOR_IO_PERCENT,
	FLOOR_HIST_MEMORY,
	FLOOR_HYST_LENGTH,
	FLOOR_HYST_TRIGGER_COUNT,
	FLOOR_NR_TUNABLES,
};

struct devfreq_floor {
	struct device *dev;		/* the device devfreq is named after */
	struct icc_path *path;
	struct devfreq *df;
	struct devfreq_dev_profile profile;
	u32 *table;			/* ascending, 5.4 units */
	unsigned int count;
	u32 bus_width;			/* 0: table in MB/s, else Hz */
	u32 tunables[FLOOR_NR_TUNABLES];
};

static u64 floor_to_kbps(struct devfreq_floor *f, u32 freq)
{
	if (f->bus_width)
		return DIV_ROUND_UP_ULL((u64)freq * f->bus_width, HZ_PER_KHZ);
	return FLOOR_MBPS_TO_KBPS(freq);
}

/*
 * devfreq keeps min_freq as a kHz PM QoS request and truncates the write:
 * the HAL's 9155 arrives as 9000, its 2597 as 2000. Take the first entry
 * at or above the request, then the top entry of the same kHz, so a value
 * from the table is never floored below itself (2597 lands on 2929, the
 * top DDR entry below 3000; all other powerhint values come back exact).
 */
static unsigned int floor_level(struct devfreq_floor *f, unsigned long freq)
{
	unsigned int lvl;

	for (lvl = 0; lvl < f->count - 1; lvl++)
		if (f->table[lvl] >= freq)
			break;

	while (lvl + 1 < f->count &&
	       f->table[lvl + 1] / HZ_PER_KHZ == freq / HZ_PER_KHZ)
		lvl++;

	return lvl;
}

static int floor_target(struct device *dev, unsigned long *freq, u32 flags)
{
	struct devfreq_floor *f = dev_get_drvdata(dev);
	unsigned int lvl = floor_level(f, *freq);
	u64 kbps = lvl ? floor_to_kbps(f, f->table[lvl]) : 0;
	int ret;

	/* The lowest entry is "no floor": leave the bus to its other voters */
	ret = icc_set_bw(f->path, 0, kbps);
	if (ret)
		return ret;

	*freq = f->table[lvl];
	return 0;
}

/* bw_hwmon/: 5.4's tunable names and ranges, stored only */
struct floor_attr {
	struct device_attribute attr;
	enum floor_tunable idx;
	u32 min, max;
};

static struct devfreq_floor *to_floor(struct device *dfdev)
{
	return dev_get_drvdata(dfdev->parent);
}

static ssize_t floor_tunable_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct floor_attr *fa = container_of(attr, struct floor_attr, attr);

	return sysfs_emit(buf, "%u\n", to_floor(dev)->tunables[fa->idx]);
}

static ssize_t floor_tunable_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct floor_attr *fa = container_of(attr, struct floor_attr, attr);
	u32 val;
	int ret;

	ret = kstrtou32(buf, 10, &val);
	if (ret)
		return ret;

	to_floor(dev)->tunables[fa->idx] = clamp(val, fa->min, fa->max);
	return count;
}

#define FLOOR_ATTR(_name, _idx, _min, _max)				\
	static struct floor_attr floor_attr_##_name = {			\
		.attr = __ATTR(_name, 0644, floor_tunable_show,		\
			       floor_tunable_store),			\
		.idx = _idx, .min = _min, .max = _max,			\
	}

FLOOR_ATTR(sample_ms, FLOOR_SAMPLE_MS, 1, 50);
FLOOR_ATTR(io_percent, FLOOR_IO_PERCENT, 1, 400);
FLOOR_ATTR(hist_memory, FLOOR_HIST_MEMORY, 0, 90);
FLOOR_ATTR(hyst_length, FLOOR_HYST_LENGTH, 0, 90);
FLOOR_ATTR(hyst_trigger_count, FLOOR_HYST_TRIGGER_COUNT, 0, 90);

static struct attribute *floor_bw_hwmon_attrs[] = {
	&floor_attr_sample_ms.attr.attr,
	&floor_attr_io_percent.attr.attr,
	&floor_attr_hist_memory.attr.attr,
	&floor_attr_hyst_length.attr.attr,
	&floor_attr_hyst_trigger_count.attr.attr,
	NULL
};

static const struct attribute_group floor_bw_hwmon_group = {
	.name = "bw_hwmon",
	.attrs = floor_bw_hwmon_attrs,
};

static void floor_remove_group(void *data)
{
	struct devfreq_floor *f = data;

	sysfs_remove_group(&f->df->dev.kobj, &floor_bw_hwmon_group);
}

static void floor_remove_devfreq(void *data)
{
	struct devfreq_floor *f = data;

	devfreq_remove_device(f->df);
	f->df = NULL;
	icc_set_bw(f->path, 0, 0);
}

static void floor_remove_opps(void *data)
{
	dev_pm_opp_remove_all_dynamic(data);
}

static void floor_release(struct device *dev)
{
	kfree(dev);
}

static void floor_unregister(void *data)
{
	device_unregister(data);
}

/*
 * 18321110.qcom,cpuN-cpu-l3-lat was a platform device name on 5.4 (reg at
 * the L3 frequency table). Here that reg would land inside osm_l3's region
 * and make osm-l3's ioremap fail with -EBUSY, so the L3 nodes have no reg
 * and name a plain child device after the 5.4 platform device instead.
 */
static struct device *floor_named_dev(struct device *parent, const char *name)
{
	struct device *dev;
	int ret;

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return ERR_PTR(-ENOMEM);

	device_initialize(dev);
	dev->parent = parent;
	dev->release = floor_release;
	ret = dev_set_name(dev, "%s", name);
	if (!ret)
		ret = device_add(dev);
	if (ret) {
		put_device(dev);
		return ERR_PTR(ret);
	}

	ret = devm_add_action_or_reset(parent, floor_unregister, dev);
	return ret ? ERR_PTR(ret) : dev;
}

static int raphael_devfreq_floor_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct devfreq_floor *f;
	const char *name;
	unsigned int i;
	int ret;

	f = devm_kzalloc(dev, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;

	ret = of_property_count_u32_elems(np, "xiaomi,freq-table");
	if (ret < 2)
		return dev_err_probe(dev, -EINVAL, "bad xiaomi,freq-table\n");
	f->count = ret;

	f->table = devm_kcalloc(dev, f->count, sizeof(*f->table), GFP_KERNEL);
	if (!f->table)
		return -ENOMEM;

	ret = of_property_read_u32_array(np, "xiaomi,freq-table", f->table,
					 f->count);
	if (ret)
		return ret;

	for (i = 1; i < f->count; i++)
		if (f->table[i] <= f->table[i - 1])
			return dev_err_probe(dev, -EINVAL,
					     "xiaomi,freq-table not ascending\n");

	of_property_read_u32(np, "xiaomi,bus-width", &f->bus_width);

	f->path = devm_of_icc_get(dev, NULL);
	if (IS_ERR(f->path))
		return dev_err_probe(dev, PTR_ERR(f->path), "no interconnect path\n");

	f->dev = dev;
	if (!of_property_read_string(np, "xiaomi,devfreq-name", &name)) {
		f->dev = floor_named_dev(dev, name);
		if (IS_ERR(f->dev))
			return dev_err_probe(dev, PTR_ERR(f->dev),
					     "cannot add %s\n", name);
	}
	dev_set_drvdata(f->dev, f);

	/* devfreq reads its limits from the OPP table */
	for (i = 0; i < f->count; i++) {
		ret = dev_pm_opp_add(f->dev, f->table[i], 0);
		if (ret) {
			dev_pm_opp_remove_all_dynamic(f->dev);
			return dev_err_probe(dev, ret, "cannot add OPP %u\n",
					     f->table[i]);
		}
	}
	ret = devm_add_action_or_reset(dev, floor_remove_opps, f->dev);
	if (ret)
		return ret;

	f->tunables[FLOOR_SAMPLE_MS] = 50;
	f->tunables[FLOOR_IO_PERCENT] = 16;
	f->tunables[FLOOR_HYST_TRIGGER_COUNT] = 3;

	f->profile.initial_freq = f->table[0];
	f->profile.target = floor_target;

	f->df = devfreq_add_device(f->dev, &f->profile,
				   DEVFREQ_GOV_POWERSAVE, NULL);
	if (IS_ERR(f->df))
		return dev_err_probe(dev, PTR_ERR(f->df), "devfreq failed\n");

	ret = devm_add_action_or_reset(dev, floor_remove_devfreq, f);
	if (ret)
		return ret;

	if (of_property_read_bool(np, "xiaomi,bw-hwmon-tunables")) {
		ret = sysfs_create_group(&f->df->dev.kobj, &floor_bw_hwmon_group);
		if (ret)
			return dev_err_probe(dev, ret, "no bw_hwmon group\n");
		ret = devm_add_action_or_reset(dev, floor_remove_group, f);
		if (ret)
			return ret;
	}

	dev_info(dev, "%s: floor %u..%u %s\n", dev_name(&f->df->dev),
		 f->table[0], f->table[f->count - 1],
		 f->bus_width ? "Hz" : "MB/s");
	return 0;
}

static const struct of_device_id raphael_devfreq_floor_match[] = {
	{ .compatible = "xiaomi,raphael-devfreq-floor" },
	{ }
};
MODULE_DEVICE_TABLE(of, raphael_devfreq_floor_match);

static struct platform_driver raphael_devfreq_floor_driver = {
	.probe = raphael_devfreq_floor_probe,
	.driver = {
		.name = "raphael-devfreq-floor",
		.of_match_table = raphael_devfreq_floor_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(raphael_devfreq_floor_driver);

MODULE_DESCRIPTION("Xiaomi raphael: msm-5.4 devfreq nodes as interconnect floors");
MODULE_LICENSE("GPL");
