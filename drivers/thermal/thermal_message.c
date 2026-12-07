// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xiaomi "thermal_message" interface: /sys/class/thermal/thermal_message.
 *
 * Xiaomi's thermal daemon (mi_thermald) uses these nodes to publish the
 * active thermal profile (sconfig), boost and temperature-state hints, the
 * board temperature it computes, and per-cluster CPU frequency caps
 * (cpu_limits). Same node set and semantics as the Xiaomi SM8150 5.4
 * kernel's drivers/thermal/thermal_core.c; cpu_limits is implemented with a
 * cpufreq max-frequency QoS request per policy instead of poking the cpufreq
 * cooling device state, so it composes with the thermal framework.
 */

#define pr_fmt(fmt) "thermal_message: " fmt

#include <linux/atomic.h>
#include <linux/cpufreq.h>
#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm_qos.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/thermal.h>
#include <linux/err.h>

#include "thermal_core.h"

static atomic_t switch_mode = ATOMIC_INIT(-1);
static atomic_t temp_state = ATOMIC_INIT(0);
static char boost_buf[128];
static char board_sensor_temp[128];
static const char *board_sensor = "invalid";

/*
 * One max-frequency request per cpufreq policy, indexed by the policy's first
 * related CPU (policy->cpu moves when the leader CPU goes offline).
 */
static struct freq_qos_request *cpu_limit_req[NR_CPUS];
/*
 * Junction guard caps (cpu_guard), kept apart from mi_thermald's so neither
 * overwrites the other: the QoS core applies the lower of the two. These are
 * never raised by the skin floor below, since they exist for exactly the case
 * where the die runs hot while the skin is still cool.
 */
static struct freq_qos_request *cpu_guard_req[NR_CPUS];
static DEFINE_MUTEX(cpu_limit_lock);

static ssize_t sconfig_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	return sysfs_emit(buf, "%d\n", atomic_read(&switch_mode));
}

static ssize_t sconfig_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t len)
{
	int val;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;

	atomic_set(&switch_mode, val);
	return len;
}
static DEVICE_ATTR(sconfig, 0664, sconfig_show, sconfig_store);

static ssize_t boost_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	return sysfs_emit(buf, "%s", boost_buf);
}

static ssize_t boost_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t len)
{
	strscpy(boost_buf, buf, sizeof(boost_buf));
	return len;
}
static DEVICE_ATTR_RW(boost);

static ssize_t temp_state_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", atomic_read(&temp_state));
}

static ssize_t temp_state_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t len)
{
	int val;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;

	atomic_set(&temp_state, val);
	return len;
}
static DEVICE_ATTR(temp_state, 0664, temp_state_show, temp_state_store);

/*
 * Skin temperature at or above which the performance-cluster floor below is
 * dropped, so mi_thermald can throttle the device back down (and it stays
 * safe). mi_thermald only reads the quiet_therm zone for its skin profiles.
 */
#define SKIN_SENSOR		"quiet_therm"
#define SKIN_FLOOR_CEIL_MDEG	58000

static bool skin_below_floor_ceiling(void)
{
	struct thermal_zone_device *tz;
	int temp;

	tz = thermal_zone_get_zone_by_name(SKIN_SENSOR);
	if (IS_ERR(tz))
		return false;

	if (thermal_zone_get_temp(tz, &temp))
		return false;

	return temp < SKIN_FLOOR_CEIL_MDEG;
}

static int cpu_qos_set_level(struct freq_qos_request **reqs, bool skin_floor,
			     unsigned int cpu, unsigned int max_freq)
{
	struct cpufreq_policy *policy;
	struct freq_qos_request *req;
	unsigned int i, idx;
	int ret;

	if (cpu >= nr_cpu_ids)
		return -EINVAL;

	/* mi_thermald hotplugs CPUs; find the policy through any online one. */
	policy = cpufreq_cpu_get(cpu);
	for_each_online_cpu(i) {
		if (policy)
			break;
		policy = cpufreq_cpu_get(i);
		if (policy && !cpumask_test_cpu(cpu, policy->related_cpus)) {
			cpufreq_cpu_put(policy);
			policy = NULL;
		}
	}
	if (!policy)
		return -ENODEV;

	idx = cpumask_first(policy->related_cpus);

	/*
	 * mi_thermald's quiet_therm (skin) profiles clamp the gold and prime
	 * clusters to ~1.3-1.8 GHz once the skin passes ~50 C, which is normal
	 * under a sustained game and cripples CPU-bound work (CoD Mobile shader
	 * preload took 10-15 min against ~1 min on stock). Die temperature and
	 * battery current are limited autonomously by LMH DCVS and BCL, so while
	 * on battery, and while skin is still below the ceiling, refuse a skin
	 * cap that would pull a performance cluster below a usable floor. Above
	 * the ceiling, yield so mi_thermald can throttle the device back down --
	 * otherwise a hot chassis cannot cool while any load keeps a fast cluster
	 * available. On external power the charge-thermal profile is left intact.
	 */
	if (skin_floor && idx >= 4 && !power_supply_is_system_supplied() &&
	    skin_below_floor_ceiling()) {
		unsigned int floor = policy->cpuinfo.max_freq * 80 / 100;

		if (max_freq < floor)
			max_freq = floor;
	}

	mutex_lock(&cpu_limit_lock);
	req = reqs[idx];
	if (!req) {
		req = kzalloc(sizeof(*req), GFP_KERNEL);
		if (!req) {
			ret = -ENOMEM;
			goto unlock;
		}
		ret = freq_qos_add_request(&policy->constraints, req,
					   FREQ_QOS_MAX, max_freq);
		if (ret < 0) {
			kfree(req);
			goto unlock;
		}
		reqs[idx] = req;
	} else {
		ret = freq_qos_update_request(req, max_freq);
	}
unlock:
	mutex_unlock(&cpu_limit_lock);
	cpufreq_cpu_put(policy);
	return ret < 0 ? ret : 0;
}

static ssize_t cpu_limits_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return 0;
}

static ssize_t cpu_limits_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t len)
{
	unsigned int cpu, max;
	int ret;

	if (sscanf(buf, "cpu%u %u", &cpu, &max) != 2) {
		pr_err("input param error, can not parse param\n");
		return -EINVAL;
	}

	ret = cpu_qos_set_level(cpu_limit_req, true, cpu, max);
	return ret ? ret : len;
}
static DEVICE_ATTR(cpu_limits, 0664, cpu_limits_show, cpu_limits_store);

static ssize_t cpu_guard_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	return 0;
}

/* "cpu<N> <max kHz>": cap the policy holding CPU N; a high value lifts it. */
static ssize_t cpu_guard_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t len)
{
	unsigned int cpu, max;
	int ret;

	if (sscanf(buf, "cpu%u %u", &cpu, &max) != 2)
		return -EINVAL;

	ret = cpu_qos_set_level(cpu_guard_req, false, cpu, max);
	return ret ? ret : len;
}
static DEVICE_ATTR(cpu_guard, 0664, cpu_guard_show, cpu_guard_store);

static ssize_t board_sensor_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s", board_sensor);
}
static DEVICE_ATTR(board_sensor, 0664, board_sensor_show, NULL);

static ssize_t board_sensor_temp_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s", board_sensor_temp);
}

static ssize_t board_sensor_temp_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t len)
{
	strscpy(board_sensor_temp, buf, sizeof(board_sensor_temp));
	return len;
}
static DEVICE_ATTR(board_sensor_temp, 0664, board_sensor_temp_show,
		   board_sensor_temp_store);

static struct attribute *thermal_message_attrs[] = {
	&dev_attr_sconfig.attr,
	&dev_attr_boost.attr,
	&dev_attr_temp_state.attr,
	&dev_attr_cpu_limits.attr,
	&dev_attr_cpu_guard.attr,
	&dev_attr_board_sensor.attr,
	&dev_attr_board_sensor_temp.attr,
	NULL,
};
ATTRIBUTE_GROUPS(thermal_message);

void thermal_message_init(const struct class *thermal_class)
{
	struct device_node *np;
	struct device *dev;

	np = of_find_node_by_name(NULL, "thermal-message");
	if (np) {
		of_property_read_string(np, "board-sensor", &board_sensor);
		of_node_put(np);
	}

	dev = device_create_with_groups(thermal_class, NULL, MKDEV(0, 0), NULL,
					thermal_message_groups,
					"thermal_message");
	if (IS_ERR(dev))
		pr_warn("create thermal_message node failed: %ld\n",
			PTR_ERR(dev));
}
