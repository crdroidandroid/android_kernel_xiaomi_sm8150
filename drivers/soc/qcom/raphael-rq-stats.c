// SPDX-License-Identifier: GPL-2.0-only
/*
 * msm-5.4's /sys/devices/system/cpu/cpu0/rq-stats/def_timer_ms, for the
 * vendor msm_irqbalance. It uses the node as a deferred sleep: it writes a
 * period, then polls the file and is woken by sysfs_notify() at most that
 * often, but only while the CPUs are awake anyway (on msm-5.4 the scheduler
 * tick queued the notification). Without the node irqbalance gives up
 * ("Failed to sleep for 5 seconds"), exits and init restarts it every 5 s.
 *
 * A deferrable timer gives the same behaviour: it never wakes an idle CPU.
 *
 * Based on drivers/soc/qcom/rq_stats.c from msm-5.4:
 * Copyright (c) 2010-2015, 2017, 2019, The Linux Foundation. All rights reserved.
 */

#include <linux/cpu.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kobject.h>
#include <linux/ktime.h>
#include <linux/sysfs.h>
#include <linux/timer.h>
#include <linux/workqueue.h>

#define RQ_STATS_DEFAULT_JIFFIES	5

static struct kobject *rq_kobj;
static struct timer_list rq_timer;
static struct work_struct rq_work;
static unsigned long rq_period = RQ_STATS_DEFAULT_JIFFIES;
static ktime_t rq_start;

static void rq_work_fn(struct work_struct *work)
{
	/* Wake the pollers */
	sysfs_notify(rq_kobj, NULL, "def_timer_ms");
}

static void rq_timer_fn(struct timer_list *t)
{
	schedule_work(&rq_work);
	mod_timer(&rq_timer, jiffies + READ_ONCE(rq_period));
}

/* As msm-5.4: reading gives the ms since the last write */
static ssize_t def_timer_ms_show(struct kobject *kobj,
				 struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%lld\n",
			  ktime_ms_delta(ktime_get(), READ_ONCE(rq_start)));
}

static ssize_t def_timer_ms_store(struct kobject *kobj,
				  struct kobj_attribute *attr,
				  const char *buf, size_t count)
{
	unsigned int ms;

	if (kstrtouint(buf, 0, &ms))
		return -EINVAL;

	WRITE_ONCE(rq_period, max(msecs_to_jiffies(ms), 1UL));
	WRITE_ONCE(rq_start, ktime_get());
	mod_timer(&rq_timer, jiffies + rq_period);

	return count;
}

static struct kobj_attribute def_timer_ms_attr = __ATTR_RW_MODE(def_timer_ms, 0600);

static struct attribute *rq_attrs[] = {
	&def_timer_ms_attr.attr,
	NULL
};

static const struct attribute_group rq_attr_group = {
	.attrs = rq_attrs,
};

static int __init raphael_rq_stats_init(void)
{
	struct device *cpu0 = get_cpu_device(0);
	int ret;

	if (!cpu0)
		return -ENODEV;

	INIT_WORK(&rq_work, rq_work_fn);
	timer_setup(&rq_timer, rq_timer_fn, TIMER_DEFERRABLE);
	rq_start = ktime_get();

	rq_kobj = kobject_create_and_add("rq-stats", &cpu0->kobj);
	if (!rq_kobj)
		return -ENOMEM;

	ret = sysfs_create_group(rq_kobj, &rq_attr_group);
	if (ret) {
		kobject_put(rq_kobj);
		return ret;
	}
	kobject_uevent(rq_kobj, KOBJ_ADD);

	mod_timer(&rq_timer, jiffies + rq_period);

	return 0;
}
late_initcall(raphael_rq_stats_init);
