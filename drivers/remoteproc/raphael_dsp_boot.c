// SPDX-License-Identifier: GPL-2.0-only
/*
 * msm-5.4 style DSP boot triggers for Android on the upstream remoteprocs.
 *
 * Qualcomm's Android init scripts boot the DSPs by writing 1 to
 * /sys/kernel/boot_adsp/boot, /sys/kernel/boot_cdsp/boot and
 * /sys/kernel/boot_slpi/boot (the msm-5.4 subsystem loaders), the thermal HAL
 * waits for /sys/kernel/boot_adsp/boot to exist, and libadsprpc opens
 * /dev/subsys_{adsp,cdsp,slpi} to hold a DSP up. Provide those on top of the
 * upstream PAS remoteprocs, listed by phandle in the "xiaomi,raphael-dsp-boot"
 * node.
 *
 * Booting happens from a work item: the firmware comes from
 * /vendor/firmware_mnt through ueventd, so it can only load once Android has
 * mounted it, which is also when init writes the boot files. The
 * remoteprocs are booted at most once and stay up; their ssr files are
 * accepted and ignored.
 *
 * Crash storms: remoteproc recovers a crashed DSP right away, every time.
 * A DSP that crashes again as soon as it is back (a user PD faulting on
 * every attach, say) keeps the SoC busy reloading it and its clients
 * reconnecting. After max_crashes crashes within crash_window seconds the
 * DSP's recovery is disabled and it stays down, with a log line saying so;
 * writing "enabled" to /sys/class/remoteproc/remoteprocN/recovery brings
 * it back. msm-5.4 had the same knob (subsystem_restart max_restarts).
 */

#include <linux/device.h>
#include <linux/fs.h>
#include <linux/kobject.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/remoteproc.h>
#include <linux/remoteproc/qcom_rproc.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#define RAPHAEL_DSP_RETRY_MS	2000
#define RAPHAEL_DSP_RETRIES	60

static unsigned int max_crashes = 5;
module_param(max_crashes, uint, 0644);
MODULE_PARM_DESC(max_crashes, "Crashes within crash_window that stop recovery (0: never)");

static unsigned int crash_window = 120;
module_param(crash_window, uint, 0644);
MODULE_PARM_DESC(crash_window, "Crash storm window in seconds");

struct raphael_dsp {
	const char *name;		/* adsp, cdsp, slpi */
	const char *ssr_name;		/* qcom_q6v5_pas ssr_name */
	struct rproc *rproc;		/* once booted */
	struct notifier_block ssr_nb;
	void *ssr_cookie;
	unsigned long crash_start;	/* jiffies of the window's first crash */
	unsigned int crashes;
	struct device_node *np;		/* the remoteproc's node */
	struct kobject *kobj;		/* /sys/kernel/boot_<name> */
	struct miscdevice subsys;	/* /dev/subsys_<name> */
	struct delayed_work work;
	struct mutex lock;
	bool requested;
	bool booted;
	int tries;
};

static struct raphael_dsp raphael_dsps[] = {
	{ .name = "adsp", .ssr_name = "lpass" },
	{ .name = "cdsp", .ssr_name = "cdsp" },
	{ .name = "slpi", .ssr_name = "dsps" },
};

static int raphael_dsp_ssr_notify(struct notifier_block *nb,
				  unsigned long event, void *data)
{
	struct raphael_dsp *dsp = container_of(nb, struct raphael_dsp, ssr_nb);
	struct qcom_ssr_notify_data *notify = data;
	struct rproc *rproc = READ_ONCE(dsp->rproc);

	if (event != QCOM_SSR_BEFORE_SHUTDOWN || !notify || !notify->crashed)
		return NOTIFY_DONE;

	if (!dsp->crashes ||
	    time_after(jiffies, dsp->crash_start + crash_window * HZ)) {
		dsp->crash_start = jiffies;
		dsp->crashes = 0;
	}
	dsp->crashes++;

	pr_warn("raphael-dsp-boot: %s crashed (%u in %u s)\n", dsp->name,
		dsp->crashes, jiffies_to_msecs(jiffies - dsp->crash_start) / 1000);

	/* Stops the next recovery: this one is already under way */
	if (rproc && max_crashes && dsp->crashes >= max_crashes &&
	    !rproc->recovery_disabled) {
		rproc->recovery_disabled = true;
		pr_err("raphael-dsp-boot: %s crashed %u times within %u s, recovery disabled\n",
		       dsp->name, dsp->crashes, crash_window);
	}

	return NOTIFY_DONE;
}

/* Why is the remoteproc missing? Print its binding state and suppliers. */
static void raphael_dsp_explain(struct raphael_dsp *dsp)
{
	struct platform_device *pdev = of_find_device_by_node(dsp->np);
	struct device_link *link;

	if (!pdev) {
		pr_warn("raphael-dsp-boot: %s: no platform device for %pOF\n",
			dsp->name, dsp->np);
		return;
	}

	pr_warn("raphael-dsp-boot: %s: %s driver %s, bound %d\n", dsp->name,
		dev_name(&pdev->dev),
		pdev->dev.driver ? pdev->dev.driver->name : "(none)",
		device_is_bound(&pdev->dev));

	list_for_each_entry(link, &pdev->dev.links.suppliers, c_node)
		pr_warn("raphael-dsp-boot: %s:   supplier %s link status %d bound %d\n",
			dsp->name, dev_name(link->supplier), link->status,
			device_is_bound(link->supplier));

	put_device(&pdev->dev);
}

static void raphael_dsp_work(struct work_struct *work)
{
	struct raphael_dsp *dsp = container_of(to_delayed_work(work),
					       struct raphael_dsp, work);
	struct rproc *rproc;
	int ret;

	mutex_lock(&dsp->lock);
	if (dsp->booted)
		goto out;

	rproc = rproc_get_by_phandle(dsp->np->phandle);
	if (!rproc) {
		if (dsp->tries == 0 || dsp->tries == RAPHAEL_DSP_RETRIES / 2)
			raphael_dsp_explain(dsp);
		if (++dsp->tries < RAPHAEL_DSP_RETRIES)
			schedule_delayed_work(&dsp->work,
					      msecs_to_jiffies(RAPHAEL_DSP_RETRY_MS));
		else
			pr_err("raphael-dsp-boot: %s: remoteproc never appeared\n",
			       dsp->name);
		goto out;
	}

	ret = rproc_boot(rproc);
	if (ret) {
		pr_err("raphael-dsp-boot: %s: boot failed: %d\n", dsp->name, ret);
		rproc_put(rproc);
		if (++dsp->tries < RAPHAEL_DSP_RETRIES)
			schedule_delayed_work(&dsp->work,
					      msecs_to_jiffies(RAPHAEL_DSP_RETRY_MS));
		goto out;
	}

	/* Keep the boot reference and the rproc reference: the DSP stays up */
	WRITE_ONCE(dsp->rproc, rproc);
	dsp->booted = true;
	pr_info("raphael-dsp-boot: %s booted\n", dsp->name);
out:
	mutex_unlock(&dsp->lock);
}

static void raphael_dsp_request(struct raphael_dsp *dsp)
{
	mutex_lock(&dsp->lock);
	if (!dsp->requested && dsp->np) {
		dsp->requested = true;
		dsp->tries = 0;
		schedule_delayed_work(&dsp->work, 0);
	}
	mutex_unlock(&dsp->lock);
}

static struct raphael_dsp *raphael_dsp_from_kobj(struct kobject *kobj)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(raphael_dsps); i++)
		if (raphael_dsps[i].kobj == kobj)
			return &raphael_dsps[i];

	return NULL;
}

static ssize_t boot_show(struct kobject *kobj, struct kobj_attribute *attr,
			 char *buf)
{
	struct raphael_dsp *dsp = raphael_dsp_from_kobj(kobj);

	return sysfs_emit(buf, "%d\n", dsp ? dsp->booted : 0);
}

static ssize_t boot_store(struct kobject *kobj, struct kobj_attribute *attr,
			  const char *buf, size_t count)
{
	struct raphael_dsp *dsp = raphael_dsp_from_kobj(kobj);
	bool val;
	int ret;

	ret = kstrtobool(buf, &val);
	if (ret)
		return ret;

	if (dsp && val)
		raphael_dsp_request(dsp);

	return count;
}

static ssize_t ssr_store(struct kobject *kobj, struct kobj_attribute *attr,
			 const char *buf, size_t count)
{
	return count;
}

static struct kobj_attribute boot_attr = __ATTR(boot, 0644, boot_show, boot_store);
static struct kobj_attribute ssr_attr = __ATTR(ssr, 0220, NULL, ssr_store);

static struct attribute *raphael_dsp_attrs[] = {
	&boot_attr.attr,
	&ssr_attr.attr,
	NULL,
};

static const struct attribute_group raphael_dsp_group = {
	.attrs = raphael_dsp_attrs,
};

static int raphael_subsys_open(struct inode *inode, struct file *filp)
{
	struct miscdevice *misc = filp->private_data;
	struct raphael_dsp *dsp = container_of(misc, struct raphael_dsp, subsys);

	raphael_dsp_request(dsp);

	return 0;
}

static const struct file_operations raphael_subsys_fops = {
	.owner = THIS_MODULE,
	.open = raphael_subsys_open,
};

static void raphael_dsp_teardown(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(raphael_dsps); i++) {
		struct raphael_dsp *dsp = &raphael_dsps[i];

		if (!IS_ERR_OR_NULL(dsp->ssr_cookie))
			qcom_unregister_ssr_notifier(dsp->ssr_cookie, &dsp->ssr_nb);
		dsp->ssr_cookie = NULL;
		if (dsp->subsys.fops)
			misc_deregister(&dsp->subsys);
		if (dsp->kobj)
			kobject_put(dsp->kobj);
		cancel_delayed_work_sync(&dsp->work);
		of_node_put(dsp->np);
	}
}

static int raphael_dsp_boot_probe(struct platform_device *pdev)
{
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(raphael_dsps); i++) {
		struct raphael_dsp *dsp = &raphael_dsps[i];
		char prop[16], name[16];

		mutex_init(&dsp->lock);
		INIT_DELAYED_WORK(&dsp->work, raphael_dsp_work);

		snprintf(prop, sizeof(prop), "qcom,%s", dsp->name);
		dsp->np = of_parse_phandle(pdev->dev.of_node, prop, 0);
		if (!dsp->np) {
			dev_warn(&pdev->dev, "no %s remoteproc\n", dsp->name);
			continue;
		}

		snprintf(name, sizeof(name), "boot_%s", dsp->name);
		dsp->kobj = kobject_create_and_add(name, kernel_kobj);
		if (!dsp->kobj) {
			ret = -ENOMEM;
			goto err;
		}
		ret = sysfs_create_group(dsp->kobj, &raphael_dsp_group);
		if (ret)
			goto err;

		dsp->subsys.minor = MISC_DYNAMIC_MINOR;
		dsp->subsys.name = devm_kasprintf(&pdev->dev, GFP_KERNEL,
						  "subsys_%s", dsp->name);
		dsp->subsys.fops = &raphael_subsys_fops;
		ret = misc_register(&dsp->subsys);
		if (ret) {
			dsp->subsys.fops = NULL;
			goto err;
		}

		dsp->ssr_nb.notifier_call = raphael_dsp_ssr_notify;
		dsp->ssr_cookie = qcom_register_ssr_notifier(dsp->ssr_name,
							     &dsp->ssr_nb);
		if (IS_ERR(dsp->ssr_cookie))
			dev_warn(&pdev->dev, "%s: no ssr notifier: %ld\n",
				 dsp->name, PTR_ERR(dsp->ssr_cookie));
	}

	return 0;

err:
	raphael_dsp_teardown();
	return ret;
}

static void raphael_dsp_boot_remove(struct platform_device *pdev)
{
	raphael_dsp_teardown();
}

static const struct of_device_id raphael_dsp_boot_of_match[] = {
	{ .compatible = "xiaomi,raphael-dsp-boot" },
	{ }
};
MODULE_DEVICE_TABLE(of, raphael_dsp_boot_of_match);

static struct platform_driver raphael_dsp_boot_driver = {
	.probe = raphael_dsp_boot_probe,
	.remove = raphael_dsp_boot_remove,
	.driver = {
		.name = "raphael-dsp-boot",
		.of_match_table = raphael_dsp_boot_of_match,
	},
};
module_platform_driver(raphael_dsp_boot_driver);

MODULE_DESCRIPTION("msm-5.4 style DSP boot triggers for raphael");
MODULE_LICENSE("GPL");
